// 64-bit POSIX host for the whole-game recompiler: the headless Linux test host now, the base of the Switch 2 host
// (__SWITCH__). Based on the recompiler's MIT-licensed web host (LICENSE-recompiler-MIT).
//
// Memory: one guest block (guest_mem.cpp) is the game's whole 32-bit address space, guest address a at
// fnv_guest_base + a. The exe is copied to its original addresses (0x00400000..); heaps, stacks, TEBs and every
// buffer the platform layer gives the game come from the guest heap in the same block. Host functions get addresses
// from 0xF0000000, outside the block: dispatch keys, never dereferenced.
//
// usage: mwr_posix --exe <game>/mbwr_pc.exe [--docs <folder>] [--log <file>]
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "guest_mem.h"
void fnv_mark_main_thread();                  // fnv_recomp_rt.cpp
#include "pal.h"
#include "pal_d3d9.h"
#include "pal_fs.h"
#include <filesystem>
#include "pal_sound.h"
extern "C" int fnv_weak_memory;            // fnv_recomp_rt.cpp

void guest_backtrace(FnvCpu& s);   // the guest call stack into the log (below)

// The platform around the game. Linux: the headless test host (below). Switch 2: port/switch2/mwr/host_switch2.cpp
// (window, Vulkan renderer on the command ring, pads, the app's own SD folder, a clean exit through the system).
#ifdef __SWITCH__
void host_platform_start();                 // after the exe is mapped, before the game starts
[[noreturn]] void host_platform_run();      // the main thread's loop while the game runs
[[noreturn]] void host_platform_exit(int code);
void host_platform_place_thread(int core);  // pin the calling thread to a core (core < 0: the next of the others)
void host_platform_paths(const char** exe, const char** docs, const char** log);
void host_platform_memlog();
#endif

extern int fnv_host_prof;                        // fnv_recomp_rt.cpp
int fnv_host_prof_report(char* out, int size, uint64_t frames);
extern std::atomic<uint32_t> g_frames_presented; // pal_d3d9.cpp
namespace {
struct ImportInfo { const char* dll; const char* name; const char* real; uint32_t arg_bytes; int cdecl_; };
const ImportInfo kImports[] = {
#include "../../out/recomp/import_table.inc"
};

// guest address space: below the host-function range; the heap starts above the exe image
const uint64_t kGuestSize = 0x80000000ull;          // 2 GB: the exe is not large-address-aware (Windows gave it 2 GB); the rest of the Switch heap is for Vulkan and thread stacks
const uint32_t kHeapLo = 0x02000000u;                // TestDriveUnlimited.exe ends at 0x016af000

FILE* g_log;
uint32_t g_image_lo, g_image_hi, g_entry, g_text_lo, g_text_hi;
std::string g_exe_path, g_docs, g_exe_virtual;   // g_exe_virtual: C:\TDU\TestDriveUnlimited.exe (what the game sees)
uint32_t g_tls_start, g_tls_end, g_tls_zero, g_tls_index, g_tls_callbacks;
bool g_has_tls;

void logf(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log ? g_log : stderr, fmt, ap);
    va_end(ap);
#ifndef __SWITCH__
    fflush(g_log ? g_log : stderr);          // the Switch's SD card is slow: host_switch2.cpp flushes in blocks
#endif
}

[[noreturn]] void host_exit(int code)
{
#ifdef __SWITCH__
    host_platform_exit(code);
#else
    fflush(nullptr);
    _exit(code);                             // no static destructors: other game threads still run
#endif
}

struct HostThread
{
    FnvCpu cpu;
    uint32_t teb, stack_lo, stack_hi;
};
thread_local HostThread* t_ht;
HostThread* g_main_ht;

uint32_t galloc(uint32_t size)
{
    uint32_t p = gmemalign(65536, (size + 65535) & ~65535u);
    if (!p) { logf("[posix] guest memory exhausted (%u bytes asked, %llu in use)\n", size, (unsigned long long)gmem_in_use()); abort(); }
    memset(g2h<void>(p), 0, size);
    return p;
}

HostThread* g_all_threads[64];

// guest threads that have ended (fnv_host_spawn): their guest stack and TEB are reused by the next thread. World
// Racing starts a loader thread for every car preview in its menus; without reuse each took 4 MB of guest memory
// for good (console log 2026-11-29: 1478 MB guest heap, then no thread could start).
std::mutex g_free_mx;
std::vector<HostThread*> g_free_threads;
HostThread* reuse_thread(uint32_t stack_size)
{
    HostThread* ht = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_free_mx);
        for (size_t i = 0; i < g_free_threads.size(); ++i)
            if (g_free_threads[i]->stack_hi - g_free_threads[i]->stack_lo >= stack_size)
            {
                ht = g_free_threads[i];
                g_free_threads.erase(g_free_threads.begin() + i);
                break;
            }
    }
    if (!ht) return nullptr;
    uint32_t teb = ht->teb, lo = ht->stack_lo, hi = ht->stack_hi;
    memset((void*)&ht->cpu, 0, sizeof ht->cpu);
    memset(g2h<void>(teb), 0, 0x800);
    M32(teb + 0x00) = 0xffffffffu;
    M32(teb + 0x04) = hi;
    M32(teb + 0x08) = lo;
    M32(teb + 0x18) = teb;
    M32(teb + 0x2c) = teb + 0x800;
    if (g_has_tls)
    {
        uint32_t len = g_tls_end - g_tls_start, block = M32(teb + 0x800);
        if (block) { memcpy(g2h<void>(block), g2h<void>(g_tls_start), len); memset(g2h<void>(block + len), 0, g_tls_zero); }
    }
    ht->cpu.fs_base = teb;
    ht->cpu.esp = hi - 64;
    ht->cpu.host = ht;
    return ht;
}
HostThread* new_thread(uint32_t stack_size)
{
    if (HostThread* ht = reuse_thread(stack_size)) return ht;
    static HostThread s_threads[64];
    static std::atomic<int> s_nthreads;
    int slot = s_nthreads++;
    HostThread* ht = slot < 64 ? &s_threads[slot] : (HostThread*)aligned_alloc(64, sizeof(HostThread));
    if (slot < 64) g_all_threads[slot] = ht;
    memset((void*)ht, 0, sizeof(HostThread));
    ht->stack_lo = galloc(stack_size);
    ht->stack_hi = ht->stack_lo + stack_size;
    uint32_t teb = ht->teb = galloc(0x1000);
    M32(teb + 0x00) = 0xffffffffu;
    M32(teb + 0x04) = ht->stack_hi;
    M32(teb + 0x08) = ht->stack_lo;
    M32(teb + 0x18) = teb;
    M32(teb + 0x2c) = teb + 0x800;
    if (g_has_tls)
    {
        uint32_t len = g_tls_end - g_tls_start;
        uint32_t block = galloc(len + g_tls_zero + 16);
        memcpy(g2h<void>(block), g2h<void>(g_tls_start), len);
        M32(teb + 0x800) = block;
    }
    ht->cpu.fs_base = teb;
    ht->cpu.esp = ht->stack_hi - 64;
    ht->cpu.host = ht;
    return ht;
}

