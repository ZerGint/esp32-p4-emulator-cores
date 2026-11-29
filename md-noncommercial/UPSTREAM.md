# PicoDrive provenance and local port notes

- Upstream: https://github.com/notaz/picodrive
- Pinned revision: 26ecb2b6358fefba24e3d68b9eb2efba7f10d5ee
- Upstream license: MAME license; see vendor/picodrive/COPYING.
- CPU implementations: upstream FAME/C (cpu/fame/famec.c) and CZ80 (cpu/cz80/cz80.c).
- VDP, Mega Drive memory, YM2612, PSG, frame/audio scheduler and FM resampler are selected from upstream PicoDrive C sources in vendor/picodrive/pico.
- No Gwenesis, SDL, Linux frontend, ARM assembly, Cyclone or DrZ80 is used.

## Local changes

pico/pico.c and pico/cart.c contain compile-time guards around Sega CD and SVP startup/frame paths because MD OTA 3 intentionally builds Mega Drive cartridge support only. The normal Mega Drive paths remain upstream code. Platform hooks, ROM/NVS loading, RGB conversion and audio submission live under main/.

cpu/fame/famec.c uses computed-goto dispatch (FAMEC_NO_GOTOS is commented out): PC and the flags stay in locals instead of the context structure. pico/32x/32x.c marks the unused 32X state (sh2s) EXT_RAM_BSS_ATTR, and main/md3_memory.lf moves other unused static buffers (alternative renderer, Sega CD, CD MP3, YM2413) to PSRAM and runs the hot Z80, YM2612, drawing, memory/VDP and sound code from internal RAM. Emulation behaviour is unchanged.

Hardware driver files in main/ were copied from the existing md_ota2 board implementation; they are kept inside this independent project. The application uses the existing md OTA partition and Game OS game_launch NVS request format; it does not modify the partition table or other projects.
