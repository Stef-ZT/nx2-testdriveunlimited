// Portable part of the whole-game recompiler runtime: the address -> function table that indirect
// calls dispatch through, host functions, traps. Platform code (host_posix.cpp and the Switch host) supplies
// fnv_host_unknown() for addresses that are neither lifted nor host functions, and fnv_host_log().
#include "fnv_recomp.h"
#include "fnv_recomp_host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <chrono>
#include <algorithm>
#include <vector>

#include <atomic>

// 1: lock-releasing zero stores are release stores (fnv_recomp.h MREL); set by the host before the game's threads start
extern "C" int fnv_weak_memory = 0;

namespace {
// open-addressing table, power-of-two size, key 0 = empty (no function lives at address 0)
uint32_t* g_keys;
FnvFn* g_vals;
uint32_t g_mask, g_count;
HostFn g_host[kHostFnMax];
const char* g_host_names[kHostFnMax];
uint32_t g_host_n;
// import tracing: the first N calls into the platform layer are logged (FNV_TRACE_IMPORTS=<N>, any other value: all).
// Off by default (builds 4-5 traced 40000 on the Switch for the start-up crash: 3 MB of log).
std::atomic<int64_t> g_trace_host_left{[] {
    if (const char* e = getenv("FNV_TRACE_IMPORTS")) { long long n = atoll(e); return (int64_t)(n > 0 ? n : INT64_MAX); }
    return (int64_t)0;
}()};
thread_local uint32_t t_host_index;              // the host function being dispatched (generic stubs read it)
static uint64_t g_hp_ic_miss, g_hp_lookups;      // game thread: inline-cache misses, table lookups
thread_local bool t_is_main;                      // the game's main thread (fnv_mark_main_thread)

inline uint32_t hash(uint32_t a) { a ^= a >> 15; a *= 0x2c1b3c6du; a ^= a >> 12; return a; }

void grow()
{
    uint32_t n = g_mask ? (g_mask + 1) * 2 : 1u << 18;
    uint32_t* keys = (uint32_t*)calloc(n, 4);
    FnvFn* vals = (FnvFn*)calloc(n, sizeof(FnvFn));
    for (uint32_t i = 0; g_mask && i <= g_mask; ++i)
        if (g_keys[i])
        {
            uint32_t j = hash(g_keys[i]) & (n - 1);
            while (keys[j]) j = (j + 1) & (n - 1);
            keys[j] = g_keys[i];
            vals[j] = g_vals[i];
        }
    free(g_keys);
    free(g_vals);
    g_keys = keys;
    g_vals = vals;
    g_mask = n - 1;
    fnv_fn_slots = vals;
}
} // namespace
int fnv_host_prof;                                // see fnv_host_prof_report()
// starts the import trace now for n calls (FNV_TRACE_AT_FRAME, pal_d3d9.cpp)
void fnv_trace_imports_now(int64_t n) { g_trace_host_left.store(n); }

extern "C" void fnv_register_functions(const uint32_t* addrs, const FnvFn* fns, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i)
    {
        if ((g_count + 1) * 2 > g_mask)
            grow();
        uint32_t j = hash(addrs[i]) & g_mask;
        while (g_keys[j] && g_keys[j] != addrs[i]) j = (j + 1) & g_mask;
        if (!g_keys[j]) ++g_count;
        g_keys[j] = addrs[i];
        g_vals[j] = fns[i];
    }
}

FnvFn fnv_lookup(uint32_t addr)
{
    if (!g_mask) return nullptr;
    uint32_t j = hash(addr) & g_mask;
    while (g_keys[j])
    {
        if (g_keys[j] == addr) return g_vals[j];
        j = (j + 1) & g_mask;
    }
    return nullptr;
}

uint32_t fnv_function_count() { return g_count; }

FnvFn* fnv_fn_slots;
// a miss of a call site's inline cache: look the target up, remember (target, slot) at the site, call it. The table
// only grows while the shards register (static constructors), so a slot stays valid for the whole run.
extern "C" void fnv_dispatch_ic(FnvCpu& s, uint32_t addr, uint64_t* ic)
{
    if (addr - fnv_host_base() < 16u * g_host_n) return fnv_dispatch(s, addr);   // an import: as before
    if (__builtin_expect(fnv_host_prof, 0) && t_is_main) ++g_hp_ic_miss;
    if (g_mask && addr)
    {
        uint32_t j = hash(addr) & g_mask;
        while (g_keys[j])
        {
            if (g_keys[j] == addr)
            {
                __atomic_store_n(ic, ((uint64_t)addr << 32) | j, __ATOMIC_RELAXED);
                return g_vals[j](s);
            }
            j = (j + 1) & g_mask;
        }
    }
    fnv_dispatch(s, addr);
}