void run_tls_callbacks(HostThread* ht, uint32_t reason)
{
    if (!g_has_tls || !g_tls_callbacks) return;
    for (uint32_t p = g_tls_callbacks; M32(p); p += 4)
    {
        uint32_t args[3] = {g_image_lo, reason, 0};
        fnv_guest_call(ht->cpu, M32(p), args, 3);
    }
}

// ---- generic stub for imports nobody implements yet --------------------------------------------------------------
const ImportInfo* g_stub_of[kHostFnMax];
std::atomic<bool> g_stub_seen[kHostFnMax];
void stub(FnvCpu& s)
{
    const ImportInfo* im = g_stub_of[fnv_host_current()];
    if (!g_stub_seen[fnv_host_current()].exchange(true))
        logf("[stub] %s!%s called (returns 0)\n", im->dll, im->real);
    s.eax = 0;
    s.esp += 4 + (im->cdecl_ ? 0 : im->arg_bytes);
}

// ---- host overrides ----------------------------------------------------------------------------------------------
void h_SHGetFolderPathA(FnvCpu& s)
{
    strcpy(gbuf(harg(s, 4)), pal_fs_virtual(g_docs).c_str());
    hret(s, 0, 5);
}
uint32_t fake_module(const char* name)
{
    if (!name) return g_image_lo;
    uint32_t h = 2166136261u;
    for (const char* p = name; *p; ++p) h = (h ^ (uint32_t)tolower((unsigned char)*p)) * 16777619u;
    return 0x7e000000u + ((h & 0xff) << 16);
}
void h_GetModuleHandleA(FnvCpu& s) { hret(s, fake_module(harg(s, 0) ? gstr(harg(s, 0)) : nullptr), 1); }
void h_GetModuleHandleW(FnvCpu& s) { hret(s, harg(s, 0) ? 0x7e010000u : g_image_lo, 1); }
void h_LoadLibraryA(FnvCpu& s)
{
    logf("[posix] LoadLibraryA(%s)\n", gstr(harg(s, 0)));
    hret(s, fake_module(gstr(harg(s, 0))), 1);
}
void h_FreeLibrary(FnvCpu& s) { hret(s, 1, 1); }
uint32_t lookup_export(const char* name);
void h_GetProcAddress(FnvCpu& s)
{
    uint32_t name = harg(s, 1);
    if (name < 0x10000) { hret(s, 0, 2); return; }
    uint32_t v = lookup_export(gstr(name));
    logf("[posix] GetProcAddress(%s) -> %08x\n", gstr(name), v);
    hret(s, v, 2);
}
void h_GetModuleFileNameA(FnvCpu& s)
{
    uint32_t n = harg(s, 2);
    std::string v = pal_fs_virtual(g_exe_path);
    strncpy(gbuf(harg(s, 1)), v.c_str(), n);
    hret(s, (uint32_t)std::min<size_t>(v.size(), n), 3);
}
void h_MessageBoxA(FnvCpu& s)
{
    logf("[posix] MessageBoxA: %s | %s\n", gstr(harg(s, 2)), gstr(harg(s, 1)));
    static int shown;
    if (shown++ < 2) guest_backtrace(s);
    hret(s, 1, 4);
}
void h_ExitProcess(FnvCpu& s)
{
    logf("[posix] ExitProcess(%u)\n", harg(s, 0));
    host_exit((int)harg(s, 0));
}
// Memory: blocks come from the guest heap and are recorded; a commit succeeds only inside a block we
// handed out; fixed-address reservations are answered from an area set aside at start-up (the game's heaps probe
// 16 MB-aligned addresses until one succeeds).
std::mutex g_vm_mx;
std::map<uint32_t, uint32_t> g_vm;
bool vm_owned(uint32_t addr, uint32_t size, uint32_t* base_out = nullptr, uint32_t* size_out = nullptr)
{
    auto it = g_vm.upper_bound(addr);
    if (it == g_vm.begin()) return false;
    --it;
    if (addr < it->first || (uint64_t)addr + size > (uint64_t)it->first + it->second) return false;
    if (base_out) *base_out = it->first;
    if (size_out) *size_out = it->second;
    return true;
}
uint32_t g_fixed_lo, g_fixed_hi;
const uint32_t kFixedArea = 1280u << 20;
bool vm_overlaps(uint32_t addr, uint32_t size)
{
    auto it = g_vm.lower_bound(addr);
    if (it != g_vm.end() && it->first < addr + size) return true;
    if (it != g_vm.begin() && (--it, it->first + it->second > addr)) return true;
    return false;
}
void h_VirtualAlloc(FnvCpu& s)
{
    uint32_t addr = harg(s, 0), size = harg(s, 1), type = harg(s, 2);
    std::lock_guard<std::mutex> lk(g_vm_mx);
    if (addr)
    {
        bool commit_only = (type & 0x1000) && !(type & 0x2000);
        if (commit_only)
        {
            hret(s, vm_owned(addr, size) ? addr : 0, 4);
            return;
        }
        uint32_t rs = (size + 65535) & ~65535u;
        if (addr >= g_fixed_lo && (uint64_t)addr + rs <= g_fixed_hi && !(addr & 0xffff) && !vm_overlaps(addr, rs))
        {
            g_vm[addr] = rs;
            memset(g2h<void>(addr), 0, rs);           // Windows hands out zeroed pages (the Switch heap is not zeroed)
            logf("[posix] fixed reservation %08x +%u KB granted\n", addr, rs >> 10);
            hret(s, addr, 4);
            return;
        }
        static uint32_t last_failed_size;
        if (rs != last_failed_size)
            logf("[posix] fixed reservation of %u KB at %08x refused (more probes may follow)\n", rs >> 10, addr);
        last_failed_size = rs;
        hret(s, 0, 4);
        return;
    }
    uint32_t p = galloc(size);
    if (p) g_vm[p] = (size + 65535) & ~65535u;
    hret(s, p, 4);
}
void h_VirtualFree(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_vm_mx);
    uint32_t addr = harg(s, 0);
    if ((harg(s, 2) & 0x8000) && g_vm.count(addr))
    {
        g_vm.erase(addr);
        if (addr < g_fixed_lo || addr >= g_fixed_hi) gfree(addr);
    }
    hret(s, 1, 3);
}
void h_VirtualQuery(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_vm_mx);
    uint32_t addr = harg(s, 0), out = harg(s, 1), base, size;
    memset(gbuf(out), 0, 28);
    if (vm_owned(addr, 1, &base, &size))
    {
        M32(out) = addr & ~4095u; M32(out + 4) = base; M32(out + 8) = 4;
        M32(out + 12) = base + size - (addr & ~4095u); M32(out + 16) = 0x1000; M32(out + 20) = 4; M32(out + 24) = 0x20000;
    }
    else if (addr >= g_image_lo && addr < g_image_hi)
    {
        M32(out) = addr & ~4095u; M32(out + 4) = g_image_lo; M32(out + 8) = 0x80;
        M32(out + 12) = g_image_hi - (addr & ~4095u); M32(out + 16) = 0x1000; M32(out + 20) = 4; M32(out + 24) = 0x1000000;
    }
    else
    {
        M32(out) = addr & ~4095u; M32(out + 12) = 4096; M32(out + 16) = 0x2000; M32(out + 24) = 0x20000;
    }
    hret(s, 28, 3);
}

