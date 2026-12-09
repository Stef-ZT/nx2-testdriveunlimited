// Portable platform layer for the recompiled game: the Win32 imports implemented in standard C++
// (threads, mutexes, files), so the same code serves the Linux test host and the Switch.
// Guest addresses are offsets into one guest memory block.
#pragma once
#include "fnv_guest_ptr.h"
#include "fnv_recomp_host.h"

// Heap use by the platform layer's own allocations, in bytes (problem reports sample them: an OOM names the pool
// that grew). Index: PAL_MEM_*.
enum { PAL_MEM_HEAP, PAL_MEM_TEX, PAL_MEM_BUF, PAL_MEM_VORBIS, PAL_MEM_VORBIS_N, PAL_MEM_SOUND, PAL_MEM_COUNT };
extern int64_t g_pal_mem[PAL_MEM_COUNT];
inline void pal_mem_add(int i, int64_t n) { __atomic_add_fetch(&g_pal_mem[i], n, __ATOMIC_RELAXED); }

struct PalEntry
{
    const char* name;   // the import's name as the exe's import table spells it
    HostFn fn;
};

// The implemented imports, terminated by {nullptr, nullptr}. Groups: pal_kernel.cpp (more to come).
const PalEntry* pal_kernel_entries();
const PalEntry* pal_user_entries();     // pal_user.cpp: user32, gdi32, comctl32, shell32, ole32, mmio, WinSock, XInput
const PalEntry* pal_input_entries();    // pal_input.cpp: DirectInput8
void pal_input_script(const char* script);                       // FNV_INPUT_SCRIPT key taps
void pal_input_key(int dik, bool down);
bool pal_input_dik_down(int dik);
void pal_input_cursor(int* x, int* y, int w, int h);             // GetCursorPos (screen w x h)
void pal_input_cursor_set(float fx, float fy);                   // touch: put the cursor there (0..1 of the screen)
void pal_event_set(uint32_t h);
uint32_t pal_current_tid();                                       // GetCurrentThreadId of the calling thread
uint32_t pal_wait(uint32_t n, const uint32_t* hs, bool all, uint32_t ms);   // WaitForMultipleObjects
void pal_input_bind_pad();                                        // TDU: the game's default controls on the pad (after the exe is mapped)                                  // SetEvent from host code (DirectSound notifications)
                               // current DirectInput key state (GetKeyboardState)                         // host input: DIK_* scan code
void pal_input_type_text(const char* text);                     // Backspace x24, the text, Return (blocks)
long long pal_d3d_hud_ms();                                     // steady-clock ms of the last race HUD draw
void fnv_host_shutdown_hint(const char* what);                // the game is tearing down: end the app if it then stalls
uint32_t pal_d3d_frames();                                    // frames presented so far (test scripts)
void pal_input_mouse(int dx, int dy, int dz, int button, bool down);   // button -1: movement only
// host gamepad as XINPUT_STATE words: buttons = wButtons | left trigger << 16 | right trigger << 24,
// left/right = thumb X | thumb Y << 16 (pal_user.cpp)
#ifdef __EMSCRIPTEN__
extern "C"
#endif
void fnv_gamepad(int connected, uint32_t buttons, uint32_t left, uint32_t right);
bool pal_gamepad_state(uint32_t* buttons, uint32_t* left, uint32_t* right);   // false: no pad
void fnv_gamepad_n(int pad, int connected, uint32_t buttons, uint32_t left, uint32_t right);   // pad 0 = fnv_gamepad
bool pal_gamepad_state_n(int pad, uint32_t* buttons, uint32_t* left, uint32_t* right);
// pal_start.cpp: FNV_START=quick begins a new game outside Doc Mitchell's house with the default character
void pal_start_quick();
void pal_start_tick(FnvCpu& s);         // main thread, once per keyboard poll
void pal_console_line(const char* line);   // run a console line on the main thread at the next poll (debugging)

// Start-up progress, for the log. The game thread writes it and the host
// only reads it, so a torn read just shows a stale value for one poll.
//   stage   kBoot* below, only ever increases
//   fetches blocks the file layer read
//   kb      kilobytes in those blocks
//   file    the file of the last fetch, NUL-terminated
enum { kBootMain = 1, kBootMenu = 2, kBootWorld = 3, kBootPorch = 4 };
// retries: file requests that had to be sent again
struct PalBoot { volatile uint32_t stage, fetches, kb, retries; char file[112]; };
extern PalBoot g_pal_boot;
void pal_boot_stage(uint32_t stage);   // raises g_pal_boot.stage to `stage` (never lowers it)
const PalEntry* pal_sound_entries();
// music: the last .mp3 this thread opened through CreateFileA (pal_kernel.cpp). The game's music thread opens the
// track with its own reader right before it builds the DirectShow graph (pal_dshow.cpp), which plays that file.
const char* pal_media_last_open();
void pal_dshow_enable_sink();
void pal_vorbis_enable_decoder();      // ov_* decode through an external decoder (pal_user.cpp)
const PalEntry* pal_crt_entries();      // pal_crt.cpp: msvcr71.dll (TDU links its C runtime dynamically)
uint32_t pal_crt_data(const char* name);   // msvcr71 data imports (_iob, _acmdln, _adjust_fdiv): guest address or 0
const PalEntry* pal_d3d9_entries();     // pal_d3d9.cpp: Direct3DCreate9
const PalEntry* pal_d3dx_entries();     // pal_d3dx.cpp: D3DX
const PalEntry* pal_media_entries();    // pal_media.cpp: DirectDraw 1 for the video player (World Racing)
uint32_t pal_media_create(uint32_t clsid);  // pal_media.cpp: CLSID_AMMultiMediaStream / CLSID_AMAudioData, else 0
// pal_user.cpp: the host's screen size, input messages for the main window, its handle
void pal_user_set_screen(int w, int h);
void pal_user_post(uint32_t msg, uint32_t wp, uint32_t lp);
uint32_t pal_user_main_window();

// Host services the PAL needs (the host provides them):
//   run guest code `fn(arg)` as a new guest thread, on the calling OS thread (it sets up the TEB, stack, TLS)
uint32_t fnv_host_thread_main(uint32_t fn, uint32_t arg);
//   start an OS thread with a native stack big enough for recompiled code (std::thread cannot set one)
//   (returns an OS thread token for fnv_host_set_priority, 0 if the platform has none)
uintptr_t fnv_host_spawn(void (*fn)(void*), void* arg);
//   Win32 priority -15..15 for a thread from fnv_host_spawn (0 token = the calling thread); no-op where unsupported
void fnv_host_set_priority(uintptr_t token, int priority);
//   a handle the PAL did not create (native test host: made by a real DLL): wait on it / close it; -1 = unknown
int64_t fnv_host_wait_foreign(uint32_t h, uint32_t ms);
bool fnv_host_close_foreign(uint32_t h);
//   the guest's own module (its image base), its path, the private documents folder
uint32_t fnv_host_image_base();
const char* fnv_host_exe_path();

// Guest-visible handle values: multiples of 4 from here (Win32 pseudo handles -1/-2 stay distinct)
static const uint32_t kPalHandleBase = 0x00100000u;

inline const char* gstr(uint32_t p) { return (const char*)FNV_P(p); }
inline char* gbuf(uint32_t p) { return (char*)FNV_P(p); }