uint32_t fnv_host_register(const char* name, HostFn fn)
{
    if (g_host_n >= kHostFnMax) { fnv_host_log("[recomp] too many host functions\n"); abort(); }
    g_host[g_host_n] = fn;
    g_host_names[g_host_n] = name;
    return fnv_host_base() + 16u * g_host_n++;
}

uint32_t fnv_host_current() { return t_host_index; }
// the main thread's last import call (name, guest return address): the Switch logs it when the game stops drawing
// and never exits (TDU's menu Quit, 2026-12-19)
std::atomic<uint32_t> g_main_last_import{~0u}, g_main_last_from{0};
void fnv_mark_main_thread() { t_is_main = true; }

// Game-thread profile of platform calls (2026-12-20, 60 fps work): with fnv_host_prof set (Switch: stats=1) every
// call from the game thread into a host function is timed; fnv_host_prof_report() lists the costliest per frame.
// Only the outermost call counts (a host function that calls back into game code keeps that time).
static uint64_t g_hp_ticks[kHostFnMax], g_hp_calls[kHostFnMax];
static int t_hp_depth_main;                      // only the main thread touches it
static inline uint64_t hp_now()
{
#if defined(__SWITCH__)
    // Horizon lets apps read the physical counter (libnx armGetSystemTick); cntvct_el0 crashed build 09 at start
    uint64_t v; __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v)); return v;
#elif defined(__aarch64__)
    uint64_t v; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v)); return v;
#else
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}
static double hp_tick_ns()
{
#if defined(__aarch64__)
    uint64_t f; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f)); return 1e9 / (double)f;
#else
    return 1.0;
#endif
}
// one line per call: "name ms/frame calls/frame"; frames = frames since the last report; resets the counters
int fnv_host_prof_report(char* out, int size, uint64_t frames)
{
    if (!fnv_host_prof || !frames || size < 64) return 0;
    double tn = hp_tick_ns();
    uint64_t total = 0;
    std::vector<uint32_t> idx;
    for (uint32_t i = 0; i < g_host_n; ++i)
        if (g_hp_ticks[i]) { total += g_hp_ticks[i]; idx.push_back(i); }
    size_t k = idx.size() < 12 ? idx.size() : 12;
    std::partial_sort(idx.begin(), idx.begin() + k, idx.end(), [](uint32_t a, uint32_t b) { return g_hp_ticks[a] > g_hp_ticks[b]; });
    int n = snprintf(out, size, "[perf] game thread in platform calls: %.2f ms/frame; inline-cache misses %.0f/frame, "
                     "table lookups %.0f/frame; top:", total * tn / 1e6 / frames, (double)g_hp_ic_miss / frames,
                     (double)g_hp_lookups / frames);
    for (size_t j = 0; j < k && n < size - 80; ++j)
        n += snprintf(out + n, size - n, " %s %.2f ms (%.0f calls)", g_host_names[idx[j]], g_hp_ticks[idx[j]] * tn / 1e6 / frames,
                      (double)g_hp_calls[idx[j]] / frames);
    memset(g_hp_ticks, 0, sizeof g_hp_ticks); memset(g_hp_calls, 0, sizeof g_hp_calls);
    g_hp_ic_miss = g_hp_lookups = 0;
    return n;
}
const char* pal_main_last_import_name() { uint32_t i = g_main_last_import.load(); return i < g_host_n ? g_host_names[i] : "none"; }
uint32_t pal_main_last_import_from() { return g_main_last_from.load(); }

#ifdef FNV_CALL_TRACE
// The first thread to enter recompiled code (the game's main thread) writes its first 4M function entries to the file
// named by FNV_CALL_TRACE_FILE, as little-endian u32 addresses (tools compare two builds' files).
namespace {
FILE* g_trace_file;
uint32_t g_trace_n;
thread_local int t_trace_role;   // 0 unknown, 1 traced, 2 not traced
std::atomic<bool> g_trace_claimed;
}
extern "C" void fnv_trace_enter(uint32_t addr)
{
    if (t_trace_role == 0)
    {
        bool f = false;
        t_trace_role = g_trace_claimed.compare_exchange_strong(f, true) ? 1 : 2;
        if (t_trace_role == 1 && getenv("FNV_CALL_TRACE_FILE")) g_trace_file = fopen(getenv("FNV_CALL_TRACE_FILE"), "wb");
    }
    if (t_trace_role != 1 || !g_trace_file || g_trace_n >= (4u << 20)) return;
    fwrite(&addr, 4, 1, g_trace_file);
    if ((++g_trace_n & 0xfff) == 0) fflush(g_trace_file);
}
#endif