struct Override { const char* name; HostFn fn; };
const Override kHost[] = {
    {"SHGetFolderPathA", h_SHGetFolderPathA}, {"GetModuleHandleA", h_GetModuleHandleA},
    {"GetModuleHandleW", h_GetModuleHandleW}, {"GetModuleFileNameA", h_GetModuleFileNameA},
    {"LoadLibraryA", h_LoadLibraryA}, {"FreeLibrary", h_FreeLibrary}, {"GetProcAddress", h_GetProcAddress},
    {"MessageBoxA", h_MessageBoxA}, {"ExitProcess", h_ExitProcess}, {"VirtualAlloc", h_VirtualAlloc},
    {"VirtualFree", h_VirtualFree}, {"VirtualQuery", h_VirtualQuery},
};

const PalEntry* const* pal_groups()
{
    static const PalEntry* g[] = {pal_crt_entries(), pal_kernel_entries(), pal_user_entries(), pal_input_entries(), pal_sound_entries(),
                                  pal_d3d9_entries(), pal_d3dx_entries(), pal_media_entries(), nullptr};
    return g;
}

uint32_t lookup_export(const char* name)
{
    static std::mutex mx;
    static std::map<std::string, uint32_t> done;
    std::lock_guard<std::mutex> lk(mx);
    auto it = done.find(name);
    if (it != done.end()) return it->second;
    uint32_t v = 0;
    for (const Override& o : kHost)
        if (!v && !strcmp(o.name, name)) v = fnv_host_register(o.name, o.fn);
    for (const PalEntry* const* grp = pal_groups(); *grp && !v; ++grp)
        for (const PalEntry* p = *grp; p->name && !v; ++p)
            if (!strcmp(p->name, name)) v = fnv_host_register(p->name, p->fn);
    done[name] = v;
    return v;
}

const ImportInfo* import_info(const char* dll, const char* name)
{
    for (const ImportInfo& im : kImports)
        if (!strcasecmp(im.dll, dll) && !strcmp(im.name, name)) return &im;
    return nullptr;
}

// ---- mapping the exe -----------------------------------------------------------------------------------------------
bool map_exe(const char* path)
{
    PalFile* f = pal_fs_open(path, "rb");
    if (!f) { logf("[posix] cannot open %s\n", path); return false; }
    std::string file;
    char chunk[1 << 16];
    for (size_t n; (n = pal_fs_read(chunk, sizeof chunk, f)) > 0;) file.append(chunk, n);
    pal_fs_close(f);
    const uint8_t* d = (const uint8_t*)file.data();
    uint32_t pe = *(uint32_t*)(d + 0x3c), opt = pe + 24;
    uint16_t nsec = *(uint16_t*)(d + pe + 6), optsize = *(uint16_t*)(d + pe + 20);
    uint32_t base = *(uint32_t*)(d + opt + 28), img = *(uint32_t*)(d + opt + 56), hdrs = *(uint32_t*)(d + opt + 60);
    if ((uint64_t)base + img > kHeapLo) { logf("[posix] the exe (%08x-%08x) overlaps the guest heap\n", base, base + img); return false; }
    memset(g2h<void>(base), 0, img);
    memcpy(g2h<void>(base), d, hdrs);
    for (int i = 0; i < nsec; ++i)
    {
        const uint8_t* sh = d + opt + optsize + 40 * i;
        uint32_t vsize = *(uint32_t*)(sh + 8), rva = *(uint32_t*)(sh + 12), rsize = *(uint32_t*)(sh + 16), raw = *(uint32_t*)(sh + 20);
        memcpy(g2h<void>(base + rva), d + raw, std::min(rsize, vsize ? vsize : rsize));
        if (!memcmp(sh, ".text", 5)) { g_text_lo = base + rva; g_text_hi = base + rva + vsize; }
    }
    g_image_lo = base;
    g_image_hi = base + img;
    g_entry = base + *(uint32_t*)(d + opt + 16);

    uint32_t tls_rva = *(uint32_t*)(d + opt + 96 + 9 * 8);
    if (tls_rva)
    {
        uint32_t t = base + tls_rva;
        g_tls_start = M32(t); g_tls_end = M32(t + 4); g_tls_index = M32(t + 8); g_tls_callbacks = M32(t + 12);
        g_tls_zero = M32(t + 16);
        g_has_tls = true;
        M32(g_tls_index) = 0;
    }
    uint32_t imp = base + *(uint32_t*)(d + opt + 96 + 1 * 8);
    int n = 0, pal = 0, host = 0, stubs = 0;
    for (uint32_t desc = imp; M32(desc + 12); desc += 20)
    {
        const char* dll = gstr(base + M32(desc + 12));
        uint32_t names = base + (M32(desc) ? M32(desc) : M32(desc + 16)), slots = base + M32(desc + 16);
        for (int k = 0; M32(names + 4 * k); ++k, ++n)
        {
            uint32_t e = M32(names + 4 * k);
            char ord[16];
            const char* nm;
            if (e & 0x80000000u) { snprintf(ord, sizeof ord, "#%u", e & 0xffff); nm = ord; }
            else nm = gstr(base + e + 2);
            const ImportInfo* im = import_info(dll, nm);
            const char* real = im ? im->real : nm;
            uint32_t v = pal_crt_data(real);       // a data import: the slot holds the variable's address
            if (v) { M32(slots + 4 * k) = v; ++pal; continue; }
            for (const Override& o : kHost)
                if (!v && !strcmp(o.name, real)) { v = fnv_host_register(o.name, o.fn); ++host; }
            for (const PalEntry* const* grp = pal_groups(); *grp && !v; ++grp)
                for (const PalEntry* p = *grp; p->name && !v; ++p)
                    if (!strcmp(p->name, real)) { v = fnv_host_register(p->name, p->fn); ++pal; }
            if (!v)
            {
                if (!im) { logf("[posix] no argument size for %s!%s\n", dll, nm); return false; }
                v = fnv_host_register(im->real, stub);
                g_stub_of[(v - fnv_host_base()) / 16] = im;
                ++stubs;
            }
            M32(slots + 4 * k) = v;
        }
    }
    logf("[posix] exe mapped at %08x-%08x (text %08x-%08x), entry %08x, %d imports: %d PAL, %d host, %d stubs; TLS %s\n",
         g_image_lo, g_image_hi, g_text_lo, g_text_hi, g_entry, n, pal, host, stubs, g_has_tls ? "yes" : "no");
    pal_input_bind_pad();
    return true;
}

