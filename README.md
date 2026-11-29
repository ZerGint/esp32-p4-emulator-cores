# ESP32-P4 emulator cores

Source code of the emulator applications for the Waveshare ESP32-P4 4.3" board (ESP32-P4 with an ESP32-C6 for Wi-Fi and
Bluetooth). Each directory holds exactly what its released binary is built from, with the licence of that code.

| Directory | System | Core | Form | Licence |
|---|---|---|---|---|
| `gba/` | Game Boy Advance | gpSP with an RV32 JIT | OTA application `gba_ota.bin` | GPL-3.0-or-later |
| `gbc/` | Game Boy / Color | gnuboy | OTA application `gbc_ota.bin` | GPL-3.0-or-later |
| `nes/` | NES / Famicom | Nofrendo | PAPP module `nes.papp` | LGPL-2.0 |
| `md-noncommercial/` | Mega Drive / Genesis | PicoDrive | OTA application `md_ota3.bin` | **non-commercial only** |
| `snes-noncommercial/` | Super Nintendo | Snes9x | OTA application `snes_ota.bin` | **non-commercial only** |

`common/` holds headers shared by the applications, `papp/` the interface of PAPP modules, `patches/` a change of ESP-IDF
that every application needs, `tools/` the build scripts.

No games, no console BIOS and no artwork are included. Use only games you are legally entitled to use.

This project is not affiliated with, endorsed or sponsored by Nintendo, Sega or any other rights holder. Product names are
used only to say which systems the software is compatible with.

## What you need

- **ESP-IDF v6.0.2** (commit `7101770dc6db2667b3c477cc31365dd1acd6db4e`) with the patch from `patches/` applied.
- The RISC-V toolchain that comes with it (`riscv32-esp-elf`, esp-15.2.0).
- Windows PowerShell for the scripts (the projects themselves are ordinary ESP-IDF projects).

The Espressif components are downloaded by the ESP-IDF component manager; their versions are pinned by the
`dependencies.lock` of each application.

## Build

Apply the patch once:

```powershell
git -C $env:IDF_PATH apply <this repository>/patches/idf-6.0.2-fb-switch.patch
```

In a PowerShell where ESP-IDF is activated (`export.ps1`):

```powershell
.\tools\build_app.ps1 -App gba      # gba, gbc, md or snes
.\tools\build_nes_papp.ps1          # the NES module
```

The results are in `build/`. `sdkconfig.release` of each application is the configuration the released binary was built with.

## Install

The applications are written to their own OTA partitions of a 32 MB flash; they are started by the Game OS launcher of this
board (not part of this repository), which passes the chosen game in NVS.

| Application | Partition | Offset | Size |
|---|---|---|---|
| `snes_ota.bin` | `snes` | `0x1800000` | 2 MB |
| `md_ota3.bin` | `md` | `0x1A00000` | 2 MB |
| `gba_ota.bin` | `gba` | `0x1C00000` | 2 MB |
| `gbc_ota.bin` | `gbc` | `0x1E00000` | 2 MB |

```powershell
esptool --chip esp32p4 -p COMx write-flash 0x1C00000 build\gba\build\gba_ota.bin
```

Do not use `idf.py flash` or the flash command printed at the end of a build: it writes a bootloader, a partition table and the
application to the first OTA partition, which on this board holds another firmware.

`nes.papp` is copied to the SD card: `/emulator/apps/nes.papp`.
