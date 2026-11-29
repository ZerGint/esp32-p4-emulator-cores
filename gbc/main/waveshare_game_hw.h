#pragma once

#include "esp_err.h"
#include "papp_runtime_services.h"

/* Initializes the display plus best-effort touch and SD for the launcher. */
/* Sharp (integer nearest-neighbour) 2x video scaling instead of the PPA's
   bilinear one. Off by default; the setter saves the choice in NVS. */
bool waveshare_game_hw_sharp_pixels(void);
void waveshare_game_hw_set_sharp_pixels(bool enabled);
esp_err_t waveshare_game_hw_init(papp_services_v2_t *services,
                                papp_services_context_t *context);
void waveshare_game_hw_show_error(esp_err_t error);
void waveshare_game_hw_backlight_off_for_ota(void);
bool waveshare_game_hw_sd_ready(void);
esp_err_t waveshare_game_hw_touch_read(uint16_t *logical_x, uint16_t *logical_y,
                                      uint8_t *count);
esp_err_t waveshare_game_hw_audio_enable(papp_services_v2_t *services);
void waveshare_game_hw_audio_stop(void);
esp_err_t waveshare_game_hw_audio_pause(void);
esp_err_t waveshare_game_hw_audio_resume(void);
/* Native emulator path: direct board services, independent of the PAPP ABI. */
esp_err_t waveshare_game_hw_native_audio_start(void);
esp_err_t waveshare_game_hw_native_audio_submit(const int16_t *samples,
                                                uint32_t count,
                                                uint32_t sample_rate);
esp_err_t waveshare_game_hw_native_present_rgb565(const uint16_t *pixels,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t stride_pixels);
/* Game Boy frame: 160x144 RGB565, shown at 3x (480x432) with the touch controls drawn
 * beside it. Sharp mode replicates pixels (nearest neighbour), otherwise the PPA scales
 * bilinearly. */
esp_err_t waveshare_game_hw_native_present_gb_rgb565(const uint16_t *pixels);
esp_err_t waveshare_game_hw_native_input_read(uint32_t *buttons);
/* player_index is zero-based: 0=P1 (BLE plus touch), 1=P2 (BLE only). */
esp_err_t waveshare_game_hw_native_input_read_player(unsigned player_index,
                                                     uint32_t *buttons);
void waveshare_game_hw_set_nes_button_swap(bool enabled);
void waveshare_game_hw_set_raw_gamepad(bool enabled);
esp_err_t waveshare_game_hw_menu_begin(uint32_t background);
void waveshare_game_hw_menu_pixel(uint32_t x, uint32_t y, uint32_t color);
void waveshare_game_hw_menu_rect(uint32_t x, uint32_t y, uint32_t w,
                                uint32_t h, uint32_t color);
void waveshare_game_hw_menu_round_rect(uint32_t x, uint32_t y, uint32_t w,
                                      uint32_t h, uint32_t radius,
                                      uint32_t color);
/* Antialiased Noto Sans UI text. Supported sizes are 16 and 18 pixels. */
uint32_t waveshare_game_hw_menu_text_width(const char *text, uint8_t font_size);
void waveshare_game_hw_menu_text(uint32_t x, uint32_t y, const char *text,
                                 uint32_t color, uint8_t font_size);
void waveshare_game_hw_menu_circle(uint32_t cx, uint32_t cy,
                                  uint32_t radius, uint32_t color);
esp_err_t waveshare_game_hw_menu_present(void);
esp_err_t waveshare_game_hw_menu_overlay_begin(void);
esp_err_t waveshare_game_hw_menu_overlay_present(void);
esp_err_t waveshare_game_hw_menu_overlay_restore(void);