// World Racing reads its display settings from Config.ini next to the exe (written by WR_Setup.exe on the PC).
// The host sets the resolution to the renderer's (MWR_RES=WxH, default 1280x720) with 16:9 on and the windowed
// flags off; the other keys keep the user's values. Written before the game starts.
void seed_config()
{
    std::string dir = g_exe_path.substr(0, g_exe_path.find_last_of('/') + 1), path = dir + "Config.ini";
    int w = 1280, h = 720;
    if (const char* r = getenv("MWR_RES")) sscanf(r, "%dx%d", &w, &h);
    std::string text;
    if (PalFile* f = pal_fs_open(path.c_str(), "rb"))
    {
        char buf[4096];
        size_t n = pal_fs_read(buf, sizeof buf, f);
        text.assign(buf, n);
        pal_fs_close(f);
    }
    if (text.empty())
        text = "[Resolution]\r\nDeviceID=0x10de0191\r\nColorMode=22\r\nWinXres=800\r\nSquarePixels=1\r\nWideWindow=0\r\n"
               "DoCenterWindow=1\r\nAntiAlias=0\r\nAnisotropicFilter=2\r\nUseSwapMode=0\r\nUseBackBuffers=1\r\n"
               "UseInterval=1\r\nAmbientLight=24\r\n[Videos]\r\nPlayVideos=1\r\n[Debug]\r\nLogging=0\r\n[Sound]\r\n"
               "SoundEnable=1\r\nMusicEnable=1\r\nQuadroOut=0\r\nSampleRate=48000\r\n";
    auto set_s = [&](const char* key, const std::string& v) {
        std::string k = std::string(key) + "=";
        size_t p = text.find("\n" + k);
        std::string line = k + v;
        if (p == std::string::npos)
        {
            size_t r = text.find("[Resolution]");
            size_t e = r == std::string::npos ? std::string::npos : text.find('\n', r);
            if (e == std::string::npos) text = "[Resolution]\r\n" + line + "\r\n" + text;
            else text.insert(e + 1, line + "\r\n");
            return;
        }
        size_t a = p + 1, b = text.find_first_of("\r\n", a);
        text.replace(a, (b == std::string::npos ? text.size() : b) - a, line);
    };
    auto set = [&](const char* key, int v) { set_s(key, std::to_string(v)); };
    // the game keeps [Resolution] only while DeviceID matches the adapter: sprintf("0x%04x%04x", VendorId, DeviceId) of
    // the identifier pal_d3d9 reports (d3d9_caps.inc: 0x10de / 0x0191); otherwise it falls back to 800x600
    set_s("DeviceID", "0x10de0191");
    set("Xres", w);
    set("Yres", h);
    set("FullScreen", 1);
    // WideScreen=1 is for a 4:3 picture stretched on a 16:9 screen: on top of a 16:9 resolution it squeezes the 3D view
    // to 3/4 of its width (measured: projection x/y 0.42 instead of 0.5625, the "wide angle" look). Off: the 16:9 back
    // buffer alone gives the right aspect (more view to the sides, the PC's vertical field of view).
    set("WideScreen", getenv("MWR_WIDE") ? atoi(getenv("MWR_WIDE")) : 0);
    set("UseInterval", 1);
    if (PalFile* f = pal_fs_open(path.c_str(), "w+b"))
    {
        pal_fs_write(text.data(), text.size(), f);
        pal_fs_close(f);
        logf("[posix] Config.ini: %dx%d\n", w, h);
    }
}

// FNV_RING_DUMP=<file>: consume the D3D9 command ring here and write the packets to a file (renderer development:
// tools replay it offscreen); FNV_RING_FRAMES limits it to that many presents (default 600). The file is derived from
// game data: it stays in out/ (git-ignored).
void start_ring_dump(const char* path)
{
    pal_d3d_enable_ring(64u << 20);
    static FILE* f = fopen(path, "wb");
    static int limit = getenv("FNV_RING_FRAMES") ? atoi(getenv("FNV_RING_FRAMES")) : 600;
    logf("[posix] ring dump to %s, %d frames\n", path, limit);
    fnv_host_spawn([](void*) {
        D3dRing* r = pal_d3d_ring();
        int frames = 0;
        for (;;)
        {
            uint32_t rd = r->read, w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
            if (rd == w) { usleep(200); continue; }
            uint32_t op = M32(r->data + rd), len = M32(r->data + rd + 4);
            if (op == OP_WRAP) { __atomic_store_n(&r->read, 0u, __ATOMIC_RELEASE); continue; }
            // FNV_RING_SKIP_S=<seconds>: until then only resource packets are written (creates, uploads), so a
            // replay starts late in a run with its textures and shaders in place
            static const double skip_s = getenv("FNV_RING_SKIP_S") ? atof(getenv("FNV_RING_SKIP_S")) : 0;
            static const auto t0 = std::chrono::steady_clock::now();
            static bool skipping = skip_s > 0;
            if (skipping && op == OP_PRESENT &&
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() >= skip_s)
            { skipping = false; logf("[posix] ring dump: recording from here\n"); }
            // (state packets are kept too: the D3D8 layer sends state only when it changes)
            // draws into other render targets than the back buffer (render-to-texture, e.g. World Racing's lighting
            // cube maps at race load) are kept as well: the frames recorded later sample them. The back buffer is the
            // target in place at the last present.
            static uint32_t target0 = 1, backbuffer = 1;
            if (op == OP_SET_TARGET && len >= 8 && M32(r->data + rd + 8) == 0) target0 = M32(r->data + rd + 12);
            if (op == OP_PRESENT) backbuffer = target0;
            bool resource = !(op == OP_DRAW || op == OP_DRAW_INDEXED || op == OP_DRAW_UP || op == OP_DRAW_INDEXED_UP ||
                              op == OP_CLEAR || op == OP_COLOR_FILL || op == OP_STRETCH || op == OP_PRESENT) ||
                            (op != OP_PRESENT && target0 != backbuffer);
            // FNV_RING_EVERY=<n>: after the skip, only every n-th frame's back-buffer draws (longer spans per file)
            static const int every = getenv("FNV_RING_EVERY") ? atoi(getenv("FNV_RING_EVERY")) : 1;
            static int seen;
            bool keep_frame = every <= 1 || seen % every == every - 1;
            if (f && frames < limit && (resource || (!skipping && keep_frame))) fwrite(g2h<void>(r->data + rd), 1, 8 + len, f);
            if (op == OP_PRESENT) __atomic_add_fetch(&r->frames_done, 1, __ATOMIC_RELEASE);
            if (op == OP_PRESENT && !skipping)
            {
                ++seen;
                if (keep_frame && ++frames == limit && f) { fclose(f); f = nullptr; logf("[posix] ring dump done\n"); }
            }
            __atomic_store_n(&r->read, rd + 8 + len, __ATOMIC_RELEASE);
        }
    }, nullptr);
}

