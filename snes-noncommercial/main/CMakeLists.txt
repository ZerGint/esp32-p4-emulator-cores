idf_component_register(SRCS "native_main.c" "retro_snes_run.c" "odroid_compat.c"
    "waveshare_game_hw.c" "game_input.c" "gamepad_registry.c"
    "xbox_ble_host.c" "xbox_ble_report.c"
    INCLUDE_DIRS "." "../components/retro_snes9x"
    REQUIRES retro_snes9x esp_psram esp_timer freertos esp_partition nvs_flash
    app_update esp_app_format esp_mm esp_hw_support spi_flash
    esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_driver_uart esp_driver_ledc esp_driver_ppa esp_driver_sdmmc esp_driver_dma
    esp_lcd esp_lcd_touch esp_codec_dev fatfs sdmmc esp_hosted bt)

option(SNES_RUN_STATS "Print SNES frame timing every 2 s (profiling builds)" OFF)
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    SNES_FRAMESKIP_POLICY=${SNES_FRAMESKIP_POLICY_ID}
    SNES_RUN_STATS=$<BOOL:${SNES_RUN_STATS}>
    SNES_RENDER_STRIP=${SNES_RENDER_STRIP}
    GAMEPAD_BLE_DIAGNOSTICS=0)
