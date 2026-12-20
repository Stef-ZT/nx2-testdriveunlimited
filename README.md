# Test Drive Unlimited for Switch 2

<img src="port/switch2/tdu/res/icon.jpg" width="128" alt="icon">

Test Drive Unlimited (Eden Games, 2007, PC) running on the Nintendo Switch 2 as homebrew: the whole island of
Oahu, 1080p, controller and touch support, sound, music, radio and videos. Offline only.

The game's Windows program is translated to native Switch code (static recompilation). A platform layer stands in
for Windows, Direct3D 9 (drawn with Vulkan), DirectSound and DirectInput.

**Status:** 0.2.0 (beta). Tested on a Switch 2 in long play sessions: free roam, races, challenges, shops, houses, the
map, radio, saving, and *Quit*. Docked at 1080p it runs at 60 fps in quieter parts of the island, indoors and in menus,
and at about 45-55 fps in the busiest parts of the island. Online play is not included.

You need your own copy of the game. This project contains none of the game's data files. For the NRO to work, you are
responsible for providing the proper `TestDriveUnlimited.exe`, the game's files and your CD key from your own
installation.

## Setup

### What you need

- A Switch 2 that can run homebrew (hbmenu through kaiHEN).
- About 8 GB free on the SD card.
- The PC game, installed and updated to version 1.66A, with this `TestDriveUnlimited.exe`:

  | Version | Size | sha256 |
  | --- | --- | --- |
  | 1.66A | 12,263,424 bytes | `1408778de813902587ad83438bce52a606f8895c5d74478762ad1c9cf92d5a96` |

  This is the exe the released NRO was built from and tested with. The app compares your exe's size with it at start
  and says so on screen if it differs. Other exes have not been tested yet; to try one, build your own NRO from it
  (see [Building from source](#building-from-source)): that NRO then expects your exe.
- `tdu.nro` from a [release](../../releases).

### Install

1. On the SD card, make the folder `switch/tdu/`.
2. Copy everything from your installed game folder (the one with `TestDriveUnlimited.exe`) into it, and put
   `tdu.nro` next to it.
3. Put your CD key (`XXXX-XXXX-XXXX-XXXX`) into a text file `switch/tdu/CDKey.txt`.
4. You should end up with:

   ```
   sdmc:/switch/tdu/tdu.nro
   sdmc:/switch/tdu/TestDriveUnlimited.exe
   sdmc:/switch/tdu/CDKey.txt
   sdmc:/switch/tdu/Euro/
   ... (the rest of the game's files)
   ```

If the exe is missing or a different version, the app says so on screen at start.

### Run

Start hbmenu through kaiHEN with title takeover (hold R while starting a game), then pick **Test Drive Unlimited**.
The first start compiles shaders while you play; later starts reuse them.
*Quit* in the game's main menu ends the app.

| Input | Menus | Driving |
| --- | --- | --- |
| Left stick | | steer |
| D-pad | move | |
| A | confirm | |
| B | back | handbrake |
| X / Y | the game's option buttons | look back / change camera |
| ZR / ZL | the game's option buttons; on the map: zoom in / out | accelerate / brake |
| R / L | next / previous tab (map categories, ...) | shift up / down |
| Right stick | | look around |
| − | | map |
| + | | pause menu |
| L3 / R3 | | horn / lights |
| L3 + R3 | on-screen keyboard (profile name, plate text) | |
| Touch screen | mouse (tap = click) | |

To enter text, highlight the field, press L3 + R3 and type; the text is confirmed for you.

### Settings

`sdmc:/switch/tdu/tdu_settings.ini` is created at the first start:

- `resolution=1080` (default), `720` (much less GPU work), or `auto` (720 handheld, 1080 docked, decided at start).
  If you play handheld too, `auto` is the best choice.
- `draw_distance=120` (default, recommended): how far away objects stay detailed and visible, in percent of the PC
  game (100 to 400). Higher values cost frame rate (150 is still fine, 200 is clearly slower).
- `stats=1` writes frame-rate and GPU reports to `tdu.log` every 600 frames and a performance sample file `prof.bin`
  (off by default; for troubleshooting)

A settings file from an older version gets the new lines added with their defaults.

The game's own options work as on the PC. To update, replace only `tdu.nro`; your profiles and saves stay.

### Radio

The game has exactly 4 stations: the folders `Euro/Radio/Radio Bot`, `Radio Classik`, `Radio Djey` and
`Sweet Radio`. Their names must stay as they are; a fifth folder is ignored. To add your own music, put MP3 files
into these folders: plain ASCII file names, at most 63 characters; `Title - Artist.mp3` shows title and artist.
The game reads at most about 2 KB of song names per station: with short file names that is around 20 songs per
start. With more songs, a different selection is picked at each start.

### Files the app writes

In `sdmc:/switch/tdu/`: `tdu.log` (log of the last run), `tdu_settings.ini`, `vk_pipelines.bin` and `mesa_cache/`
(shader caches), `_docs/` (profiles and saves), `_radio/` (generated station lists), and with `stats=1` `prof.bin`.

If you have questions or find a bug, please open an issue.

## Building from source

Needs Docker. Put `TestDriveUnlimited.exe` into `exe/` and run `./build.sh` (Linux, macOS, WSL) or double-click
`build.bat` (Windows, Docker Desktop). The result is `output/tdu.nro`. The build uses only public tools
(`Dockerfile`): devkitPro's devkitA64, the ounce devkit for the Switch 2 (libounce, OunceVK) and vkd3d.

How it works: `tools/mwr/discover.py` finds the program's functions, `tools/recomp.py` translates them to C++,
`port/` holds the platform layer and the Vulkan renderer, and `port/switch2/tdu/` the Switch side.

## Credits

- Made by Stef-ZT with [Claude Code](https://claude.com/claude-code) (Anthropic).
- [ounce-devkit](https://pkg.ouncebrew.org): kaiHEN, libounce and OunceVK, on top of devkitPro and libnx.
- [vkd3d](https://gitlab.winehq.org/wine/vkd3d) for Direct3D shaders (patched in `third_party/vkd3d-1.19-tdu.patch`),
  [TLSF](https://github.com/mattconte/tlsf) for memory, and FFmpeg, libvorbis and mpg123 for videos, music and
  sound. Full list in [THIRD_PARTY.md](THIRD_PARTY.md).
- Thanks to SgtMetz's [fnv-web-recomp](https://github.com/SgtMetz/fnv-web-recomp) and Bugel's [fnvOunce](https://github.com/Bugel/fnvOunce).

Test Drive Unlimited belongs to Eden Games, Atari and their successors. Test Drive is a trademark of its owner.
This project is not affiliated with or endorsed by them.

## License

[GPL-3.0](LICENSE) (see also [NOTICE](NOTICE)), for this project's own code only. It grants nothing in the game, its
program or its files, or in anything generated from them.