// FNV_AUDIO_DUMP=<file.wav>: the sound the game makes (DirectSound mixer, music, voices), consumed in real time like an
// audio device and written as 48 kHz stereo 16-bit WAV for FNV_AUDIO_SECONDS (default 120). Test host only; the file
// is game-derived: keep it in out/.
void start_audio_dump(const char* path)
{
    pal_sound_enable(8192, 2048);
    pal_dshow_enable_sink();
    pal_vorbis_enable_decoder();
    static FILE* f = fopen(path, "wb");
    static uint32_t seconds = getenv("FNV_AUDIO_SECONDS") ? (uint32_t)atoi(getenv("FNV_AUDIO_SECONDS")) : 120;
    if (!f) { logf("[posix] cannot write %s\n", path); return; }
    static uint8_t header[44] = {};
    fwrite(header, 1, 44, f);
    logf("[posix] audio dump to %s, %u s\n", path, seconds);
    fnv_host_spawn([](void*) {
        PalAudioRing* r = pal_sound_ring();
        const uint32_t block = 1024;
        uint32_t total = 0, peak = 0;
        std::vector<int16_t> out(block * 2);
        auto next = std::chrono::steady_clock::now();
        while (total < seconds * PAL_AUDIO_RATE)
        {
            next += std::chrono::microseconds(1000000ull * block / PAL_AUDIO_RATE);
            std::this_thread::sleep_until(next);
            uint32_t rd = r->read, w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
            const float* ring = g2h<float>(r->data);
            for (uint32_t i = 0; i < block; ++i)
            {
                float l = 0, rr = 0;
                if (rd + i != w && w - rd > i) { uint32_t at = (rd + i) % r->frames; l = ring[2 * at]; rr = ring[2 * at + 1]; }
                out[2 * i] = (int16_t)(l * 32767.f);
                out[2 * i + 1] = (int16_t)(rr * 32767.f);
                uint32_t a = (uint32_t)abs(out[2 * i]);
                if (a > peak) peak = a;
            }
            uint32_t got = w - rd < block ? w - rd : block;
            __atomic_store_n(&r->read, rd + got, __ATOMIC_RELEASE);
            fwrite(out.data(), 4, block, f);
            total += block;
            if (total % (PAL_AUDIO_RATE * 10) < block) logf("[posix] audio %u s, peak %u\n", total / PAL_AUDIO_RATE, peak);
        }
        uint32_t bytes = total * 4;
        auto le = [](uint8_t* p, uint32_t v, int n) { for (int i = 0; i < n; ++i) p[i] = (uint8_t)(v >> (8 * i)); };
        memcpy(header, "RIFF", 4); le(header + 4, 36 + bytes, 4); memcpy(header + 8, "WAVEfmt ", 8); le(header + 16, 16, 4);
        le(header + 20, 1, 2); le(header + 22, 2, 2); le(header + 24, PAL_AUDIO_RATE, 4); le(header + 28, PAL_AUDIO_RATE * 4, 4);
        le(header + 32, 4, 2); le(header + 34, 16, 2); memcpy(header + 36, "data", 4); le(header + 40, bytes, 4);
        fseek(f, 0, SEEK_SET);
        fwrite(header, 1, 44, f);
        fclose(f);
        logf("[posix] audio dump done\n");
    }, nullptr);
}

} // namespace

uint32_t pal_lookup_export(const char* name) { return lookup_export(name); }

// World Racing quits through ExitProcess / the end of WinMain (host_exit); no quit flag to watch.
bool game_quit_requested() { return false; }
// FNV_TEST_QUIT_AT=<seconds> (TDU test host): post WM_CLOSE to the game window once, as Alt+F4 would, to test the
// shutdown path without menus. FNV_TEST_QUIT_MSG=<hex> posts another message instead (e.g. 12 = WM_QUIT).
void quit_if_requested()
{
    static const double at = getenv("FNV_TEST_QUIT_AT") ? atof(getenv("FNV_TEST_QUIT_AT")) : -1;
    static const auto t0 = std::chrono::steady_clock::now();
    static bool done;
    if (done || at < 0) return;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < at) return;
    done = true;
    uint32_t msg = getenv("FNV_TEST_QUIT_MSG") ? (uint32_t)strtoul(getenv("FNV_TEST_QUIT_MSG"), nullptr, 16) : 0x10u;
    logf("[posix] test quit: posting message %x to the game window (frame %u)\n", msg, pal_d3d_frames());
    pal_user_post(msg, 0, 0);
}

namespace {

void game_main()
{
#ifdef __SWITCH__
    host_platform_place_thread(0);
#endif
    t_ht = g_main_ht = new_thread(16u << 20);
    fnv_mark_main_thread();
    run_tls_callbacks(t_ht, 1);
    pal_boot_stage(kBootMain);
    logf("[posix] calling the original entry point %08x\n", g_entry);
    uint32_t r = fnv_guest_call(t_ht->cpu, g_entry, nullptr, 0);
    logf("[posix] entry point returned %u\n", r);
    host_exit((int)r);
}
} // namespace

