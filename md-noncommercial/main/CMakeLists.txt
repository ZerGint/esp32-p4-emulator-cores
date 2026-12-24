set(PICO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../vendor/picodrive")

option(MD3_AUDIO_PCM_CAPTURE "Enable 5-second PicoDrive PCM WAV capture" OFF)
option(MD3_PERF_PROFILE "Enable detailed per-frame PicoDrive profiling" OFF)
option(MD3_RUN_STATS "Log a pacing/video/audio summary every 5 s of play" OFF)

idf_component_register(
    SRCS
        "main.c"
        "md3_pprof.c"
        "waveshare_game_hw.c"
        "game_input.c"
        "gamepad_registry.c"
        "xbox_ble_host.c"
        "xbox_ble_report.c"
        "picodrive_platform.c"
        "${PICO_ROOT}/pico/cart.c"
        "${PICO_ROOT}/pico/debug.c"
        "${PICO_ROOT}/pico/draw.c"
        "${PICO_ROOT}/pico/draw2.c"
        "${PICO_ROOT}/pico/eeprom.c"
        "${PICO_ROOT}/pico/media.c"
        "${PICO_ROOT}/pico/memory.c"
        "${PICO_ROOT}/pico/misc.c"
        "${PICO_ROOT}/pico/mode4.c"
        "${PICO_ROOT}/pico/patch.c"
        "${PICO_ROOT}/pico/pico.c"
        "${PICO_ROOT}/pico/sek.c"
        "${PICO_ROOT}/pico/state.c"
        "${PICO_ROOT}/pico/videoport.c"
        "${PICO_ROOT}/pico/z80if.c"
        "${PICO_ROOT}/pico/cd/mcd.c"
        "${PICO_ROOT}/pico/cd/memory.c"
        "${PICO_ROOT}/pico/cd/sek.c"
        "${PICO_ROOT}/pico/cd/cdc.c"
        "${PICO_ROOT}/pico/cd/cdd.c"
        "${PICO_ROOT}/pico/cd/cd_image.c"
        "${PICO_ROOT}/pico/cd/cd_parse.c"
        "${PICO_ROOT}/pico/cd/gfx.c"
        "${PICO_ROOT}/pico/cd/gfx_dma.c"
        "${PICO_ROOT}/pico/cd/misc.c"
        "${PICO_ROOT}/pico/cd/pcm.c"
        "${PICO_ROOT}/pico/cd/megasd.c"
        "${PICO_ROOT}/pico/pico/pico.c"
        "${PICO_ROOT}/pico/pico/memory.c"
        "${PICO_ROOT}/pico/pico/xpcm.c"
        "${PICO_ROOT}/pico/carthw/svp/svp.c"
        "${PICO_ROOT}/pico/carthw/svp/memory.c"
        "${PICO_ROOT}/pico/carthw/svp/ssp16.c"
        "${PICO_ROOT}/pico/32x/32x.c"
        "${PICO_ROOT}/pico/32x/memory.c"
        "${PICO_ROOT}/pico/32x/draw.c"
        "${PICO_ROOT}/pico/32x/sh2soc.c"
        "${PICO_ROOT}/pico/32x/pwm.c"
        "${PICO_ROOT}/cpu/drc/cmn.c"
        "${PICO_ROOT}/cpu/sh2/sh2.c"
        "${PICO_ROOT}/cpu/sh2/mame/sh2pico.c"
        "${PICO_ROOT}/pico/carthw/carthw.c"
        "${PICO_ROOT}/pico/carthw/eeprom_spi.c"
        "${PICO_ROOT}/pico/sound/mix.c"
        "${PICO_ROOT}/pico/sound/resampler.c"
        "${PICO_ROOT}/pico/sound/sn76496.c"
        "${PICO_ROOT}/pico/sound/sound.c"
        "${PICO_ROOT}/pico/sound/ym2612.c"
        "${PICO_ROOT}/pico/sound/ym2413.c"
        "${PICO_ROOT}/platform_common_mp3.c"
        "${PICO_ROOT}/platform_common_mp3_drmp3.c"
        "${PICO_ROOT}/platform_common_mp3_sync.c"
        "${PICO_ROOT}/cpu/fame/famec.c"
        "${PICO_ROOT}/cpu/cz80/cz80.c"
        "${PICO_ROOT}/unzip/unzip.c"
        "${PICO_ROOT}/zlib/adler32.c"
        "${PICO_ROOT}/zlib/crc32.c"
        "${PICO_ROOT}/zlib/inflate.c"
        "${PICO_ROOT}/zlib/inftrees.c"
        "${PICO_ROOT}/zlib/inffast.c"
        "${PICO_ROOT}/zlib/zutil.c"
    LDFRAGMENTS "md3_memory.lf"
    INCLUDE_DIRS "." "platform/include" "${PICO_ROOT}" "${PICO_ROOT}/pico"
                 "${PICO_ROOT}/cpu" "${PICO_ROOT}/unzip" "${PICO_ROOT}/zlib"
                 "${PICO_ROOT}" "${PICO_ROOT}/platform_common" "${PICO_ROOT}/platform_common/dr_libs"
    REQUIRES app_update esp_app_format esp_partition esp_psram esp_mm esp_hw_support
        spi_flash esp_timer freertos nvs_flash driver esp_driver_gpio esp_driver_i2c
        esp_driver_i2s esp_driver_uart esp_driver_ledc esp_driver_ppa esp_driver_dma esp_driver_sdmmc esp_lcd esp_lcd_touch
        esp_codec_dev fatfs sdmmc esp_hosted bt
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    EMU_F68K
    _USE_CZ80
    NO_SMS
    GAMEPAD_BLE_DIAGNOSTICS=0
    _USE_MATH_DEFINES
)
if(MD3_AUDIO_PCM_CAPTURE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MD3_AUDIO_PCM_CAPTURE=1)
endif()
if(MD3_PERF_PROFILE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MD3_PERF_PROFILE=1 PPROF=1)
endif()
if(MD3_RUN_STATS)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MD3_RUN_STATS=1)
endif()
target_compile_options(${COMPONENT_LIB} PRIVATE -O3 -ffunction-sections -fdata-sections)
# The ESP32-P4 HP cores implement Zba/Zbb/Zbs/Zcb (the GBA OTA core uses them
# too): shifted-add addressing, rotates, min/max and bit ops help the 68000,
# Z80 and FM interpreters. Keep IDF's xesploop/xespv extensions.
target_compile_options(${COMPONENT_LIB} PRIVATE
    "-march=rv32imafc_zicsr_zifencei_zaamo_zalrsc_zba_zbb_zbs_zcb_xesploop_xespv")

target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error=implicit-fallthrough
    -Wno-error=empty-body -Wno-error=old-style-definition
    -Wno-error=calloc-transposed-args
    -Wno-error=stringop-overflow
    -Wno-error=unterminated-string-initialization)
