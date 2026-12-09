// Machine state and calling convention for the whole-game recompiler (tools/recomp.py).
// Every original function 0xXXXXXXXX becomes `void f_XXXXXXXX(FnvCpu& s)`. Guest memory is host memory at the
// original addresses (one guest memory block), guest stacks included, so a
// guest pointer is used directly. The same generated code builds for the Linux test host and the Switch.
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

struct FnvCpu
{
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    int zf, sf, cf, of, pf, df;
    int c0, c2, c3;                  // x87 condition codes from the last compare
    double st[8];
    int depth;                       // x87 stack depth (st[depth-1] is ST(0))
    int x87rc;                       // x87 rounding control (control word bits 10-11): 0 nearest, 1 down, 2 up, 3 chop
    alignas(16) uint8_t xmm[8][16];
    uint8_t mm[8][8];
    uint32_t fs_base;                // guest address of this thread's TEB block (fs:[0] = SEH chain head)
    void* host;                     // the host's per-thread data (fnv_recomp_rt.cpp)
};

typedef void (*FnvFn)(FnvCpu&);

extern "C" {
void fnv_dispatch(FnvCpu& s, uint32_t addr);                  // indirect call/jump to a guest address
// inline cache: every indirect call site keeps its last target and that target's
// slot in the function table in one word, so a repeat call skips the table's hash and probe
void fnv_dispatch_ic(FnvCpu& s, uint32_t addr, uint64_t* ic);
extern FnvFn* fnv_fn_slots;                                    // the table's functions (fixed once the shards registered)
void fnv_rtrap(FnvCpu& s, uint32_t addr, const char* what);   // unrecoverable: report and stop the guest
void fnv_rtrap_soft(uint32_t addr, const char* what);         // report once, continue
void fnv_register_functions(const uint32_t* addrs, const FnvFn* fns, uint32_t n);   // one table per shard
}

// Call trace (compile with -DFNV_CALL_TRACE): every recompiled function records its address on entry, so two builds
// (two builds) can be compared until they diverge (fnv_recomp_rt.cpp writes the main thread's sequence).
#ifdef FNV_CALL_TRACE
extern "C" void fnv_trace_enter(uint32_t addr);
#define FNV_ENTER(a) fnv_trace_enter(a)
#else
#define FNV_ENTER(a) ((void)0)
#endif

// Guest memory. FNV_GUEST_BASE_RUNTIME (64-bit hosts: the Switch 2 and the Linux test host): guest address a lives
// at fnv_guest_base + a, inside one plain memory block the host allocates (no fixed or second mappings). Without it,
// guest addresses are host addresses (32-bit x86). FNV_G(a) is the host address as an integer.
#ifdef FNV_GUEST_BASE_RUNTIME
extern "C" uint8_t* fnv_guest_base;
#define FNV_G(a) ((uintptr_t)fnv_guest_base + (uintptr_t)(uint32_t)(a))
// at the top of every recompiled body (tools/recomp.py): the base in a local of the same name, which FNV_G then
// uses. The global could be overwritten by any guest store as far as the compiler knows, so it was reloaded after each.
#define FNV_BASE_LOCAL uint8_t* const fnv_guest_base = ::fnv_guest_base; (void)fnv_guest_base; \
    alignas(16) uint8_t fnv_xl[8][16]; s.bind_xmm(fnv_xl)
