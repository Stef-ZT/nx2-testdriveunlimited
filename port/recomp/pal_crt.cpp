// PAL C runtime group: msvcr71.dll, which Test Drive Unlimited links dynamically (the earlier ports had their CRT
// linked into the exe and lifted with it). cdecl: the caller pops the arguments, so every function returns with
// hret(s, v, 0). Strings and buffers are guest addresses; wchar_t is 16-bit (Windows). printf/scanf read their
// variable arguments from the guest stack. FILE* values are guest blocks (32 bytes, the size of MSVC's FILE) that
// only stand for a host PalFile; _iob[0..2] are stdin/stdout/stderr (output goes to the log).
// x87-result functions (_CIpow, _CIfmod, _CIacos, _CIasin, floor, ceil, atof) are lowered inline by tools/recomp.py.
#include "guest_mem.h"
#include "pal.h"
#include "pal_fs.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

uint32_t pal_lookup_export(const char* name);   // host_posix.cpp: an import's host entry by name

namespace {
#define A(i) harg(s, (i))
#define RET(v) return hret(s, (uint32_t)(v), 0)
#define GP(a) ((void*)FNV_G(a))

void logline(const char* fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fnv_host_log(buf);
}

std::string host_path(const char* p)
{
    std::string r(p ? p : "");
    for (char& c : r)
        if (c == '\\') c = '/';
    return r;
}

// ---- 16-bit wide strings <-> UTF-8 ------------------------------------------------------------------------------
const uint16_t* gw(uint32_t p) { return (const uint16_t*)FNV_P(p); }
uint16_t* gwbuf(uint32_t p) { return (uint16_t*)FNV_P(p); }
size_t wlen(const uint16_t* w) { size_t n = 0; while (w[n]) ++n; return n; }

std::string w2u(const uint16_t* w, size_t n = (size_t)-1)
{
    std::string out;
    for (size_t i = 0; i < n && w[i]; ++i)
    {
        uint32_t c = w[i];
        if (c < 0x80) out += (char)c;
        else if (c < 0x800) { out += (char)(0xc0 | (c >> 6)); out += (char)(0x80 | (c & 0x3f)); }
        else { out += (char)(0xe0 | (c >> 12)); out += (char)(0x80 | ((c >> 6) & 0x3f)); out += (char)(0x80 | (c & 0x3f)); }
    }
    return out;
}
std::vector<uint16_t> u2w(const std::string& u)
{
    std::vector<uint16_t> out;
    for (size_t i = 0; i < u.size();)
    {
        unsigned char c = (unsigned char)u[i];
        uint32_t v;
        if (c < 0x80) { v = c; i += 1; }
        else if ((c & 0xe0) == 0xc0 && i + 1 < u.size()) { v = ((c & 0x1f) << 6) | (u[i + 1] & 0x3f); i += 2; }
        else if ((c & 0xf0) == 0xe0 && i + 2 < u.size()) { v = ((c & 0x0f) << 12) | ((u[i + 1] & 0x3f) << 6) | (u[i + 2] & 0x3f); i += 3; }
        else { v = c; i += 1; }    // a stray byte: keep it as Latin-1
        out.push_back((uint16_t)v);
    }
    return out;
}

// ---- printf over guest arguments -------------------------------------------------------------------------------
// fmt: narrow format (wide formats arrive converted to UTF-8). wide: the wide printf family (%s = wide string,
// %S = narrow, %c = wide char). ap: guest address of the first variable argument, advanced as they are read.
std::string gformat(const char* fmt, uint32_t ap, bool wide)
{
    std::string out;
    char spec[64], buf[512];
    for (const char* p = fmt; *p;)
    {
        if (*p != '%') { out += *p++; continue; }
        if (p[1] == '%') { out += '%'; p += 2; continue; }
        const char* st = p++;
        while (*p && strchr("-+ #0", *p)) ++p;
        int width = -1, prec = -1;
        bool star_w = false, star_p = false;
        if (*p == '*') { star_w = true; ++p; } else while (isdigit((unsigned char)*p)) ++p;
        if (*p == '.') { ++p; if (*p == '*') { star_p = true; ++p; } else while (isdigit((unsigned char)*p)) ++p; }
        int size = 0;   // 0 default, 'h', 'l', 'L', 'q' (64-bit)
        for (;;)
        {
            if (*p == 'h') { size = 'h'; ++p; }
            else if (*p == 'l') { size = (size == 'l') ? 'q' : 'l'; ++p; }
            else if (*p == 'L') { size = 'L'; ++p; }
            else if (*p == 'w') { size = 'l'; ++p; }
            else if (p[0] == 'I' && p[1] == '6' && p[2] == '4') { size = 'q'; p += 3; }
            else if (p[0] == 'I' && p[1] == '3' && p[2] == '2') { size = 0; p += 3; }
            else if (*p == 'I') { size = 0; ++p; }
            else break;
        }
        char conv = *p ? *p++ : 0;
        if (!conv) break;
        // the spec without size prefixes and without '*' (those values are passed explicitly)
        std::string f;
        for (const char* q = st; q < p - 1; ++q)
            if (!strchr("hlLwI3624", *q) || q == st) f += *q;
        // keep digits that belong to width/precision: rebuild from parts instead
        f = "%";
        for (const char* q = st + 1; *q && strchr("-+ #0", *q); ++q) f += *q;
        if (star_w) width = (int)M32(ap), ap += 4;
        if (star_w) f += std::to_string(width);
        else { const char* q = st + 1; while (*q && strchr("-+ #0", *q)) ++q; while (isdigit((unsigned char)*q)) f += *q++; }
        {
            const char* q = st + 1;
            while (*q && strchr("-+ #0", *q)) ++q;
            if (*q == '*') ++q; else while (isdigit((unsigned char)*q)) ++q;
            if (*q == '.')
            {
                f += '.';
                ++q;
                if (star_p) { prec = (int)M32(ap); ap += 4; f += std::to_string(prec); }
                else while (isdigit((unsigned char)*q)) f += *q++;
            }
        }
        switch (conv)
        {
        case 'd': case 'i': case 'u': case 'o': case 'x': case 'X':
            if (size == 'q')
            {
                uint64_t v = (uint64_t)M32(ap) | ((uint64_t)M32(ap + 4) << 32);
                ap += 8;
                snprintf(spec, sizeof spec, "%sll%c", f.c_str(), conv);
                snprintf(buf, sizeof buf, spec, (unsigned long long)v);
            }
            else
            {
                uint32_t v = M32(ap);
                ap += 4;
                if (size == 'h') v = (conv == 'd' || conv == 'i') ? (uint32_t)(int32_t)(int16_t)v : (v & 0xffff);
                snprintf(spec, sizeof spec, "%s%c", f.c_str(), conv);
                if (conv == 'd' || conv == 'i') snprintf(buf, sizeof buf, spec, (int)(int32_t)v);
                else snprintf(buf, sizeof buf, spec, (unsigned)v);
            }
            out += buf;
            break;
        case 'e': case 'E': case 'f': case 'g': case 'G': case 'a': case 'A':
        {
            double v;
            memcpy(&v, GP(ap), 8);
            ap += 8;
            snprintf(spec, sizeof spec, "%s%c", f.c_str(), conv);
            snprintf(buf, sizeof buf, spec, v);
            out += buf;
            break;
        }
        case 'p':
            snprintf(buf, sizeof buf, "%08X", M32(ap));
            ap += 4;
            out += buf;
            break;
        case 'c': case 'C':
        {
            uint32_t v = M32(ap) & 0xffff;
            ap += 4;
            bool w = conv == 'C' ? !wide : (wide ? size != 'h' : size == 'l');
            std::string ch = w ? w2u((const uint16_t*)&v, 1) : std::string(1, (char)v);
            snprintf(spec, sizeof spec, "%ss", f.c_str());
            snprintf(buf, sizeof buf, spec, ch.c_str());
            out += buf;
            break;
        }
        case 's': case 'S':
        {
            uint32_t a = M32(ap);
            ap += 4;
            bool w = conv == 'S' ? !wide : (wide ? size != 'h' : size == 'l');
            std::string str = !a ? std::string("(null)") : w ? w2u(gw(a), prec >= 0 ? (size_t)prec : (size_t)-1) : std::string(gstr(a));
            snprintf(spec, sizeof spec, "%ss", f.c_str());
            std::vector<char> big(str.size() + 64 + (width > 0 ? width : 0) + 256);
            snprintf(big.data(), big.size(), spec, str.c_str());
            out += big.data();
            break;
        }
        case 'n':
            M32(M32(ap)) = (uint32_t)out.size();
            ap += 4;
            break;
        default:
            out.append(st, p);
        }
    }
    return out;
}

// copies at most cap-1 bytes and a NUL (cap 0: unlimited); returns the full length, or -1 if truncated (_snprintf)
int put_narrow(uint32_t dst, const std::string& str, int64_t cap, bool msvc_trunc)
{
    char* d = gbuf(dst);
    if (cap < 0) { memcpy(d, str.c_str(), str.size() + 1); return (int)str.size(); }
    if ((int64_t)str.size() < cap) { memcpy(d, str.c_str(), str.size() + 1); return (int)str.size(); }
    if (cap > 0) memcpy(d, str.data(), (size_t)cap);     // _snprintf: no NUL when the text fills the buffer
    (void)msvc_trunc;
    return -1;
}

// ---- scanf over guest pointers ----------------------------------------------------------------------------------
// returns the number of assigned fields, or -1 if the input ended before the first conversion; *used: bytes read
int gscan(const char* in, const char* fmt, uint32_t ap, bool wide, size_t* used)
{
    const char* s0 = in;
    int assigned = 0;
    bool any = false;
    for (const char* p = fmt; *p;)
    {
        if (isspace((unsigned char)*p)) { while (isspace((unsigned char)*in)) ++in; ++p; continue; }
        if (*p != '%' || p[1] == '%')
        {
            if (*p == '%') ++p;
            if (*in != *p) break;
            ++in; ++p;
            continue;
        }
        ++p;
        bool skip = false;
        if (*p == '*') { skip = true; ++p; }
        int width = 0;
        while (isdigit((unsigned char)*p)) width = width * 10 + (*p++ - '0');
        int size = 0;
        for (;;)
        {
            if (*p == 'h') { size = 'h'; ++p; }
            else if (*p == 'l') { size = size == 'l' ? 'q' : 'l'; ++p; }
            else if (*p == 'L') { size = 'L'; ++p; }
            else if (*p == 'w') { size = 'l'; ++p; }
            else if (p[0] == 'I' && p[1] == '6' && p[2] == '4') { size = 'q'; p += 3; }
            else break;
        }
        char conv = *p;
        if (!conv) break;
        std::string set;
        if (conv == '[')
        {
            const char* q = p + 1;
            if (*q == '^') ++q;
            if (*q == ']') ++q;
            while (*q && *q != ']') ++q;
            set.assign(p, q + (*q ? 1 : 0));
            p = *q ? q + 1 : q;
        }
        else ++p;
        if (conv == 'n') { if (!skip) M32(M32(ap)) = (uint32_t)(in - s0); if (!skip) ap += 4; continue; }
        if (conv != 'c' && conv != '[') while (isspace((unsigned char)*in)) ++in;
        if (!*in) { if (!any) { *used = in - s0; return assigned ? assigned : -1; } break; }
        any = true;
        std::string w = width ? std::to_string(width) : std::string();
        int n = 0;
        uint32_t dst = skip ? 0 : M32(ap);
        if (!skip) ap += 4;
        switch (conv)
        {
        case 'd': case 'i': case 'u': case 'o': case 'x': case 'X':
        {
            long long v = 0;
            std::string sp = "%" + w + "ll" + (char)(conv == 'X' ? 'x' : conv) + "%n";
            if (sscanf(in, sp.c_str(), &v, &n) < 1) { *used = in - s0; return assigned; }
            if (dst)
            {
                if (size == 'q') { M32(dst) = (uint32_t)v; M32(dst + 4) = (uint32_t)((unsigned long long)v >> 32); }
                else if (size == 'h') M16(dst) = (uint16_t)v;
                else M32(dst) = (uint32_t)v;
            }
            break;
        }
        case 'e': case 'E': case 'f': case 'g': case 'G': case 'a':
        {
            double v = 0;
            std::string sp = "%" + w + "lf%n";
            if (sscanf(in, sp.c_str(), &v, &n) < 1) { *used = in - s0; return assigned; }
            if (dst)
            {
                if (size == 'l' || size == 'L') memcpy(GP(dst), &v, 8);
                else { float f = (float)v; memcpy(GP(dst), &f, 4); }
            }
            break;
        }
        case 's': case 'S': case 'c': case 'C': case '[':
        {
            size_t cap = strlen(in) + 2;
            std::vector<char> tmp(cap);
            std::string sp = "%" + (conv == 'c' || conv == 'C' ? (w.empty() ? std::string("1") : w) : w) +
                             (conv == '[' ? set : std::string(1, conv == 'S' ? 's' : conv == 'C' ? 'c' : conv)) + "%n";
            if (sscanf(in, sp.c_str(), tmp.data(), &n) < 1) { *used = in - s0; return assigned; }
            size_t len = (conv == 'c' || conv == 'C') ? (size_t)n : strlen(tmp.data());
            bool wdst = (conv == 'S' || conv == 'C') ? !wide : (wide ? size != 'h' : size == 'l');
            if (dst)
            {
                bool term = conv != 'c' && conv != 'C';
                if (wdst)
                {
                    std::vector<uint16_t> ws = u2w(std::string(tmp.data(), len));
                    memcpy(GP(dst), ws.data(), ws.size() * 2);
                    if (term) gwbuf(dst)[ws.size()] = 0;
                }
                else
                {
                    memcpy(GP(dst), tmp.data(), len);
                    if (term) gbuf(dst)[len] = 0;
                }
            }
            break;
        }
        default:
            *used = in - s0;
            return assigned;
        }
        in += n;
        if (dst) ++assigned;
    }
    *used = in - s0;
    return assigned;
}

// ---- files -------------------------------------------------------------------------------------------------------
struct GFile
{
    PalFile* f = nullptr;
    bool text = false, eof = false, err = false;
    int std_id = -1;    // 0 stdin, 1 stdout, 2 stderr
    int unget = -1;
};
std::mutex g_fmx;
std::unordered_map<uint32_t, GFile*> g_files;   // guest FILE* -> state
std::unordered_map<int, PalFile*> g_fds;         // _open descriptors
int g_next_fd = 3;
uint32_t g_iob, g_fmode, g_commode, g_acmdln, g_adjust_fdiv, g_tm, g_argv, g_envp;
std::string g_stdline[3];

GFile* file_of(uint32_t fp)
{
    std::lock_guard<std::mutex> lk(g_fmx);
    auto it = g_files.find(fp);
    return it == g_files.end() ? nullptr : it->second;
}

void std_write(int id, const char* p, size_t n)
{
    std::string& line = g_stdline[id];
    for (size_t i = 0; i < n; ++i)
    {
        if (p[i] == '\n') { logline("[crt %s] %s", id == 2 ? "stderr" : "stdout", line.c_str()); line.clear(); }
        else if (line.size() < 2000) line += p[i];
    }
}

size_t file_write(GFile* g, const void* p, size_t n)
{
    if (g->std_id >= 0) { std_write(g->std_id, (const char*)p, n); return n; }
    size_t w = pal_fs_write(p, n, g->f);
    if (w < n) g->err = true;
    return w;
}

size_t file_read(GFile* g, void* p, size_t n)
{
    if (g->std_id >= 0 || !n) { if (n) g->eof = true; return 0; }
    uint8_t* d = (uint8_t*)p;
    size_t got = 0;
    if (g->unget >= 0) { d[got++] = (uint8_t)g->unget; g->unget = -1; }
    while (got < n)
    {
        size_t r = pal_fs_read(d + got, n - got, g->f);
        if (!r) { g->eof = true; break; }
        if (g->text)                       // text mode: \r\n -> \n (a lone \r is dropped too)
        {
            size_t k = got;
            for (size_t i = got; i < got + r; ++i)
                if (d[i] != '\r') d[k++] = d[i];
            r = k - got;
        }
        got += r;
    }
    return got;
}

void init_data()
{
    static std::once_flag once;
    std::call_once(once, [] {
        g_iob = gcalloc(20, 32);
        for (int i = 0; i < 3; ++i)
        {
            GFile* g = new GFile;
            g->std_id = i;
            g_files[g_iob + 32u * i] = g;
        }
        g_fmode = gcalloc(1, 4);
        g_commode = gcalloc(1, 4);
        g_adjust_fdiv = gcalloc(1, 4);
        g_acmdln = gcalloc(1, 4);
        std::string cmd = std::string("\"") + fnv_host_exe_path() + "\"";
        M32(g_acmdln) = gstatic_str(cmd.c_str());
        g_tm = gcalloc(1, 64);
        g_argv = gcalloc(2, 4);
        M32(g_argv) = gstatic_str(fnv_host_exe_path());
        g_envp = gcalloc(1, 4);
    });
}

void note(const char* what, const char* path, bool ok)
{
#ifndef __SWITCH__
    static const bool all = getenv("FNV_LOG_OPENS") != nullptr;
    if (all) logline("[file] %s %s%s", what, path, ok ? "" : " -> failed");
#else
    static std::atomic<int> n{0};
    if (!ok && n.fetch_add(1) < 200) logline("[file] %s %s -> failed", what, path);
#endif
}
void open_common(FnvCpu& s, const char* path, const char* mode)
{
    std::string m = mode;
    const char* hm = m.find('w') != std::string::npos ? "w+b" : m.find('a') != std::string::npos ? "a+b"
                   : m.find('+') != std::string::npos ? "r+b" : "rb";
    PalFile* f = pal_fs_open(host_path(path).c_str(), hm);
    note(mode, path, f != nullptr);
    if (!f) RET(0);
    if (m.find('a') != std::string::npos) pal_fs_seek(f, 0, SEEK_END);
    GFile* g = new GFile;
    g->f = f;
    g->text = m.find('b') == std::string::npos;
    uint32_t fp = gcalloc(1, 32);
    std::lock_guard<std::mutex> lk(g_fmx);
    g_files[fp] = g;
    RET(fp);
}

// ---- the entries ---------------------------------------------------------------------------------------------------
void c_fopen(FnvCpu& s) { open_common(s, gstr(A(0)), gstr(A(1))); }
void c_fclose(FnvCpu& s)
{
    GFile* g;
    {
        std::lock_guard<std::mutex> lk(g_fmx);
        auto it = g_files.find(A(0));
        if (it == g_files.end() || it->second->std_id >= 0) RET(-1);
        g = it->second;
        g_files.erase(it);
    }
    pal_fs_close(g->f);
    delete g;
    gfree(A(0));
    RET(0);
}
void c_fread(FnvCpu& s)
{
    GFile* g = file_of(A(3));
    uint32_t size = A(1), count = A(2);
    if (!g || !size || !count) RET(0);
    size_t got = file_read(g, GP(A(0)), (size_t)size * count);
    RET(got / size);
}
void c_fwrite(FnvCpu& s)
{
    GFile* g = file_of(A(3));
    uint32_t size = A(1), count = A(2);
    if (!g || !size || !count) RET(0);
    RET(file_write(g, GP(A(0)), (size_t)size * count) / size);
}
void c_fseek(FnvCpu& s)
{
    GFile* g = file_of(A(0));
    if (!g || g->std_id >= 0) RET(-1);
    g->eof = false;
    g->unget = -1;
    RET(pal_fs_seek(g->f, (int32_t)A(1), (int)A(2)) ? -1 : 0);
}
void c_ftell(FnvCpu& s)
{
    GFile* g = file_of(A(0));
    if (!g || g->std_id >= 0) RET(-1);
    RET((int32_t)pal_fs_tell(g->f) - (g->unget >= 0 ? 1 : 0));
}
void c_rewind(FnvCpu& s)
{
    GFile* g = file_of(A(0));
    if (g && g->std_id < 0) { pal_fs_seek(g->f, 0, SEEK_SET); g->eof = g->err = false; g->unget = -1; }
    RET(0);
}
void c_fflush(FnvCpu& s)
{
    GFile* g = A(0) ? file_of(A(0)) : nullptr;
    if (g && g->f) pal_fs_flush(g->f);
    RET(0);
}
void c_fgetc(FnvCpu& s)
{
    GFile* g = file_of(A(0));
    uint8_t c;
    if (!g || file_read(g, &c, 1) != 1) RET(-1);
    RET(c);
}
void c_fputs(FnvCpu& s)
{
    GFile* g = file_of(A(1));
    if (!g) RET(-1);
    const char* p = gstr(A(0));
    file_write(g, p, strlen(p));
    RET(0);
}
void c_fprintf(FnvCpu& s)
{
    GFile* g = file_of(A(0));
    std::string out = gformat(gstr(A(1)), s.esp + 12, false);
    if (!g) RET(-1);
    file_write(g, out.data(), out.size());
    RET(out.size());
}
void c_printf(FnvCpu& s)
{
    std::string out = gformat(gstr(A(0)), s.esp + 8, false);
    std_write(1, out.data(), out.size());
    RET(out.size());
}
void c_fscanf(FnvCpu& s)
{
    GFile* g = file_of(A(0));
    if (!g || g->std_id >= 0) RET(-1);
    int64_t pos = pal_fs_tell(g->f);
    std::vector<char> buf(65536 + 1);
    size_t n = pal_fs_read(buf.data(), 65536, g->f);
    buf[n] = 0;
    if (!n) { g->eof = true; RET(-1); }
    // text mode: the CRT would never show \r; for scanning a \r is plain white space except inside %c / %[
    size_t used = 0;
    int r = gscan(buf.data(), gstr(A(1)), s.esp + 12, false, &used);
    pal_fs_seek(g->f, pos + (int64_t)used, SEEK_SET);
    RET(r);
}
void c_sprintf(FnvCpu& s) { RET(put_narrow(A(0), gformat(gstr(A(1)), s.esp + 12, false), -1, false)); }
void c_vsprintf(FnvCpu& s) { RET(put_narrow(A(0), gformat(gstr(A(1)), A(2), false), -1, false)); }
void c__snprintf(FnvCpu& s) { RET(put_narrow(A(0), gformat(gstr(A(2)), s.esp + 16, false), A(1), true)); }
void c__vsnprintf(FnvCpu& s) { RET(put_narrow(A(0), gformat(gstr(A(2)), A(3), false), A(1), true)); }
void c_swprintf(FnvCpu& s)     // VC7.1: swprintf(wchar_t* buf, const wchar_t* fmt, ...) without a count
{
    std::vector<uint16_t> w = u2w(gformat(w2u(gw(A(1))).c_str(), s.esp + 12, true));
    memcpy(GP(A(0)), w.data(), w.size() * 2);
    gwbuf(A(0))[w.size()] = 0;
    RET(w.size());
}
void c_sscanf(FnvCpu& s)
{
    size_t used;
    RET(gscan(gstr(A(0)), gstr(A(1)), s.esp + 12, false, &used));
}
void c_swscanf(FnvCpu& s)
{
    size_t used;
    RET(gscan(w2u(gw(A(0))).c_str(), w2u(gw(A(1))).c_str(), s.esp + 12, true, &used));
}

// low-level I/O
void c__open(FnvCpu& s)
{
    uint32_t fl = A(1);
    const char* hm = (fl & 0x200) ? "w+b" : (fl & 3) ? ((fl & 0x100) ? "a+b" : "r+b") : "rb";   // _O_TRUNC / RDWR|WRONLY / _O_CREAT
    PalFile* f = pal_fs_open(host_path(gstr(A(0))).c_str(), hm);
    note("_open", gstr(A(0)), f != nullptr);
    if (f && (fl & 0x100) && !(fl & 0x200)) pal_fs_seek(f, 0, (fl & 8) ? SEEK_END : SEEK_SET);
    if (!f) RET(-1);
    std::lock_guard<std::mutex> lk(g_fmx);
    int fd = g_next_fd++;
    g_fds[fd] = f;
    RET(fd);
}
PalFile* fd_of(uint32_t fd)
{
    std::lock_guard<std::mutex> lk(g_fmx);
    auto it = g_fds.find((int)fd);
    return it == g_fds.end() ? nullptr : it->second;
}
void c__close(FnvCpu& s)
{
    PalFile* f;
    {
        std::lock_guard<std::mutex> lk(g_fmx);
        auto it = g_fds.find((int)A(0));
        if (it == g_fds.end()) RET(-1);
        f = it->second;
        g_fds.erase(it);
    }
    pal_fs_close(f);
    RET(0);
}
void c__read(FnvCpu& s) { PalFile* f = fd_of(A(0)); RET(f ? (int)pal_fs_read(GP(A(1)), A(2), f) : -1); }
void c__lseek(FnvCpu& s)
{
    PalFile* f = fd_of(A(0));
    if (!f || pal_fs_seek(f, (int32_t)A(1), (int)A(2))) RET(-1);
    RET(pal_fs_tell(f));
}
int64_t fd_size(PalFile* f)
{
    int64_t pos = pal_fs_tell(f);
    pal_fs_seek(f, 0, SEEK_END);
    int64_t n = pal_fs_tell(f);
    pal_fs_seek(f, pos, SEEK_SET);
    return n;
}
void c__filelength(FnvCpu& s) { PalFile* f = fd_of(A(0)); RET(f ? (int32_t)fd_size(f) : -1); }
void c__fstat(FnvCpu& s)          // struct _stat (32-bit time_t and size): 36 bytes
{
    PalFile* f = fd_of(A(0));
    if (!f) RET(-1);
    uint8_t* st = (uint8_t*)GP(A(1));
    memset(st, 0, 36);
    *(uint16_t*)(st + 6) = 0x8000 | 0x1b6;           // _S_IFREG, read/write
    *(uint16_t*)(st + 8) = 1;
    *(int32_t*)(st + 20) = (int32_t)fd_size(f);
    RET(0);
}
void c__fstat64(FnvCpu& s)        // struct _stat64: 56 bytes, 64-bit size at 24
{
    PalFile* f = fd_of(A(0));
    if (!f) RET(-1);
    uint8_t* st = (uint8_t*)GP(A(1));
    memset(st, 0, 56);
    *(uint16_t*)(st + 6) = 0x8000 | 0x1b6;
    *(uint16_t*)(st + 8) = 1;
    *(int64_t*)(st + 24) = fd_size(f);
    RET(0);
}

// directories
bool wild(const char* pat, const char* str)
{
    for (; *pat; ++pat, ++str)
    {
        if (*pat == '*')
        {
            for (const char* s2 = str;; ++s2) { if (wild(pat + 1, s2)) return true; if (!*s2) return false; }
        }
        if (!*str) return false;
        if (*pat != '?' && tolower((unsigned char)*pat) != tolower((unsigned char)*str)) return false;
    }
    return !*str;
}
struct Find { std::string dir; std::vector<std::string> names; size_t next = 0; };
std::unordered_map<uint32_t, Find*> g_finds;
uint32_t g_next_find = 1;
bool fill_finddata(uint32_t out, const Find* f, const std::string& name)   // struct _finddata_t: 280 bytes
{
    PalStat st{};
    std::string full = f->dir + "/" + name;
    pal_fs_stat(full.c_str(), &st);
    uint8_t* d = (uint8_t*)GP(out);
    memset(d, 0, 280);
    *(uint32_t*)d = st.dir ? 0x10 : 0x20;          // _A_SUBDIR / _A_ARCH
    *(uint32_t*)(d + 4) = *(uint32_t*)(d + 8) = *(uint32_t*)(d + 12) = (uint32_t)st.mtime;
    *(uint32_t*)(d + 16) = (uint32_t)st.size;
    snprintf((char*)d + 20, 260, "%s", name.c_str());
    return true;
}
void c__findfirst(FnvCpu& s)
{
    std::string pat = host_path(gstr(A(0)));
    size_t sl = pat.find_last_of('/');
    Find* f = new Find;
    f->dir = sl == std::string::npos ? "." : pat.substr(0, sl);
    std::string mask = sl == std::string::npos ? pat : pat.substr(sl + 1);
    std::vector<std::string> all;
    pal_fs_list(f->dir.c_str(), all);
    if (mask == "*.*") mask = "*";
    for (const std::string& n : all)
        if (wild(mask.c_str(), n.c_str())) f->names.push_back(n);
    note("_findfirst", gstr(A(0)), !f->names.empty());
    if (f->names.empty()) { delete f; RET(-1); }
    fill_finddata(A(1), f, f->names[0]);
    f->next = 1;
    std::lock_guard<std::mutex> lk(g_fmx);
    uint32_t h = g_next_find++;
    g_finds[h] = f;
    RET(h);
}
void c__findnext(FnvCpu& s)
{
    Find* f;
    {
        std::lock_guard<std::mutex> lk(g_fmx);
        auto it = g_finds.find(A(0));
        if (it == g_finds.end()) RET(-1);
        f = it->second;
    }
    if (f->next >= f->names.size()) RET(-1);
    fill_finddata(A(1), f, f->names[f->next++]);
    RET(0);
}
void c__findclose(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_fmx);
    auto it = g_finds.find(A(0));
    if (it == g_finds.end()) RET(-1);
    delete it->second;
    g_finds.erase(it);
    RET(0);
}
void c__chdir(FnvCpu& s) { pal_fs_chdir(host_path(gstr(A(0))).c_str()); RET(0); }
void c__rmdir(FnvCpu& s) { RET(pal_fs_remove(host_path(gstr(A(0))).c_str()) ? 0 : -1); }
void c_remove(FnvCpu& s) { RET(pal_fs_remove(host_path(gstr(A(0))).c_str()) ? 0 : -1); }
void c__chmod(FnvCpu& s) { PalStat st; RET(pal_fs_stat(host_path(gstr(A(0))).c_str(), &st) ? 0 : -1); }
void c__splitpath(FnvCpu& s)
{
    std::string p = gstr(A(0)), drive, dir, fname, ext;
    if (p.size() >= 2 && p[1] == ':') { drive = p.substr(0, 2); p = p.substr(2); }
    size_t sl = p.find_last_of("\\/");
    if (sl != std::string::npos) { dir = p.substr(0, sl + 1); p = p.substr(sl + 1); }
    size_t dot = p.find_last_of('.');
    if (dot != std::string::npos) { ext = p.substr(dot); p = p.substr(0, dot); }
    fname = p;
    const std::string* parts[4] = {&drive, &dir, &fname, &ext};
    for (int i = 0; i < 4; ++i)
        if (A(1 + i)) memcpy(gbuf(A(1 + i)), parts[i]->c_str(), parts[i]->size() + 1);
    RET(0);
}

