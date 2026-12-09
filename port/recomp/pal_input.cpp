// PAL input group: DirectInput8 as guest COM objects (pal_com.h). Keyboard and mouse report the host's input
// (pal_input_key / pal_input_mouse, fed by the host); with no input they report idle devices.
#include "pal_com.h"
#include "pal.h"
#include "guest_mem.h"
#include "pal_sound.h"

#include <stdio.h>

#include <string.h>
#include <ctype.h>
#include <string>

#include <stdlib.h>

#include <chrono>
#include <deque>
#include <mutex>
#include <thread>

namespace {
#define A(i) harg(s, (i))
#define RET(v, n) return hret(s, (uint32_t)(v), (n))

struct Event { uint32_t ofs, data; };
const uint32_t kPadGuid = 0x50414431u;  // instance GUID of the virtual pad (first word; the rest as GUID_Joystick)
struct Device
{
    bool mouse;
    std::deque<Event> events;      // buffered data (GetDeviceData)
    bool pad = false;              // a virtual gamepad (DIJOYSTATE)
    int pad_index = 0;             // which host pad (0 = player 1, 1 = player 2: pal_gamepad_state_n)
    int32_t lo = 0, hi = 65535;    // axis range (DIPROP_RANGE)
};
std::mutex g_mx;
uint8_t g_keys[256];               // DIK_ scan codes, 0x80 = down
int32_t g_dx, g_dy, g_dz;          // mouse deltas since the last GetDeviceState
uint8_t g_buttons[8];
Device g_keyboard{false, {}}, g_mouse{true, {}}, g_pad{false, {}, true}, g_pad2{false, {}, true, 1};
uint32_t g_seq;

Device* dev(FnvCpu& s) { return (Device*)com_host(A(0)); }
}  // namespace
uint32_t dik_to_vk(int dik);
void fnv_image_range(uint32_t* lo, uint32_t* hi);
namespace {


// ---- IDirectInputDevice8A ----------------------------------------------------------------------------------------
void d_ok1(FnvCpu& s) { RET(0, 1); }     // Acquire, Unacquire, Poll (this only)
void d_ok2(FnvCpu& s) { RET(0, 2); }     // SetDataFormat, SetEventNotification
void d_ok3(FnvCpu& s) { RET(0, 3); }     // SetCooperativeLevel, SetProperty, GetProperty
void d_GetCapabilities(FnvCpu& s)
{
    uint32_t c = A(1);
    uint32_t size = M32(c);
    memset(gbuf(c + 4), 0, size > 4 ? size - 4 : 0);
    M32(c + 4) = 0x5;                                    // DIDC_ATTACHED | DIDC_POLLEDDEVICE
    M32(c + 8) = dev(s)->pad ? 0x115 : dev(s)->mouse ? 0x12 : 0x13;   // DI8DEVTYPE_GAMEPAD (standard) / MOUSE / KEYBOARD
    M32(c + 12) = dev(s)->pad ? 6 : dev(s)->mouse ? 3 : 0;            // axes
    M32(c + 16) = dev(s)->pad ? 10 : dev(s)->mouse ? 8 : 256;         // buttons
    if (dev(s)->pad && M32(c) >= 24) M32(c + 20) = 1;                  // POVs
    RET(0, 2);
}
// The host pad as a DirectInput game pad, Xbox-style layout (XInput-style state from pal_gamepad_state):
//   lX/lY left stick, lRx/lRy right stick, lZ left trigger and lRz right trigger (centre at rest, pressed: up to the
//   maximum); buttons 0 A, 1 B, 2 X, 3 Y, 4 LB, 5 RB, 6 Back, 7 Start, 8 left stick,
//   9 right stick; POV d-pad
void pad_state(Device* d, uint32_t out, uint32_t cb)
{
    uint8_t st[80] = {};
    uint32_t b = 0, l = 0, r = 0;
    pal_gamepad_state_n(d->pad_index, &b, &l, &r);
    auto axis = [&](int v, bool flip) {                  // -32768..32767 -> range
        double t = (v + 32768.0) / 65535.0;
        if (flip) t = 1.0 - t;
        return (int32_t)(d->lo + t * (double)(d->hi - d->lo) + 0.5);
    };
    auto unit = [&](double t) { return (int32_t)(d->lo + t * (double)(d->hi - d->lo) + 0.5); };
    int32_t ax[8];
    ax[0] = axis((int16_t)(l & 0xffff), false);
    ax[1] = axis((int16_t)(l >> 16), true);            // DirectInput: down is positive
    double lt = ((b >> 16) & 0xff) / 255.0, rt = ((b >> 24) & 0xff) / 255.0;
    ax[2] = unit(0.5 + 0.5 * lt);                       // Z: ZL, Rz: ZR (separate, so gas and brake are independent)
    ax[3] = axis((int16_t)(r & 0xffff), false);
    ax[4] = axis((int16_t)(r >> 16), true);
    ax[5] = unit(0.5 + 0.5 * rt);
    ax[6] = ax[7] = unit(0.5);                           // no sliders
    memcpy(st, ax, 32);
    bool up = b & 1, down = b & 2, left = b & 4, right = b & 8;
    int32_t pov = -1;
    if (up) pov = right ? 4500 : left ? 31500 : 0;
    else if (down) pov = right ? 13500 : left ? 22500 : 18000;
    else if (right) pov = 9000;
    else if (left) pov = 27000;
    uint32_t povs[4] = {(uint32_t)pov, 0xffffffffu, 0xffffffffu, 0xffffffffu};
    memcpy(st + 32, povs, 16);
    // TDU reads the pad itself everywhere (menus and driving), as the Xbox 360 pad's DirectInput layout
    static const uint32_t kBit[10] = {0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200, 0x0020, 0x0010, 0x0040, 0x0080};
    for (int i = 0; i < 10; ++i) st[48 + i] = (b & kBit[i]) ? 0x80 : 0;
    memcpy(gbuf(out), st, cb < 80 ? cb : 80);
    if (cb > 80) memset(gbuf(out + 80), 0, cb - 80);
}
void d_SetProperty(FnvCpu& s)
{
    Device* d = dev(s);
    if (d->pad && A(1) == 4)                             // DIPROP_RANGE (applied to every axis)
    {
        uint32_t p = A(2);
        d->lo = (int32_t)M32(p + 16); d->hi = (int32_t)M32(p + 20);
    }
    RET(0, 3);
}
// One object of a device by its data offset into a DIDEVICEOBJECTINSTANCEA (316 bytes; dwSize already set by the
// caller): keyboard = every scan code, mouse = 3 axes + 8 buttons, pad = 6 axes, 2 sliders, the POV, 12 buttons.
// false: no object at that offset.
bool fill_object(Device* d, uint32_t p, uint32_t obj)
{
    // guidType: GUID_XAxis.. (A36D02E0 + n), GUID_Button A36D02F0, GUID_Key 55728220, GUID_POV A36D02F2
    uint32_t guid1;
    uint32_t type;
    char name[32];
    if (!d->pad)
    {
        if (d->mouse ? obj >= 20 : obj >= 256) return false;
        bool axis = d->mouse && obj < 12;
        if (axis && obj % 4) return false;
        snprintf(name, sizeof name, d->mouse ? (axis ? "Mouse axis %u" : "Mouse button %u") : "Key %u", axis ? obj / 4 : obj);
        type = axis ? 0x1 | ((obj / 4) << 8) : 0xC | ((d->mouse ? obj - 12 : obj) << 8);   // DIDFT_RELAXIS / PSHBUTTON
        guid1 = axis ? 0xA36D02E0u + obj / 4 : d->mouse ? 0xA36D02F0u : 0x55728220u;
    }
    else
    {
        static const char* const kAxis[6] = {"X Axis", "Y Axis", "Left Trigger", "X Rotation", "Y Rotation", "Right Trigger"};
        static const uint32_t kAxisGuid[6] = {0xA36D02E0u, 0xA36D02E1u, 0xA36D02E2u, 0xA36D02F4u, 0xA36D02F5u, 0xA36D02E3u};
        static const char* const kBtn[10] = {"A", "B", "X", "Y", "LB", "RB", "Back", "Start", "Left Stick", "Right Stick"};
        // X, Y, Z (ZL), Rx, Ry, Rz (ZR), the d-pad, 10 buttons; every axis rests at its centre. Objects resting at an
        // end (sliders) look like a held input to TDU ("press only one key at a time")
        if (obj < 24 && obj % 4 == 0) { type = 0x2 | ((obj / 4) << 8); snprintf(name, sizeof name, "%s", kAxis[obj / 4]); guid1 = kAxisGuid[obj / 4]; }
        else if (obj == 32) { type = 0x10; snprintf(name, sizeof name, "D-Pad"); guid1 = 0xA36D02F2u; }
        else if (obj >= 48 && obj < 58) { type = 0xC | ((obj - 48) << 8); snprintf(name, sizeof name, "%s", kBtn[obj - 48]); guid1 = 0xA36D02F0u; }
        else return false;
    }
    uint32_t size = M32(p);
    memset(gbuf(p + 4), 0, size > 4 ? size - 4 : 0);
    static const uint8_t kTail[8] = {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
    M32(p + 4) = guid1;
    M16(p + 8) = guid1 == 0x55728220u ? 0xD33C : 0xC9F3;
    M16(p + 10) = guid1 == 0x55728220u ? 0x11CF : 0x11CF;
    memcpy(gbuf(p + 12), kTail, 8);
    M32(p + 20) = obj;                                   // dwOfs
    M32(p + 24) = type;
    snprintf(gbuf(p + 32), 260, "%s", name);
    return true;
}
// GetObjectInfo(this, DIDEVICEOBJECTINSTANCEA*, obj, how): by offset (DIPH_BYOFFSET) only
void d_GetObjectInfo(FnvCpu& s)
{
    if (A(3) != 1 || !fill_object(dev(s), A(1), A(2))) RET(0x80070002u, 4);
    RET(0, 4);
}
// EnumObjects(this, callback, ref, flags): every object above (the flags' type filter is applied), until the callback
// returns DIENUM_STOP (0)
void d_EnumObjects(FnvCpu& s)
{
    Device* d = dev(s);
    uint32_t cb = A(1), ref = A(2), flags = A(3);
    uint32_t p = gcalloc(1, 316);
    uint32_t esp = s.esp;
    for (uint32_t obj = 0; obj < 260; ++obj)
    {
        M32(p) = 316;
        if (!fill_object(d, p, obj)) continue;
        uint32_t t = M32(p + 24);
        if (flags && !(t & flags & 0xff)) continue;       // DIDFT_AXIS 3 / BUTTON 0xC / POV 0x10 (DIDFT_ALL 0)
        uint32_t args[2] = {p, ref};
        if (!fnv_guest_call(s, cb, args, 2)) break;
    }
    s.esp = esp;
    gfree(p);
    RET(0, 4);
}

void d_GetDeviceState(FnvCpu& s)
{
    if (!dev(s)->mouse) pal_start_tick(s);
    if (!dev(s)->pad) { static int n[2]; if (n[dev(s)->mouse]++ == 0) fnv_host_log(dev(s)->mouse ? "[input] GetDeviceState (mouse)\n" : "[input] GetDeviceState (keyboard)\n"); }     // the main thread's input poll: a safe point for console lines
    uint32_t cb = A(1), out = A(2);
    if (dev(s)->pad)
    {
        static int n;
        if (n++ == 0) fnv_host_log("[input] the game polls the pad\n");
        static int n2;
        if (dev(s)->pad_index == 1 && n2++ == 0) fnv_host_log("[input] the game polls pad 2\n");
        pad_state(dev(s), out, cb);
        RET(0, 3);
    }
    std::lock_guard<std::mutex> lk(g_mx);
    memset(gbuf(out), 0, cb);
    if (!dev(s)->mouse)
    {
        memcpy(gbuf(out), g_keys, cb < 256 ? cb : 256);
    }
    else
    {
        M32(out) = (uint32_t)g_dx; M32(out + 4) = (uint32_t)g_dy;
        if (cb >= 12) M32(out + 8) = (uint32_t)g_dz;
        for (uint32_t i = 0; i < 8 && 12 + i < cb; ++i) M8(out + 12 + i) = g_buttons[i];
        g_dx = g_dy = g_dz = 0;
    }
    RET(0, 3);
}
void d_GetDeviceData(FnvCpu& s)
{
    { static int n[4]; int t = dev(s)->mouse ? 0 : !dev(s)->pad ? 1 : 2 + dev(s)->pad_index;
      if (n[t]++ == 0) { static const char* const kN[4] = {"mouse", "keyboard", "pad", "pad 2"}; char m[64];
                         snprintf(m, sizeof m, "[input] GetDeviceData (%s)\n", kN[t]); fnv_host_log(m); } }
    uint32_t cbo = A(1), rg = A(2), pn = A(3), flags = A(4);
    std::lock_guard<std::mutex> lk(g_mx);
    Device* d = dev(s);
    uint32_t want = M32(pn), n = 0;
    while (n < want && n < d->events.size())
    {
        const Event& e = d->events[n];
        if (rg)
        {
            uint32_t p = rg + n * cbo;
            memset(gbuf(p), 0, cbo);
            M32(p) = e.ofs; M32(p + 4) = e.data; M32(p + 12) = ++g_seq;
        }
        ++n;
    }
    if (!(flags & 1))                                    // DIGDD_PEEK leaves them
        d->events.erase(d->events.begin(), d->events.begin() + n);
    M32(pn) = n;
    RET(0, 5);
}
// DIDEVICEINSTANCEA (0x244 bytes) as EnumDevices and GetDeviceInfo give it
void fill_instance(uint32_t inst, uint32_t guid, uint32_t devtype, const char* name)
{
    memset(gbuf(inst), 0, 0x244);
    M32(inst) = 0x244;
    M32(inst + 4) = guid; M32(inst + 8) = 0x11CF0000u | 0xE91E; M32(inst + 12) = 0x4544C000u; M32(inst + 16) = 0x00005453u;
    // guidProduct as Windows gives it for a USB device: {PIDVID-0000-0000-0000-504944564944}; the pads are an Xbox
    // 360 pad (045E:028E), which games recognise by these ids
    bool is_pad = guid == kPadGuid || guid == kPadGuid + 1;
    M32(inst + 20) = is_pad ? 0x028E045Eu : guid; M32(inst + 24) = is_pad ? 0 : 0x0000E91Eu;
    if (is_pad) { M32(inst + 28) = 0x49500000u; M32(inst + 32) = 0x44495644u; }   // bytes 00 00 50 49 44 56 49 44
    M32(inst + 36) = devtype;
    snprintf(gbuf(inst + 40), 260, "%s", name);
    snprintf(gbuf(inst + 300), 260, "%s", name);
}
// the instance GUID matters: TDU finds the device of each saved control by it (0x97fca0); all zero, every control
// landed on the first device, the mouse
void d_GetDeviceInfo(FnvCpu& s)
{
    uint32_t p = A(1);
    if (M32(p) != 0x244) RET(0x80070057u, 2);     // DIERR_INVALIDPARAM (only the A version's size)
    if (dev(s)->pad) fill_instance(p, kPadGuid + dev(s)->pad_index, 0x0115, "XBOX 360 For Windows (Controller)");
    else if (dev(s)->mouse) fill_instance(p, 0x6F1D2B60u, 0x0112, "Mouse");
    else fill_instance(p, 0x6F1D2B61u, 0x0413, "Keyboard");
    RET(0, 2);
}

// ---- IDirectInput8A ------------------------------------------------------------------------------------------------
void i_CreateDevice(FnvCpu& s)
{
    static ComClass* cls = com_class("IDirectInputDevice8A", {
        {"GetCapabilities", d_GetCapabilities}, {"SetProperty", d_SetProperty}, {"GetObjectInfo", d_GetObjectInfo}, {"EnumObjects", d_EnumObjects}, {"GetProperty", d_ok3},
        {"Acquire", d_ok1}, {"Unacquire", d_ok1}, {"GetDeviceState", d_GetDeviceState},
        {"GetDeviceData", d_GetDeviceData}, {"SetDataFormat", d_ok2}, {"SetEventNotification", d_ok2},
        {"SetCooperativeLevel", d_ok3}, {"GetDeviceInfo", d_GetDeviceInfo}, {"Poll", d_ok1}});
    uint32_t guid = A(1);
    bool mouse = M32(guid) == 0x6F1D2B60u;               // GUID_SysMouse (GUID_SysKeyboard is ...61)
    bool pad = M32(guid) == kPadGuid, pad2 = M32(guid) == kPadGuid + 1;
    M32(A(2)) = com_new(cls, pad2 ? &g_pad2 : pad ? &g_pad : mouse ? &g_mouse : &g_keyboard);
    RET(0, 4);
}
// EnumDevices(this, type, callback, ref, flags): keyboard, mouse and the game pad (World Racing enumerates everything
// and opens keyboards and game controllers by their instance GUID)
void i_EnumDevices(FnvCpu& s)
{
    uint32_t type = A(1), cb = A(2), ref = A(3);
    struct Dev { uint32_t guid, devtype; const char* name; };
    // the pad first: World Racing makes the first game controller it finds the default control device of new profiles
    // controller 2 (player 2 in split screen) is listed with controller 1 even while it is not connected yet: the game
    // looks for controllers only at start, and a second controller may be connected later
    static const Dev kDevs[] = {{kPadGuid, 0x0115, "XBOX 360 For Windows (Controller)"}, {kPadGuid + 1, 0x0115, "XBOX 360 For Windows (Controller)"},
                                {0x6F1D2B61u, 0x0413, "Keyboard"}, {0x6F1D2B60u, 0x0112, "Mouse"}};
    uint32_t inst = gmalloc(0x244);
    for (const Dev& d : kDevs)
    {
        uint32_t t = d.devtype & 0xff;
        bool want = type == 0 || type == t || (type == 4 && t >= 0x14) || (type == 3 && t == 0x13) || (type == 2 && t == 0x12);
        if (!want) continue;
        if (d.guid == kPadGuid || d.guid == kPadGuid + 1)
        { uint32_t b, l, r; if (!pal_gamepad_state(&b, &l, &r) && !getenv("MWR_PAD_ALWAYS")) continue; }
        fill_instance(inst, d.guid, d.devtype, d.name);
        uint32_t args[2] = {inst, ref};
        if (!fnv_guest_call(s, cb, args, 2)) break;     // DIENUM_STOP
    }
    gfree(inst);
    RET(0, 5);
}
void i_GetDeviceStatus(FnvCpu& s) { RET(M32(A(1)) == 0x6F1D2B60u || M32(A(1)) == 0x6F1D2B61u ? 0 : 0x80040154u, 2); }


void p_DirectInput8Create(FnvCpu& s)
{
    static ComClass* cls = com_class("IDirectInput8A", {
        {"CreateDevice", i_CreateDevice}, {"EnumDevices", i_EnumDevices}, {"GetDeviceStatus", i_GetDeviceStatus}});
    M32(A(3)) = com_new(cls, nullptr);
    RET(0, 5);
}

const PalEntry kInput[] = {{"DirectInput8Create", p_DirectInput8Create}, {nullptr, nullptr}};
} // namespace

const PalEntry* pal_input_entries() { return kInput; }
bool pal_input_dik_down(int dik) { return dik >= 0 && dik < 256 && (g_keys[dik] & 0x80); }

// FNV_INPUT_SCRIPT="ms:dik,ms:dik,..." (hex scan codes, delays from the previous step, the first from start-up): key
// taps for unattended runs
void pal_input_script(const char* script)
{
    std::string sc(script);
    std::thread([sc]() {
        size_t i = 0;
        while (i < sc.size())
        {
            size_t comma = sc.find(',', i);
            std::string step = sc.substr(i, comma == std::string::npos ? std::string::npos : comma - i);
            i = comma == std::string::npos ? sc.size() : comma + 1;
            size_t colon = step.find(':');
            if (colon == std::string::npos) continue;
            {
                char* unit = nullptr;
                long n = strtol(step.c_str(), &unit, 10);
                if (unit && *unit == 'f')               // "<n>f:...": wait n presented frames (independent of the host's speed)
                {
                    uint32_t until = pal_d3d_frames() + (uint32_t)n;
                    while ((int32_t)(pal_d3d_frames() - until) < 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                else std::this_thread::sleep_for(std::chrono::milliseconds(n));
            }
            if (step[colon + 1] == 'p' || step[colon + 1] == 'q')   // "p<hex>": XInput buttons (0x1000 A, 0x0002 down, ...)
            {                                                       // "q<hex>": the same on pad 2
                int pad = step[colon + 1] == 'q';
                fnv_gamepad_n(pad, 1, (uint32_t)strtoul(step.c_str() + colon + 2, nullptr, 16), 0, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                fnv_gamepad_n(pad, 1, 0, 0, 0);
                continue;
            }
            if (step[colon + 1] == 'W')                 // "W<hex pad 1>/<hex pad 2>/<ms>[/<stick 1>/<stick 2>]": both pads held
            {
                char* e = nullptr;
                uint32_t b1 = (uint32_t)strtoul(step.c_str() + colon + 2, &e, 16), b2 = 0, l1 = 0, l2 = 0;
                int ms = 1000;
                if (e && *e == '/') b2 = (uint32_t)strtoul(e + 1, &e, 16);
                if (e && *e == '/') ms = (int)strtol(e + 1, &e, 10);
                if (e && *e == '/') l1 = (uint32_t)strtoul(e + 1, &e, 16);
                if (e && *e == '/') l2 = (uint32_t)strtoul(e + 1, &e, 16);
                fnv_gamepad_n(0, 1, b1, l1, 0);
                fnv_gamepad_n(1, 1, b2, l2, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                fnv_gamepad_n(0, 1, 0, 0, 0);
                fnv_gamepad_n(1, 1, 0, 0, 0);
                continue;
            }
            if (step[colon + 1] == 'n')                 // "n": connect pad 2 (idle)
            {
                fnv_gamepad_n(1, 1, 0, 0, 0);
                continue;
            }
            if (step[colon + 1] == 'P' || step[colon + 1] == 'Q')   // "P<hex>/<ms>": hold XInput buttons (triggers: 0xff<<16 LT, 0xff<<24 RT)
            {                                                       // "Q...": the same on pad 2
                int pad = step[colon + 1] == 'Q';
                // "P<hex>/<ms>/<left stick hex>": with the left stick held too (x | y << 16, int16, y up)
                char* e = nullptr;
                uint32_t b = (uint32_t)strtoul(step.c_str() + colon + 2, &e, 16);
                int ms = e && *e == '/' ? atoi(e + 1) : 1000;
                uint32_t left = 0;
                if (e && *e == '/') { const char* e2 = strchr(e + 1, '/'); if (e2) left = (uint32_t)strtoul(e2 + 1, nullptr, 16); }
                fnv_gamepad_n(pad, 1, b, left, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                fnv_gamepad_n(pad, 1, 0, 0, 0);
                continue;
            }
            if (step[colon + 1] == 'w')                 // "w<n>": n mouse wheel notches (120 each; negative = towards the user)
            {
                int n = atoi(step.c_str() + colon + 2);
                for (int k = 0; k < (n < 0 ? -n : n); ++k) { pal_input_mouse(0, 0, n < 0 ? -120 : 120, -1, false); std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
                continue;
            }
            if (step[colon + 1] == 'm')                 // "m<dx>/<dy>[/c]": move the mouse (in steps of 10), c = then click the left button
            {
                int dx = 0, dy = 0; char c = 0;
                sscanf(step.c_str() + colon + 2, "%d/%d/%c", &dx, &dy, &c);
                for (int k = 0; k < 20; ++k) { pal_input_mouse(dx / 20, dy / 20, 0, -1, false); std::this_thread::sleep_for(std::chrono::milliseconds(30)); }
                if (c == 'c')
                {
                    pal_input_mouse(0, 0, 0, 0, true); std::this_thread::sleep_for(std::chrono::milliseconds(300));
                    pal_input_mouse(0, 0, 0, 0, false);
                }
                continue;
            }
            if (step[colon + 1] == 'T')                 // "T<text>": as the Switch keyboard types it
            {
                pal_input_type_text(step.c_str() + colon + 2);
                continue;
            }
            if (step[colon + 1] == 'C')                 // "C<hex>": a WM_CHAR only (text entry without key presses)
            {
                pal_user_post(0x102u, (uint32_t)strtoul(step.c_str() + colon + 2, nullptr, 16), 1u);
                continue;
            }
            if (step[colon + 1] == 'D')                 // "D<dik>": a DirectInput key tap only (no window messages)
            {
                int dik = (int)strtol(step.c_str() + colon + 2, nullptr, 16) & 255;
                { std::lock_guard<std::mutex> lk(g_mx); g_keys[dik] = 0x80; g_keyboard.events.push_back({(uint32_t)dik, 0x80u}); }
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                { std::lock_guard<std::mutex> lk(g_mx); g_keys[dik] = 0; g_keyboard.events.push_back({(uint32_t)dik, 0u}); }
                continue;
            }
            if (step[colon + 1] == 'M')                 // "M<dik>": WM_KEYDOWN/UP only (no DirectInput, no WM_CHAR)
            {
                int dik = (int)strtol(step.c_str() + colon + 2, nullptr, 16) & 255;
                uint32_t vk = dik_to_vk(dik), lp = 1u | ((uint32_t)(dik & 0x7f) << 16);
                pal_user_post(0x100u, vk, lp);
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                pal_user_post(0x101u, vk, lp | 0xC0000000u);
                continue;
            }
            if (step[colon + 1] == 'K')                 // "K<dik>/<ms>": hold a key
            {
                char* e = nullptr;
                int dik = (int)strtol(step.c_str() + colon + 2, &e, 16);
                int ms = e && *e == '/' ? atoi(e + 1) : 1000;
                pal_input_key(dik, true);
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                pal_input_key(dik, false);
                continue;
            }
            int dik = (int)strtol(step.c_str() + colon + 1, nullptr, 16);
            pal_input_key(dik, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            pal_input_key(dik, false);
        }
    }).detach();
}

// host input: DirectInput scan code (DIK_*) down/up, mouse movement and buttons
// DIK scan code -> Windows virtual key (the keys the menus and the host mapping use)
uint32_t dik_to_vk(int dik)
{
    switch (dik)
    {
    case 0x01: return 0x1B; case 0x1C: return 0x0D; case 0x0E: return 0x08; case 0x0F: return 0x09; case 0x39: return 0x20;
    case 0xC8: return 0x26; case 0xD0: return 0x28; case 0xCB: return 0x25; case 0xCD: return 0x27;
    case 0xC9: return 0x21; case 0xD1: return 0x22; case 0xC7: return 0x24; case 0xCF: return 0x23;
    case 0xD2: return 0x2D; case 0xD3: return 0x2E; case 0x1D: return 0x11; case 0x2A: return 0x10; case 0x36: return 0x10;
    case 0x38: return 0x12; case 0x9C: return 0x0D;
    default: break;
    }
    if (dik >= 0x3B && dik <= 0x44) return 0x70 + (dik - 0x3B);            // F1..F10
    static const char kRow1[] = "1234567890", kQ[] = "QWERTYUIOP", kA[] = "ASDFGHJKL", kZ[] = "ZXCVBNM";
    if (dik >= 0x02 && dik <= 0x0B) return (uint32_t)kRow1[dik - 0x02];
    if (dik >= 0x10 && dik <= 0x19) return (uint32_t)kQ[dik - 0x10];
    if (dik >= 0x1E && dik <= 0x26) return (uint32_t)kA[dik - 0x1E];
    if (dik >= 0x2C && dik <= 0x32) return (uint32_t)kZ[dik - 0x2C];
    return 0;
}
void pal_input_key(int dik, bool down)
{
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_keys[dik & 255] = down ? 0x80 : 0;
        g_keyboard.events.push_back({(uint32_t)(dik & 255), down ? 0x80u : 0u});
    }
    // and as window messages (World Racing's menus read WM_KEYDOWN / WM_CHAR)
    if (uint32_t vk = dik_to_vk(dik))
    {
        uint32_t lp = 1u | ((uint32_t)(dik & 0x7f) << 16) | (dik & 0x80 ? 1u << 24 : 0) | (down ? 0 : 0xC0000000u);
        pal_user_post(down ? 0x100u : 0x101u, vk, lp);
        bool shift;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            shift = (g_keys[0x2a] | g_keys[0x36]) != 0;
        }
        if (down && (vk == 0x0D || vk == 0x1B || vk == 0x08 || vk == 0x20 || (vk >= '0' && vk <= 'Z')))
            pal_user_post(0x102u, vk >= 'A' && vk <= 'Z' && !shift ? vk + 32 : vk, lp);   // WM_CHAR (capital with Shift)
    }
}
// typed text (Switch keyboard): into the text field the player opened (A on "Name"): Backspace x24 clears the old text
// (inside a field it deletes; outside one it is the menus' "Back"), then the characters (Shift held for capitals),
// then Return. Blocks (~0.12 s per key): run it on its own thread.
static int dik_of(char c)
{
    static const char* rows[] = {"1234567890", "qwertyuiop", "asdfghjkl", "zxcvbnm"};
    static const int base[] = {0x02, 0x10, 0x1e, 0x2c};
    c = (char)tolower((unsigned char)c);
    for (int r = 0; r < 4; ++r)
        if (const char* at = strchr(rows[r], c)) return base[r] + (int)(at - rows[r]);
    if (c == ' ') return 0x39;
    if (c == '-') return 0x0c;
    if (c == '.') return 0x34;
    return 0;
}
void pal_input_type_text(const char* text)
{
    auto press = [](int dik, bool shift) {
        if (shift) pal_input_key(0x2a, true);
        pal_input_key(dik, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));   // TDU samples text keys slowly: 60 ms lost most letters
        pal_input_key(dik, false);
        if (shift) pal_input_key(0x2a, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    };
    // (no Backspaces first: TDU's fields start empty and Backspace outside a field is its menus' Back)
    for (const char* c = text; *c; ++c)
        if (int d = dik_of(*c)) press(d, isupper((unsigned char)*c) != 0);
    press(0x1c, false);
}
// The Windows cursor (GetCursorPos): moved by the mouse deltas, kept on the screen; pal_input_cursor_set for touch
int g_cur_x = -1, g_cur_y = -1;
float g_set_fx = -1, g_set_fy = -1;   // a touch waiting to be placed in the game's screen size
void pal_input_cursor(int* x, int* y, int w, int h)
{
    std::lock_guard<std::mutex> lk(g_mx);
    if (g_set_fx >= 0) { g_cur_x = (int)(g_set_fx * w); g_cur_y = (int)(g_set_fy * h); g_set_fx = -1; }
    if (g_cur_x < 0) { g_cur_x = w - 1; g_cur_y = h - 1; }   // a corner: at the centre it hovers a menu item and holds the highlight
    g_cur_x = g_cur_x < 0 ? 0 : g_cur_x >= w ? w - 1 : g_cur_x;
    g_cur_y = g_cur_y < 0 ? 0 : g_cur_y >= h ? h - 1 : g_cur_y;
    *x = g_cur_x; *y = g_cur_y;
}
void pal_input_cursor_set(float fx, float fy) { std::lock_guard<std::mutex> lk(g_mx); g_set_fx = fx; g_set_fy = fy; }
void pal_input_mouse(int dx, int dy, int dz, int button, bool down)
{
    std::lock_guard<std::mutex> lk(g_mx);
    if (g_cur_x >= 0) { g_cur_x += dx; g_cur_y += dy; }
    g_dx += dx; g_dy += dy; g_dz += dz;
    if (dx) g_mouse.events.push_back({0, (uint32_t)dx});
    if (dy) g_mouse.events.push_back({4, (uint32_t)dy});
    if (dz) g_mouse.events.push_back({8, (uint32_t)dz});
    if (button >= 0 && button < 8)
    {
        g_buttons[button] = down ? 0x80 : 0;
        g_mouse.events.push_back({12u + (uint32_t)button, down ? 0x80u : 0u});
    }
}

// TDU's default controls (DevicesPC.ini, stored in the exe XOR-chained: byte ^= previous plain byte) bind every action
// to the keyboard, so a pad does nothing until each action is rebound by hand. This rewrites them for "Pad" 0 (the
// Xbox 360 layout above; the game names its controls STICK_0_* = X/Y/Z, STICK_1_* = Rx/Ry/Rz, POV_0_*, BUTTON_n):
// ZR gas and ZL brake (analog, Rz and Z), left stick steer, B handbrake, R/L gear up/down, Y camera, X look back,
// L3 horn, R3 lights, right stick look around, - map; menus: d-pad, A ok, B back, + quit/pause, X/Y/ZL/ZR the options,
// L/R the previous/next tab (MENU_SORT_*, Page Up/Down on the PC: the map's categories).
// Actions not listed keep their keyboard keys. Same size as the original (the exe holds the length); new profiles
// and "default" in Options > Controls take it.
void pal_input_bind_pad()
{
    const uint32_t kAt = 0xf9dc68, kLen = 0x1545;          // 1.66A: the table at 0x6b1917 (name, data, length)
    static const char* const kBind[][2] = {
        {"CAR_ACCEL", "STICK_1_FORWARD"}, {"CAR_BRAKE", "STICK_0_FORWARD"}, {"CAR_LEFT", "STICK_0_LEFT"},
        {"CAR_RIGHT", "STICK_0_RIGHT"}, {"CAR_HBRAKE", "BUTTON_1"}, {"BIKE_ACCEL", "STICK_1_FORWARD"},
        {"BIKE_BRAKE", "STICK_0_FORWARD"}, {"BIKE_LEFT", "STICK_0_LEFT"}, {"BIKE_RIGHT", "STICK_0_RIGHT"},
        {"BIKE_LEAN_FORWARD", "STICK_0_UP"}, {"BIKE_LEAN_BACKWARD", "STICK_0_DOWN"}, {"CAR_GUP", "BUTTON_5"},
        {"CAR_GDOWN", "BUTTON_4"}, {"BIKE_GUP", "BUTTON_5"}, {"BIKE_GDOWN", "BUTTON_4"}, {"CAR_CAMERA", "BUTTON_3"},
        {"CAR_BACKVIEW", "BUTTON_2"}, {"CAR_HORN", "BUTTON_8"}, {"CAR_LIGHT", "BUTTON_9"},
        {"CAR_HEAD_LEFT", "STICK_1_LEFT"}, {"CAR_HEAD_RIGHT", "STICK_1_RIGHT"}, {"CAR_HEAD_UP", "STICK_1_UP"},
        {"CAR_HEAD_DOWN", "STICK_1_DOWN"}, {"IN_GAME_MENU_UP", "POV_0_UP"}, {"IN_GAME_MENU_DOWN", "POV_0_DOWN"},
        {"IN_GAME_MENU_LEFT", "POV_0_LEFT"}, {"IN_GAME_MENU_RIGHT", "POV_0_RIGHT"}, {"MAP", "BUTTON_6"},
        {"MENU_LEFT", "POV_0_LEFT"}, {"MENU_RIGHT", "POV_0_RIGHT"}, {"MENU_UP", "POV_0_UP"}, {"MENU_DOWN", "POV_0_DOWN"},
        {"MENU_VALIDATE", "BUTTON_0"}, {"MENU_BACK", "BUTTON_1"}, {"MENU_QUIT", "BUTTON_7"},
        {"MENU_OPTION_1", "BUTTON_2"}, {"MENU_OPTION_2", "BUTTON_3"}, {"MENU_OPTION_3", "STICK_0_FORWARD"},
        {"MENU_OPTION_4", "STICK_1_FORWARD"}, {"MENU_SORT_LEFT", "BUTTON_4"}, {"MENU_SORT_RIGHT", "BUTTON_5"}, {"MAP_CURSOR_LEFT", "STICK_0_LEFT"}, {"MAP_CURSOR_RIGHT", "STICK_0_RIGHT"},
        {"MAP_CURSOR_UP", "STICK_0_UP"}, {"MAP_CURSOR_DOWN", "STICK_0_DOWN"}, {"MAP_LEFT", "STICK_1_LEFT"},
        {"MAP_RIGHT", "STICK_1_RIGHT"}, {"MAP_UP", "STICK_1_UP"}, {"MAP_DOWN", "STICK_1_DOWN"}};
    uint32_t lo = 0, hi = 0;
    fnv_image_range(&lo, &hi);
    if (kAt < lo || kAt + kLen > hi || getenv("FNV_KEYBOARD_CONTROLS")) return;   // (test host: the game's own)
    uint8_t* enc = (uint8_t*)gbuf(kAt);
    std::string ini(kLen, '\0');
    uint8_t c = 0;
    for (uint32_t i = 0; i < kLen; ++i) { c ^= enc[i]; ini[i] = (char)c; }
    if (ini.compare(0, 10, "[Settings]")) { fnv_host_log("[input] DevicesPC.ini not found (other exe version): keyboard controls\n"); return; }
    // every line with its whitespace runs cut to one tab (room for the longer pad names), the listed actions rebound
    std::string out;
    int bound = 0;
    size_t at = 0;
    while (at < ini.size())
    {
        size_t e = ini.find('\n', at);
        if (e == std::string::npos) e = ini.size();
        std::string line = ini.substr(at, e - at), tight;
        at = e + 1;
        for (char ch : line)
        {
            if (ch == '\r') continue;
            bool ws = ch == ' ' || ch == '\t';
            if (ws && (tight.empty() || tight.back() == '\t')) continue;
            tight += ws ? '\t' : ch;
        }
        while (!tight.empty() && tight.back() == '\t') tight.pop_back();
        if (!tight.compare(0, 10, "AddAction\t"))
            for (auto& b : kBind)
            {
                std::string key = std::string("\"") + b[0] + "\"\t";
                if (tight.compare(10, key.size(), key)) continue;
                // AddAction "NAME" "ALL" <n> "<group>" "<device>" "<index>" "<control>": keep the first five fields
                size_t f = 0;
                for (int k = 0; k < 5 && f != std::string::npos; ++k) f = tight.find('\t', f + 1);
                if (f == std::string::npos) break;
                tight = tight.substr(0, f) + "\t\"Pad\"\t\"0\"\t\"" + b[1] + "\"";   // DI8DEVTYPE_GAMEPAD is "Pad" (0x435738)
                ++bound;
                break;
            }
        if (!tight.empty()) out += tight + "\r\n";                 // the game's parser needs the Windows line ends
    }
    if (out.size() > kLen) { fnv_host_log("[input] DevicesPC.ini: pad controls do not fit, keyboard controls\n"); return; }
    size_t used = out.size();
    out.resize(kLen, '\n');
    c = 0;
    for (uint32_t i = 0; i < kLen; ++i) { enc[i] = (uint8_t)out[i] ^ c; c = (uint8_t)out[i]; }
    char m[96];
    snprintf(m, sizeof m, "[input] default controls: %d actions on the pad (%zu of %u bytes)\n", bound, used, kLen);
    fnv_host_log(m);
}
