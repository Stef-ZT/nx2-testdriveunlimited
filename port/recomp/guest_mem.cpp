// Guest memory block and guest heap (guest_mem.h). The heap is TLSF (third_party/tlsf, BSD) over the part of the
// block above heap_lo, behind one mutex. Platforms: Linux (mmap, lazily backed) and the Switch 2 (one aligned
// allocation from libounce's heap: plain memory, nothing mapped twice).
#include "guest_mem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <mutex>
#include <vector>

#if !defined(__SWITCH__)
#include <sys/mman.h>
#endif

extern "C" {
#include "../../third_party/tlsf/tlsf.h"
}

#ifdef FNV_GUEST_BASE_RUNTIME
extern "C" { uint8_t* fnv_guest_base; }
#endif

namespace {
std::mutex g_mx;
tlsf_t g_tlsf;
uint64_t g_size;
uint64_t g_in_use;
uint32_t g_heap_lo;
}

bool gmem_init(uint64_t size, uint32_t heap_lo)
{
#ifdef FNV_GUEST_BASE_RUNTIME
    // The block starts on a 16 MB boundary: the TLSF heap aligns host addresses, so guest alignments (gmemalign) are
    // only right up to the block's own alignment. 16 MB more is taken and the start rounded up.
    const uintptr_t kBlockAlign = 16u << 20;
#if defined(__SWITCH__)
    // 64 KB alignment for the allocation itself: libounce refuses aligned_alloc(2 MiB, 3+ GiB)
    void* raw = aligned_alloc(0x10000, size + kBlockAlign);
    if (!raw) return false;
    void* p = (void*)(((uintptr_t)raw + kBlockAlign - 1) & ~(kBlockAlign - 1));
    // Linux's mmap block is all zeros, the Switch heap is not guaranteed to be: zero it once, so the game finds the same
    // memory on both
    memset(raw, 0, size + kBlockAlign);
#else
    void* raw = mmap(nullptr, size + kBlockAlign, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (raw == MAP_FAILED) return false;
    void* p = (void*)(((uintptr_t)raw + kBlockAlign - 1) & ~(kBlockAlign - 1));
    // test host only, to reproduce console build 2: FNV_TEST_BASE_OFFSET=<bytes> (e.g. 0x10000: a block only 64 KB
    // aligned) and FNV_TEST_DIRTY_MEMORY=<byte> (the block filled with that byte instead of zeros)
    if (const char* o = getenv("FNV_TEST_BASE_OFFSET")) p = (uint8_t*)p + strtoul(o, nullptr, 0);
    if (const char* d = getenv("FNV_TEST_DIRTY_MEMORY")) memset(p, (int)strtoul(d, nullptr, 0), size);
    // test host only: the first 64 KB of guest space (null pointers and small offsets from them) faults, so a stray
    // null access stops at once instead of reading the zero page
    mprotect(p, 0x10000, PROT_NONE);
#endif
    fnv_guest_base = (uint8_t*)p;
#endif
    g_size = size;
    g_heap_lo = heap_lo;
    uint8_t* lo = (uint8_t*)FNV_G(heap_lo);
    size_t ctl = tlsf_size();
    g_tlsf = tlsf_create(lo);
    if (!g_tlsf) return false;
    // TLSF pools are limited to tlsf_block_size_max(); add as many pools as the space needs. The pools start after the
    // control structure (rounded up to 16) and end a page before the block does.
    uint8_t* at = lo + ((ctl + 15) & ~(size_t)15);
    size_t pool = (size_t)(size - heap_lo) - (size_t)(at - lo) - 4096;
    while (pool > 1u << 20)
    {
        size_t n = pool;
        if (n > tlsf_block_size_max() - tlsf_pool_overhead()) n = (tlsf_block_size_max() - tlsf_pool_overhead()) & ~(size_t)4095;
        if (!tlsf_add_pool(g_tlsf, at, n)) return false;
        at += n;
        pool -= n;
    }
    return true;
}

uint64_t gmem_size() { return g_size; }
uint64_t gmem_in_use() { return g_in_use; }

uint32_t gmalloc(uint32_t n) { return gmemalign(16, n); }

uint32_t gmemalign(uint32_t align, uint32_t n)
{
    if (align < 16) align = 16;
    std::lock_guard<std::mutex> lk(g_mx);
    void* p = tlsf_memalign(g_tlsf, align, n ? n : 1);
    if (!p) return 0;
    g_in_use += tlsf_block_size(p);
    return h2g(p);
}

uint32_t gcalloc(uint32_t n, uint32_t m)
{
    uint64_t t = (uint64_t)n * m;
    if (t > 0xffffffffu) return 0;
    uint32_t p = gmalloc((uint32_t)t);
    if (p) memset(g2h<void>(p), 0, (size_t)t);
    return p;
}

uint32_t grealloc(uint32_t p, uint32_t n)
{
    if (!p) return gmalloc(n);
    std::lock_guard<std::mutex> lk(g_mx);
    void* h = g2h<void>(p);
    size_t was = tlsf_block_size(h);
    void* q = tlsf_realloc(g_tlsf, h, n ? n : 1);
    if (!q) return 0;
    g_in_use += tlsf_block_size(q) - was;
    return h2g(q);
}

void gfree(uint32_t p)
{
    if (!p) return;
    std::lock_guard<std::mutex> lk(g_mx);
    void* h = g2h<void>(p);
    g_in_use -= tlsf_block_size(h);
    tlsf_free(g_tlsf, h);
}

uint32_t gblock_size(uint32_t p) { return p ? (uint32_t)tlsf_block_size(g2h<void>(p)) : 0; }

uint32_t gstatic_buf(const void* src, uint32_t n)
{
    uint32_t p = gmalloc(n);
    if (p) memcpy(g2h<void>(p), src, n);
    return p;
}
uint32_t gstatic_str(const char* s) { return gstatic_buf(s, (uint32_t)strlen(s) + 1); }

// ---- host object handles ----------------------------------------------------------------------------------------
namespace {
const uint32_t kHobjMax = 1u << 20;
std::atomic<void*>* g_hobj = new std::atomic<void*>[kHobjMax]();
std::atomic<uint32_t> g_hobj_next{1};
std::mutex g_hobj_mx;
std::vector<uint32_t> g_hobj_free;
}

uint32_t hobj_put(void* p)
{
    uint32_t h = 0;
    {
        std::lock_guard<std::mutex> lk(g_hobj_mx);
        if (!g_hobj_free.empty()) { h = g_hobj_free.back(); g_hobj_free.pop_back(); }
    }
    if (!h) h = g_hobj_next++;
    if (h >= kHobjMax) { fprintf(stderr, "[gmem] host object table full\n"); abort(); }
    g_hobj[h].store(p, std::memory_order_release);
    return h;
}
void* hobj_get(uint32_t h) { return h && h < kHobjMax ? g_hobj[h].load(std::memory_order_acquire) : nullptr; }
void hobj_del(uint32_t h)
{
    if (!h || h >= kHobjMax) return;
    g_hobj[h].store(nullptr, std::memory_order_release);
    std::lock_guard<std::mutex> lk(g_hobj_mx);
    g_hobj_free.push_back(h);
}