#else
#define FNV_G(a) ((uintptr_t)(uint32_t)(a))
#define FNV_BASE_LOCAL alignas(16) uint8_t fnv_xl[8][16]; s.bind_xmm(fnv_xl)
#endif
#define M8(a) (*(uint8_t*)FNV_G(a))
#define M16(a) (*(uint16_t*)FNV_G(a))
#define M32(a) (*(uint32_t*)FNV_G(a))
#define M64(a) (*(uint64_t*)FNV_G(a))
#define MF(a) (*(float*)FNV_G(a))
#define MD(a) (*(double*)FNV_G(a))
#define X(i) (s.xmm[i])
#define MMX(i) (s.mm[i])
// Lock release on weakly ordered CPUs (ARM: Apple Silicon, phones). The game releases its spinlocks with a plain
// store of 0 (`owner = 0`, inlined in dozens of functions), which on x86 orders every earlier store and load before it.
// A plain store on ARM64 (`str`) is unordered, so another core could take the lock and still see the critical section's
// writes half done (heap pool lists, scene lists: a wild `free` in report 20261117-M5S4QA). tools/recomp.py lowers
// every 32-bit store of zero to non-stack memory as MREL: with fnv_weak_memory set (FNV_MEMORY_ORDER=weak
// unless the CPU is x86) a zero becomes a release store (`stlr`), elsewhere it stays a plain store.
extern "C" int fnv_weak_memory;
inline void fnv_store_release0(uint32_t a)
{
    if (a & 3u) { __atomic_thread_fence(__ATOMIC_RELEASE); M32(a) = 0u; }      // atomics need natural alignment
    else __atomic_store_n((uint32_t*)FNV_G(a), 0u, __ATOMIC_RELEASE);
}
// the Switch is always weak: a constant there (the global had to be reloaded after every guest store)
#if defined(__SWITCH__) && defined(__aarch64__)
#define FNV_WEAK_MEMORY 1
#else
#define FNV_WEAK_MEMORY fnv_weak_memory
#endif
#define MREL(a, v) do { uint32_t a__ = (uint32_t)(a), v__ = (uint32_t)(v); \
    if (__builtin_expect(v__ == 0u && FNV_WEAK_MEMORY, 0)) fnv_store_release0(a__); else M32(a__) = v__; } while (0)
#define PUSH(v) do { uint32_t v__ = (uint32_t)(v); s.esp -= 4; M32(s.esp) = v__; } while (0)
#define POP() (s.esp += 4, M32(s.esp - 4))
#define ST(i) (s.st[s.depth - 1 - (i)])
#define FPUSH(v) do { double v__ = (v); s.st[s.depth++] = v__; } while (0)
#define FPOP() (s.depth--)
// fist/fistp/frndint under the x87 rounding control the game set with fldcw. Games truncate with their own
// `fnstcw; or 0xc00; fldcw; fistp` sequences; rounding to nearest there would move values by one.
// Out of range or NaN gives the x86 "integer indefinite" (0x8000...).
inline double fnv_x87_round(double v, int rc)
{
    switch (rc & 3) { case 1: return floor(v); case 2: return ceil(v); case 3: return trunc(v); default: return nearbyint(v); }
}
inline uint16_t fnv_fist16(double v, int rc) { double r = fnv_x87_round(v, rc); return r >= -32768.0 && r < 32768.0 ? (uint16_t)(int16_t)r : 0x8000u; }
inline uint32_t fnv_fist32(double v, int rc) { double r = fnv_x87_round(v, rc); return r >= -2147483648.0 && r < 2147483648.0 ? (uint32_t)(int32_t)r : 0x80000000u; }
inline uint64_t fnv_fist64(double v, int rc)
{
    double r = fnv_x87_round(v, rc);
    return r >= -9223372036854775808.0 && r < 9223372036854775808.0 ? (uint64_t)(int64_t)r : 0x8000000000000000ull;
}

#include "../runtime/fnv_lift_ops.h"