namespace {
// return addresses on the guest stack that follow a call instruction (direct e8, or ff /2 through a register or memory)
bool after_call(uint32_t v)
{
    if (v < g_text_lo + 6 || v >= g_text_hi) return false;
    if (M8(v - 5) == 0xe8) return true;
    if (M8(v - 2) == 0xff && (M8(v - 1) & 0x38) == 0x10) return true;     // call reg / call [reg]
    if (M8(v - 3) == 0xff && (M8(v - 2) & 0x38) == 0x10) return true;     // call [reg+d8]
    if (M8(v - 6) == 0xff && (M8(v - 5) & 0x38) == 0x10) return true;     // call [abs] / [reg+d32]
    return false;
}
} // namespace
void guest_backtrace(FnvCpu& s)
{
    if (!t_ht) return;
    for (uint32_t p = s.esp, shown = 0; p >= t_ht->stack_lo && p + 4 <= t_ht->stack_hi && shown < 32; p += 4)
    {
        uint32_t v = M32(p);
        if (after_call(v))
        {
            logf("[posix]   guest stack +%04x: return to %08x\n", p - s.esp, v);
            ++shown;
        }
    }
}

// ---- runtime and PAL hooks -------------------------------------------------------------------------------------------
uint32_t fnv_host_base() { return 0xf0000000u; }
// Quit from TDU's main menu left a black screen on the console: the game tears down (device released, window
// destroyed) but never reaches ExitProcess (some wait at shutdown never returns). After such a sign, the app ends
// once nothing has been presented for 4 s; a device recreated in game (new mode) presents again and cancels it.
void fnv_host_shutdown_hint(const char* what)
{
    static std::atomic<bool> armed{false};
    if (pal_d3d_frames() < 600) return;                   // start-up: the game makes and drops a first device
    if (armed.exchange(true)) return;
    logf("[posix] shutdown sign: %s\n", what);
    std::thread([] {
        const uint32_t start = pal_d3d_frames();
        for (int quiet_ms = 0; quiet_ms < 4000; quiet_ms += 100)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (pal_d3d_frames() - start > 30)              // the game draws again: not a shutdown
            {
                logf("[posix] shutdown sign withdrawn (frames presented again)\n");
                armed = false;
                return;
            }
        }
        logf("[posix] the game stopped presenting after its shutdown began: ending the app\n");
        host_exit(0);
    }).detach();
}
void fnv_host_log(const char* text) { logf("%s", text); }
bool fnv_host_is_main_thread() { return t_ht && t_ht == g_main_ht; }
void fnv_host_unknown(FnvCpu& s, uint32_t addr) { fnv_rtrap(s, addr, "dispatch to an address with no function"); }
[[noreturn]] void fnv_host_fatal(FnvCpu& s, uint32_t addr, const char* what)
{
    logf("[posix] stopping: %s at %08x (guest esp %08x)\n", what, addr, s.esp);
    logf("[posix]   eax %08x ecx %08x edx %08x ebx %08x esi %08x edi %08x ebp %08x\n", s.eax, s.ecx, s.edx, s.ebx,
         s.esi, s.edi, s.ebp);
    guest_backtrace(s);
    host_exit(3);
}
uint32_t fnv_host_thread_main(uint32_t fn, uint32_t arg)
{
    t_ht = new_thread(4u << 20);
    run_tls_callbacks(t_ht, 2);
    uint32_t args[1] = {arg};
    return fnv_guest_call(t_ht->cpu, fn, args, 1);
}
std::atomic<int> g_live_threads;
std::atomic<int> g_threads_ended{0};          // guest threads that returned (TDU: only at shutdown, 2026-12-19)
int fnv_host_threads_ended() { return g_threads_ended.load(); }
// host threads that have ended, to be joined: a detached thread's stack is not given back on the Switch (console log
// 2026-11-29: after ~30 car previews not even a 16 MB stack could be had). Joined at the next spawn.
std::mutex g_done_mx;
std::vector<pthread_t> g_done_threads;
uintptr_t fnv_host_spawn(void (*fn)(void*), void* arg)
{
    {
        std::vector<pthread_t> done;
        {
            std::lock_guard<std::mutex> lk(g_done_mx);
            done.swap(g_done_threads);
        }
        for (pthread_t d : done) pthread_join(d, nullptr);
    }
    struct P { void (*fn)(void*); void* arg; };
    // recompiled code recurses on the host stack: 64 MB; the Switch refuses that (error 12), so
    // fall back to 32 and 16 MB
    P* p = new P{fn, arg};
    pthread_t th;
    int rc = -1;
    for (uint32_t mb = 64; mb >= 16; mb /= 2)
    {
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, (size_t)mb << 20);
        rc = pthread_create(&th, &at, [](void* p) -> void* {
            P q = *(P*)p;
            delete (P*)p;
#ifdef __SWITCH__
            host_platform_place_thread(-1);
#endif
            q.fn(q.arg);
            if (t_ht)
            {
                std::lock_guard<std::mutex> lk(g_free_mx);
                g_free_threads.push_back(t_ht);
                t_ht = nullptr;
            }
            {
                std::lock_guard<std::mutex> lk(g_done_mx);
                g_done_threads.push_back(pthread_self());
            }
            int live = --g_live_threads;
            g_threads_ended.fetch_add(1);
            static int nlog;
            if (nlog++ < 200) logf("[posix] thread ended (%d running)\n", live);
            return nullptr;
        }, p);
        pthread_attr_destroy(&at);
        if (rc == 0)
        {
            int live = ++g_live_threads;
            logf("[posix] thread started on a %u MB stack (%d running)\n", mb, live);
            break;
        }
        logf("[posix] thread: thread with a %u MB stack failed (%d)\n", mb, rc);
    }
    if (rc != 0) { logf("[posix] cannot start a thread: ending\n"); host_exit(1); }
    return 0;
}
void fnv_host_set_priority(uintptr_t, int) {}
int64_t fnv_host_wait_foreign(uint32_t, uint32_t) { return -1; }
bool fnv_host_close_foreign(uint32_t) { return false; }
uint32_t fnv_host_image_base() { return g_image_lo; }
const char* fnv_host_exe_path() { return g_exe_virtual.empty() ? g_exe_path.c_str() : g_exe_virtual.c_str(); }
uint64_t fnv_host_rdtsc(void)
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() * 3u;
}
void fnv_host_cpuid(int out[4], int leaf, int)
{
    memset(out, 0, 16);
    if (leaf == 0) { out[0] = 1; memcpy(&out[1], "Genu", 4); memcpy(&out[3], "ineI", 4); memcpy(&out[2], "ntel", 4); }
    // World Racing: FPU, TSC, CMOV, MMX; no SSE and no 3DNow! (no extended leaves), so the CRT and the engine's
    // CPU-dispatched maths take their x87 paths (the SSE/3DNow! versions use instructions the lifter does not have)
    else if (leaf == 1) { out[0] = 0x000006f2; out[3] = (1 << 0) | (1 << 4) | (1 << 15) | (1 << 23); }
}

