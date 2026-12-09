// File access under the PAL (pal_kernel.cpp: CreateFileA, FindFirstFileA, INI files...). Two backends:
//   pal_fs_std.cpp  stdio + std::filesystem
// Paths are as the game spells them (Windows separators allowed); backends normalise them.
#pragma once
#include <stdint.h>
#include <stddef.h>

#include <string>
#include <vector>

struct PalFile;
struct PalStat { bool dir; uint64_t size; int64_t mtime; };   // mtime: seconds since 1970

PalFile* pal_fs_open(const char* path, const char* mode);      // fopen modes: rb, r+b, w+b
size_t pal_fs_read(void* buf, size_t n, PalFile* f);
size_t pal_fs_write(const void* buf, size_t n, PalFile* f);
int pal_fs_seek(PalFile* f, int64_t off, int whence);          // 0 on success
int64_t pal_fs_tell(PalFile* f);
void pal_fs_flush(PalFile* f);
void pal_fs_close(PalFile* f);
bool pal_fs_stat(const char* path, PalStat* st);
bool pal_fs_list(const char* dir, std::vector<std::string>& names);   // entry names, no . / ..
bool pal_fs_mkdir(const char* path);
bool pal_fs_remove(const char* path);
bool pal_fs_rename(const char* from, const char* to);
bool pal_fs_copy(const char* from, const char* to, bool fail_if_exists);
std::string pal_fs_cwd();
void pal_fs_chdir(const char* path);
std::string pal_fs_resolve(const char* path);
// changes through this layer so far (writes, opens for writing, removes, renames, new folders): a cache of file
// contents (INI files, pal_kernel.cpp) is current while the count has not moved, without asking the file system
uint64_t pal_fs_change_count();   // the backend's own spelling
// TDU expects Windows paths with a drive letter (it splits its own path at ':'): the game folder is shown to it as
// C:\TDU. Paths under C:\TDU map to host_dir; any other C:\ path to host_dir/_c/... (pal_fs_std.cpp norm()).
void pal_fs_set_vroot(const char* host_dir);
std::string pal_fs_virtual(const std::string& host_path);   // host path -> C:\TDU\..., unchanged if outside
