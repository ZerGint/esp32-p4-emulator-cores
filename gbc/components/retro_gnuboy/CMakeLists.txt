# gnuboy (Game Boy / Game Boy Color) from RetroESP32-P4 commit 339f17ff; the platform glue is
# main/retro_gbc_run.c and main/odroid_compat.c of this project.
idf_component_register(
    SRCS "cpu.c" "debug.c" "emu.c" "events.c" "exports.c" "fastmem.c" "hw.c" "inflate.c"
         "keytable.c" "lcd.c" "lcdc.c" "loader.c" "main.c" "mem.c" "newsound.c" "palette.c"
         "path.c" "rccmds.c" "rcfile.c" "rckeys.c" "rcvars.c" "refresh.c" "rtc.c" "save.c"
         "sound.c" "split.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "../../main"
    REQUIRES esp_psram esp_timer freertos nvs_flash esp_partition)

target_compile_options(${COMPONENT_LIB} PRIVATE -O3 -w
    -Wno-error=format -Wno-error=pointer-sign -Wno-error=maybe-uninitialized
    -Wno-error=unused-variable -Wno-error=unused-but-set-variable -Wno-error=unused-function
    -Wno-error=implicit-function-declaration -Wno-error=int-conversion
    -Wno-error=format-truncation -Wno-error=misleading-indentation
    -Wno-error=incompatible-pointer-types -Wno-error=char-subscripts -Wno-error=array-bounds)
target_compile_definitions(${COMPONENT_LIB} PRIVATE GNUBOY_NO_MINIZIP=1 IS_LITTLE_ENDIAN=1)