#ifndef __SWITCH__
// FNV_PROFILE=<file> (test host only): every 1 ms of CPU time (SIGPROF) the interrupted host address and thread are
// kept; a thread writes them to the file every 2 s as "thread address" lines, after a "base <address of main>" line
// (tools/mwr/prof.py turns them into time per recompiled function)
#include <signal.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <ucontext.h>
int main(int argc, char** argv);
static std::atomic<uint32_t> g_prof_n;
static uint64_t g_prof[1u << 22][2];
static void prof_signal(int, siginfo_t*, void* uc)
{
    uint32_t i = g_prof_n.fetch_add(1, std::memory_order_relaxed);
    if (i < (1u << 22)) { g_prof[i][0] = (uint64_t)syscall(SYS_gettid); g_prof[i][1] = (uint64_t)((ucontext_t*)uc)->uc_mcontext.gregs[REG_RIP]; }
}
static void prof_start(const char* path)
{
    struct sigaction sa = {};
    sa.sa_sigaction = prof_signal;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, nullptr);
    itimerval t = {{0, 1000}, {0, 1000}};
    setitimer(ITIMER_PROF, &t, nullptr);
    std::string file = path;
    std::thread([file] {
        uint32_t done = 0;
        if (FILE* f = fopen(file.c_str(), "w")) { fprintf(f, "base %llx\n", (unsigned long long)(uintptr_t)&main); fclose(f); }
        for (;;)
        {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            uint32_t n = std::min<uint32_t>(g_prof_n.load(), 1u << 22);
            if (FILE* f = fopen(file.c_str(), "a"))
            {
                for (; done < n; ++done) fprintf(f, "%llu %llx\n", (unsigned long long)g_prof[done][0], (unsigned long long)g_prof[done][1]);
                fprintf(f, "frame %u\n", pal_d3d_frames());   // frames presented so far: time per frame between markers
                fclose(f);
            }
        }
    }).detach();
}
#endif

int main(int argc, char** argv)
{
#ifndef __SWITCH__
    if (const char* p = getenv("FNV_PROFILE")) prof_start(p);
#ifndef __SWITCH__
    // FNV_HOST_PROF=<seconds>: the game thread's time in platform calls, logged every <seconds> (fnv_recomp_rt.cpp)
    if (const char* hp = getenv("FNV_HOST_PROF"))
    {
        static int every = atoi(hp) > 0 ? atoi(hp) : 10;
        fnv_host_prof = 1;
        std::thread([] {
            uint32_t last = 0;
            for (;;)
            {
                std::this_thread::sleep_for(std::chrono::seconds(every));
                uint32_t f = g_frames_presented.load();
                static char buf[1024];
                if (fnv_host_prof_report(buf, sizeof buf, f - last)) logf("%s (%u frames)\n", buf, f - last);
                last = f;
            }
        }).detach();
    }
#endif
#endif
    const char* exe = nullptr;
    const char* docs = nullptr;
#ifdef __SWITCH__
    const char* log = nullptr;
    host_platform_paths(&exe, &docs, &log);
#ifdef FNV_PGO
    // the instrumented build crashed before the first 2 s block reached the SD (2026-12-20): write every line at once
    if (log && (g_log = fopen(log, "w"))) setvbuf(g_log, nullptr, _IOLBF, 4096);
#else
    if (log && (g_log = fopen(log, "w"))) setvbuf(g_log, nullptr, _IOFBF, 256u << 10);
#endif
#endif
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (!strcmp(argv[i], "--exe")) exe = argv[i + 1];
        if (!strcmp(argv[i], "--docs")) docs = argv[i + 1];
        if (!strcmp(argv[i], "--log")) g_log = fopen(argv[i + 1], "w");
    }
    if (!g_log) g_log = stdout;
    if (!exe) { logf("usage: mwr_posix --exe <mbwr_pc.exe> [--docs <folder>] [--log <file>]\n"); return 2; }
    g_exe_path = exe;
    for (char& c : g_exe_path) if (c == '\\') c = '/';
    g_docs = docs ? docs : "fnv_docs";
    if (!gmem_init(kGuestSize, kHeapLo)) { logf("[posix] cannot set up %llu MB of guest memory\n", (unsigned long long)(kGuestSize >> 20)); return 1; }
    if (const char* e = getenv("MWR_THREAD_TEST"))     // test: n short guest threads one after another (thread reuse)
    {
        int n = atoi(e);
        uint64_t m0 = gmem_in_use();
        for (int i = 0; i < n; ++i)
        {
            static std::atomic<int> done;
            fnv_host_spawn([](void*) { t_ht = new_thread(4u << 20); ++done; }, nullptr);
            while (done.load() <= i) usleep(100);
            usleep(2000);
        }
        logf("[posix] thread test: %d threads, guest memory %llu -> %llu KB\n", n, (unsigned long long)(m0 >> 10),
             (unsigned long long)(gmem_in_use() >> 10));
        return 0;
    }
    logf("[posix] %u recompiled functions; guest block %p, %llu MB\n", fnv_function_count(), (void*)fnv_guest_base,
         (unsigned long long)(kGuestSize >> 20));
    // Lock releases (MREL, tools/recomp.py): release stores on ARM, where another core could otherwise take a lock
    // and see the critical section's writes half done; x86 orders every store. FNV_MEMORY_ORDER=weak|x86 overrides.
#if defined(__aarch64__) || defined(__arm__)
    fnv_weak_memory = 1;
#endif
    if (const char* mo = getenv("FNV_MEMORY_ORDER")) fnv_weak_memory = !strcmp(mo, "weak");
    logf("[posix] memory order: %s\n", fnv_weak_memory ? "weak (release stores for lock unlocks)" : "x86 (plain stores)");
#ifdef __SWITCH__
    host_platform_memlog();
#endif
    if (!map_exe(g_exe_path.c_str())) return 1;
    g_fixed_lo = gmemalign(16u << 20, kFixedArea);
    g_fixed_hi = g_fixed_lo + kFixedArea;
    logf("[posix] fixed-address reservation area %08x-%08x\n", g_fixed_lo, g_fixed_hi);
    std::string dir = g_exe_path.substr(0, g_exe_path.find_last_of('/'));
    {
        std::error_code ec;   // the root must be absolute: the game's C:\TDU paths map onto it
        std::string abs = dir.find(':') != std::string::npos || dir[0] == '/' ? dir : std::filesystem::absolute(dir, ec).string();
        pal_fs_set_vroot(abs.c_str());
        g_exe_virtual = pal_fs_virtual(abs + g_exe_path.substr(g_exe_path.find_last_of('/')));
    }
    pal_fs_chdir(dir.c_str());
    if (chdir(dir.c_str())) logf("[posix] cannot enter %s\n", dir.c_str());
