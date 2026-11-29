# Licensing

**There is no single licence for this repository.** Each directory is distributed under its own licence; read it before you
use or redistribute anything. Copyright notices and licence headers in the files are authoritative and must be kept.

| Directory | Licence of the application as a whole | Licence text | Third-party code and origin |
|---|---|---|---|
| `gba/` | GPL-3.0-or-later | `gba/LICENSE` | gpSP (Exophase and contributors, GPL-2.0-or-later); RV32 JIT by Midworld Kim, https://github.com/midworld/gpsp ; front end of the application (`main/gpsp_*`) from https://github.com/midworld/gpsp-esp32 (GPL-3.0-or-later); open GBA BIOS replacement (Normmatt and the VBA-M team, via ReGBA, GPL-2.0), sources in `gba/components/gpsp/core/bios/source` |
| `gbc/` | GPL-3.0-or-later | `gbc/LICENSE` | gnuboy (Laguna, Gilgamesh and contributors, GPL-2.0-or-later, see `gbc/components/retro_gnuboy/NOTICE.md`), https://github.com/rofl0r/gnuboy , taken from RetroESP32-P4 commit `339f17ff`, https://github.com/giltal/RetroESP32-P4 ; `inflate.c` is public domain; the `main/odroid_*.h` interface headers come from RetroESP32-P4 (MIT according to its README) |
| `nes/` | LGPL-2.0 | `nes/LICENSE` | Nofrendo (c) 1998-2000 Matthew Conte, with the fixes of Espressif's esp32-nesemu, taken from https://github.com/tangstoney/esp32p4-nesemu commit `7baf1171` |
| `md-noncommercial/` | PicoDrive licence: **may not be sold or used in a commercial product or activity** | `md-noncommercial/LICENSE` | PicoDrive (notaz and others), https://github.com/notaz/picodrive commit `26ecb2b6`; FAME/C and CZ80 CPU cores; dr_mp3 (David Reid); zlib |
| `snes-noncommercial/` | Snes9x licence: **non-commercial use only** | `snes-noncommercial/LICENSE` | Snes9x (copyright holders listed in the licence), from the ndssfc port as carried by RetroESP32-P4 commit `339f17ff`; `main/retro_snes_run.c` and `main/odroid_*.h` are adapted from the same project (MIT according to its README) |
| `common/`, `papp/`, `tools/` | MIT | `LICENSES/MIT.txt` | written for this project, (c) ZerGint; the PAPP idea and format follow RetroESP32-P4 |
| `patches/` | Apache-2.0 | `LICENSES/Apache-2.0.txt` | a change to ESP-IDF |
| fonts in `*/main/*_ui_font_data.h` | SIL Open Font License 1.1 | `LICENSES/OFL-1.1.txt` | Noto Sans, (c) The Noto Project Authors |

## The two non-commercial directories

`md-noncommercial/` and `snes-noncommercial/` **must not be sold, bundled with a commercial product or used to promote one**.
If you reuse this repository in anything commercial, leave these two directories and their binaries out.

## Why `gbc/` is under version 3 of the GPL

gnuboy may be redistributed under version 2 of the GPL or any later version. The application is linked with ESP-IDF
(Apache-2.0), which is compatible with version 3 but not with version 2 alone, so it is distributed under version 3 or later.

## Files written for this project inside the application directories

The board layer of each application (display, touch, audio, SD card, gamepads, menus in `*/main/`) is distributed here as
part of that application, under the licence of its directory.