// x86 intrinsics the lifted code uses (rdtsc, cpuid, MXCSR), as fnv_* functions: native on 32-bit x86, emulated on
// every other host (64-bit hosts too: the game must see the CPU fnv_host_cpuid describes, SSE2 and nothing newer)
#if defined(__i386__) || defined(_M_IX86)
#include <intrin.h>
#include <xmmintrin.h>
inline uint64_t fnv_rdtsc() { return __rdtsc(); }
inline void fnv_cpuidex(int out[4], int leaf, int sub) { __cpuidex(out, leaf, sub); }
inline uint32_t fnv_getcsr() { return _mm_getcsr(); }
inline void fnv_setcsr(uint32_t v) { _mm_setcsr(v); }
#else
uint64_t fnv_host_rdtsc(void);                          // host clock in "cycles" (Switch: the system tick, never cntvct_el0)
void fnv_host_cpuid(int out[4], int leaf, int sub);     // the CPU the game should see (SSE2, no newer)
inline uint64_t fnv_rdtsc() { return fnv_host_rdtsc(); }
inline void fnv_cpuidex(int out[4], int leaf, int sub) { fnv_host_cpuid(out, leaf, sub); }
inline uint32_t& fnv_mxcsr() { static thread_local uint32_t v = 0x1f80u; return v; }
inline uint32_t fnv_getcsr() { return fnv_mxcsr(); }
inline void fnv_setcsr(uint32_t v) { fnv_mxcsr() = v; }
#endif

