// Guest memory on 64-bit hosts (FNV_GUEST_BASE_RUNTIME): one plain block, allocated once by the host, holds the whole
// 32-bit guest address space the game sees: guest address a is fnv_guest_base + a. The exe image sits at its original
// addresses (0x00400000..), everything else the game or the platform layer hands to the game (heaps, stacks, TEBs,
// D3D9 lock buffers, COM objects, strings) comes from the guest heap below, inside the same block.
// No second mapping, no fixed addresses, no page-fault tricks: the Switch 2 rules (CLAUDE.md).
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "fnv_guest_ptr.h"

// host side: set up the block (size bytes of guest address space; the heap starts at heap_lo)
bool gmem_init(uint64_t size, uint32_t heap_lo);
uint64_t gmem_size();

// guest heap: guest addresses, 16-byte aligned, 0 on failure. Thread-safe.
uint32_t gmalloc(uint32_t n);
uint32_t gcalloc(uint32_t n, uint32_t m);
uint32_t gmemalign(uint32_t align, uint32_t n);
uint32_t grealloc(uint32_t p, uint32_t n);
void gfree(uint32_t p);
uint32_t gblock_size(uint32_t p);
uint64_t gmem_in_use();

// a copy of a host string / buffer in guest memory, kept for the life of the process (static answers like
// GetCommandLineA, D3DXGetPixelShaderProfile)
uint32_t gstatic_str(const char* s);
uint32_t gstatic_buf(const void* p, uint32_t n);

#ifdef FNV_GUEST_BASE_RUNTIME
// host pointer -> guest address: only for pointers into the guest block
inline uint32_t h2g(const void* p) { return (uint32_t)((uintptr_t)p - (uintptr_t)fnv_guest_base); }
#else
inline uint32_t h2g(const void* p) { return (uint32_t)(uintptr_t)p; }
#endif
template <typename T> inline T* g2h(uint32_t a) { return (T*)FNV_P(a); }

// Host objects the game holds a 32-bit word for (the host mutex of a CRITICAL_SECTION, the C++ object behind a guest
// COM object): a 64-bit pointer does not fit, so the word is a handle into this table. Lookups are lock-free.
uint32_t hobj_put(void* p);     // a new handle (never 0 or 0xffffffff)
void* hobj_get(uint32_t h);     // nullptr for 0 / unknown
void hobj_del(uint32_t h);      // the handle may be handed out again