const char* fnv_host_name(uint32_t addr)
{
    uint32_t i = (addr - fnv_host_base()) / 16u;
    return i < g_host_n ? g_host_names[i] : "?";
}

extern "C" void fnv_dispatch(FnvCpu& s, uint32_t addr)
{
    // platform-layer calls first (every Direct3D/Win32 call comes here): they are never in the game's table, and the
    // table probe for them used to run to an empty slot first (2026-12-20)
    uint32_t hb = fnv_host_base();
    if (addr - hb < 16u * g_host_n && (addr - hb) % 16u == 0)
    {
        t_host_index = (addr - hb) / 16u;
        if (t_is_main)   // for the quit watchdog's message only: relaxed (a seq_cst store is a full barrier on ARM)
        {
            g_main_last_import.store(t_host_index, std::memory_order_relaxed);
            g_main_last_from.store(M32(s.esp), std::memory_order_relaxed);
        }
        if (__builtin_expect(fnv_host_prof && t_is_main && !t_hp_depth_main, 0))
        {
            uint32_t i = t_host_index;
            ++t_hp_depth_main;
            uint64_t t0 = hp_now();
            g_host[i](s);
            g_hp_ticks[i] += hp_now() - t0;
            ++g_hp_calls[i];
            --t_hp_depth_main;
            return;
        }
        if (g_trace_host_left.load(std::memory_order_relaxed) <= 0)
            return g_host[(addr - hb) / 16u](s);
        const char* nm = g_host_names[(addr - hb) / 16u];
        // the frequent ones stay out (TlsGetValue only when it finds nothing)
        static const char* const kQuiet[] = {"GetCurrentThreadId", "EnterCriticalSection", "LeaveCriticalSection",
                                             "HeapSize", "TryEnterCriticalSection", "InterlockedIncrement",
                                             "InterlockedDecrement", "GetTickCount", "QueryPerformanceCounter", "timeGetTime",
                                             "HeapAlloc", "HeapFree", "HeapReAlloc", "GetLastError", "SetLastError", "TlsSetValue", "ReadFile", "SetFilePointer"};
        for (const char* q : kQuiet)
            if (!strcmp(nm, q)) return g_host[(addr - hb) / 16u](s);
        uint32_t ret = M32(s.esp), a0 = M32(s.esp + 4), a1 = M32(s.esp + 8), a2 = M32(s.esp + 12);
        g_host[(addr - hb) / 16u](s);
        if (!strcmp(nm, "TlsGetValue") && s.eax) return;
        if (g_trace_host_left.fetch_sub(1) <= 0) return;
        char buf[200];
        snprintf(buf, sizeof buf, "[host] %s(%08x, %08x, %08x) -> %08x (from %08x)%c", g_host_names[(addr - hb) / 16u], a0, a1,
                 a2, s.eax, ret, 10);
        fnv_host_log(buf);
        return;
    }
    if (__builtin_expect(fnv_host_prof, 0) && t_is_main) ++g_hp_lookups;
    if (FnvFn f = fnv_lookup(addr))
        return f(s);
    fnv_host_unknown(s, addr);
}

extern "C" void fnv_rtrap(FnvCpu& s, uint32_t addr, const char* what)
{
    char buf[256];
    snprintf(buf, sizeof buf, "[recomp] trap at %08x: %s (eax=%08x ecx=%08x edx=%08x esp=%08x ebp=%08x)\n", addr, what,
             s.eax, s.ecx, s.edx, s.esp, s.ebp);
    fnv_host_log(buf);
    fnv_host_fatal(s, addr, what);
}

extern "C" void fnv_rtrap_soft(uint32_t addr, const char* what)
{
    static uint32_t seen[256];
    static uint32_t nseen;
    for (uint32_t i = 0; i < nseen; ++i)
        if (seen[i] == addr) return;
    if (nseen < 256) seen[nseen++] = addr;
    char buf[256];
    snprintf(buf, sizeof buf, "[recomp] warning at %08x: %s\n", addr, what);
    fnv_host_log(buf);
}

// Host -> guest call: arguments are pushed right to left (stdcall/cdecl), then a sentinel return address. Returns
// eax; the callee's pop (stdcall) or the caller's cleanup (cdecl) are both handled by restoring esp.
uint32_t fnv_guest_call(FnvCpu& s, uint32_t fn, const uint32_t* args, int nargs)
{
    uint32_t esp0 = s.esp;
    for (int i = nargs - 1; i >= 0; --i)
        PUSH(args[i]);
    PUSH(kGuestReturnSentinel);
    fnv_dispatch(s, fn);
    s.esp = esp0;
    return s.eax;
}
