#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "papp_runtime_services.h"

typedef struct {
    uint32_t written_sample_frames;
    uint32_t drops;
    uint32_t write_errors;
    uint32_t queue_starvations;
    uint32_t queue_depth;
#if defined(MD3_PERF_PROFILE)
    uint32_t queue_high_water;
#endif
} waveshare_audio_diag_t;

esp_err_t waveshare_game_hw_init(papp_services_v2_t *services,
                                papp_services_context_t *context);
bool waveshare_game_hw_sd_ready(void);
void waveshare_game_hw_audio_diag_take(waveshare_audio_diag_t *stats);
void waveshare_game_hw_set_nes_button_swap(bool enabled);
esp_err_t waveshare_game_hw_audio_enable(papp_services_v2_t *services);
esp_err_t waveshare_game_hw_native_audio_start(uint32_t sample_rate);
esp_err_t waveshare_game_hw_native_audio_submit(const int16_t *samples,
                                                uint32_t count,
                                                uint32_t sample_rate);
esp_err_t waveshare_game_hw_native_audio_submit_stereo(
    const int16_t *samples, uint32_t frames, uint32_t sample_rate);
esp_err_t waveshare_game_hw_native_audio_submit_stereo_blocking(
    const int16_t *samples, uint32_t frames, uint32_t sample_rate);
esp_err_t waveshare_game_hw_native_audio_capture_request(void);
esp_err_t waveshare_game_hw_audio_pause(void);
esp_err_t waveshare_game_hw_audio_resume(void);
esp_err_t waveshare_game_hw_native_present_rgb565(const uint16_t *pixels,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t stride_pixels);
esp_err_t waveshare_game_hw_native_input_read(uint32_t *buttons);
esp_err_t waveshare_game_hw_native_input_read_player(unsigned player,
                                                     uint32_t *buttons);
esp_err_t waveshare_game_hw_touch_read(uint16_t *logical_x,
                                       uint16_t *logical_y, uint8_t *count);
uint32_t waveshare_game_hw_menu_text_width(const char *text, uint8_t font_size);
void waveshare_game_hw_menu_text(uint32_t x, uint32_t y, const char *text,
                                 uint32_t color, uint8_t font_size);
void waveshare_game_hw_menu_round_rect(uint32_t x, uint32_t y, uint32_t w,
                                       uint32_t h, uint32_t radius,
                                       uint32_t color);
esp_err_t waveshare_game_hw_menu_overlay_begin(void);
esp_err_t waveshare_game_hw_menu_overlay_present(void);
esp_err_t waveshare_game_hw_menu_overlay_restore(void);
void waveshare_game_hw_menu_overlay_discard(void);
/* Sharp (integer nearest-neighbour) 2x video scaling instead of the PPA's
   bilinear one. Off by default; the setter saves the choice in NVS. */
bool waveshare_game_hw_sharp_pixels(void);
/* Audio output rate chosen in the game menu (22050 or 44100 Hz, saved in
   NVS; 22050 by default), and a change of the running output rate. Change
   the rate only while audio is paused (game menu) or not yet started. */
uint32_t waveshare_game_hw_audio_rate_setting(void);
void waveshare_game_hw_set_audio_rate_setting(uint32_t sample_rate);
esp_err_t waveshare_game_hw_native_audio_set_rate(uint32_t sample_rate);
/** The first touch point from the last input poll's GT911 read, in logical
    coordinates, without another I2C transaction. */
esp_err_t waveshare_game_hw_touch_cached(uint16_t *logical_x,
                                         uint16_t *logical_y, uint8_t *count);
/** Log internal/DMA/PSRAM heap free and largest blocks, tagged with where. */
void waveshare_game_hw_log_internal_heap(const char *where);
void waveshare_game_hw_set_sharp_pixels(bool enabled);
uint8_t waveshare_game_hw_native_volume_get(void);
esp_err_t waveshare_game_hw_native_volume_set(uint8_t volume);
void waveshare_game_hw_set_raw_gamepad(bool enabled);
void waveshare_game_hw_audio_stop(void);