// memory
void c_malloc(FnvCpu& s) { RET(gmalloc(A(0) ? A(0) : 1)); }
void c_calloc(FnvCpu& s) { RET(gcalloc(A(0), A(1) ? A(1) : 1)); }
void c_realloc(FnvCpu& s)
{
    if (!A(0)) RET(gmalloc(A(1) ? A(1) : 1));
    if (!A(1)) { gfree(A(0)); RET(0); }
    RET(grealloc(A(0), A(1)));
}
void c_free(FnvCpu& s) { gfree(A(0)); RET(0); }
void c__aligned_malloc(FnvCpu& s) { RET(gmemalign(A(1) < 16 ? 16 : A(1), A(0) ? A(0) : 1)); }
void c__aligned_free(FnvCpu& s) { gfree(A(0)); RET(0); }
void c_memset(FnvCpu& s) { if (A(2)) memset(GP(A(0)), (int)A(1), A(2)); RET(A(0)); }
void c_memmove(FnvCpu& s) { if (A(2)) memmove(GP(A(0)), GP(A(1)), A(2)); RET(A(0)); }

// strings: results that point into an argument are guest addresses
uint32_t gres(uint32_t base, const char* host_base, const char* r) { return r ? base + (uint32_t)(r - host_base) : 0; }
void c_strchr(FnvCpu& s) { const char* p = gstr(A(0)); RET(gres(A(0), p, strchr(p, (int)(A(1) & 0xff)))); }
void c_strrchr(FnvCpu& s) { const char* p = gstr(A(0)); RET(gres(A(0), p, strrchr(p, (int)(A(1) & 0xff)))); }
void c_strstr(FnvCpu& s) { const char* p = gstr(A(0)); RET(gres(A(0), p, strstr(p, gstr(A(1))))); }
void c_strcspn(FnvCpu& s) { RET(strcspn(gstr(A(0)), gstr(A(1)))); }
void c_strncat(FnvCpu& s) { strncat(gbuf(A(0)), gstr(A(1)), A(2)); RET(A(0)); }
void c_strncpy(FnvCpu& s)
{
    char* d = gbuf(A(0));
    const char* p = gstr(A(1));
    uint32_t n = A(2), i = 0;
    for (; i < n && p[i]; ++i) d[i] = p[i];
    for (; i < n; ++i) d[i] = 0;
    RET(A(0));
}
void c_strncmp(FnvCpu& s) { RET(strncmp(gstr(A(0)), gstr(A(1)), A(2))); }
void c__stricmp(FnvCpu& s) { RET(strcasecmp(gstr(A(0)), gstr(A(1)))); }
// TDU 1.66A: a profile's saved control list (chunk "KMAP", loaded at 0x8970a0) overrides the default controls entry by
// entry; profiles made before the pad defaults (pal_input_bind_pad) hold keyboard keys. The check "is this saved entry
// an action of the default list" (0x895f40, _strnicmp returning to 0x895f66) is answered "no": the saved list is
// dropped at load and the defaults (pad) fill every action. shortcut: remaps made in Options > Controls do not survive
// a restart; keep them only if the user ever wants custom controls.
void c__strnicmp(FnvCpu& s)
{
    if (M32(s.esp) == 0x895f66u) RET(1);
    RET(strncasecmp(gstr(A(0)), gstr(A(1)), A(2)));
}
void c__strlwr(FnvCpu& s) { for (char* p = gbuf(A(0)); *p; ++p) *p = (char)tolower((unsigned char)*p); RET(A(0)); }
void c__strupr(FnvCpu& s) { for (char* p = gbuf(A(0)); *p; ++p) *p = (char)toupper((unsigned char)*p); RET(A(0)); }
thread_local uint32_t t_strtok;
void c_strtok(FnvCpu& s)
{
    uint32_t p = A(0) ? A(0) : t_strtok;
    if (!p) RET(0);
    const char* delim = gstr(A(1));
    char* h = gbuf(p);
    h += strspn(h, delim);
    if (!*h) { t_strtok = 0; RET(0); }
    char* e = h + strcspn(h, delim);
    if (*e) { *e = 0; t_strtok = h2g(e + 1); } else t_strtok = 0;
    RET(h2g(h));
}
void c_strtoul(FnvCpu& s)
{
    const char* p = gstr(A(0));
    char* end;
    unsigned long v = strtoul(p, &end, (int)A(2));
    if (A(1)) M32(A(1)) = A(0) + (uint32_t)(end - p);
    RET(v > 0xffffffffUL ? 0xffffffffu : (uint32_t)v);
}
void c_atoi(FnvCpu& s) { RET(atoi(gstr(A(0)))); }
void c_atol(FnvCpu& s) { RET((int32_t)atol(gstr(A(0)))); }
void c__atoi64(FnvCpu& s) { long long v = atoll(gstr(A(0))); s.edx = (uint32_t)((unsigned long long)v >> 32); RET((uint32_t)v); }
void c__itoa(FnvCpu& s)
{
    int32_t v = (int32_t)A(0);
    unsigned radix = A(2) ? A(2) : 10;
    char tmp[40];
    int n = 0;
    bool neg = radix == 10 && v < 0;
    uint32_t u = neg ? (uint32_t)(-(int64_t)v) : (uint32_t)v;
    do { unsigned d = u % radix; tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); u /= radix; } while (u);
    char* out = gbuf(A(1));
    int k = 0;
    if (neg) out[k++] = '-';
    while (n) out[k++] = tmp[--n];
    out[k] = 0;
    RET(A(1));
}
void c__gcvt(FnvCpu& s)          // _gcvt(double value, int digits, char* buf): the double takes two slots
{
    double v;
    memcpy(&v, GP(s.esp + 4), 8);
    char fmt[16];
    snprintf(fmt, sizeof fmt, "%%.%dg", (int)A(2));
    snprintf(gbuf(A(3)), 64, fmt, v);
    RET(A(3));
}
void c_tolower(FnvCpu& s) { RET(tolower((int)A(0))); }
void c_toupper(FnvCpu& s) { RET(toupper((int)A(0))); }
void c_isdigit(FnvCpu& s) { int c = (int)A(0); RET(c >= 0 && c < 256 && isdigit(c) ? 4 : 0); }
void c_isspace(FnvCpu& s) { int c = (int)A(0); RET(c >= 0 && c < 256 && isspace(c) ? 8 : 0); }
void c_isgraph(FnvCpu& s) { int c = (int)A(0); RET(c >= 0 && c < 128 && isgraph(c) ? 0x157 : 0); }
void c_islower(FnvCpu& s) { int c = (int)A(0); RET(c >= 0 && c < 128 && islower(c) ? 2 : 0); }
void c__ismbblead(FnvCpu& s) { RET(0); }     // single-byte code page

