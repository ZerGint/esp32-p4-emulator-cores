idf_component_register(SRCS "native_main.c" "retro_gbc_run.c" "odroid_compat.c"
    "waveshare_game_hw.c" "game_input.c" "gamepad_registry.c"
    "xbox_ble_host.c" "xbox_ble_report.c"
    INCLUDE_DIRS "." "../components/retro_gnuboy/include"
    REQUIRES retro_gnuboy esp_psram esp_timer freertos esp_partition nvs_flash
    app_update esp_app_format esp_mm esp_hw_support spi_flash
    esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_driver_uart esp_driver_ledc esp_driver_ppa esp_driver_sdmmc esp_driver_dma
    esp_lcd esp_lcd_touch esp_codec_dev fatfs sdmmc esp_hosted bt)

target_compile_definitions(${COMPONENT_LIB} PRIVATE GAMEPAD_BLE_DIAGNOSTICS=0
    GNUBOY_NO_MINIZIP=1 IS_LITTLE_ENDIAN=1)
