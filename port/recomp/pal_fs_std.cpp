// pal_fs backend over stdio and std::filesystem See pal_fs.h.
#include "pal_fs.h"
#include "fnv_recomp_host.h"

#include <ctype.h>
#include <stdio.h>
#include <sys/stat.h>
#include <errno.h>

#include <stdlib.h>

#include <string.h>
#include <strings.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <algorithm>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#define fseeko _fseeki64
#define ftello _ftelli64
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {
// Linux: the game spells paths in any case ("FrontEnd\\WR.ds"), the file system is case-sensitive. A path that
// does not exist as spelled is matched component by component, ignoring case (directory listings cached; the cache
// forgets a directory whenever this layer changes anything). Windows and the Switch's SD card need none of this.
std::string exact(const std::string& s);
#ifndef _WIN32
extern thread_local bool t_missing;
#endif
std::string g_vroot;      // host folder shown to the game as C:\TDU

// TDU's radio: Euro/Bnk/Sound/Radio/<station>.station lists a station's songs (UTF-16: "name", the count, then per
// song "file.mp3" "title" "artist"); the files are Euro/Radio/<station>/<file>. When that folder holds MP3s, the list
// is made from them instead ("Title - Artist.mp3" as the game names its own; else the name is the title), so songs
// are added by copying files. The game (0x7c7540) takes 63 characters per name and
// reads the list into a ~2 KB buffer: a longer list overflows it and crashes at start (2026-12-19, 19 short names). Written to
// <game>/_radio/ once per run; the game's own list stays untouched.
std::string radio_station(const std::string& path)
{
    static std::mutex mx;
    static std::map<std::string, std::string> made;
    std::lock_guard<std::mutex> lk(mx);
    auto it = made.find(path);
    if (it != made.end()) return it->second;
    std::string& out = made[path] = path;
    size_t slash = path.find_last_of('/');
    std::string station = path.substr(slash + 1, path.size() - slash - 1 - 8);   // without ".station"
#ifndef _WIN32
    bool missing = t_missing;                   // exact() sets it for the song folder: keep the station file's answer
#endif
    std::string dir = exact(g_vroot + "/Euro/Radio/" + station);
#ifndef _WIN32
    t_missing = missing;
#endif
    std::vector<std::string> songs;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec))
    {
        std::string n = e.path().filename().string();
        if (n.size() > 4 && !strcasecmp(n.c_str() + n.size() - 4, ".mp3")) songs.push_back(n);
    }
    // the list must stay under ~2 KB (UTF-16, 2 bytes a character): with more songs than fit, each start takes a
    // different random set (all of them over time)
    std::string skipped;
    std::vector<std::string> ok;
    for (const std::string& f : songs)        // the game turns names into 8-bit text (wcstombs): plain ASCII only
        if (f.size() <= 63 && std::all_of(f.begin(), f.end(), [](char c) { return (unsigned char)c < 0x80; })) ok.push_back(f);
        else skipped += " " + f;
    songs.swap(ok);
    size_t total = songs.size();
    if (songs.empty()) return out;
    auto line_of = [&](const std::string& f) {
        std::string stem = f.substr(0, f.size() - 4), title = stem, artist;
        size_t d = stem.find(" - ");
        if (d != std::string::npos) { title = stem.substr(0, d); artist = stem.substr(d + 3); }
        // the game's list reader (0x7c7480) is not used to empty "" fields
        if (title.empty()) title = station;
        if (artist.empty()) artist = station;
        return "\"" + f + "\"\t\"" + title.substr(0, 63) + "\"\t\"" + artist.substr(0, 63) + "\"\r\n";
    };
    std::mt19937 rng((uint32_t)std::chrono::steady_clock::now().time_since_epoch().count() ^ (uint32_t)std::hash<std::string>()(station));
    std::shuffle(songs.begin(), songs.end(), rng);
    const size_t budget = 2000 / 2 - 1;       // characters (bytes / 2, minus the byte-order mark), a margin below 2 KB
    size_t used = station.size() + 4 + 4;     // "name"\r\n and the count line
    std::vector<std::string> picked;
    for (const std::string& f : songs)
    {
        size_t len = line_of(f).size();
        if (used + len > budget) continue;    // a shorter name later may still fit
        used += len;
        picked.push_back(f);
    }
    songs.swap(picked);
    std::sort(songs.begin(), songs.end());
    std::u16string t;
    auto put = [&](const std::string& u8) {          // UTF-8 file names -> UTF-16 (BMP)
        for (size_t i = 0; i < u8.size();)
        {
            unsigned char c = u8[i];
            int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            uint32_t cp = n == 1 ? c : c & (0x3F >> (n - 1));
            for (int k = 1; k < n && i + k < u8.size(); ++k) cp = cp << 6 | (u8[i + k] & 0x3F);
            t += cp < 0x10000 ? (char16_t)cp : u'?';
            i += n;
        }
    };
    put("\"" + station + "\"\r\n");
    int n = 0;
    std::string body;
    for (const std::string& f : songs) { body += line_of(f); ++n; }
    put(std::to_string(n) + "\r\n" + body);
    fs::create_directories(g_vroot + "/_radio", ec);
    std::string gen = g_vroot + "/_radio/" + station + ".station";
    if (FILE* f = fopen(gen.c_str(), "wb"))
    {
        fwrite("\xff\xfe", 1, 2, f);
        for (char16_t c : t) { unsigned char b2[2] = {(unsigned char)(c & 0xff), (unsigned char)(c >> 8)}; fwrite(b2, 1, 2, f); }
        fclose(f);
        out = gen;
        fnv_host_log(("[radio] " + station + ": " + std::to_string(n) + " of " + std::to_string(total) + " songs from " + dir +
                      (skipped.empty() ? "" : "; skipped (names over 63 characters or not plain ASCII):" + skipped) + "\n").c_str());
    }
    return out;
}