#ifdef __SWITCH__
    host_platform_start();
#else
    pal_vorbis_enable_decoder();           // voices decode here too (as on the Switch), not only with an audio dump
    if (const char* sc = getenv("FNV_INPUT_SCRIPT")) pal_input_script(sc);
    if (const char* st = getenv("FNV_START")) if (!strcmp(st, "quick")) pal_start_quick();
    if (const char* rd = getenv("FNV_RING_DUMP")) start_ring_dump(rd);
    if (const char* ad = getenv("FNV_AUDIO_DUMP")) start_audio_dump(ad);
#endif
    // the game's main thread on a host thread with a big stack (the recompiled code recurses on it)
    static std::atomic<bool> done{false};
    fnv_host_spawn([](void*) { game_main(); done = true; }, nullptr);
#ifdef __SWITCH__
    host_platform_run();
#else
    // FNV_TEST_QUIT_AT=<seconds>: set the quit flag as the menu's Quit does (tests the exit path without input)
    double quit_at = getenv("FNV_TEST_QUIT_AT") ? atof(getenv("FNV_TEST_QUIT_AT")) : -1;
    auto t0 = std::chrono::steady_clock::now();
    // FNV_CONSOLE="<seconds>:<line>|<seconds>:<line>...": console lines (pal_start.cpp), each <seconds> after the main
    // menu came up (tests and profiling without input, e.g. "5:coc FreesideNorthGate")
    std::vector<std::pair<double, std::string>> console;
    if (const char* cl = getenv("FNV_CONSOLE"))
    {
        std::string all = cl;
        for (size_t at = 0; at <= all.size();)
        {
            size_t end = all.find('|', at);
            if (end == std::string::npos) end = all.size();
            std::string item = all.substr(at, end - at);
            size_t colon = item.find(':');
            if (colon != std::string::npos) console.push_back({atof(item.substr(0, colon).c_str()), item.substr(colon + 1)});
            at = end + 1;
        }
    }
    double menu_at = -1;
    for (;;)
    {
        usleep(10000);
        double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        // with FNV_START=quick the console lines count from the porch (the quick start's end), else from the menu
        if (menu_at < 0 && g_pal_boot.stage >= (getenv("FNV_START") ? (uint32_t)kBootPorch : (uint32_t)kBootMenu)) menu_at = t;
        while (menu_at >= 0 && !console.empty() && t - menu_at >= console.front().first)
        {
            logf("[posix] console: %s\n", console.front().second.c_str());
            pal_console_line(console.front().second.c_str());
            console.erase(console.begin());
        }
        quit_if_requested();
    }
#endif
}

// World Racing's view distance (tools/recomp.py view_range_hook): the game stores a radius in map tiles, 15 for
// "high". MWR_VIEW_RANGE (mwr_settings.ini view_range on the Switch) replaces the "high" value; low and medium stay.
// The game collects at most 961 visible tiles (its own limit), so a larger radius cannot overrun its lists.
// the exe image's guest range (pal_input.cpp: the default pad layout is patched in the game's data)
void fnv_image_range(uint32_t* lo, uint32_t* hi) { *lo = g_image_lo; *hi = g_image_hi; }

// World Racing's detail limits (tools/recomp.py detail_hooks): with View distance = high the game keeps the nearest
// map tiles up to a geometry budget, at most 3,000 / 2,500 scenery objects, draws other cars up to 4,000 units (about
// 4 map tiles) and switches them to simpler models at fixed distances. In busy areas and with view range 30 that makes
// scenery and cars pop in. MWR_DETAIL (mwr_settings.ini detail on the Switch): a percentage of the game's values,
// 100..300 (object counts at most 4,000: the game's list holds 4,096).
static uint32_t detail_pct()
{
    static const uint32_t pct = [] {
        const char* e = getenv("MWR_DETAIL");
        int p = e ? atoi(e) : 100;
        if (p < 100) p = 100;
        if (p > 300) p = 300;
        char b[96];
        snprintf(b, sizeof b, "[mwr] detail: %d%% of the game's limits\n", p);
        fnv_host_log(b);
        return (uint32_t)p;
    }();
    return pct;
}
uint32_t mwr_tile_budget(uint32_t game_value) { return (uint32_t)((uint64_t)game_value * detail_pct() / 100); }
uint32_t mwr_detail_count(uint32_t game_value)
{
    uint32_t v = (uint32_t)((uint64_t)game_value * detail_pct() / 100);
    return v > 4000 ? 4000 : v;
}
double mwr_detail_dist() { return detail_pct() / 100.0; }

// TDU's draw distance (tools/recomp.py tdu_lod_hook): the game's LOD factor (0xfac608) is divided by MWR_DRAW_DISTANCE
// / 100 (tdu_settings.ini draw_distance on the Switch, 100..400 percent of the game's distances; 100 = the PC game).
// Objects then switch to simpler models and disappear that much farther away. Only what the game has loaded (the
// areas around the player) can be drawn: this does not stream more of the map.
void tdu_lod_store(const void* xmm)
{
    static const float scale = [] {
        const char* e = getenv("MWR_DRAW_DISTANCE");
        int p = e ? atoi(e) : 100;
        if (p < 100) p = 100;
        if (p > 400) p = 400;
        char b[96];
        snprintf(b, sizeof b, "[tdu] draw distance: %d%% of the game's\n", p);
        fnv_host_log(b);
        return 100.0f / (float)p;
    }();
    float v;
    memcpy(&v, xmm, 4);
    v *= scale;
    memcpy(g2h<void>(0xfac608u), &v, 4);
}

uint32_t mwr_view_range(uint32_t game_value)
{
    static const uint32_t v = [] {
        const char* e = getenv("MWR_VIEW_RANGE");
        int r = e ? atoi(e) : 0;
        if (r < 15) return 0u;
        if (r > 30) r = 30;   // more overfills the game's list of 961 visible tiles (40: single-player race hit it): parts of the world vanish
        char b[96];
        snprintf(b, sizeof b, "[mwr] view distance: high = %d tiles (game: 15)\n", r);
        fnv_host_log(b);
        return (uint32_t)r;
    }();
    return v ? v : game_value;
}