// Registers in locals. A recompiled function body names its machine state `s`, which is an FnvLocal over the
// thread's FnvCpu (`s_`): the integer registers and the flags the body uses are plain locals, so the compiler keeps
// them in registers. Through the FnvCpu they would be reloaded after every guest store, since guest memory may alias
// anything (the build has no strict aliasing). The locals go back to the FnvCpu before anything else can see it (a
// call, a return, a tail jump, a trap) and are reloaded after a call returns. M (tools/recomp.py) says which fields
// the body uses: bit 0-7 eax..edi, bit 8 zf/sf/cf/of/pf, bit 9 df, bits 10-17 xmm0-7 (TDU's SSE maths: in memory,
// every guest store forced the compiler to reload them). A field outside M is never touched, so the
// FnvCpu's value passes through unchanged. The arithmetic flags are not stored at a call or return and not reloaded
// after a call: MSVC never reads a flag across a call (tools/flags_scan.py checks the whole exe); stored, the last flag
// result before every call stayed live code. Tail jumps keep them (out_jmp). x87, MMX and fs_base stay in the FnvCpu (references).
// xmm registers: in bodies that make no calls (tools/recomp.py sets bits 10-17 only there) a local array of the body
// (FNV_BASE_LOCAL) holds the ones it uses, so guest stores cannot alias them (TDU's matrix functions shrank to a third);
// elsewhere they stay in the FnvCpu. Not a member of FnvLocal: a partly written xmm (movss) made GCC keep the whole
// FnvLocal in memory, registers and flags included (Switch compiler, 2026-12-09: +15% code over shard 19).
template <unsigned M>
struct FnvLocal
{
    FnvCpu& c;
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    int zf, sf, cf, of, pf, df;
    uint8_t (*xmm)[16];               // c.xmm, or the body's local copy (bind_xmm)
    int &c0, &c2, &c3;
    double (&st)[8];
    int& depth;
    int& x87rc;
    uint8_t (&mm)[8][8];
    uint32_t& fs_base;
    explicit FnvLocal(FnvCpu& c_)
        : c(c_), xmm(c_.xmm), c0(c_.c0), c2(c_.c2), c3(c_.c3), st(c_.st), depth(c_.depth), x87rc(c_.x87rc), mm(c_.mm), fs_base(c_.fs_base)
    {
        in();
        if (M & 256) { zf = c.zf; sf = c.sf; cf = c.cf; of = c.of; pf = c.pf; }
    }
    inline __attribute__((always_inline)) void bind_xmm(uint8_t (*local)[16])
    {
        if (!(M >> 10 & 0xffu)) return;
        xmm = local;
        xin();
    }
    // a tail jump (RJMP, TAILCALL) passes the flags on: some "functions" start inside another one's code, after a
    // compare (a start found from data, 0x515010), and the code before them falls through
    inline __attribute__((always_inline)) void out_jmp()
    {
        out();
        if (M & 256) { c.zf = zf; c.sf = sf; c.cf = cf; c.of = of; c.pf = pf; }
    }
    inline __attribute__((always_inline)) void in()
    {
        if (M & 1) eax = c.eax;
        if (M & 2) ecx = c.ecx;
        if (M & 4) edx = c.edx;
        if (M & 8) ebx = c.ebx;
        if (M & 16) esp = c.esp;
        if (M & 32) ebp = c.ebp;
        if (M & 64) esi = c.esi;
        if (M & 128) edi = c.edi;
        if (M & 512) df = c.df;
    }
    inline __attribute__((always_inline)) void xin()
    {
        // constant indices only (a loop here kept the whole FnvLocal in memory: GCC did not unroll it)
#define FNV_XIN(i) if (M >> (10 + i) & 1) memcpy(xmm[i], c.xmm[i], 16);
        if (!(M >> 10 & 0xffu)) return;
        FNV_XIN(0) FNV_XIN(1) FNV_XIN(2) FNV_XIN(3) FNV_XIN(4) FNV_XIN(5) FNV_XIN(6) FNV_XIN(7)
#undef FNV_XIN
    }
    // after a call to a function that keeps the registers in NR (tools/callee_saved.py): those stay as they are
    inline __attribute__((always_inline)) void in_keep(unsigned nr)
    {
        if ((M & 1) && !(nr & 1)) eax = c.eax;
        if ((M & 2) && !(nr & 2)) ecx = c.ecx;
        if ((M & 4) && !(nr & 4)) edx = c.edx;
        if ((M & 8) && !(nr & 8)) ebx = c.ebx;
        if ((M & 16) && !(nr & 16)) esp = c.esp;
        if ((M & 32) && !(nr & 32)) ebp = c.ebp;
        if ((M & 64) && !(nr & 64)) esi = c.esi;
        if ((M & 128) && !(nr & 128)) edi = c.edi;
        if (M & 512) df = c.df;
    }
    inline __attribute__((always_inline)) void out()
    {
        if (M & 1) c.eax = eax;
        if (M & 2) c.ecx = ecx;
        if (M & 4) c.edx = edx;
        if (M & 8) c.ebx = ebx;
        if (M & 16) c.esp = esp;
        if (M & 32) c.ebp = ebp;
        if (M & 64) c.esi = esi;
        if (M & 128) c.edi = edi;
        if (M & 512) c.df = df;
#define FNV_XOUT(i) if (M >> (10 + i) & 1) memcpy(c.xmm[i], xmm[i], 16);
        if (!(M >> 10 & 0xffu)) return;
        FNV_XOUT(0) FNV_XOUT(1) FNV_XOUT(2) FNV_XOUT(3) FNV_XOUT(4) FNV_XOUT(5) FNV_XOUT(6) FNV_XOUT(7)
#undef FNV_XOUT
    }
};
inline FnvCpu& fnv_c(FnvCpu& s) { return s; }
inline void fnv_out(FnvCpu&) {}
inline void fnv_in(FnvCpu&) {}
template <unsigned M> inline FnvCpu& fnv_c(FnvLocal<M>& s) { return s.c; }
template <unsigned M> inline __attribute__((always_inline)) void fnv_out(FnvLocal<M>& s) { s.out(); }
template <unsigned M> inline __attribute__((always_inline)) void fnv_in(FnvLocal<M>& s) { s.in(); }
inline void fnv_out_jmp(FnvCpu&) {}
template <unsigned M> inline __attribute__((always_inline)) void fnv_out_jmp(FnvLocal<M>& s) { s.out_jmp(); }
inline void fnv_in_keep(FnvCpu&, unsigned) {}
template <unsigned M> inline __attribute__((always_inline)) void fnv_in_keep(FnvLocal<M>& s, unsigned nr) { s.in_keep(nr); }