std::string norm(const char* p)
{
    std::string s(p ? p : "");
#ifndef _WIN32
    for (char& c : s)
        if (c == '\\') c = '/';
    if (!g_vroot.empty() && s.size() >= 2 && s[1] == ':' && isalpha((unsigned char)s[0]) && (s.size() == 2 || s[2] == '/'))
    {
        std::string rest = s.substr(2);
        if (rest.size() >= 4 && !strncasecmp(rest.c_str(), "/tdu", 4) && (rest.size() == 4 || rest[4] == '/'))
            s = g_vroot + rest.substr(4);
        else
            s = g_vroot + "/_c" + rest;
    }
    // the game keeps its key in "My Documents"\Test Drive Unlimited\CDKey.txt: keep it next to the exe instead
    static const char kKey[] = "/test drive unlimited/cdkey.txt";
    if (!g_vroot.empty() && s.size() >= sizeof kKey - 1 && !strcasecmp(s.c_str() + s.size() - (sizeof kKey - 1), kKey))
        s = g_vroot + "/CDKey.txt";
    s = exact(s);
    if (!g_vroot.empty() && s.size() > 8 && !strcasecmp(s.c_str() + s.size() - 8, ".station")) s = radio_station(s);
#endif
    return s;
}
} // namespace

static std::atomic<uint64_t> g_changes;
#ifndef _WIN32
#include <dirent.h>
#include <map>
#include <mutex>
namespace {
std::mutex g_ci_mx;
struct DirList { bool ok; std::vector<std::string> names; };
std::map<std::string, DirList> g_ci_dirs;
uint64_t g_ci_seen = ~0ull;
thread_local bool t_missing = false;     // the last exact() found the path missing from a cached directory listing
// The path as the file system spells it, matched component by component through cached directory listings, ignoring
// case. A component missing from a listing that could be read means the file does not exist: t_missing is set and the
// callers answer without touching the SD card (2026-11-27: the game probes loose Data\ files for every model and
// texture it loads; each failed stat/fopen on the console's SD card costs milliseconds on the game's threads, and the
// old code made three of them per probe). The cache forgets everything whenever this layer changes the file system.
std::string exact(const std::string& s)
{
    t_missing = false;
    if (s.empty()) return s;
    std::lock_guard<std::mutex> lk(g_ci_mx);
    if (g_ci_seen != g_changes.load()) { g_ci_dirs.clear(); g_ci_seen = g_changes.load(); }
    std::string out;
    size_t i = 0;
    size_t colon = s.find(":/");
    if (colon != std::string::npos && s.find('/') == colon + 1) { out = s.substr(0, colon + 2); i = colon + 2; }   // sdmc:/
    else if (s[0] == '/') { out = "/"; i = 1; }
    while (i <= s.size())
    {
        size_t j = s.find('/', i);
        if (j == std::string::npos) j = s.size();
        std::string part = s.substr(i, j - i), dir = out.empty() ? "." : out;
        if (dir.size() > 1 && dir.back() == '/' && dir[dir.size() - 2] != ':') dir.pop_back();
        if (!part.empty() && part != "." && part != "..")
        {
            auto it = g_ci_dirs.find(dir);
            if (it == g_ci_dirs.end())
            {
                DirList l{false, {}};
                if (DIR* d = opendir(dir.c_str()))
                {
                    l.ok = true;
                    while (dirent* e = readdir(d)) l.names.push_back(e->d_name);
                    closedir(d);
                }
                it = g_ci_dirs.emplace(dir, std::move(l)).first;
            }
            bool found = false;
            for (const std::string& n : it->second.names)
                if (!strcasecmp(n.c_str(), part.c_str())) { part = n; found = true; break; }
            if (!found && it->second.ok)
            {
                t_missing = true;                    // the folders as found, the rest as spelled (a file about to be made)
                if (!out.empty() && out.back() != '/') out += '/';
                return out + s.substr(i);
            }
        }
        if (!out.empty() && out.back() != '/') out += '/';
        out += part;
        i = j + 1;
    }
    return out;
}
} // namespace
#endif
uint64_t pal_fs_change_count() { return g_changes.load(); }
PalFile* pal_fs_open(const char* path, const char* mode)
{
    const bool writes = strpbrk(mode, "wa+") != nullptr;
    if (writes) ++g_changes;
    std::string p = norm(path);
#ifndef _WIN32
    if (!writes && t_missing) { errno = ENOENT; return nullptr; }
#endif
    FILE* f = fopen(p.c_str(), mode);
#ifdef __SWITCH__
    // newlib's default FILE buffer is 1 KB: every small read of the game would be one SD card access
    if (f) setvbuf(f, nullptr, _IOFBF, 64u << 10);
#endif
    return (PalFile*)f;
}
size_t pal_fs_read(void* buf, size_t n, PalFile* f) { return fread(buf, 1, n, (FILE*)f); }
size_t pal_fs_write(const void* buf, size_t n, PalFile* f) { ++g_changes; return fwrite(buf, 1, n, (FILE*)f); }
int pal_fs_seek(PalFile* f, int64_t off, int whence) { return fseeko((FILE*)f, off, whence); }
int64_t pal_fs_tell(PalFile* f) { return ftello((FILE*)f); }
void pal_fs_flush(PalFile* f) { fflush((FILE*)f); }
void pal_fs_close(PalFile* f) { fclose((FILE*)f); }
bool pal_fs_stat(const char* path, PalStat* st)
{
#ifdef _WIN32
    struct _stat64 s;
    if (_stat64(norm(path).c_str(), &s)) return false;
#else
    struct stat s;
    std::string p = norm(path);
    if (t_missing) return false;
    if (stat(p.c_str(), &s)) return false;
#endif
    st->dir = (s.st_mode & S_IFMT) == S_IFDIR;
    st->size = (uint64_t)s.st_size;
    st->mtime = (int64_t)s.st_mtime;
    return true;
}
bool pal_fs_list(const char* dir, std::vector<std::string>& names)
{
    static const bool log = getenv("FNV_FS_LOG") != nullptr;   // timing of directory scans
    static const auto t0 = std::chrono::steady_clock::now();
    if (log)
        fprintf(stderr, "[fs] %.2f list %s%c", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), dir, 10);
    std::error_code ec;
    for (auto& e : fs::directory_iterator(fs::path(norm(dir)), ec)) names.push_back(e.path().filename().string());
    return !ec;
}
bool pal_fs_mkdir(const char* path)
{
#ifdef _WIN32
    return _mkdir(norm(path).c_str()) == 0;
#else
    ++g_changes;
    return mkdir(norm(path).c_str(), 0777) == 0;
#endif
}
bool pal_fs_remove(const char* path) { ++g_changes; return remove(norm(path).c_str()) == 0; }
bool pal_fs_rename(const char* from, const char* to) { ++g_changes; return rename(norm(from).c_str(), norm(to).c_str()) == 0; }
// a plain read/write loop: std::filesystem::copy_file sizes the copy from fstat, which newlib's devoptabs (the Switch)
// do not promise
bool pal_fs_copy(const char* from, const char* to, bool fail_if_exists)
{
    const std::string src = norm(from), dst = norm(to);
    struct stat st;
    if (fail_if_exists && !stat(dst.c_str(), &st)) return false;
    FILE* in = fopen(src.c_str(), "rb");
    if (!in) return false;
    FILE* out = fopen(dst.c_str(), "wb");
    if (!out) { fclose(in); return false; }
    ++g_changes;
    static char buf[1 << 16];
    static std::mutex mx;
    std::lock_guard<std::mutex> lk(mx);
    bool ok = true;
    for (size_t n; (n = fread(buf, 1, sizeof buf, in)) > 0;)
        if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
    if (ferror(in)) ok = false;
    fclose(in);
    if (fclose(out)) ok = false;
    return ok;
}
std::string pal_fs_resolve(const char* path) { return norm(path); }
void pal_fs_chdir(const char* path)
{
    std::error_code ec;
    ++g_changes;                                   // "." means another folder now
    fs::current_path(fs::path(norm(path)), ec);
}
std::string pal_fs_cwd()
{
    std::error_code ec;
    return pal_fs_virtual(fs::current_path(ec).string());
}
void pal_fs_set_vroot(const char* host_dir)
{
    g_vroot = host_dir;
    while (g_vroot.size() > 1 && g_vroot.back() == '/') g_vroot.pop_back();
}
std::string pal_fs_virtual(const std::string& host)
{
    if (g_vroot.empty() || host.compare(0, g_vroot.size(), g_vroot) || (host.size() > g_vroot.size() && host[g_vroot.size()] != '/'))
        return host;
    std::string v = "C:\\TDU" + host.substr(g_vroot.size());
    for (char& c : v)
        if (c == '/') c = '\\';
    return v;
}