void c_wcslen(FnvCpu& s) { RET(wlen(gw(A(0)))); }
void c_wcscpy(FnvCpu& s) { const uint16_t* p = gw(A(1)); memmove(GP(A(0)), p, (wlen(p) + 1) * 2); RET(A(0)); }
void c_wcsncpy(FnvCpu& s)
{
    uint16_t* d = gwbuf(A(0));
    const uint16_t* p = gw(A(1));
    uint32_t n = A(2), i = 0;
    for (; i < n && p[i]; ++i) d[i] = p[i];
    for (; i < n; ++i) d[i] = 0;
    RET(A(0));
}
void c_wcschr(FnvCpu& s)
{
    const uint16_t* p = gw(A(0));
    uint16_t c = (uint16_t)A(1);
    for (uint32_t i = 0;; ++i)
    {
        if (p[i] == c) RET(A(0) + 2 * i);
        if (!p[i]) RET(0);
    }
}
void c_wcstombs(FnvCpu& s)
{
    const uint16_t* p = gw(A(1));
    size_t n = wlen(p);
    if (!A(0)) RET(n);
    char* d = gbuf(A(0));
    uint32_t cap = A(2), i = 0;
    for (; i < cap && i < n; ++i) d[i] = p[i] < 256 ? (char)p[i] : '?';
    if (i < cap) d[i] = 0;
    RET(i);
}

