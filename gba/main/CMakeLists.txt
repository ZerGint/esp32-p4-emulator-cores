idf_component_register(
    SRCS
        "native_main.c"
        "gpsp_frontend.c"
        "gpsp_png.c" "gpsp_save.c" "gpsp_save_file.c"
        "gpsp_screenshot.c" "gpsp_settings.c" "gpsp_state.c"
        "gpsp_storage.c" "gpsp_ui.c"
        "gpsp_rv32_platform.c"
        "gpsp_board.c"
        "gpsp_profile.c" "gpsp_status.c" "gpsp_rv32_memory_audit.c"
        "gpsp_stall_trace.c"
        "waveshare_game_hw.c" "game_input.c" "gamepad_registry.c"
        "xbox_ble_host.c" "xbox_ble_report.c"
    INCLUDE_DIRS "." "include"
    LDFRAGMENTS "gpsp_memory.lf"
    PRIV_REQUIRES gpsp gpsp_font esp_psram esp_timer freertos esp_partition
        nvs_flash app_update esp_app_format esp_mm esp_hw_support spi_flash
        esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_driver_uart esp_driver_ppa esp_driver_ledc
        esp_driver_dma
        esp_driver_sdmmc esp_lcd esp_lcd_touch esp_codec_dev fatfs sdmmc
        esp_hosted bt
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    GPSP_RV32_MEMORY_AUDIT=$<BOOL:${CONFIG_GPSP_RV32_MEMORY_AUDIT}>
    GPSP_RV32_DISPATCH_DIAGNOSTICS=$<BOOL:${CONFIG_GPSP_RV32_DISPATCH_DIAGNOSTICS}>
    GPSP_RV32_LINK_PROFILE=$<BOOL:${CONFIG_GPSP_RV32_LINK_PROFILE}>
    GAMEPAD_BLE_DIAGNOSTICS=0)
