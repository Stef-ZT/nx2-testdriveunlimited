# Third-party components

These are linked into `tdu.nro` when you build it. This repository holds none of their code except TLSF and the
vkd3d patch; the build downloads them (see `Dockerfile`).

| Component | Used for | License |
|---|---|---|
| libnx | Switch system library | ISC: [licenses/libnx-ISC.txt](licenses/libnx-ISC.txt) |
| libounce | Switch 2 runtime | ISC: [licenses/libounce-ISC.txt](licenses/libounce-ISC.txt) |
| mimalloc | memory allocator inside libounce | MIT: [licenses/mimalloc-MIT.txt](licenses/mimalloc-MIT.txt) |
| OunceVK | Vulkan driver for Switch 2 homebrew | MIT (Mesa) and zlib: [licenses/ouncevk-mesa-license.rst](licenses/ouncevk-mesa-license.rst), [licenses/ouncevk-zlib-license.txt](licenses/ouncevk-zlib-license.txt) |
| vkd3d 1.19 (vkd3d-shader) | Direct3D 9 shaders to SPIR-V; patched with `third_party/vkd3d-1.19-tdu.patch` | LGPL-2.1 or later: [licenses/vkd3d-COPYING.txt](licenses/vkd3d-COPYING.txt), source: <https://dl.winehq.org/vkd3d/source/> |
| SPIRV-Headers | headers for vkd3d (build only) | MIT-style (Khronos): <https://github.com/KhronosGroup/SPIRV-Headers> |
| TLSF | guest memory allocator (`third_party/tlsf`) | BSD: see `third_party/tlsf/tlsf.c` |
| FFmpeg (libavcodec, libavutil, libswresample) | the game's WMV/WMA videos | LGPL-2.1 or later: <https://ffmpeg.org/legal.html> |
| dav1d | used by devkitPro's FFmpeg build | BSD-2-Clause: <https://code.videolan.org/videolan/dav1d> |
| mpg123 | MP3 music | LGPL-2.1: <https://mpg123.org> |
| libvorbis, libogg | Ogg sound | BSD-3-Clause: <https://xiph.org/licenses/bsd/> |
| zlib | compression | zlib: [licenses/zlib-LICENSE.txt](licenses/zlib-LICENSE.txt) |

Not included: the game's data files. For the NRO to work, you are responsible for providing the proper
`TestDriveUnlimited.exe` and the game's files on your SD card; they are read at run time.