// call: the original return address goes on the guest stack, then the callee's host function runs; its `ret N`
// pops that address and N argument bytes. Direct calls name the function; indirect ones dispatch on the address.
#define RCALL(fn, ret) do { PUSH(ret); fnv_out(s); fn(fnv_c(s)); fnv_in(s); } while (0)
#define FNV_IDISPATCH(c, t) do { static uint64_t ic__; const uint64_t v__ = __atomic_load_n(&ic__, __ATOMIC_RELAXED); \
    if (__builtin_expect((uint32_t)(v__ >> 32) == (t) && v__ != 0, 1)) fnv_fn_slots[(uint32_t)v__](c); \
    else fnv_dispatch_ic((c), (t), &ic__); } while (0)
#define RCALLI(target, ret) do { uint32_t t__ = (uint32_t)(target); PUSH(ret); fnv_out(s); FNV_IDISPATCH(fnv_c(s), t__); fnv_in(s); } while (0)
// tail jump: the target's ret returns for both
// calls whose callee keeps the registers in NR (bits: 8 ebx, 32 ebp, 64 esi, 128 edi): not reloaded afterwards.
// NS (registers not stored before the call) is always 0 from tools/recomp.py.
#define RCALLK(fn, ret, ns, nr) do { PUSH(ret); fnv_out(s); fn(fnv_c(s)); fnv_in_keep(s, (nr)); } while (0)
#define RCALLIK(target, ret, ns, nr) do { uint32_t t__ = (uint32_t)(target); PUSH(ret); fnv_out(s); \
    FNV_IDISPATCH(fnv_c(s), t__); fnv_in_keep(s, (nr)); } while (0)
#define RJMP(fn) do { fnv_out_jmp(s); fn(fnv_c(s)); return; } while (0)
#define TAILCALL(target) do { uint32_t t__ = (uint32_t)(uintptr_t)(target); fnv_out_jmp(s); FNV_IDISPATCH(fnv_c(s), t__); return; } while (0)
#define RETURN(nbytes) do { s.esp += 4u + (uint32_t)(nbytes); fnv_out(s); return; } while (0)

// traps emitted by the lifter code paths the recompiler reuses
#define fnv_trap(a, w) (fnv_out(s), fnv_rtrap(fnv_c(s), (a), (w)))
#define fnv_trap_soft(a, w) fnv_rtrap_soft((a), (w))

// ---- additions for the newer tools/recomp.py passes ----

// tools/x87_static.py: x87 values in locals x87_N above the entry depth x87_base. FSW_AT(r): the status word with
// TOP for the real depth (x87_base + r). X87_CHECK(n, ret): after a call, the callee must have left n values.
#define FSW_AT(r) ((uint32_t)((s.c0 << 8) | (s.c2 << 10) | (((8 - (s.depth + (r))) & 7) << 11) | (s.c3 << 14)))
#define X87_CHECK(n, ret) do { if (__builtin_expect(s.depth != x87_base + (n), 0)) \
    fnv_trap((ret), "x87 stack depth after this call differs from the static analysis"); } while (0)

// tools/stack_slots.py: [ebp +/- N] frame slots as C++ locals (sl_pNN arguments, sl_mNN locals). FNV_SLA/FNV_SLL
// load a slot from the guest frame once it is set up; FNV_SL/FNV_SLF/FNV_SLD name it as an integer/float/double.
#define FNV_SL(name, addr, fn, off) (name)
#define FNV_SLF(name, addr, fn, off) (*(float*)&(name))
#define FNV_SF(name) (*(float*)&(name))
#define FNV_SLD(name, addr, fn, off) (*(double*)&(name))
#define FNV_SLA(name, addr) memcpy(&(name), (const void*)FNV_G(addr), sizeof(name))
#define FNV_SLL(name, addr) memcpy(&(name), (const void*)FNV_G(addr), sizeof(name))

// tools/recomp.py INLINE_IMPORTS and instruction helpers
uint32_t fnv_tls_get(FnvCpu& c, uint32_t index);          // TlsGetValue (pal_kernel.cpp)
