set(SNES9X_SRCS
    spc700.c memmap.c apu.c globals.c c4emu.c cpuops.c dsp1emu.c srtc.c
    apu_blargg.c clip.c cpu.c gfx.c soundux.c cpuexec.c obc1.c dsp2emu.c
    tile.c ppu.c dma.c save.c c4.c dsp1.c getset.c fxstub.c)
idf_component_register(SRCS ${SNES9X_SRCS} INCLUDE_DIRS "." ".."
    REQUIRES esp_psram esp_timer freertos esp_partition)
target_compile_options(${COMPONENT_LIB} PRIVATE -O3 -Wno-error=implicit-function-declaration
    -Wno-error=implicit-fallthrough -Wno-error=unterminated-string-initialization
    -Wno-error=format -Wno-error=incompatible-pointer-types -Wno-error=unused-variable
    -Wno-error=unused-but-set-variable -Wno-error=sign-compare
    -Wno-error=missing-prototypes -Wno-error=missing-declarations)
# The ESP32-P4 HP cores implement Zba/Zbb/Zbs/Zcb (GBA and MD use them):
# shifted-add addressing and bit ops help the 65816/SPC700 interpreters and
# the PPU. Keep IDF's xesploop/xespv extensions.
target_compile_options(${COMPONENT_LIB} PRIVATE
    "-march=rv32imafc_zicsr_zifencei_zaamo_zalrsc_zba_zbb_zbs_zcb_xesploop_xespv")
target_compile_definitions(${COMPONENT_LIB} PUBLIC NO_ZERO_LUT)
target_compile_definitions(${COMPONENT_LIB} PRIVATE SNES_RENDER_STRIP=${SNES_RENDER_STRIP}
    SNES_RENDER_STRIP_IRAM=$<BOOL:${SNES_RENDER_STRIP_IRAM}>
    SNES_WRAM_INTERNAL=$<BOOL:${SNES_WRAM_INTERNAL}>)
# Render-time counters ride with the 2-second run stats of profiling builds.
target_compile_definitions(${COMPONENT_LIB} PUBLIC SNES_RENDER_PROF=$<BOOL:${SNES_RUN_STATS}>)
target_compile_definitions(${COMPONENT_LIB} PUBLIC SNES_PPU_TILE_CACHE=$<BOOL:${SNES_PPU_TILE_CACHE}>)