// time
void c_time(FnvCpu& s) { uint32_t t = (uint32_t)::time(nullptr); if (A(0)) M32(A(0)) = t; RET(t); }
void c_clock(FnvCpu& s)
{
    static const auto t0 = std::chrono::steady_clock::now();
    RET(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
}
void c_localtime(FnvCpu& s)
{
    init_data();
    time_t t = (time_t)(int32_t)M32(A(0));
    struct tm tmv;
    localtime_r(&t, &tmv);
    int32_t v[9] = {tmv.tm_sec, tmv.tm_min, tmv.tm_hour, tmv.tm_mday, tmv.tm_mon, tmv.tm_year, tmv.tm_wday, tmv.tm_yday, tmv.tm_isdst};
    memcpy(GP(g_tm), v, sizeof v);
    RET(g_tm);
}
void c__ftime(FnvCpu& s)          // struct _timeb: time_t time, unsigned short millitm, short timezone, short dstflag
{
    auto now = std::chrono::system_clock::now().time_since_epoch();
    int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    M32(A(0)) = (uint32_t)(ms / 1000);
    M16(A(0) + 4) = (uint16_t)(ms % 1000);
    M16(A(0) + 6) = 0;
    M16(A(0) + 8) = 0;
    RET(0);
}
void c__strtime(FnvCpu& s)
{
    time_t t = ::time(nullptr);
    struct tm tmv;
    localtime_r(&t, &tmv);
    snprintf(gbuf(A(0)), 9, "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    RET(A(0));
}

// misc
thread_local uint32_t t_seed = 1;
void c_srand(FnvCpu& s) { t_seed = A(0); RET(0); }
void c_rand(FnvCpu& s) { t_seed = t_seed * 214013u + 2531011u; RET((t_seed >> 16) & 0x7fff); }
thread_local FnvCpu* t_qs;
thread_local uint32_t t_qcmp;
// the comparator is looked up once per qsort (fnv_guest_call went through the function table's hash for every
// comparison: thousands per frame for the render lists)
thread_local FnvFn t_qfn;
int qs_cmp(const void* a, const void* b)
{
    if (!t_qfn)
    {
        uint32_t args[2] = {h2g(a), h2g(b)};
        return (int)fnv_guest_call(*t_qs, t_qcmp, args, 2);
    }
    FnvCpu& s = *t_qs;
    uint32_t esp0 = s.esp;
    PUSH(h2g(b));
    PUSH(h2g(a));
    PUSH(kGuestReturnSentinel);
    t_qfn(s);
    s.esp = esp0;
    return (int)s.eax;
}
void c_qsort(FnvCpu& s)
{
    FnvCpu* prev = t_qs;
    uint32_t prevc = t_qcmp;
    FnvFn prevf = t_qfn;
    t_qs = &s;
    t_qcmp = A(3);
    t_qfn = fnv_lookup(t_qcmp);                 // null for a host function: then the general path
    uint32_t base = A(0), num = A(1), width = A(2), esp = s.esp;
    if (num > 1 && width) qsort(GP(base), num, width, qs_cmp);
    s.esp = esp;
    t_qs = prev;
    t_qcmp = prevc;
    t_qfn = prevf;
    RET(0);
}
void c_getenv(FnvCpu& s) { RET(0); }
void c_system(FnvCpu& s) { logline("[crt] system(\"%s\") refused", A(0) ? gstr(A(0)) : ""); RET(-1); }
void c_perror(FnvCpu& s) { logline("[crt] perror: %s", A(0) ? gstr(A(0)) : ""); RET(0); }
void c__controlfp(FnvCpu& s)
{
    // _MCW_RC 0x300 (near 0, down 0x100, up 0x200, chop 0x300) = the x87 rounding control the lifter models
    uint32_t mask = A(1), nw = A(0);
    if (mask & 0x300) s.x87rc = (int)((nw >> 8) & 3);
    RET(0x0009001fu | ((uint32_t)s.x87rc << 8));
}
void c___set_app_type(FnvCpu& s) { RET(0); }
void c___setusermatherr(FnvCpu& s) { RET(0); }
void c___p__fmode(FnvCpu& s) { init_data(); RET(g_fmode); }
void c___p__commode(FnvCpu& s) { init_data(); RET(g_commode); }
void c___getmainargs(FnvCpu& s)   // (int* argc, char*** argv, char*** envp, int dowildcard, _startupinfo*)
{
    init_data();
    M32(A(0)) = 1;
    M32(A(1)) = g_argv;
    M32(A(2)) = g_envp;
    RET(0);
}
void c__initterm(FnvCpu& s)
{
    uint32_t esp = s.esp;
    for (uint32_t p = A(0), e = A(1); p < e; p += 4)
        if (M32(p)) fnv_guest_call(s, M32(p), nullptr, 0);
    s.esp = esp;
    RET(0);
}
void c__onexit(FnvCpu& s) { RET(A(0)); }       // the process ends through ExitProcess: exit handlers never run
void c___dllonexit(FnvCpu& s) { RET(A(0)); }
void call_exit(FnvCpu& s, uint32_t code)
{
    logline("[crt] exit(%d)", (int)code);
    uint32_t args[1] = {code};
    fnv_guest_call(s, pal_lookup_export("ExitProcess"), args, 1);
}
void c_exit(FnvCpu& s) { call_exit(s, A(0)); }
void c__exit(FnvCpu& s) { call_exit(s, A(0)); }
void c__cexit(FnvCpu& s) { RET(0); }
void c__c_exit(FnvCpu& s) { RET(0); }
void c__amsg_exit(FnvCpu& s) { logline("[crt] _amsg_exit(%u)", A(0)); call_exit(s, 255); }
void c__purecall(FnvCpu& s) { fnv_rtrap(s, M32(s.esp), "pure virtual function call (_purecall)"); }
void c_terminate(FnvCpu& s) { fnv_rtrap(s, M32(s.esp), "terminate()"); }
void c_security(FnvCpu& s) { fnv_rtrap(s, M32(s.esp), "__security_error_handler (buffer overrun check)"); }
void c__XcptFilter(FnvCpu& s) { RET(0); }      // EXCEPTION_CONTINUE_SEARCH
void c_throw(FnvCpu& s)
{
    // C++ exceptions are not supported by the runtime (no guest unwinding): report where the throw came from
    fnv_rtrap(s, M32(s.esp), "C++ throw (_CxxThrowException): exceptions are not implemented");
}
void c_eh_handler(FnvCpu& s) { RET(1); }       // ExceptionContinueSearch: nothing is ever dispatched to it
void c_type_info_dtor(FnvCpu& s) { s.esp += 4; }   // thiscall, no arguments


// x87 math reached through a register (the direct IAT calls are inlined by tools/recomp.py): on the FnvCpu's stack
#define XST(i) (s.st[s.depth - 1 - (i)])
void c__CIpow(FnvCpu& s) { double y = XST(0), x = XST(1); s.depth--; XST(0) = pow(x, y); s.esp += 4; }
void c__CIfmod(FnvCpu& s) { double y = XST(0), x = XST(1); s.depth--; XST(0) = fmod(x, y); s.esp += 4; }
void c__CIacos(FnvCpu& s) { XST(0) = acos(XST(0)); s.esp += 4; }
void c__CIasin(FnvCpu& s) { XST(0) = asin(XST(0)); s.esp += 4; }
void c_floor(FnvCpu& s) { double v; memcpy(&v, GP(s.esp + 4), 8); s.st[s.depth++] = floor(v); s.esp += 4; }
void c_ceil(FnvCpu& s) { double v; memcpy(&v, GP(s.esp + 4), 8); s.st[s.depth++] = ceil(v); s.esp += 4; }
void c_atof(FnvCpu& s) { s.st[s.depth++] = atof(gstr(A(0))); s.esp += 4; }
// byte order (WinSock, stdcall): pure functions the game uses on its own data too
void w_swap32(FnvCpu& s) { hret(s, __builtin_bswap32(A(0)), 1); }
void w_swap16(FnvCpu& s) { hret(s, __builtin_bswap16((uint16_t)A(0)), 1); }
void k_GetDriveTypeA(FnvCpu& s)    // C:\ (the game's folder, pal_fs.h) is a fixed drive; no other drive exists
{
    const char* p = A(0) ? gstr(A(0)) : "C:\\";
    hret(s, (p[0] == 'C' || p[0] == 'c') ? 3u : 1u, 1);
}

// GDI, as far as the DirectX sample font (CD3DFont: a DC, a font, a 32-bit DIB, TextOutA per glyph, then the DIB's
// alpha becomes a texture) needs it to succeed. Nothing is drawn: that debug font stays blank.
uint32_t g_gdi_next = 0x00200000u;
void g_newobj(FnvCpu& s, int nargs) { hret(s, g_gdi_next += 4, nargs); }
void g_CreateCompatibleDC(FnvCpu& s) { g_newobj(s, 1); }
void g_CreateFontA(FnvCpu& s) { g_newobj(s, 14); }
void g_SelectObject(FnvCpu& s) { hret(s, 0x001ffff0u, 2); }
void g_DeleteObject(FnvCpu& s) { hret(s, 1, 1); }
void g_DeleteDC(FnvCpu& s) { hret(s, 1, 1); }
void g_SetMapMode(FnvCpu& s) { hret(s, 1, 2); }
void g_SetTextAlign(FnvCpu& s) { hret(s, 0, 2); }
void g_SetColor(FnvCpu& s) { hret(s, 0, 2); }                  // SetTextColor / SetBkColor / SetBkMode
void g_GetDeviceCaps(FnvCpu& s) { uint32_t i = A(1); hret(s, i == 88 || i == 90 ? 96u : i == 12 ? 32u : i == 8 ? 1280u : i == 10 ? 720u : 0u, 2); }
void g_GetStockObject(FnvCpu& s) { hret(s, 0x001fff00u + 4 * (A(0) & 31), 1); }
void g_CreateDIBSection(FnvCpu& s)   // (hdc, BITMAPINFO*, usage, void** bits, section, offset)
{
    uint32_t bi = A(1);
    int32_t w = (int32_t)M32(bi + 4), h = (int32_t)M32(bi + 8);
    uint32_t bpp = M16(bi + 14);
    uint32_t stride = (((uint32_t)(w < 0 ? -w : w) * bpp + 31) / 32) * 4;
    uint32_t n = stride * (uint32_t)(h < 0 ? -h : h);
    uint32_t bits = gcalloc(1, n ? n : 4);
    if (A(3)) M32(A(3)) = bits;
    hret(s, g_gdi_next += 4, 6);
}
void g_GetTextExtentPoint32A(FnvCpu& s)   // (hdc, str, len, SIZE*): a fixed 0.6 em x 1 em cell (12 pt at 96 dpi)
{
    M32(A(3)) = 10u * A(2);
    M32(A(3) + 4) = 16u;
    hret(s, 1, 4);
}
void g_TextOutA(FnvCpu& s) { hret(s, 1, 5); }
void g_ExtTextOutA(FnvCpu& s) { hret(s, 1, 8); }
void k_MulDiv(FnvCpu& s)
{
    int32_t a = (int32_t)A(0), b = (int32_t)A(1), c = (int32_t)A(2);
    if (!c) { hret(s, 0xffffffffu, 3); return; }
    int64_t p = (int64_t)a * b, r = (p + ((p < 0) == (c < 0) ? c / 2 : -c / 2)) / c;   // rounded, as Windows does
    hret(s, (uint32_t)(int32_t)r, 3);
}

// winmm multimedia timers (TDU's sound engine runs on a periodic timeSetEvent callback): each timer is a guest thread
// of its own (a host function as its thread procedure) that calls back on time. The callback is
// void CALLBACK cb(UINT id, UINT msg, DWORD_PTR user, DWORD_PTR, DWORD_PTR).
struct MmTimer { uint32_t id, delay, cb, user, flags; std::atomic<bool> stop{false}; };
std::mutex g_tmx;
std::unordered_map<uint32_t, MmTimer*> g_timers;
uint32_t g_next_timer = 1;
void timer_thread(FnvCpu& s)
{
    MmTimer* t;
    {
        std::lock_guard<std::mutex> lk(g_tmx);
        auto it = g_timers.find(A(0));
        t = it == g_timers.end() ? nullptr : it->second;
    }
    uint32_t esp = s.esp;
    auto next = std::chrono::steady_clock::now();
    while (t && !t->stop.load())
    {
        next += std::chrono::milliseconds(t->delay ? t->delay : 1);
        std::this_thread::sleep_until(next);
        if (t->stop.load()) break;
        if (t->flags & 0x30) logline("[winmm] timer %u: event callbacks are not supported", t->id), t->stop = true;
        else { uint32_t args[5] = {t->id, 0, t->user, 0, 0}; fnv_guest_call(s, t->cb, args, 5); s.esp = esp; }
        if (!(t->flags & 1)) break;                       // TIME_ONESHOT
        if (std::chrono::steady_clock::now() > next + std::chrono::milliseconds(100)) next = std::chrono::steady_clock::now();
    }
    hret(s, 0, 1);
}
void w_timeSetEvent(FnvCpu& s)    // (delay, resolution, callback, user, flags)
{
    static const uint32_t entry = fnv_host_register("[winmm timer thread]", timer_thread);
    MmTimer* t = new MmTimer;
    t->delay = A(0); t->cb = A(2); t->user = A(3); t->flags = A(4);
    {
        std::lock_guard<std::mutex> lk(g_tmx);
        t->id = g_next_timer++;
        g_timers[t->id] = t;
    }
    logline("[winmm] timeSetEvent %u ms, callback %08x, flags %x -> %u", t->delay, t->cb, t->flags, t->id);
    uint32_t id = t->id;
    fnv_host_spawn([](void* p) { fnv_host_thread_main(entry, (uint32_t)(uintptr_t)p); }, (void*)(uintptr_t)id);
    hret(s, id, 5);
}
void w_timeKillEvent(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_tmx);
    auto it = g_timers.find(A(0));
    if (it == g_timers.end()) { hret(s, 97, 1); return; }    // MMSYSERR_INVALPARAM
    it->second->stop = true;                               // the thread ends at its next tick (the object stays)
    g_timers.erase(it);
    hret(s, 0, 1);
}
void w_timeGetDevCaps(FnvCpu& s) { M32(A(0)) = 1; M32(A(0) + 4) = 1000000; hret(s, 0, 2); }

const PalEntry kEntries[] = {
    {"timeSetEvent", w_timeSetEvent}, {"timeKillEvent", w_timeKillEvent}, {"timeGetDevCaps", w_timeGetDevCaps},
    {"CreateCompatibleDC", g_CreateCompatibleDC}, {"CreateFontA", g_CreateFontA}, {"SelectObject", g_SelectObject},
    {"DeleteObject", g_DeleteObject}, {"DeleteDC", g_DeleteDC}, {"SetMapMode", g_SetMapMode}, {"SetTextAlign", g_SetTextAlign},
    {"SetTextColor", g_SetColor}, {"SetBkColor", g_SetColor}, {"SetBkMode", g_SetColor}, {"GetDeviceCaps", g_GetDeviceCaps},
    {"GetStockObject", g_GetStockObject}, {"CreateDIBSection", g_CreateDIBSection},
    {"GetTextExtentPoint32A", g_GetTextExtentPoint32A}, {"TextOutA", g_TextOutA}, {"ExtTextOutA", g_ExtTextOutA}, {"MulDiv", k_MulDiv},
    {"_CIpow", c__CIpow}, {"_CIfmod", c__CIfmod}, {"_CIacos", c__CIacos}, {"_CIasin", c__CIasin},
    {"floor", c_floor}, {"ceil", c_ceil}, {"atof", c_atof}, {"ntohl", w_swap32}, {"htonl", w_swap32},
    {"ntohs", w_swap16}, {"GetDriveTypeA", k_GetDriveTypeA},
    {"fopen", c_fopen}, {"fclose", c_fclose}, {"fread", c_fread}, {"fwrite", c_fwrite}, {"fseek", c_fseek},
    {"ftell", c_ftell}, {"rewind", c_rewind}, {"fflush", c_fflush}, {"fgetc", c_fgetc}, {"fputs", c_fputs},
    {"fprintf", c_fprintf}, {"printf", c_printf}, {"fscanf", c_fscanf}, {"sprintf", c_sprintf},
    {"vsprintf", c_vsprintf}, {"_snprintf", c__snprintf}, {"_vsnprintf", c__vsnprintf}, {"swprintf", c_swprintf},
    {"sscanf", c_sscanf}, {"swscanf", c_swscanf}, {"_open", c__open}, {"_close", c__close}, {"_read", c__read},
    {"_lseek", c__lseek}, {"_filelength", c__filelength}, {"_fstat", c__fstat}, {"_fstat64", c__fstat64},
    {"_findfirst", c__findfirst}, {"_findnext", c__findnext}, {"_findclose", c__findclose}, {"_chdir", c__chdir},
    {"_rmdir", c__rmdir}, {"remove", c_remove}, {"_chmod", c__chmod}, {"_splitpath", c__splitpath},
    {"malloc", c_malloc}, {"calloc", c_calloc}, {"realloc", c_realloc}, {"free", c_free},
    {"_aligned_malloc", c__aligned_malloc}, {"_aligned_free", c__aligned_free}, {"memset", c_memset},
    {"memmove", c_memmove}, {"strchr", c_strchr}, {"strrchr", c_strrchr}, {"strstr", c_strstr},
    {"strcspn", c_strcspn}, {"strncat", c_strncat}, {"strncpy", c_strncpy}, {"strncmp", c_strncmp},
    {"_stricmp", c__stricmp}, {"_strcmpi", c__stricmp}, {"_strnicmp", c__strnicmp}, {"_strlwr", c__strlwr},
    {"_strupr", c__strupr}, {"strtok", c_strtok}, {"strtoul", c_strtoul}, {"atoi", c_atoi}, {"atol", c_atol},
    {"_atoi64", c__atoi64}, {"_itoa", c__itoa}, {"_gcvt", c__gcvt}, {"tolower", c_tolower}, {"toupper", c_toupper},
    {"isdigit", c_isdigit}, {"isspace", c_isspace}, {"isgraph", c_isgraph}, {"islower", c_islower},
    {"_ismbblead", c__ismbblead}, {"wcslen", c_wcslen}, {"wcscpy", c_wcscpy}, {"wcsncpy", c_wcsncpy},
    {"wcschr", c_wcschr}, {"wcstombs", c_wcstombs}, {"time", c_time}, {"clock", c_clock},
    {"localtime", c_localtime}, {"_ftime", c__ftime}, {"_strtime", c__strtime}, {"srand", c_srand},
    {"rand", c_rand}, {"qsort", c_qsort}, {"getenv", c_getenv}, {"system", c_system}, {"perror", c_perror},
    {"_controlfp", c__controlfp}, {"__set_app_type", c___set_app_type}, {"__setusermatherr", c___setusermatherr},
    {"__p__fmode", c___p__fmode}, {"__p__commode", c___p__commode}, {"__getmainargs", c___getmainargs},
    {"_initterm", c__initterm}, {"_onexit", c__onexit}, {"__dllonexit", c___dllonexit}, {"exit", c_exit},
    {"_exit", c__exit}, {"_cexit", c__cexit}, {"_c_exit", c__c_exit}, {"_amsg_exit", c__amsg_exit},
    {"_purecall", c__purecall}, {"?terminate@@YAXXZ", c_terminate}, {"__security_error_handler", c_security},
    {"_XcptFilter", c__XcptFilter}, {"_CxxThrowException", c_throw}, {"__CxxFrameHandler", c_eh_handler},
    {"_except_handler3", c_eh_handler}, {"??1type_info@@UAE@XZ", c_type_info_dtor},
    {nullptr, nullptr}};
} // namespace

const PalEntry* pal_crt_entries() { return kEntries; }

// Data imports (the IAT slot holds the variable's address, not a function): 0 for any other name
uint32_t pal_crt_data(const char* name)
{
    init_data();
    if (!strcmp(name, "_iob")) return g_iob;
    if (!strcmp(name, "_acmdln")) return g_acmdln;
    if (!strcmp(name, "_adjust_fdiv")) return g_adjust_fdiv;
    return 0;
}
