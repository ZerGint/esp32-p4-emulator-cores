#include "esp_system.h"
#include "waveshare_game_hw.h"
#include "snes_ui_font_data.h"

#include <stdbool.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "driver/ppa.h"
#include "esp_async_memcpy.h"
#include "esp_cache.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_ldo_regulator.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_st7701.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nes_fused_renderer.h"
#include "megadrive_native_video_geometry.h"
#include "game_input.h"
#include "xbox_ble_host.h"
#include "xbox_ble_report.h"
#include "esp_vfs_fat.h"
#include "es8311_codec.h"
#include "../../common/game_ext_amp.h"
#include "../../common/game_bt_audio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"

#include "../../common/game_touch_hit.h"

/* ---- touch controls drawn as outlines only (the game stays visible through them) ----
 * Every shape: a 2 px line in the theme border colour with a 1 px dark halo on both sides so
 * that it reads on light and on dark pictures. Only the line pixels are written. */
static void logical_pixel(uint32_t x, uint32_t y, uint16_t color);
static uint16_t menu_color(uint32_t color);
static void gt_stick_message_draw(void);

static inline int gt_abs(int v) { return v < 0 ? -v : v; }

static int gt_in_plus(int dx, int dy, int half, int arm, int margin)
{
    const int a = arm / 2 + margin, h = half + margin;
    return (gt_abs(dx) <= a && gt_abs(dy) <= h) || (gt_abs(dy) <= a && gt_abs(dx) <= h);
}

static void gt_plus_frame(uint32_t cx, uint32_t cy, int half, int arm, int t, uint16_t color, uint16_t halo)
{
    for (int dy = -(half + 2); dy <= half + 2; ++dy) {
        for (int dx = -(half + 2); dx <= half + 2; ++dx) {
            const int in0 = gt_in_plus(dx, dy, half, arm, 0);
            uint16_t pixel;
            if (in0 && !gt_in_plus(dx, dy, half, arm, -t)) pixel = color;
            else if ((gt_in_plus(dx, dy, half, arm, 1) && !in0) ||
                     (gt_in_plus(dx, dy, half, arm, -t) && !gt_in_plus(dx, dy, half, arm, -t - 1)))
                pixel = halo;
            else continue;
            logical_pixel((uint32_t)((int)cx + dx), (uint32_t)((int)cy + dy), pixel);
        }
    }
}

static void gt_ring(uint32_t cx, uint32_t cy, int r, int t, uint16_t color, uint16_t halo)
{
    const int outer = r * r, inner = (r - t) * (r - t);
    const int outer_halo = (r + 1) * (r + 1), inner_halo = (r - t - 1) * (r - t - 1);
    for (int dy = -(r + 1); dy <= r + 1; ++dy) {
        for (int dx = -(r + 1); dx <= r + 1; ++dx) {
            const int d = dx * dx + dy * dy;
            uint16_t pixel;
            if (d <= outer && d > inner) pixel = color;
            else if ((d <= outer_halo && d > outer) || (d <= inner && d > inner_halo)) pixel = halo;
            else continue;
            logical_pixel((uint32_t)((int)cx + dx), (uint32_t)((int)cy + dy), pixel);
        }
    }
}

static int gt_in_rrect(int px, int py, int w, int h, int r, int margin)
{
    const int x0 = -margin, y0 = -margin, x1 = w + margin, y1 = h + margin;
    int rr = r + margin;
    if (rr < 0) rr = 0;
    if (px < x0 || px >= x1 || py < y0 || py >= y1) return 0;
    const int cx = px < x0 + rr ? x0 + rr : (px >= x1 - rr ? x1 - rr - 1 : px);
    const int cy = py < y0 + rr ? y0 + rr : (py >= y1 - rr ? y1 - rr - 1 : py);
    return (px - cx) * (px - cx) + (py - cy) * (py - cy) <= rr * rr;
}

static void gt_rrect_frame(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t r, int t,
                           uint16_t color, uint16_t halo)
{
    for (int py = -2; py < (int)h + 2; ++py) {
        for (int px = -2; px < (int)w + 2; ++px) {
            const int in0 = gt_in_rrect(px, py, (int)w, (int)h, (int)r, 0);
            uint16_t pixel;
            if (in0 && !gt_in_rrect(px, py, (int)w, (int)h, (int)r, -t)) pixel = color;
            else if ((gt_in_rrect(px, py, (int)w, (int)h, (int)r, 1) && !in0) ||
                     (gt_in_rrect(px, py, (int)w, (int)h, (int)r, -t) &&
                      !gt_in_rrect(px, py, (int)w, (int)h, (int)r, -t - 1)))
                pixel = halo;
            else continue;
            logical_pixel(x + (uint32_t)px, y + (uint32_t)py, pixel);
        }
    }
}

/* Label text: theme border colour with a dark halo (the passed colour is ignored). */
static void gt_hud_text(uint32_t x, uint32_t y, const char *text, uint32_t color, uint8_t font_size)
{
    (void)color;
    const uint32_t halo = gt_theme()->bg;
    for (int oy = -1; oy <= 1; ++oy)
        for (int ox = -1; ox <= 1; ++ox)
            if (ox != 0 || oy != 0)
                waveshare_game_hw_menu_text(x + (uint32_t)ox, y + (uint32_t)oy, text, halo, font_size);
    waveshare_game_hw_menu_text(x, y, text, GT_BORDER, font_size);
}

#define LCD_PHYS_W 480u
#define LCD_PHYS_H 800u
#define LCD_LOGICAL_W 800u
#define LCD_LOGICAL_H 480u
#define SNES_HUD_BUTTON_TOP 5u
#define SNES_HUD_BUTTON_W 64u
#define SNES_HUD_BUTTON_H 26u
#define SNES_HUD_SELECT_X 346u
#define SNES_HUD_START_X 422u
#define SNES_HUD_MENU_X 710u
#define NES_X 144u
#define NES_W 512u
#define NES_H 480u
#define AUDIO_RATE 32000u
#define PERF_LOG_INTERVAL_US 60000000LL
/* Sized for 32 kHz SNES PCM blocks at the emulation frame cadence. */
#define AUDIO_BLOCK_SAMPLES 768u
#define AUDIO_CHANNELS 2u
#define AUDIO_DMA_DESC_COUNT 8u
#define AUDIO_DMA_FRAME_COUNT 256u
#define AUDIO_DMA_BUFFER_BYTES (AUDIO_DMA_FRAME_COUNT * AUDIO_CHANNELS * sizeof(int16_t))
#define AUDIO_QUEUE_DEPTH 4u
#define VOLUME_PANEL_X 6u
#define VOLUME_PANEL_Y 78u
#define VOLUME_PANEL_W 20u
#define VOLUME_PANEL_H 198u
#define VOLUME_TRACK_X 12u
#define VOLUME_TRACK_Y 112u
#define VOLUME_TRACK_W 8u
#define VOLUME_TRACK_H 150u

static const char *TAG = "game_hw";
static const st7701_lcd_init_cmd_t s_st7701_init[] = {
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x13}, 5, 0},
    {0xEF, (uint8_t[]){0x08}, 1, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x10}, 5, 0},
    {0xC0, (uint8_t[]){0x63, 0x00}, 2, 0},
    {0xC1, (uint8_t[]){0x0D, 0x02}, 2, 0},
    {0xC2, (uint8_t[]){0x17, 0x08}, 2, 0},
    {0xCC, (uint8_t[]){0x10}, 1, 0},
    {0xB0, (uint8_t[]){0x40, 0xC9, 0x94, 0x0E, 0x10, 0x05, 0x0B, 0x09, 0x08, 0x26, 0x04, 0x52, 0x10, 0x69, 0x6B, 0x69}, 16, 0},
    {0xB1, (uint8_t[]){0x40, 0xD2, 0x98, 0x0C, 0x92, 0x07, 0x09, 0x08, 0x07, 0x25, 0x02, 0x0E, 0x0C, 0x6E, 0x78, 0x55}, 16, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x11}, 5, 0},
    {0xB0, (uint8_t[]){0x5D}, 1, 0}, {0xB1, (uint8_t[]){0x4E}, 1, 0},
    {0xB2, (uint8_t[]){0x87}, 1, 0}, {0xB3, (uint8_t[]){0x80}, 1, 0},
    {0xB5, (uint8_t[]){0x4E}, 1, 0}, {0xB7, (uint8_t[]){0x85}, 1, 0},
    {0xB8, (uint8_t[]){0x21}, 1, 0}, {0xB9, (uint8_t[]){0x10, 0x1F}, 2, 0},
    {0xBB, (uint8_t[]){0x03}, 1, 0}, {0xBC, (uint8_t[]){0x00}, 1, 0},
    {0xC1, (uint8_t[]){0x78}, 1, 0}, {0xC2, (uint8_t[]){0x78}, 1, 0},
    {0xD0, (uint8_t[]){0x88}, 1, 0}, {0xE0, (uint8_t[]){0x00, 0x3A, 0x02}, 3, 0},
    {0xE1, (uint8_t[]){0x04, 0xA0, 0x00, 0xA0, 0x05, 0xA0, 0x00, 0xA0, 0x00, 0x40, 0x40}, 11, 0},
    {0xE2, (uint8_t[]){0x30, 0x00, 0x40, 0x40, 0x32, 0xA0, 0x00, 0xA0, 0x00, 0xA0, 0x00, 0xA0, 0x00}, 13, 0},
    {0xE3, (uint8_t[]){0x00, 0x00, 0x33, 0x33}, 4, 0},
    {0xE4, (uint8_t[]){0x44, 0x44}, 2, 0},
    {0xE5, (uint8_t[]){0x09, 0x2E, 0xA0, 0xA0, 0x0B, 0x30, 0xA0, 0xA0, 0x05, 0x2A, 0xA0, 0xA0, 0x07, 0x2C, 0xA0, 0xA0}, 16, 0},
    {0xE6, (uint8_t[]){0x00, 0x00, 0x33, 0x33}, 4, 0},
    {0xE7, (uint8_t[]){0x44, 0x44}, 2, 0},
    {0xE8, (uint8_t[]){0x08, 0x2D, 0xA0, 0xA0, 0x0A, 0x2F, 0xA0, 0xA0, 0x04, 0x29, 0xA0, 0xA0, 0x06, 0x2B, 0xA0, 0xA0}, 16, 0},
    {0xEB, (uint8_t[]){0x00, 0x00, 0x4E, 0x4E, 0x00, 0x00, 0x00}, 7, 0},
    {0xEC, (uint8_t[]){0x08, 0x01}, 2, 0},
    {0xED, (uint8_t[]){0xB0, 0x2B, 0x98, 0xA4, 0x56, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xF7, 0x65, 0x4A, 0x89, 0xB2, 0x0B}, 16, 0},
    {0xEF, (uint8_t[]){0x08, 0x08, 0x08, 0x45, 0x3F, 0x54}, 6, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x00}, 5, 0},
    {0x11, (uint8_t[]){0x00}, 0, 120}, {0x29, (uint8_t[]){0x00}, 0, 0},
};

typedef struct {
    uint16_t count;
    uint32_t epoch;
    int16_t samples[AUDIO_BLOCK_SAMPLES * AUDIO_CHANNELS];
} audio_block_t;

typedef enum {
    LCD_PERF_VSYNC_WAIT,
    LCD_PERF_SCALE_MAP_WRITE,
    LCD_PERF_PPA_CONFIG,
    LCD_PERF_PPA_SUBMIT,
    LCD_PERF_PPA_WAIT,
    LCD_PERF_SHARP_SCALE,
    LCD_PERF_OVERLAY,
    LCD_PERF_CACHE_SYNC,
    LCD_PERF_SUBMIT,
    LCD_PERF_CALLBACK,
    LCD_PERF_INTERVAL,
    LCD_PERF_COUNT,
} lcd_perf_metric_t;

typedef struct {
    uint64_t total_us;
    uint32_t max_us;
    uint32_t count;
} lcd_perf_stat_t;

/* Keep the large PCM blocks out of the 4 KiB main/audio task stacks. */
static audio_block_t s_audio_submit_block;
static audio_block_t s_audio_worker_block;
static audio_block_t s_audio_stale_block;
static esp_lcd_panel_handle_t s_panel;
static ppa_client_handle_t s_ppa_srm;
static SemaphoreHandle_t s_ppa_done;
static esp_lcd_panel_io_handle_t s_panel_io;
static esp_lcd_dsi_bus_handle_t s_dsi_bus;
static esp_lcd_touch_handle_t s_touch;
static i2c_master_bus_handle_t s_i2c_bus;
static sdmmc_card_t *s_sd_card;
static sd_pwr_ctrl_handle_t s_sd_power;
static uint16_t *s_framebuffers[2];
static uint16_t *s_menu_snapshot;
static bool s_menu_snapshot_valid;
static bool s_menu_overlay_lock_held;
static bool s_game_fb_initialized[2];
/* Picture offset the side columns of each framebuffer were cleared for. */
static uint32_t s_border_offset[2] = {UINT32_MAX, UINT32_MAX};
static uint8_t s_active_fb;
static uint8_t s_render_fb;
static uint16_t *s_draw_buffer;
static SemaphoreHandle_t s_vsync;
/* The SNES frame worker and its volume/menu overlays share the PPA client,
 * draw-buffer selector, and completion semaphore. Serialize the full render. */
static SemaphoreHandle_t s_display_mutex;
static QueueHandle_t s_audio_queue;
static SemaphoreHandle_t s_audio_codec_mutex;
static SemaphoreHandle_t s_audio_submit_mutex;
static esp_codec_dev_handle_t s_codec;
static i2s_chan_handle_t s_i2s_tx;
static const uint8_t s_audio_dma_silence[AUDIO_DMA_BUFFER_BYTES] = {0};
static bool s_sd_ready;
static bool s_touch_ready;
static bool s_audio_ready;
static bool s_audio_muted;
static volatile bool s_audio_paused;
static bool s_backlight_pwm_ready;
static bool s_backlight_forced_off = true;
static uint8_t s_brightness_percent = 100;
static volatile uint32_t s_audio_epoch;
static uint64_t s_dropped_audio;
static uint64_t s_audio_submitted_blocks;
static uint64_t s_audio_written_blocks;
static uint64_t s_audio_submitted_samples;
static uint64_t s_audio_written_samples;
static uint64_t s_audio_write_errors;
static uint32_t s_audio_max_write_us;
static int64_t s_audio_stats_epoch_us;
static bool s_audio_first_queue_logged;
static bool s_audio_first_write_logged;
static portMUX_TYPE s_audio_stats_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_frame_count;
static int64_t s_fps_epoch;
static bool s_logged_first_frame;
static bool s_logged_fused_renderer;
static uint8_t s_volume_percent = 70;
static volatile bool s_nes_button_swap;
static volatile bool s_raw_gamepad;
static uint8_t s_hud_volume[2] = {UINT8_MAX, UINT8_MAX};
static esp_timer_handle_t s_volume_save_timer;
static TaskHandle_t s_volume_save_task;
static esp_err_t apply_codec_volume(uint8_t volume);
static void apply_backlight_level(void);
static lcd_perf_stat_t s_lcd_perf[LCD_PERF_COUNT];
static int64_t s_lcd_perf_epoch_us;
static int64_t s_lcd_last_frame_us;
static uint32_t s_lcd_perf_frames;
static uint32_t s_lcd_vsync_timeouts;

static esp_err_t present_draw_buffer(void);
static esp_err_t begin_draw_buffer(void);

static bool IRAM_ATTR on_refresh_done(esp_lcd_panel_handle_t panel,
                                     esp_lcd_dpi_panel_event_data_t *event,
                                     void *user_context)
{
    (void)panel;
    (void)event;
    (void)user_context;
    BaseType_t higher_priority_task_woken = pdFALSE;
    if (s_vsync != NULL) {
        xSemaphoreGiveFromISR(s_vsync, &higher_priority_task_woken);
    }
    return higher_priority_task_woken == pdTRUE;
}

/* Framebuffer ownership. The refresh-done event fires every frame, so a
 * token left from an earlier frame let drawing start in the framebuffer
 * still being scanned out (tearing; anything erased and redrawn there could
 * flicker). The fb-switch event (the project's IDF patch,
 * game_os/patches/idf-6.0.2-fb-switch.patch) reports when GDMA really starts
 * scanning the submitted framebuffer; only then is the other one free. */
static volatile bool s_fb_switch_pending;
static volatile uint8_t s_fb_requested;
static SemaphoreHandle_t s_fb_switch_done;
static uint32_t s_fb_switch_timeouts;

static bool IRAM_ATTR on_fb_switch_done(esp_lcd_panel_handle_t panel,
                                        uint8_t fb_index, void *user_context)
{
    (void)panel;
    (void)user_context;
    BaseType_t higher_priority_task_woken = pdFALSE;
    if (s_fb_switch_pending && fb_index == s_fb_requested) {
        s_fb_switch_pending = false;
        if (s_fb_switch_done != NULL)
            xSemaphoreGiveFromISR(s_fb_switch_done, &higher_priority_task_woken);
    }
    return higher_priority_task_woken == pdTRUE;
}

static bool IRAM_ATTR on_ppa_transaction_done(ppa_client_handle_t client,
                                              ppa_event_data_t *event,
                                              void *user_data)
{
    (void)client;
    (void)event;
    (void)user_data;
    BaseType_t higher_priority_task_woken = pdFALSE;
    if (s_ppa_done != NULL) {
        xSemaphoreGiveFromISR(s_ppa_done, &higher_priority_task_woken);
    }
    return higher_priority_task_woken == pdTRUE;
}

static uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static uint16_t menu_color(uint32_t color)
{
    if (color <= UINT16_MAX) return (uint16_t)color;
    return rgb565((uint8_t)(color >> 16), (uint8_t)(color >> 8),
                  (uint8_t)color);
}

static __attribute__((unused)) void circle(uint32_t cx, uint32_t cy, uint32_t radius, uint16_t color);
static void hud_text_scaled(uint32_t x, uint32_t y, const char *text,
                            uint16_t color, uint32_t scale);

/* Game coordinates are landscape; the panel framebuffer is portrait. The
 * extra 180-degree rotation corrects the upside-down physical presentation. */
static void logical_pixel(uint32_t x, uint32_t y, uint16_t color)
{
    if (x >= LCD_LOGICAL_W || y >= LCD_LOGICAL_H || s_draw_buffer == NULL) return;
    const uint32_t physical_x = LCD_PHYS_W - 1u - y;
    const uint32_t physical_y = x;
    s_draw_buffer[physical_y * LCD_PHYS_W + physical_x] = color;
}

static void fill_logical_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                              uint16_t color)
{
    /* Preserve the old unsigned endpoint semantics, including wrapped sums. */
    uint32_t x1 = x + w, y1 = y + h;
    if (s_draw_buffer == NULL || x1 <= x || y1 <= y ||
        x >= LCD_LOGICAL_W || y >= LCD_LOGICAL_H) return;
    if (x1 > LCD_LOGICAL_W) x1 = LCD_LOGICAL_W;
    if (y1 > LCD_LOGICAL_H) y1 = LCD_LOGICAL_H;
    typedef uint32_t alias_u32_t __attribute__((__may_alias__));
    const uint32_t pair = (uint32_t)color | ((uint32_t)color << 16);
    for (uint32_t xx = x; xx < x1; ++xx) {
        uint16_t *dst = s_draw_buffer + (size_t)xx * LCD_PHYS_W +
                        LCD_PHYS_W - y1;
        uint32_t count = y1 - y;
        if (((uintptr_t)dst & 2u) != 0u) {
            *dst++ = color;
            --count;
        }
        alias_u32_t *dst32 = (alias_u32_t *)dst;
        while (count >= 2u) {
            *dst32++ = pair;
            count -= 2u;
        }
        if (count != 0u) *(uint16_t *)dst32 = color;
    }
}

esp_err_t waveshare_game_hw_menu_begin(uint32_t background)
{
    esp_err_t err = begin_draw_buffer();
    if (err != ESP_OK) return err;
    s_game_fb_initialized[0] = false;
    s_game_fb_initialized[1] = false;
    s_border_offset[0] = s_border_offset[1] = UINT32_MAX;
    fill_logical_rect(0, 0, LCD_LOGICAL_W, LCD_LOGICAL_H,
                      menu_color(background));
    return ESP_OK;
}

esp_err_t waveshare_game_hw_menu_overlay_begin(void)
{
    if (s_display_mutex == NULL || s_panel == NULL ||
        xSemaphoreTake(s_display_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    if (s_menu_snapshot == NULL) {
        s_menu_snapshot = heap_caps_malloc(
            LCD_PHYS_W * LCD_PHYS_H * sizeof(*s_menu_snapshot),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_menu_snapshot == NULL) {
            xSemaphoreGive(s_display_mutex);
            return ESP_ERR_NO_MEM;
        }
    }
    if (begin_draw_buffer() != ESP_OK || s_active_fb > 1u ||
        s_framebuffers[s_active_fb] == NULL || s_draw_buffer == NULL) {
        s_draw_buffer = NULL;
        xSemaphoreGive(s_display_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    const size_t bytes = LCD_PHYS_W * LCD_PHYS_H * sizeof(*s_menu_snapshot);
    if (!s_menu_snapshot_valid) {
        const esp_err_t sync_err = esp_cache_msync(
            s_framebuffers[s_active_fb], bytes,
            ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
        if (sync_err != ESP_OK) {
            s_draw_buffer = NULL;
            xSemaphoreGive(s_display_mutex);
            return sync_err;
        }
        memcpy(s_menu_snapshot, s_framebuffers[s_active_fb], bytes);
        s_menu_snapshot_valid = true;
    }
    memcpy(s_draw_buffer, s_menu_snapshot, bytes);
    s_menu_overlay_lock_held = true;
    return ESP_OK;
}

void waveshare_game_hw_menu_pixel(uint32_t x, uint32_t y, uint32_t color)
{
    logical_pixel(x, y, menu_color(color));
}

void waveshare_game_hw_menu_rect(uint32_t x, uint32_t y, uint32_t w,
                                uint32_t h, uint32_t color)
{
    fill_logical_rect(x, y, w, h, menu_color(color));
}

void waveshare_game_hw_menu_round_rect(uint32_t x, uint32_t y, uint32_t w,
                                      uint32_t h, uint32_t radius,
                                      uint32_t color)
{
    const uint16_t pixel_color = menu_color(color);
    if (radius == 0 || radius * 2u > w || radius * 2u > h) {
        fill_logical_rect(x, y, w, h, pixel_color);
        return;
    }
    uint32_t x1 = x + w, y1 = y + h;
    if (s_draw_buffer == NULL || x1 <= x || y1 <= y ||
        x >= LCD_LOGICAL_W || y >= LCD_LOGICAL_H) return;
    if (x1 > LCD_LOGICAL_W) x1 = LCD_LOGICAL_W;
    if (y1 > LCD_LOGICAL_H) y1 = LCD_LOGICAL_H;
    const uint64_t radius_sq = (uint64_t)radius * radius;
    for (uint32_t px = x; px < x1; ++px) {
        const uint32_t local_x = px - x;
        uint64_t dx = 0;
        if (local_x < radius) dx = radius - local_x;
        else if (local_x >= w - radius)
            dx = local_x - ((uint64_t)w - radius - 1u);
        uint64_t low = dx == 0 ? radius : 0, high = radius;
        const uint64_t remaining_sq = radius_sq - dx * dx;
        while (low < high) {
            const uint64_t mid = low + (high - low + 1u) / 2u;
            if (mid * mid <= remaining_sq) low = mid;
            else high = mid - 1u;
        }
        const uint64_t inset = radius - low;
        const uint64_t start = (uint64_t)y + inset;
        uint64_t end = (uint64_t)y + h - inset;
        if (end > y1) end = y1;
        if (end > start)
            fill_logical_rect(px, (uint32_t)start, 1u,
                              (uint32_t)(end - start), pixel_color);
    }
}

void waveshare_game_hw_menu_circle(uint32_t cx, uint32_t cy,
                                  uint32_t radius, uint32_t color)
{
    circle(cx, cy, radius, menu_color(color));
}

esp_err_t waveshare_game_hw_menu_present(void)
{
    return present_draw_buffer();
}

esp_err_t waveshare_game_hw_menu_overlay_present(void)
{
    if (!s_menu_overlay_lock_held) return ESP_ERR_INVALID_STATE;
    const esp_err_t err = present_draw_buffer();
    if (err != ESP_OK) s_draw_buffer = NULL;
    s_menu_overlay_lock_held = false;
    xSemaphoreGive(s_display_mutex);
    return err;
}

esp_err_t waveshare_game_hw_menu_overlay_restore(void)
{
    if (s_menu_snapshot == NULL || !s_menu_snapshot_valid) return ESP_OK;
    esp_err_t err = waveshare_game_hw_menu_overlay_begin();
    if (err != ESP_OK) return err;
    err = waveshare_game_hw_menu_overlay_present();
    if (err == ESP_OK) {
        heap_caps_free(s_menu_snapshot);
        s_menu_snapshot = NULL;
        s_menu_snapshot_valid = false;
    }
    return err;
}

static __attribute__((unused)) void circle(uint32_t cx, uint32_t cy, uint32_t radius, uint16_t color)
{
    for (int32_t y = -(int32_t)radius; y <= (int32_t)radius; ++y) {
        for (int32_t x = -(int32_t)radius; x <= (int32_t)radius; ++x) {
            if (x * x + y * y <= (int32_t)(radius * radius))
                logical_pixel((uint32_t)((int32_t)cx + x),
                              (uint32_t)((int32_t)cy + y), color);
        }
    }
}

static void hud_round_rect_outline(uint32_t x, uint32_t y, uint32_t w,
                                   uint32_t h, uint32_t radius,
                                   uint16_t fill, uint16_t outline)
{
    (void)fill;
    gt_rrect_frame(x, y, w, h, radius, 2, outline, menu_color(gt_theme()->bg));
}

typedef struct {
    uint8_t cell_w;
    uint8_t cell_h;
    uint16_t packed_glyph_bytes;
    const uint8_t *advance;
    const uint8_t *width;
    const uint8_t *bitmap;
} snes_ui_font_t;

static bool snes_ui_get_font(uint8_t font_size, snes_ui_font_t *font)
{
    if (font == NULL) return false;
    if (font_size == 16u) {
        *font = (snes_ui_font_t){
            .cell_w = SNES_UI_FONT16_CELL_W,
            .cell_h = SNES_UI_FONT16_CELL_H,
            .packed_glyph_bytes = SNES_UI_FONT16_PACKED_GLYPH_BYTES,
            .advance = snes_ui_font16_advance,
            .width = snes_ui_font16_width,
            .bitmap = &snes_ui_font16_bitmap[0][0],
        };
        return true;
    }
    if (font_size == 18u) {
        *font = (snes_ui_font_t){
            .cell_w = SNES_UI_FONT18_CELL_W,
            .cell_h = SNES_UI_FONT18_CELL_H,
            .packed_glyph_bytes = SNES_UI_FONT18_PACKED_GLYPH_BYTES,
            .advance = snes_ui_font18_advance,
            .width = snes_ui_font18_width,
            .bitmap = &snes_ui_font18_bitmap[0][0],
        };
        return true;
    }
    return false;
}

static int snes_ui_glyph_index(char ch)
{
    if (ch == ' ') return 0;
    if (ch >= 'A' && ch <= 'Z') return 1 + ch - 'A';
    if (ch >= '0' && ch <= '9') return 27 + ch - '0';
    if (ch == '%') return 37;
    return -1;
}

static uint16_t blend_rgb565(uint16_t background, uint16_t foreground,
                             uint8_t coverage)
{
    if (coverage >= 15u) return foreground;
    if (coverage == 0u) return background;
    const uint32_t inv = 15u - coverage;
    const uint32_t r = ((((foreground >> 11) & 0x1fu) * coverage) +
                        (((background >> 11) & 0x1fu) * inv) + 7u) / 15u;
    const uint32_t g = ((((foreground >> 5) & 0x3fu) * coverage) +
                        (((background >> 5) & 0x3fu) * inv) + 7u) / 15u;
    const uint32_t b = (((foreground & 0x1fu) * coverage) +
                        ((background & 0x1fu) * inv) + 7u) / 15u;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static void logical_blend_pixel(uint32_t x, uint32_t y, uint16_t color,
                                uint8_t coverage)
{
    if (coverage == 0u || x >= LCD_LOGICAL_W || y >= LCD_LOGICAL_H ||
        s_draw_buffer == NULL) return;
    const uint32_t physical_x = LCD_PHYS_W - 1u - y;
    const uint32_t physical_y = x;
    uint16_t *pixel = &s_draw_buffer[physical_y * LCD_PHYS_W + physical_x];
    *pixel = blend_rgb565(*pixel, color, coverage);
}

uint32_t waveshare_game_hw_menu_text_width(const char *text, uint8_t font_size)
{
    snes_ui_font_t font;
    if (text == NULL || !snes_ui_get_font(font_size, &font)) return 0;
    uint32_t width = 0;
    for (const char *p = text; *p != '\0'; ++p) {
        const int glyph = snes_ui_glyph_index(*p);
        if (glyph >= 0) width += font.advance[glyph];
    }
    return width;
}

void waveshare_game_hw_menu_text(uint32_t x, uint32_t y, const char *text,
                                uint32_t color, uint8_t font_size)
{
    snes_ui_font_t font;
    if (text == NULL || !snes_ui_get_font(font_size, &font)) return;
    const uint16_t foreground = menu_color(color);
    for (const char *p = text; *p != '\0'; ++p) {
        const int glyph_index = snes_ui_glyph_index(*p);
        if (glyph_index < 0) continue;
        const uint8_t glyph_width = font.width[glyph_index];
        const uint8_t *bitmap = font.bitmap +
            (size_t)glyph_index * font.packed_glyph_bytes;
        for (uint32_t row = 0; row < font.cell_h; ++row) {
            for (uint32_t col = 0; col < glyph_width; ++col) {
                const uint32_t pixel_index = row * font.cell_w + col;
                const uint8_t packed = bitmap[pixel_index >> 1];
                const uint8_t coverage = (pixel_index & 1u) == 0u
                    ? (uint8_t)(packed >> 4) : (uint8_t)(packed & 0x0fu);
                logical_blend_pixel(x + col, y + row, foreground, coverage);
            }
        }
        x += font.advance[glyph_index];
    }
}

static void hud_draw_centered(uint32_t cx, uint32_t cy, const char *text,
                              uint8_t font_size)
{
    const uint32_t text_width = waveshare_game_hw_menu_text_width(text, font_size);
    const uint32_t text_height = font_size == 18u
        ? SNES_UI_FONT18_CELL_H : SNES_UI_FONT16_CELL_H;
    const uint32_t x = cx >= text_width / 2u ? cx - text_width / 2u : 0u;
    const uint32_t y = cy >= text_height / 2u ? cy - text_height / 2u + 1u : 1u;
    gt_hud_text(x, y, text, 0xF2F7FF, font_size);
}

static void hud_draw_centered_in_rect(uint32_t x, uint32_t y, uint32_t w,
                                      uint32_t h, const char *text,
                                      uint8_t font_size)
{
    const uint32_t text_width = waveshare_game_hw_menu_text_width(text, font_size);
    const uint32_t text_height = font_size == 18u
        ? SNES_UI_FONT18_CELL_H : SNES_UI_FONT16_CELL_H;
    const uint32_t text_x = x + (w > text_width ? (w - text_width) / 2u : 0u);
    const uint32_t text_y = y + (h > text_height ? (h - text_height) / 2u : 0u) + 1u;
    gt_hud_text(text_x, text_y, text, 0xF2F7FF, font_size);
}

static bool xbox_controller_connected(void)
{
    xbox_ble_snapshot_t snapshot;
    xbox_ble_host_snapshot(&snapshot);
    return snapshot.active_connection_count != 0u;
}

static __attribute__((unused)) void clear_rect_outside_game(uint32_t x, uint32_t y,
                                    uint32_t w, uint32_t h,
                                    uint32_t game_x, uint32_t game_y,
                                    uint32_t game_w, uint32_t game_h)
{
    const uint16_t background = rgb565(0, 0, 0);
    const uint32_t x_end = x + w;
    const uint32_t y_end = y + h;
    const uint32_t game_x_end = game_x + game_w;
    const uint32_t game_y_end = game_y + game_h;
    const uint32_t ix0 = x > game_x ? x : game_x;
    const uint32_t iy0 = y > game_y ? y : game_y;
    const uint32_t ix1 = x_end < game_x_end ? x_end : game_x_end;
    const uint32_t iy1 = y_end < game_y_end ? y_end : game_y_end;

    if (ix0 >= ix1 || iy0 >= iy1) {
        fill_logical_rect(x, y, w, h, background);
        return;
    }
    if (y < iy0) fill_logical_rect(x, y, w, iy0 - y, background);
    if (iy1 < y_end) fill_logical_rect(x, iy1, w, y_end - iy1, background);
    if (x < ix0) fill_logical_rect(x, iy0, ix0 - x, iy1 - iy0, background);
    if (ix1 < x_end) fill_logical_rect(ix1, iy0, x_end - ix1,
                                       iy1 - iy0, background);
}

static void draw_menu_button(void)
{
    const uint16_t tile = menu_color(GT_PANEL);
    const uint16_t border = menu_color(GT_BORDER);
    hud_round_rect_outline(SNES_HUD_MENU_X, SNES_HUD_BUTTON_TOP,
                           SNES_HUD_BUTTON_W, SNES_HUD_BUTTON_H, 7, tile, border);
    hud_draw_centered_in_rect(SNES_HUD_MENU_X, SNES_HUD_BUTTON_TOP,
                              SNES_HUD_BUTTON_W, SNES_HUD_BUTTON_H, "MENU", 16);
}

/* The touch gamepad (everything except MENU). */
static void draw_pad_controls(void)
{
    const uint16_t tile = menu_color(GT_PANEL);
    const uint16_t border = menu_color(GT_BORDER);
    const uint16_t halo = menu_color(gt_theme()->bg);

    /* D-pad: a continuous plus-shaped tile with a two-pixel cyan outline. */
    gt_plus_frame(GT_DPAD_CX, GT_DPAD_CY, GT_DPAD_HALF, GT_DPAD_ARM, 2, border, halo);

    /* Game Boy face buttons: B on the left, A on the right. */
    gt_ring(GT_PAIR_A_X, GT_PAIR_A_Y, GT_FACE_R, 2, border, halo);
    gt_ring(GT_PAIR_B_X, GT_PAIR_B_Y, GT_FACE_R, 2, border, halo);

    /* Match the shared NES/MD utility-button layout. */
    hud_round_rect_outline(SNES_HUD_SELECT_X, SNES_HUD_BUTTON_TOP,
                           SNES_HUD_BUTTON_W, SNES_HUD_BUTTON_H, 7, tile, border);
    hud_round_rect_outline(SNES_HUD_START_X, SNES_HUD_BUTTON_TOP,
                           SNES_HUD_BUTTON_W, SNES_HUD_BUTTON_H, 7, tile, border);

    hud_draw_centered(GT_PAIR_A_X, GT_PAIR_A_Y, "A", 16);
    hud_draw_centered(GT_PAIR_B_X, GT_PAIR_B_Y, "B", 16);
    hud_draw_centered_in_rect(SNES_HUD_SELECT_X, SNES_HUD_BUTTON_TOP,
                              SNES_HUD_BUTTON_W, SNES_HUD_BUTTON_H, "SELECT", 16);
    hud_draw_centered_in_rect(SNES_HUD_START_X, SNES_HUD_BUTTON_TOP,
                              SNES_HUD_BUTTON_W, SNES_HUD_BUTTON_H, "START", 16);
}

/* ---- cached touch-control overlay ----
 * Drawing the controls shape by shape costs several milliseconds, and it used to run on every
 * frame (the picture covers part of them). The shapes are drawn once into two scratch frames
 * (black and white background: a pixel that changed in either was written) and kept as pixel
 * lists per layer (MENU, pad):
 *   inside - lies over the game picture, replayed on every frame;
 *   margin - lies beside the picture, written once per framebuffer, and wiped once per
 *            framebuffer when a controller takes over (the game never repaints the margins). */
typedef struct {
    uint32_t offset;   /* index into the portrait framebuffer */
    uint16_t color;
} control_px_t;

typedef struct {
    control_px_t *inside;
    size_t inside_n;
    control_px_t *margin;
    size_t margin_n;
} control_layer_t;

enum { CTL_LAYER_MENU = 0, CTL_LAYER_PAD, CTL_LAYER_COUNT };
static control_layer_t s_ctl_layer[CTL_LAYER_COUNT];
static bool s_ctl_valid;
static uint32_t s_ctl_rect[4];       /* logical game picture: x, y, w, h */
static uint32_t s_ctl_style;         /* border and halo colours */
static uint32_t s_ctl_generation = 1;
/* Per framebuffer and layer: the generation of the margin pixels it holds (0 = none). */
static uint32_t s_ctl_margin_gen[CTL_LAYER_COUNT][3];
static int64_t s_ctl_retry_us;

static void control_cache_free(void)
{
    for (int i = 0; i < CTL_LAYER_COUNT; ++i) {
        heap_caps_free(s_ctl_layer[i].inside);
        heap_caps_free(s_ctl_layer[i].margin);
        s_ctl_layer[i] = (control_layer_t){0};
    }
    s_ctl_valid = false;
}

/* The margins of a framebuffer were wiped (or never drawn): draw them again. */
static void control_margins_invalidate(uint8_t fb_index)
{
    if (fb_index >= 3) return;
    for (int i = 0; i < CTL_LAYER_COUNT; ++i) s_ctl_margin_gen[i][fb_index] = 0;
}

static bool control_px_inside(size_t index, const uint32_t rect[4])
{
    const uint32_t lx = (uint32_t)(index / LCD_PHYS_W);
    const uint32_t ly = LCD_PHYS_W - 1u - (uint32_t)(index % LCD_PHYS_W);
    return lx >= rect[0] && lx < rect[0] + rect[2] && ly >= rect[1] && ly < rect[1] + rect[3];
}

static bool control_layer_build(control_layer_t *layer, void (*draw)(void), uint16_t *dark,
                                uint16_t *light, const uint32_t rect[4])
{
    const size_t pixels = (size_t)LCD_PHYS_W * LCD_PHYS_H;
    uint16_t *saved = s_draw_buffer;
    memset(dark, 0x00, pixels * sizeof(uint16_t));
    memset(light, 0xFF, pixels * sizeof(uint16_t));
    s_draw_buffer = dark;
    draw();
    s_draw_buffer = light;
    draw();
    s_draw_buffer = saved;

    size_t inside = 0, margin = 0;
    for (size_t i = 0; i < pixels; ++i) {
        if (dark[i] == 0x0000 && light[i] == 0xFFFF) continue;   /* never written */
        if (control_px_inside(i, rect)) ++inside; else ++margin;
    }
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    layer->inside = inside ? heap_caps_malloc(inside * sizeof(control_px_t), caps) : NULL;
    layer->margin = margin ? heap_caps_malloc(margin * sizeof(control_px_t), caps) : NULL;
    if ((inside && layer->inside == NULL) || (margin && layer->margin == NULL)) return false;
    for (size_t i = 0; i < pixels; ++i) {
        if (dark[i] == 0x0000 && light[i] == 0xFFFF) continue;
        /* Text edges are blended with the old pixel: keep the blend over black. */
        const control_px_t px = { .offset = (uint32_t)i, .color = dark[i] };
        if (control_px_inside(i, rect)) layer->inside[layer->inside_n++] = px;
        else layer->margin[layer->margin_n++] = px;
    }
    return true;
}

static bool control_cache_rebuild(const uint32_t rect[4], uint32_t style)
{
    control_cache_free();
    const size_t bytes = (size_t)LCD_PHYS_W * LCD_PHYS_H * sizeof(uint16_t);
    uint16_t *dark = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint16_t *light = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    bool ok = dark != NULL && light != NULL &&
              control_layer_build(&s_ctl_layer[CTL_LAYER_MENU], draw_menu_button, dark, light, rect) &&
              control_layer_build(&s_ctl_layer[CTL_LAYER_PAD], draw_pad_controls, dark, light, rect);
    heap_caps_free(dark);
    heap_caps_free(light);
    if (!ok) {
        control_cache_free();
        return false;
    }
    memcpy(s_ctl_rect, rect, sizeof(s_ctl_rect));
    s_ctl_style = style;
    s_ctl_valid = true;
    ++s_ctl_generation;
    /* The margins of the old layout must not stay on the other framebuffers. */
    memset(s_game_fb_initialized, 0, sizeof(s_game_fb_initialized));
    ESP_LOGI(TAG, "touch controls cached: pad %u+%u px, menu %u+%u px (picture %u,%u %ux%u)",
             (unsigned)s_ctl_layer[CTL_LAYER_PAD].inside_n, (unsigned)s_ctl_layer[CTL_LAYER_PAD].margin_n,
             (unsigned)s_ctl_layer[CTL_LAYER_MENU].inside_n, (unsigned)s_ctl_layer[CTL_LAYER_MENU].margin_n,
             (unsigned)rect[0], (unsigned)rect[1], (unsigned)rect[2], (unsigned)rect[3]);
    return true;
}

static inline void control_replay(uint16_t *fb, const control_px_t *list, size_t count)
{
    for (size_t i = 0; i < count; ++i) fb[list[i].offset] = list[i].color;
}

static inline void control_wipe(uint16_t *fb, const control_px_t *list, size_t count)
{
    for (size_t i = 0; i < count; ++i) fb[list[i].offset] = 0;
}

/* Draws the touch controls over the finished game frame in s_draw_buffer. (game_x, game_y,
 * game_w, game_h) is the game picture in logical coordinates: the controls outside it are not
 * repainted by the game, so they are written once and wiped once when a controller connects. */
static void draw_game_controls(uint32_t game_x, uint32_t game_y, uint32_t game_w, uint32_t game_h)
{
    gt_stick_message_draw();
    const bool connected = xbox_controller_connected();
    const uint32_t rect[4] = {game_x, game_y, game_w, game_h};
    const uint32_t style = ((uint32_t)menu_color(GT_BORDER) << 16) | menu_color(gt_theme()->bg);
    if (!s_ctl_valid || memcmp(rect, s_ctl_rect, sizeof(rect)) != 0 || style != s_ctl_style) {
        const int64_t now = esp_timer_get_time();
        if (now < s_ctl_retry_us || !control_cache_rebuild(rect, style)) {
            /* Out of memory: fall back to drawing the shapes every frame. */
            s_ctl_retry_us = now + 2000000;
            draw_menu_button();
            if (!connected) draw_pad_controls();
            return;
        }
    }
    uint16_t *fb = s_draw_buffer;
    const uint8_t fb_index = s_render_fb < 3 ? s_render_fb : 0;
    for (int layer = 0; layer < CTL_LAYER_COUNT; ++layer) {
        const control_layer_t *l = &s_ctl_layer[layer];
        uint32_t *marker = &s_ctl_margin_gen[layer][fb_index];
        if (layer == CTL_LAYER_MENU || !connected) {
            control_replay(fb, l->inside, l->inside_n);
            if (*marker != s_ctl_generation) {
                control_replay(fb, l->margin, l->margin_n);
                *marker = s_ctl_generation;
            }
        } else if (*marker == s_ctl_generation) {
            control_wipe(fb, l->margin, l->margin_n);   /* a controller took over */
            *marker = 0;
        }
    }
}

static uint8_t hud_glyph(char c, uint8_t row)
{
    static const uint8_t digits[10][5] = {
        {7, 5, 5, 5, 7}, {2, 6, 2, 2, 7}, {7, 1, 7, 4, 7},
        {7, 1, 7, 1, 7}, {5, 5, 7, 1, 1}, {7, 4, 7, 1, 7},
        {7, 4, 7, 5, 7}, {7, 1, 1, 1, 1}, {7, 5, 7, 5, 7},
        {7, 5, 7, 1, 7},
    };
    if (row >= 5) return 0;
    if (c >= '0' && c <= '9') return digits[c - '0'][row];
    switch (c) {
    case 'M': { const uint8_t g[] = {5, 7, 7, 5, 5}; return g[row]; }
    case 'N': { const uint8_t g[] = {5, 7, 7, 7, 5}; return g[row]; }
    case 'F': { const uint8_t g[] = {7, 4, 6, 4, 4}; return g[row]; }
    case 'P': { const uint8_t g[] = {6, 5, 6, 4, 4}; return g[row]; }
    case 'S': { const uint8_t g[] = {7, 4, 7, 1, 7}; return g[row]; }
    case 'E': { const uint8_t g[] = {7, 4, 6, 4, 7}; return g[row]; }
    case 'C': { const uint8_t g[] = {7, 4, 4, 4, 7}; return g[row]; }
    case 'T': { const uint8_t g[] = {7, 2, 2, 2, 2}; return g[row]; }
    case 'A': { const uint8_t g[] = {2, 5, 7, 5, 5}; return g[row]; }
    case 'R': { const uint8_t g[] = {6, 5, 6, 5, 5}; return g[row]; }
    case 'B': { const uint8_t g[] = {6, 5, 6, 5, 6}; return g[row]; }
    case 'X': { const uint8_t g[] = {5, 5, 2, 5, 5}; return g[row]; }
    case 'Y': { const uint8_t g[] = {5, 5, 2, 2, 2}; return g[row]; }
    case 'L': { const uint8_t g[] = {4, 4, 4, 4, 7}; return g[row]; }
    case 'U': { const uint8_t g[] = {5, 5, 5, 5, 7}; return g[row]; }
    case 'V': { const uint8_t g[] = {5, 5, 5, 5, 2}; return g[row]; }
    case 'O': { const uint8_t g[] = {7, 5, 5, 5, 7}; return g[row]; }
    case '%': { const uint8_t g[] = {5, 1, 2, 4, 5}; return g[row]; }
    default: return 0;
    }
}

static void hud_text_scaled(uint32_t x, uint32_t y, const char *text,
                            uint16_t color, uint32_t scale)
{
    for (; *text != '\0'; ++text, x += 4u * scale) {
        for (uint8_t row = 0; row < 5; ++row) {
            const uint8_t bits = hud_glyph(*text, row);
            for (uint8_t col = 0; col < 3; ++col) {
                if ((bits & (1u << (2u - col))) != 0) {
                    fill_logical_rect(x + col * scale, y + row * scale,
                                      scale, scale, color);
                }
            }
        }
    }
}

static void draw_volume_slider(uint8_t fb_index)
{
    fill_logical_rect(VOLUME_PANEL_X, VOLUME_PANEL_Y,
                      VOLUME_PANEL_W, VOLUME_PANEL_H, rgb565(18, 25, 38));
    hud_text_scaled(VOLUME_PANEL_X + 2u, VOLUME_PANEL_Y + 7u, "VOL",
                    rgb565(230, 240, 255), 1);
    fill_logical_rect(VOLUME_TRACK_X, VOLUME_TRACK_Y,
                      VOLUME_TRACK_W, VOLUME_TRACK_H, rgb565(65, 75, 90));
    const uint32_t fill_height = (VOLUME_TRACK_H * s_volume_percent) / 100u;
    fill_logical_rect(VOLUME_TRACK_X, VOLUME_TRACK_Y + VOLUME_TRACK_H - fill_height,
                      VOLUME_TRACK_W, fill_height, rgb565(50, 200, 150));
    s_hud_volume[fb_index] = s_volume_percent;
}

static void lcd_perf_record(lcd_perf_metric_t metric, uint32_t elapsed_us)
{
    if ((unsigned)metric >= LCD_PERF_COUNT) return;
    lcd_perf_stat_t *stat = &s_lcd_perf[metric];
    stat->total_us += elapsed_us;
    ++stat->count;
    if (elapsed_us > stat->max_us) stat->max_us = elapsed_us;
}

/* Writes a whole frame back from the cache in pieces. esp_cache_msync holds the interrupts off for
 * the whole range it is given: about 0.4 ms for a 768 KB frame (measured 12-24 in the assistant with
 * an interrupt latency probe; 0.14 ms in 32 KB pieces). The display driver has to restart its transfer
 * from an interrupt within the vertical blanking, about 0.85 ms, and a late restart shows as one blue
 * frame: the pieces leave more room for whatever else delays that interrupt. The 3.6 ms maximum that
 * LCD_PERF once printed for this call is wall time and includes task switches. */
static esp_err_t cache_writeback_frame(void *buffer)
{
    const size_t bytes = LCD_PHYS_W * LCD_PHYS_H * sizeof(uint16_t);
    const size_t piece = 32u * 1024u;
    for (size_t offset = 0; offset < bytes; offset += piece) {
        const size_t len = bytes - offset < piece ? bytes - offset : piece;
        const esp_err_t err = esp_cache_msync((uint8_t *)buffer + offset, len,
                                              ESP_CACHE_MSYNC_FLAG_DIR_C2M |
                                                  ESP_CACHE_MSYNC_FLAG_TYPE_DATA |
                                                  ESP_CACHE_MSYNC_FLAG_UNALIGNED);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static esp_err_t present_draw_buffer(void)
{
    if (s_draw_buffer == NULL || s_panel == NULL) return ESP_ERR_INVALID_STATE;
    const int64_t cache_start_us = esp_timer_get_time();
    esp_err_t err = cache_writeback_frame(s_draw_buffer);
    const uint32_t cache_us =
        (uint32_t)(esp_timer_get_time() - cache_start_us);
    lcd_perf_record(LCD_PERF_CACHE_SYNC, cache_us);
    if (err != ESP_OK) return err;
    const int64_t submit_start_us = esp_timer_get_time();
    s_fb_requested = s_render_fb;
    if (s_fb_switch_done != NULL) {
        (void)xSemaphoreTake(s_fb_switch_done, 0);
        s_fb_switch_pending = true;
    }
    err = esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_PHYS_W, LCD_PHYS_H,
                                    s_draw_buffer);
    if (err != ESP_OK) s_fb_switch_pending = false;
    lcd_perf_record(LCD_PERF_SUBMIT,
                    (uint32_t)(esp_timer_get_time() - submit_start_us));
    if (err == ESP_OK) {
        s_active_fb = s_render_fb;
        s_draw_buffer = NULL;
        s_backlight_forced_off = false;
        apply_backlight_level();
    }
    return err;
}

static esp_err_t begin_draw_buffer(void)
{
    if (s_fb_switch_done != NULL) {
        const int64_t wait_start_us = esp_timer_get_time();
        /* Wait until the last submitted framebuffer is on screen, so the
           other one is no longer read by the display. */
        while (s_fb_switch_pending) {
            if (xSemaphoreTake(s_fb_switch_done, pdMS_TO_TICKS(100)) != pdTRUE &&
                s_fb_switch_pending) {
                ++s_fb_switch_timeouts;
                ESP_LOGW(TAG, "LCD framebuffer switch wait timed out (%u)",
                         (unsigned)s_fb_switch_timeouts);
                s_fb_switch_pending = false;
            }
        }
        lcd_perf_record(LCD_PERF_VSYNC_WAIT,
                        (uint32_t)(esp_timer_get_time() - wait_start_us));
    } else if (s_vsync != NULL) {
        const int64_t wait_start_us = esp_timer_get_time();
        const BaseType_t got_boundary =
            xSemaphoreTake(s_vsync, pdMS_TO_TICKS(100));
        lcd_perf_record(LCD_PERF_VSYNC_WAIT,
                        (uint32_t)(esp_timer_get_time() - wait_start_us));
        if (got_boundary != pdTRUE) {
            ++s_lcd_vsync_timeouts;
            ESP_LOGW(TAG, "LCD frame boundary wait timed out; drawing into inactive framebuffer");
        }
    }
    s_render_fb = (uint8_t)(1u - s_active_fb);
    s_draw_buffer = s_framebuffers[s_render_fb];
    return s_draw_buffer != NULL ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static uint32_t lcd_perf_average(lcd_perf_metric_t metric)
{
    const lcd_perf_stat_t *stat = &s_lcd_perf[metric];
    return stat->count == 0 ? 0 : (uint32_t)(stat->total_us / stat->count);
}

static void lcd_perf_log_if_due(void)
{
    const int64_t now_us = esp_timer_get_time();
    if (s_lcd_perf_epoch_us == 0) {
        s_lcd_perf_epoch_us = now_us;
        return;
    }
    const int64_t window_us = now_us - s_lcd_perf_epoch_us;
    if (window_us < PERF_LOG_INTERVAL_US) return;
    const uint32_t fps = (uint32_t)
        (((uint64_t)s_lcd_perf_frames * 1000000u) / (uint64_t)window_us);
    ESP_LOGI(TAG,
             "LCD_PERF display_fps=%u vsync_wait_us_avg/max=%u/%u "
             "scale_map_write_us_avg/max=%u/%u ppa_config_us_avg/max=%u/%u "
             "ppa_submit_us_avg/max=%u/%u ppa_complete_wait_us_avg/max=%u/%u "
             "sharp_scale_us_avg/max=%u/%u overlay_us_avg/max=%u/%u "
             "cache_sync_us_avg/max=%u/%u lcd_submit_us_avg/max=%u/%u "
             "video_cb_us_avg/max=%u/%u frame_interval_us_avg/max=%u/%u "
             "vsync_timeouts=%u",
             fps,
             lcd_perf_average(LCD_PERF_VSYNC_WAIT),
             s_lcd_perf[LCD_PERF_VSYNC_WAIT].max_us,
             lcd_perf_average(LCD_PERF_SCALE_MAP_WRITE),
             s_lcd_perf[LCD_PERF_SCALE_MAP_WRITE].max_us,
             lcd_perf_average(LCD_PERF_PPA_CONFIG),
             s_lcd_perf[LCD_PERF_PPA_CONFIG].max_us,
             lcd_perf_average(LCD_PERF_PPA_SUBMIT),
             s_lcd_perf[LCD_PERF_PPA_SUBMIT].max_us,
             lcd_perf_average(LCD_PERF_PPA_WAIT),
             s_lcd_perf[LCD_PERF_PPA_WAIT].max_us,
             lcd_perf_average(LCD_PERF_SHARP_SCALE),
             s_lcd_perf[LCD_PERF_SHARP_SCALE].max_us,
             lcd_perf_average(LCD_PERF_OVERLAY),
             s_lcd_perf[LCD_PERF_OVERLAY].max_us,
             lcd_perf_average(LCD_PERF_CACHE_SYNC),
             s_lcd_perf[LCD_PERF_CACHE_SYNC].max_us,
             lcd_perf_average(LCD_PERF_SUBMIT),
             s_lcd_perf[LCD_PERF_SUBMIT].max_us,
             lcd_perf_average(LCD_PERF_CALLBACK),
             s_lcd_perf[LCD_PERF_CALLBACK].max_us,
             lcd_perf_average(LCD_PERF_INTERVAL),
             s_lcd_perf[LCD_PERF_INTERVAL].max_us,
             (unsigned)s_lcd_vsync_timeouts);
    memset(s_lcd_perf, 0, sizeof(s_lcd_perf));
    s_lcd_perf_frames = 0;
    s_lcd_vsync_timeouts = 0;
    s_lcd_perf_epoch_us = now_us;
}

void waveshare_game_hw_show_error(esp_err_t error)
{
    if (begin_draw_buffer() != ESP_OK) return;
    fill_logical_rect(0, 0, LCD_LOGICAL_W, LCD_LOGICAL_H, rgb565(16, 24, 39));
    fill_logical_rect(0, 0, LCD_LOGICAL_W, 40, rgb565(220, 0, 0));
    const uint32_t code = (uint32_t)error;
    for (uint32_t bit = 0; bit < 16; ++bit) {
        const uint16_t color = (code & (1u << bit)) != 0
                                   ? rgb565(255, 255, 255)
                                   : rgb565(32, 0, 0);
        fill_logical_rect(320u + bit * 10u, 12, 8, 16, color);
    }
    esp_err_t sync_err = present_draw_buffer();
    if (sync_err != ESP_OK) {
        ESP_LOGE(TAG, "Error screen cache sync failed: %s",
                 esp_err_to_name(sync_err));
    }
}

/* Sharp (integer nearest-neighbour) 2x scaling, as in the GBA and MD ports.
 * The PPA SRM scaler is bilinear only, which blurs pixel art. In sharp mode
 * the PPA rotates the frame (scale 1.0, an exact copy) into a PSRAM buffer;
 * this display task (core 1) doubles every pixel into 16 framebuffer rows at
 * a time in internal RAM, and GDMA copies each chunk into the framebuffer
 * while the next one is expanded. Writing the image from the CPU instead
 * would stream ~490 KB per frame through the PSRAM cache shared with the
 * emulation core. When GDMA cannot take a copy (no DMA RAM for its link
 * list), the PPA copies the same frame from the same chunks. */
#define SNES_SHARP_SRC_W 256u      /* rotated: chunk rows come from here */
#define SNES_SHARP_MAX_LINES 240u  /* rotated width */
#define SNES_SHARP_CHUNK_ROWS 8u   /* rotated rows per chunk = 16 fb rows */
#define SNES_SHARP_CHUNK_FB_ROWS (2u * SNES_SHARP_CHUNK_ROWS)
#define SNES_SHARP_CHUNK_PIXELS (SNES_SHARP_CHUNK_FB_ROWS * LCD_PHYS_W)
#define SNES_SHARP_CHUNK_BYTES (SNES_SHARP_CHUNK_PIXELS * sizeof(uint16_t))
#define SNES_SHARP_ALIGN 128u
#define SNES_SHARP_NVS_NAMESPACE "snes"
#define SNES_SHARP_NVS_KEY "sharp_pixels"

static volatile bool s_snes_sharp_pixels;
static bool s_snes_sharp_unavailable;
static uint16_t *s_snes_rotated;
static size_t s_snes_rotated_size;
static uint16_t *s_snes_chunk[2];
/* Geometry the chunk side columns were last cleared for. */
static uint32_t s_snes_chunk_x = UINT32_MAX, s_snes_chunk_w = UINT32_MAX;
static uint32_t s_snes_sharp_failures;
static bool s_snes_chunks_internal;
static async_memcpy_handle_t s_snes_mcp;
static SemaphoreHandle_t s_snes_mcp_done;

static bool IRAM_ATTR snes_sharp_dma_done(async_memcpy_handle_t mcp,
                                          async_memcpy_event_t *event, void *arg)
{
    (void)mcp;
    (void)event;
    (void)arg;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_snes_mcp_done, &woken);
    return woken == pdTRUE;
}

static void snes_sharp_install_gdma(void)
{
    s_snes_mcp_done = xSemaphoreCreateCounting(2, 0);
    async_memcpy_config_t config = ASYNC_MEMCPY_DEFAULT_CONFIG();
    config.backlog = 4;
    config.dma_burst_size = 64;
    if (s_snes_mcp_done != NULL &&
        esp_async_memcpy_install_gdma_axi(&config, &s_snes_mcp) == ESP_OK) {
        /* A copy without DMA RAM for its link list falls back to the PPA;
           the driver's own error line per copy would block on the console. */
        esp_log_level_set("async_mcp.gdma", ESP_LOG_NONE);
        return;
    }
    s_snes_mcp = NULL;
    if (s_snes_mcp_done != NULL) vSemaphoreDelete(s_snes_mcp_done);
    s_snes_mcp_done = NULL;
}

bool waveshare_game_hw_sharp_pixels(void)
{
    return s_snes_sharp_pixels;
}

void waveshare_game_hw_set_sharp_pixels(bool enabled)
{
    if (s_snes_sharp_pixels != enabled)
        ESP_LOGI(TAG, "SNES_SCALE mode=%s", enabled ? "sharp" : "bilinear");
    s_snes_sharp_pixels = enabled;
    nvs_handle_t handle;
    esp_err_t err = nvs_open(SNES_SHARP_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, SNES_SHARP_NVS_KEY, enabled ? 1u : 0u);
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }
    if (err != ESP_OK)
        ESP_LOGW(TAG, "Could not save %s/%s: %s", SNES_SHARP_NVS_NAMESPACE,
                 SNES_SHARP_NVS_KEY, esp_err_to_name(err));
}

static void load_sharp_pixels(void)
{
    nvs_handle_t handle;
    uint8_t value = 0;
    if (nvs_open(SNES_SHARP_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        (void)nvs_get_u8(handle, SNES_SHARP_NVS_KEY, &value);
        nvs_close(handle);
    }
    s_snes_sharp_pixels = value != 0;
    ESP_LOGI(TAG, "SNES_SCALE mode=%s (saved)",
             s_snes_sharp_pixels ? "sharp" : "bilinear");
}

static bool snes_sharp_ready(void)
{
    if (s_snes_rotated != NULL) return true;
    if (s_snes_sharp_unavailable) return false;
    s_snes_rotated_size = (SNES_SHARP_MAX_LINES * SNES_SHARP_SRC_W * sizeof(uint16_t) +
                           SNES_SHARP_ALIGN - 1u) & ~(SNES_SHARP_ALIGN - 1u);
    for (unsigned i = 0; i < 2u; ++i)
        s_snes_chunk[i] = heap_caps_aligned_calloc(SNES_SHARP_ALIGN, 1,
                SNES_SHARP_CHUNK_BYTES,
                MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    s_snes_chunks_internal = s_snes_chunk[0] != NULL && s_snes_chunk[1] != NULL;
    if (s_snes_chunks_internal) snes_sharp_install_gdma();
    if (!s_snes_chunks_internal) {
        heap_caps_free(s_snes_chunk[0]);
        heap_caps_free(s_snes_chunk[1]);
        for (unsigned i = 0; i < 2u; ++i)
            s_snes_chunk[i] = heap_caps_aligned_calloc(SNES_SHARP_ALIGN, 1,
                    SNES_SHARP_CHUNK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    }
    uint16_t *rotated = heap_caps_aligned_calloc(SNES_SHARP_ALIGN, 1,
            s_snes_rotated_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (s_snes_chunk[0] == NULL || s_snes_chunk[1] == NULL || rotated == NULL) {
        heap_caps_free(s_snes_chunk[0]);
        heap_caps_free(s_snes_chunk[1]);
        heap_caps_free(rotated);
        s_snes_chunk[0] = s_snes_chunk[1] = NULL;
        s_snes_sharp_unavailable = true;
        ESP_LOGW(TAG, "SNES sharp scaling unavailable: no buffers; using bilinear");
        return false;
    }
    s_snes_rotated = rotated;
    ESP_LOGI(TAG, "SNES sharp scaling ready: copy=%s internal free=%u largest=%u",
             s_snes_mcp != NULL ? "gdma_internal+ppa_fallback" :
             s_snes_chunks_internal ? "ppa_internal" : "ppa_psram",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return true;
}

/* Expand rotated rows [first, first + SNES_SHARP_CHUNK_ROWS) into chunk:
 * each pixel becomes 2x2 at columns [x, x + 2 * w) of two framebuffer rows.
 * The columns outside stay black (cleared when the geometry changes). */
static void snes_expand_chunk(uint16_t *chunk, const uint16_t *rotated,
                              uint32_t w, uint32_t first, uint32_t x)
{
    for (uint32_t r = 0; r < SNES_SHARP_CHUNK_ROWS; ++r) {
        const uint16_t *src = rotated + (first + r) * w;
        uint16_t *row0 = chunk + r * 2u * LCD_PHYS_W;
        if ((x & 1u) == 0u) {
            uint32_t *dst = (uint32_t *)(row0 + x);
            for (uint32_t c = 0; c < w; ++c) {
                const uint32_t a = src[c];
                dst[c] = a | (a << 16);
            }
        } else {
            /* 239-line frames sit at an odd column. */
            uint16_t *dst = row0 + x;
            for (uint32_t c = 0; c < w; ++c)
                dst[2u * c] = dst[2u * c + 1u] = src[c];
        }
        memcpy(row0 + LCD_PHYS_W, row0, LCD_PHYS_W * sizeof(uint16_t));
    }
}

/* Copy one expanded chunk into framebuffer rows starting at fb_row. */
static esp_err_t snes_sharp_copy_chunk(uint16_t *fb, const uint16_t *chunk,
                                       uint32_t fb_row)
{
    const ppa_srm_oper_config_t config = {
        .in = {
            .buffer = chunk,
            .pic_w = LCD_PHYS_W,
            .pic_h = SNES_SHARP_CHUNK_FB_ROWS,
            .block_w = LCD_PHYS_W,
            .block_h = SNES_SHARP_CHUNK_FB_ROWS,
            .block_offset_x = 0,
            .block_offset_y = 0,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = fb,
            .buffer_size = LCD_PHYS_W * LCD_PHYS_H * sizeof(uint16_t),
            .pic_w = LCD_PHYS_W,
            .pic_h = LCD_PHYS_H,
            .block_offset_x = 0,
            .block_offset_y = fb_row,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x = 1.0f,
        .scale_y = 1.0f,
        .mode = PPA_TRANS_MODE_NON_BLOCKING,
        .alpha_update_mode = PPA_ALPHA_NO_CHANGE,
    };
    (void)xSemaphoreTake(s_ppa_done, 0);
    return ppa_do_scale_rotate_mirror(s_ppa_srm, &config);
}

static void snes_sharp_failed(const char *stage, esp_err_t err,
                              const char *fallback)
{
    /* Rate-limit: a persistent failure would otherwise log every frame. */
    if ((s_snes_sharp_failures++ % 300u) == 0u)
        ESP_LOGW(TAG, "SNES sharp %s failed: %s; %s (count=%u)", stage,
                 esp_err_to_name(err), fallback, (unsigned)s_snes_sharp_failures);
}

/* Draw the 256 x lines frame into fb with exact 2x pixels, rotated like the
 * bilinear path (columns from x, rows from NES_X). ESP_OK when drawn; any
 * error lets the caller use the bilinear PPA path for the whole frame. */
static esp_err_t snes_present_sharp(const uint16_t *pixels, uint32_t lines,
                                    uint16_t *fb, uint32_t x)
{
    const uint32_t w = lines;             /* rotated width */
    const uint32_t h = SNES_SHARP_SRC_W;  /* rotated height */
    if (w > SNES_SHARP_MAX_LINES || x + 2u * w > LCD_PHYS_W ||
        NES_X + 2u * h > LCD_PHYS_H)
        return ESP_ERR_INVALID_SIZE;
    if (!snes_sharp_ready()) return ESP_ERR_NO_MEM;

    const ppa_srm_oper_config_t config = {
        .in = {
            .buffer = pixels,
            .pic_w = SNES_SHARP_SRC_W,
            .pic_h = lines,
            .block_w = SNES_SHARP_SRC_W,
            .block_h = lines,
            .block_offset_x = 0,
            .block_offset_y = 0,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = s_snes_rotated,
            .buffer_size = s_snes_rotated_size,
            .pic_w = w,
            .pic_h = h,
            .block_offset_x = 0,
            .block_offset_y = 0,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_270,
        .scale_x = 1.0f,
        .scale_y = 1.0f,
        .mode = PPA_TRANS_MODE_NON_BLOCKING,
        .alpha_update_mode = PPA_ALPHA_NO_CHANGE,
    };
    (void)xSemaphoreTake(s_ppa_done, 0);
    esp_err_t err = ppa_do_scale_rotate_mirror(s_ppa_srm, &config);
    if (err != ESP_OK) {
        snes_sharp_failed("rotate", err, "bilinear frame");
        return err;
    }
    (void)xSemaphoreTake(s_ppa_done, portMAX_DELAY);
    /* The driver invalidates the output before DMA; invalidate again so no
     * line prefetched during the transfer is read stale. */
    (void)esp_cache_msync(s_snes_rotated, s_snes_rotated_size,
                          ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);

    if (x != s_snes_chunk_x || w != s_snes_chunk_w) {
        memset(s_snes_chunk[0], 0, SNES_SHARP_CHUNK_BYTES);
        memset(s_snes_chunk[1], 0, SNES_SHARP_CHUNK_BYTES);
        s_snes_chunk_x = x;
        s_snes_chunk_w = w;
    }
    const uint32_t chunks = h / SNES_SHARP_CHUNK_ROWS;
    uint16_t *const active = fb + (size_t)NES_X * LCD_PHYS_W;
    const size_t active_bytes = (size_t)h * 2u * LCD_PHYS_W * sizeof(uint16_t);
    if (s_snes_mcp != NULL && ((uintptr_t)active % SNES_SHARP_ALIGN) == 0) {
        /* GDMA: expand chunk k + 1 while chunk k is copied; at most two
           copies in flight, one per chunk buffer, completed in order. */
        unsigned in_flight = 0;
        for (uint32_t k = 0; k < chunks; ++k) {
            uint16_t *chunk = s_snes_chunk[k & 1u];
            if (in_flight == 2u) {
                (void)xSemaphoreTake(s_snes_mcp_done, portMAX_DELAY);
                --in_flight;
            }
            snes_expand_chunk(chunk, s_snes_rotated, w, k * SNES_SHARP_CHUNK_ROWS, x);
            err = esp_async_memcpy(s_snes_mcp, active + k * SNES_SHARP_CHUNK_PIXELS,
                                   chunk, SNES_SHARP_CHUNK_BYTES,
                                   snes_sharp_dma_done, NULL);
            if (err != ESP_OK) break;
            ++in_flight;
        }
        while (in_flight > 0u) {
            (void)xSemaphoreTake(s_snes_mcp_done, portMAX_DELAY);
            --in_flight;
        }
        if (err == ESP_OK) {
            (void)esp_cache_msync(active, active_bytes,
                                  ESP_CACHE_MSYNC_FLAG_DIR_M2C |
                                      ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
            return ESP_OK;
        }
        /* No DMA RAM for a link list: copy this whole frame with the PPA. */
        snes_sharp_failed("gdma copy", err, "PPA copies this frame");
        err = ESP_OK;
    }
    /* PPA: expand chunk k + 1 while the PPA copies chunk k. The PPA takes one
       transaction at a time; it writes back the chunk from the cache before
       reading it. */
    bool copying = false;
    for (uint32_t k = 0; k < chunks; ++k) {
        uint16_t *chunk = s_snes_chunk[k & 1u];
        snes_expand_chunk(chunk, s_snes_rotated, w, k * SNES_SHARP_CHUNK_ROWS, x);
        if (copying) (void)xSemaphoreTake(s_ppa_done, portMAX_DELAY);
        copying = false;
        err = snes_sharp_copy_chunk(fb, chunk, NES_X + k * SNES_SHARP_CHUNK_FB_ROWS);
        if (err != ESP_OK) break;
        copying = true;
    }
    if (copying) (void)xSemaphoreTake(s_ppa_done, portMAX_DELAY);
    if (err != ESP_OK) {
        snes_sharp_failed("copy", err, "bilinear frame");
        return err;
    }
    /* The overlays drawn next read and write this area through the cache. */
    (void)esp_cache_msync(active, active_bytes,
                          ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
    return ESP_OK;
}

static int display_frame_internal(void *context, const uint16_t *pixels,
                                  uint32_t width, uint32_t height,
                                  uint32_t stride, bool allow_ppa)
{
    (void)context;
    const int64_t callback_start_us = esp_timer_get_time();
    if (pixels == NULL || width != 256 ||
        (height != 224 && height != 239 && height != 240) || stride < width)
        return ESP_ERR_INVALID_ARG;
    if (s_display_mutex == NULL ||
        xSemaphoreTake(s_display_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    /* Render only into the inactive DSI framebuffer; the panel continues
     * scanning the active framebuffer until the complete new image is ready. */
    if (begin_draw_buffer() != ESP_OK) {
        xSemaphoreGive(s_display_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    uint16_t *fb = s_draw_buffer;
    if (!s_game_fb_initialized[s_render_fb]) {
        memset(fb, 0, LCD_PHYS_W * LCD_PHYS_H * sizeof(uint16_t));
        s_game_fb_initialized[s_render_fb] = true;
        s_hud_volume[s_render_fb] = UINT8_MAX;
        control_margins_invalidate(s_render_fb);
    }

    const int64_t scale_start_us = esp_timer_get_time();
    bool used_ppa = false;
    const uint32_t offset_x = (LCD_PHYS_W - height * 2u) / 2u;
    const uint32_t bottom_x = offset_x + height * 2u;
    /* The columns beside the picture hold only overlays redrawn every frame
       (or cleared by draw_game_controls); black them once per framebuffer,
       and again when the picture height (224/239 lines) changes, instead of
       ~50 KB of CPU writes through the shared PSRAM cache every frame. */
    if (s_border_offset[s_render_fb] != offset_x) {
        for (uint32_t y = 0; y < LCD_PHYS_H; ++y) {
            uint16_t *row = fb + y * LCD_PHYS_W;
            if (offset_x != 0) memset(row, 0, offset_x * sizeof(uint16_t));
            if (bottom_x < LCD_PHYS_W)
                memset(row + bottom_x, 0,
                       (LCD_PHYS_W - bottom_x) * sizeof(uint16_t));
        }
        s_border_offset[s_render_fb] = offset_x;
        control_margins_invalidate(s_render_fb);
    }

    if (allow_ppa && s_snes_sharp_pixels && s_ppa_srm != NULL &&
        s_ppa_done != NULL && stride == width &&
        snes_present_sharp(pixels, height, fb, offset_x) == ESP_OK)
        used_ppa = true;
    if (!used_ppa && allow_ppa && s_ppa_srm != NULL && s_ppa_done != NULL &&
        stride == width) {
        /* Rotate and 2x-scale directly into the inactive LCD framebuffer.
         * This removes the intermediate image and the CPU pixel-duplication
         * pass; the PPA's SRM scaling is bilinear, so verify pixel-art
         * sharpness on hardware before keeping this path in production. */
        const int64_t config_start_us = esp_timer_get_time();
        const ppa_srm_oper_config_t config = {
            .in = {
                .buffer = pixels,
                .pic_w = width,
                .pic_h = height,
                .block_w = width,
                .block_h = height,
                .block_offset_y = 0,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
            },
            .out = {
                .buffer = fb,
                .buffer_size = LCD_PHYS_W * LCD_PHYS_H * sizeof(uint16_t),
                .pic_w = LCD_PHYS_W,
                .pic_h = LCD_PHYS_H,
                .block_offset_x = offset_x,
                .block_offset_y = NES_X,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
            },
            .rotation_angle = PPA_SRM_ROTATION_ANGLE_270,
            .scale_x = 2.0f,
            .scale_y = 2.0f,
            .mode = PPA_TRANS_MODE_NON_BLOCKING,
            .alpha_update_mode = PPA_ALPHA_NO_CHANGE,
        };
        lcd_perf_record(LCD_PERF_PPA_CONFIG,
                        (uint32_t)(esp_timer_get_time() - config_start_us));
        (void)xSemaphoreTake(s_ppa_done, 0);
        const int64_t submit_start_us = esp_timer_get_time();
        const esp_err_t ppa_err = ppa_do_scale_rotate_mirror(s_ppa_srm, &config);
        lcd_perf_record(LCD_PERF_PPA_SUBMIT,
                        (uint32_t)(esp_timer_get_time() - submit_start_us));
        if (ppa_err == ESP_OK) {
            const int64_t wait_start_us = esp_timer_get_time();
            (void)xSemaphoreTake(s_ppa_done, portMAX_DELAY);
            lcd_perf_record(LCD_PERF_PPA_WAIT,
                            (uint32_t)(esp_timer_get_time() - wait_start_us));
            used_ppa = true;
        } else {
            ESP_LOGW(TAG, "PPA direct scale failed (%s); using software transform",
                     esp_err_to_name(ppa_err));
            ppa_unregister_client(s_ppa_srm);
            s_ppa_srm = NULL;
        }
    }
    if (!used_ppa) {
        /* Fallback mapping: physical_x = 479 - logical_y,
         * physical_y = logical_x. */
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t py = NES_X + 2u * x;
            uint16_t *row0 = fb + py * LCD_PHYS_W;
            uint16_t *row1 = row0 + LCD_PHYS_W;
            for (uint32_t y = 0; y < height; ++y) {
                const uint16_t color = pixels[y * stride + x];
                const uint32_t px = LCD_PHYS_W - 1u - (offset_x + 2u * y);
                row0[px] = color;
                row0[px - 1u] = color;
                row1[px] = color;
                row1[px - 1u] = color;
            }
        }
    }
    lcd_perf_record(LCD_PERF_SCALE_MAP_WRITE,
                    (uint32_t)(esp_timer_get_time() - scale_start_us));
    const int64_t overlay_start_us = esp_timer_get_time();
    if (s_hud_volume[s_render_fb] != s_volume_percent)
        draw_volume_slider(s_render_fb);
    /* Keep touch controls visible: the NES image covers their screen area. */
    draw_game_controls(NES_X, offset_x, 2u * width, bottom_x - offset_x);
    lcd_perf_record(LCD_PERF_OVERLAY,
                    (uint32_t)(esp_timer_get_time() - overlay_start_us));
    const int64_t now = esp_timer_get_time();
    if (s_lcd_last_frame_us != 0) {
        lcd_perf_record(LCD_PERF_INTERVAL,
                        (uint32_t)(callback_start_us - s_lcd_last_frame_us));
    }
    s_lcd_last_frame_us = callback_start_us;
    ++s_frame_count;
    if (!s_logged_first_frame) {
        ESP_LOGI(TAG, "PAPP_FIRST_FRAME presented");
        s_logged_first_frame = true;
    }
    if (now - s_fps_epoch >= PERF_LOG_INTERVAL_US) {
        const uint32_t display_fps = (uint32_t)(((uint64_t)s_frame_count * 1000000u) /
                                                (uint64_t)(now - s_fps_epoch));
        ESP_LOGI(TAG, "FPS=%u heap_free=%u psram_free=%u", display_fps,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        s_frame_count = 0;
        s_fps_epoch = now;
    }
    const esp_err_t result = present_draw_buffer();
    lcd_perf_record(LCD_PERF_CALLBACK,
                    (uint32_t)(esp_timer_get_time() - callback_start_us));
    if (result == ESP_OK) ++s_lcd_perf_frames;
    lcd_perf_log_if_due();
    xSemaphoreGive(s_display_mutex);
    return result;
}

static int display_frame(void *context, const uint16_t *pixels,
                         uint32_t width, uint32_t height, uint32_t stride)
{
    return display_frame_internal(context, pixels, width, height, stride, true);
}

static int display_frame_native_rgb565(
    void *context, const papp_video_frame_rgb565_t *frame)
{
    (void)context;
    if (frame == NULL || frame->pixels == NULL ||
        frame->geometry != PAPP_VIDEO_GEOMETRY_INTEGER_2X_CENTERED ||
        !md_native_video_source_valid(frame->width, frame->height,
            frame->stride_pixels, frame->buffer_size_bytes, frame->viewport.x,
            frame->viewport.y, frame->viewport.width, frame->viewport.height))
        return ESP_ERR_INVALID_ARG;

    md_native_video_roi_t roi;
    if (!md_native_video_geometry(frame->width, frame->height,
            frame->stride_pixels, frame->viewport.x, frame->viewport.y,
            frame->viewport.width, frame->viewport.height, &roi))
        return ESP_ERR_INVALID_ARG;
    if (begin_draw_buffer() != ESP_OK) return ESP_ERR_INVALID_STATE;
    uint16_t *fb = s_draw_buffer;
    if (!s_game_fb_initialized[s_render_fb]) {
        memset(fb, 0, LCD_PHYS_W * LCD_PHYS_H * sizeof(uint16_t));
        s_game_fb_initialized[s_render_fb] = true;
        s_hud_volume[s_render_fb] = UINT8_MAX;
        control_margins_invalidate(s_render_fb);
    }

    bool used_ppa = false;
    if (s_ppa_srm != NULL && s_ppa_done != NULL &&
        ((uintptr_t)fb & 31u) == 0u) {
        const ppa_srm_oper_config_t config = {
            .in = {
                .buffer = frame->pixels,
                .pic_w = frame->stride_pixels,
                .pic_h = frame->height,
                .block_w = roi.source_width,
                .block_h = roi.source_height,
                .block_offset_x = roi.source_x,
                .block_offset_y = roi.source_y,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
            },
            .out = {
                .buffer = fb,
                .buffer_size = LCD_PHYS_W * LCD_PHYS_H * sizeof(uint16_t),
                .pic_w = LCD_PHYS_W,
                .pic_h = LCD_PHYS_H,
                .block_offset_x = roi.physical_x,
                .block_offset_y = roi.physical_y,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
            },
            .rotation_angle = PPA_SRM_ROTATION_ANGLE_270,
            .scale_x = 2.0f,
            .scale_y = 2.0f,
            .mode = PPA_TRANS_MODE_NON_BLOCKING,
            .alpha_update_mode = PPA_ALPHA_NO_CHANGE,
        };
        (void)xSemaphoreTake(s_ppa_done, 0);
        if (ppa_do_scale_rotate_mirror(s_ppa_srm, &config) == ESP_OK) {
            (void)xSemaphoreTake(s_ppa_done, portMAX_DELAY);
            used_ppa = true;
        }
    }
    if (!used_ppa) {
        for (uint32_t y = 0; y < roi.source_height; ++y) {
            const uint16_t *src = frame->pixels +
                (roi.source_y + y) * frame->stride_pixels + roi.source_x;
            for (uint32_t x = 0; x < roi.source_width; ++x) {
                uint32_t px, py;
                if (!md_native_video_map_pixel(&roi, x, y, 0, 0, &px, &py))
                    return ESP_ERR_INVALID_SIZE;
                uint16_t *dst = fb + py * LCD_PHYS_W + px;
                dst[0] = dst[-1] = dst[LCD_PHYS_W] =
                    dst[LCD_PHYS_W - 1u] = src[x];
            }
        }
    }
    if (s_hud_volume[s_render_fb] != s_volume_percent)
        draw_volume_slider(s_render_fb);
    draw_game_controls(roi.logical_x, roi.logical_y,
                       roi.logical_width, roi.logical_height);
    return present_draw_buffer();
}

static int display_frame_indexed(void *context, const uint8_t *pixels,
                                 const uint16_t *palette, uint32_t width,
                                 uint32_t height, uint32_t stride)
{
    (void)context;
    const int64_t callback_start_us = esp_timer_get_time();
    if (pixels == NULL || palette == NULL || width != NES_FUSED_SRC_W ||
        height != NES_FUSED_SRC_H || stride < width) {
        return ESP_ERR_INVALID_ARG;
    }
    if (begin_draw_buffer() != ESP_OK) return ESP_ERR_INVALID_STATE;
    uint16_t *fb = s_draw_buffer;
    if (!s_game_fb_initialized[s_render_fb]) {
        memset(fb, 0, LCD_PHYS_W * LCD_PHYS_H * sizeof(uint16_t));
        s_game_fb_initialized[s_render_fb] = true;
        s_hud_volume[s_render_fb] = UINT8_MAX;
        control_margins_invalidate(s_render_fb);
    }

    const int64_t render_start_us = esp_timer_get_time();
    /* Source rows include Nofrendo's guard pixels via the supplied stride.
     * Destination traversal keeps RGB565 pair stores sequential. It uses
     * aligned 32-bit pair stores; retain the 16-bit variant as a safe fallback
     * if a future panel driver supplies a less-aligned framebuffer. */
    const bool aligned_fast_path = (((uintptr_t)fb & 3u) == 0);
    const bool rendered = aligned_fast_path
        ? nes_fused_render_destination_order(
              pixels, stride, palette, fb, LCD_PHYS_W, LCD_PHYS_W, LCD_PHYS_H)
        : nes_fused_render_source_order(
              pixels, stride, palette, fb, LCD_PHYS_W, LCD_PHYS_W, LCD_PHYS_H);
    const uint32_t render_us = (uint32_t)(esp_timer_get_time() - render_start_us);
    lcd_perf_record(LCD_PERF_SCALE_MAP_WRITE, render_us);
    if (!rendered) return ESP_ERR_INVALID_SIZE;
    if (!s_logged_fused_renderer) {
        ESP_LOGI(TAG, "NES_RENDER_MODE mode=FUSED PPA=disabled traversal=%s",
                 aligned_fast_path ? "destination_rows" : "source_order_fallback");
        s_logged_fused_renderer = true;
    }

    const int64_t overlay_start_us = esp_timer_get_time();
    if (s_hud_volume[s_render_fb] != s_volume_percent)
        draw_volume_slider(s_render_fb);
    draw_game_controls(0, 0, LCD_LOGICAL_W, LCD_LOGICAL_H);
    lcd_perf_record(LCD_PERF_OVERLAY,
                    (uint32_t)(esp_timer_get_time() - overlay_start_us));
    const int64_t now = esp_timer_get_time();
    if (s_lcd_last_frame_us != 0) {
        lcd_perf_record(LCD_PERF_INTERVAL,
                        (uint32_t)(callback_start_us - s_lcd_last_frame_us));
    }
    s_lcd_last_frame_us = callback_start_us;
    ++s_frame_count;
    if (!s_logged_first_frame) {
        ESP_LOGI(TAG, "PAPP_FIRST_FRAME presented");
        s_logged_first_frame = true;
    }
    if (now - s_fps_epoch >= PERF_LOG_INTERVAL_US) {
        const uint32_t display_fps = (uint32_t)(((uint64_t)s_frame_count * 1000000u) /
                                                (uint64_t)(now - s_fps_epoch));
        ESP_LOGI(TAG, "FPS=%u heap_free=%u psram_free=%u", display_fps,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        s_frame_count = 0;
        s_fps_epoch = now;
    }
    const esp_err_t result = present_draw_buffer();
    lcd_perf_record(LCD_PERF_CALLBACK,
                    (uint32_t)(esp_timer_get_time() - callback_start_us));
    if (result == ESP_OK) ++s_lcd_perf_frames;
    lcd_perf_log_if_due();
    return result;
}

static uint32_t button_from_point(uint16_t px, uint16_t py)
{
    if (px >= LCD_PHYS_W || py >= LCD_PHYS_H) return 0;
    const uint16_t x = py;
    const uint16_t y = LCD_LOGICAL_H - 1u - px;
    if (x >= SNES_HUD_MENU_X && x < SNES_HUD_MENU_X + SNES_HUD_BUTTON_W &&
        y >= SNES_HUD_BUTTON_TOP && y < SNES_HUD_BUTTON_TOP + SNES_HUD_BUTTON_H)
        return PAPP_BUTTON_EXIT;
    { const uint32_t dpad = gt_dpad_hit((int)x, (int)y); if (dpad != 0u) return dpad; }

    if (gt_in_circle(x, y, GT_PAIR_A_X, GT_PAIR_A_Y, GT_FACE_HIT_R)) return PAPP_BUTTON_A;
    if (gt_in_circle(x, y, GT_PAIR_B_X, GT_PAIR_B_Y, GT_FACE_HIT_R)) return PAPP_BUTTON_B;
    if (x >= SNES_HUD_SELECT_X && x < SNES_HUD_SELECT_X + SNES_HUD_BUTTON_W &&
        y >= SNES_HUD_BUTTON_TOP && y < SNES_HUD_BUTTON_TOP + SNES_HUD_BUTTON_H)
        return PAPP_BUTTON_SELECT;
    if (x >= SNES_HUD_START_X && x < SNES_HUD_START_X + SNES_HUD_BUTTON_W &&
        y >= SNES_HUD_BUTTON_TOP && y < SNES_HUD_BUTTON_TOP + SNES_HUD_BUTTON_H)
        return PAPP_BUTTON_START;
    return 0;
}

static bool update_volume_from_touch(uint16_t px, uint16_t py)
{
    if (px >= LCD_PHYS_W || py >= LCD_PHYS_H) return false;
    const uint16_t x = py;
    const uint16_t y = LCD_LOGICAL_H - 1u - px;
    if (x < VOLUME_PANEL_X || x >= VOLUME_PANEL_X + VOLUME_PANEL_W ||
        y < VOLUME_PANEL_Y || y >= VOLUME_PANEL_Y + VOLUME_PANEL_H)
        return false;
    const uint32_t clamped_y = y < VOLUME_TRACK_Y ? VOLUME_TRACK_Y :
        (y >= VOLUME_TRACK_Y + VOLUME_TRACK_H ?
            VOLUME_TRACK_Y + VOLUME_TRACK_H - 1u : y);
    const uint32_t percent = ((VOLUME_TRACK_Y + VOLUME_TRACK_H - 1u - clamped_y) * 100u) /
                             (VOLUME_TRACK_H - 1u);
    if (s_volume_percent != (uint8_t)percent) {
        const uint8_t volume = (uint8_t)percent;
        s_volume_percent = volume;
        if (s_audio_ready) {
            const esp_err_t volume_err = apply_codec_volume(volume);
            if (volume_err != ESP_OK) {
                ESP_LOGW(TAG, "Could not apply shared audio/output_volume=%u%%: %s",
                         (unsigned)volume, esp_err_to_name(volume_err));
            }
        }
        if (s_volume_save_timer != NULL) {
            (void)esp_timer_stop(s_volume_save_timer);
            esp_err_t timer_err = esp_timer_start_once(s_volume_save_timer, 750000);
            if (timer_err != ESP_OK) {
                ESP_LOGW(TAG, "Volume persistence debounce failed: %s",
                         esp_err_to_name(timer_err));
            }
        }
    }
    return true;
}

static void volume_persist_task(void *arg)
{
    (void)arg;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const uint8_t volume = s_volume_percent;
        nvs_handle_t handle;
        esp_err_t err = nvs_open("audio", NVS_READWRITE, &handle);
        if (err == ESP_OK) {
            err = nvs_set_i32(handle, "output_volume", volume);
            if (err == ESP_OK) err = nvs_commit(handle);
            nvs_close(handle);
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to save shared audio/output_volume: %s",
                     esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "Saved shared audio/output_volume=%u", (unsigned)volume);
        }
    }
}

static void volume_save_timer_cb(void *arg)
{
    (void)arg;
    if (s_volume_save_task != NULL) xTaskNotifyGive(s_volume_save_task);
}

static void load_shared_volume(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("audio", NVS_READONLY, &handle);
    if (err == ESP_OK) {
        int32_t volume = 70;
        err = nvs_get_i32(handle, "output_volume", &volume);
        nvs_close(handle);
        if (err == ESP_OK && volume >= 0 && volume <= 100) {
            s_volume_percent = (uint8_t)volume;
        } else if (err != ESP_ERR_NVS_NOT_FOUND && err != ESP_OK) {
            ESP_LOGW(TAG, "Could not read shared audio/output_volume: %s; using 70%%",
                     esp_err_to_name(err));
        } else if (err == ESP_OK) {
            ESP_LOGW(TAG, "Shared output_volume=%" PRId32 " out of range; using 70%%", volume);
        }
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "Could not open shared audio NVS namespace: %s; using 70%%",
                 esp_err_to_name(err));
    }

    const esp_timer_create_args_t timer_args = {
        .callback = volume_save_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "game_volume_save",
        .skip_unhandled_events = true,
    };
    err = esp_timer_create(&timer_args, &s_volume_save_timer);
    if (err != ESP_OK) {
        s_volume_save_timer = NULL;
        ESP_LOGE(TAG, "Could not create volume save timer: %s", esp_err_to_name(err));
    }
    BaseType_t task_created = xTaskCreate(volume_persist_task, "game_vol_nvs", 3072,
                                          NULL, 3, &s_volume_save_task);
    if (task_created != pdPASS) {
        s_volume_save_task = NULL;
        ESP_LOGE(TAG, "Could not create volume persistence task");
    }
    ESP_LOGI(TAG, "Shared XiaoZhi audio/output_volume=%u%%", (unsigned)s_volume_percent);
}

static esp_err_t apply_codec_volume(uint8_t volume)
{
    if (s_codec == NULL || s_audio_codec_mutex == NULL)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_audio_codec_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    const int codec_err = esp_codec_dev_set_out_vol(s_codec, volume);
    xSemaphoreGive(s_audio_codec_mutex);
    return codec_err == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
}

/* Touch points from the last GT911 read, physical panel coordinates. One
 * read over I2C costs ~0.65 ms of the emulation core, and player-1 input
 * is polled twice per frame (the frame loop and S9xReadJoypad); the panel
 * is now read at most every 30 ms (~2 frames) and the points reused. */
#define TOUCH_POLL_INTERVAL_US 30000
static uint16_t s_touch_cache_x[5], s_touch_cache_y[5];
static uint8_t s_touch_cache_count;
static int64_t s_touch_cache_us;

static void touch_cache_refresh(void)
{
    const int64_t now = esp_timer_get_time();
    if (s_touch_cache_us != 0 && now - s_touch_cache_us < TOUCH_POLL_INTERVAL_US)
        return;
    s_touch_cache_us = now;
    if (esp_lcd_touch_read_data(s_touch) != ESP_OK) return;
    uint16_t strength[5] = {0};
    uint8_t count = 0;
    (void)esp_lcd_touch_get_coordinates(s_touch, s_touch_cache_x, s_touch_cache_y,
                                        strength, &count, 5);
    s_touch_cache_count = count > 5u ? 5u : count;
}

/* ---- right stick: volume (up / down) and brightness (left / right) ---- */
static int64_t s_stick_next_us;
static const char *s_stick_label;
static int s_stick_value;
static int64_t s_stick_until_us;

static void gt_stick_message_draw(void)
{
    if (s_stick_label == NULL || esp_timer_get_time() >= s_stick_until_us) return;
    char text[24];
    snprintf(text, sizeof(text), "%s %d%%", s_stick_label, s_stick_value);
    const uint32_t width = waveshare_game_hw_menu_text_width(text, 16);
    gt_hud_text(400u - width / 2u, 8u, text, 0u, 16);
}

static int s_stick_control = -1;
static esp_timer_handle_t s_stick_bri_timer;

static void stick_bri_save_cb(void *arg)
{
    (void)arg;
    nvs_handle_t handle;
    if (nvs_open("display", NVS_READWRITE, &handle) == ESP_OK) {
        (void)nvs_set_i32(handle, "brightness", s_brightness_percent);
        (void)nvs_commit(handle);
        nvs_close(handle);
    }
}

static void gt_stick_apply(const game_input_state_t *pad)
{
    /* A cleared / not yet reconnected pad reads as axes 0 = "stick pushed fully up-left". */
    if (pad == NULL || !pad->connected) return;
    if (pad->right_x == 0u && pad->right_y == 0u) return;   /* no sample yet */
    if (pad == NULL) return;
    if (s_stick_control < 0) s_stick_control = gt_stick_nvs_load();
    if (!s_stick_control) return;
    int volume_step = 0, brightness_step = 0;
    const int64_t now = esp_timer_get_time();
    if (!gt_stick_steps(pad->right_x, pad->right_y, now, &s_stick_next_us, &volume_step, &brightness_step)) return;
    if (volume_step != 0) {
        int volume = (int)s_volume_percent + volume_step;
        volume = volume < 0 ? 0 : (volume > 100 ? 100 : volume);
        if (volume != (int)s_volume_percent) {
            s_volume_percent = (uint8_t)volume;
            s_hud_volume[0] = UINT8_MAX;
            s_hud_volume[1] = UINT8_MAX;
            if (s_audio_ready) {
                /* The slider value alone does nothing: push it to the codec (and its mute). */
                (void)apply_codec_volume((uint8_t)volume);
                if (s_audio_codec_mutex != NULL &&
                    xSemaphoreTake(s_audio_codec_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
                    if (esp_codec_dev_set_out_mute(s_codec, volume == 0) == ESP_CODEC_DEV_OK)
                        s_audio_muted = volume == 0;
                    xSemaphoreGive(s_audio_codec_mutex);
                }
            }
            if (s_volume_save_timer != NULL) {
                (void)esp_timer_stop(s_volume_save_timer);
                (void)esp_timer_start_once(s_volume_save_timer, 750000);
            }
        }
        s_stick_label = "VOLUME";
        s_stick_value = volume;
    } else if (brightness_step != 0) {
        int brightness = (int)s_brightness_percent + brightness_step;
        brightness = brightness < 5 ? 5 : (brightness > 100 ? 100 : brightness);
        if (brightness != (int)s_brightness_percent) {
            s_brightness_percent = (uint8_t)brightness;
            apply_backlight_level();
            if (s_stick_bri_timer == NULL) {
                const esp_timer_create_args_t args = {.callback = stick_bri_save_cb, .name = "stick_bri_save"};
                (void)esp_timer_create(&args, &s_stick_bri_timer);
            }
            if (s_stick_bri_timer != NULL) {
                (void)esp_timer_stop(s_stick_bri_timer);
                (void)esp_timer_start_once(s_stick_bri_timer, 750000);
            }
        }
        s_stick_label = "BRIGHTNESS";
        s_stick_value = brightness;
    }
    s_stick_until_us = now + 1200000;
}

static int input_read_internal(void *context, uint32_t *buttons,
                               bool apply_papp_controls,
                               unsigned player_index)
{
    (void)context;
    if (buttons == NULL || player_index > 1u) return ESP_ERR_INVALID_ARG;
    uint32_t state = 0;
    const bool controller_connected = xbox_controller_connected();
    if (player_index == 0u && s_touch_ready) {
        touch_cache_refresh();
        const uint16_t *x = s_touch_cache_x, *y = s_touch_cache_y;
        const uint8_t count = s_touch_cache_count;
        {
            for (uint8_t i = 0; i < count; ++i) {
                if (!update_volume_from_touch(x[i], y[i])) {
                    const uint32_t touch_button = button_from_point(x[i], y[i]);
                    if (touch_button == PAPP_BUTTON_EXIT)
                        state |= PAPP_BUTTON_EXIT;
                    else if (!controller_connected)
                        state |= touch_button;
                }
                else if (apply_papp_controls)
                    state |= PAPP_BUTTON_SHARE;
            }
        }
    }
    game_input_state_t player_input = {0};
    game_input_get_player_state((uint8_t)(player_index + 1u), &player_input);
    if (player_index == 0u) gt_stick_apply(&player_input);
    const uint32_t gamepad_buttons = player_input.buttons;
    uint32_t mapped;
    if (apply_papp_controls && s_raw_gamepad) {
        mapped = state | gamepad_buttons;
        if (gamepad_buttons & PAPP_BUTTON_GUIDE)
            mapped |= PAPP_BUTTON_EXIT;
    } else if (apply_papp_controls) {
        const int turbo_on =
            ((uint64_t)esp_timer_get_time() / 50000u & 1u) == 0u;
        mapped = state | (s_nes_button_swap
            ? xbox_ble_report_apply_nes_controls(gamepad_buttons, turbo_on)
            : xbox_ble_report_apply_game_controls(gamepad_buttons, turbo_on));
    } else if (player_index == 0u) {
        /* Native SNES uses all four face buttons directly; only keep the
         * shared Guide-to-exit behavior from the PAPP input adapter. */
        mapped = state | gamepad_buttons;
        if (gamepad_buttons & PAPP_BUTTON_GUIDE)
            mapped |= PAPP_BUTTON_EXIT;
    } else {
        /* Controller 2 is game input only: no touch or system actions. */
        mapped = gamepad_buttons;
    }
    *buttons = mapped;
    return ESP_OK;
}

static int input_read(void *context, uint32_t *buttons)
{
    return input_read_internal(context, buttons, true, 0u);
}

void waveshare_game_hw_set_nes_button_swap(bool enabled)
{
    s_nes_button_swap = enabled;
}

void waveshare_game_hw_set_raw_gamepad(bool enabled)
{
    s_raw_gamepad = enabled;
}

esp_err_t waveshare_game_hw_touch_read(uint16_t *logical_x,
                                      uint16_t *logical_y, uint8_t *count)
{
    if (logical_x == NULL || logical_y == NULL || count == NULL)
        return ESP_ERR_INVALID_ARG;
    *count = 0;
    if (!s_touch_ready) return ESP_ERR_INVALID_STATE;
    esp_err_t err = esp_lcd_touch_read_data(s_touch);
    if (err != ESP_OK) return err;
    uint16_t x[5] = {0}, y[5] = {0}, strength[5] = {0};
    uint8_t point_count = 0;
    const bool touched = esp_lcd_touch_get_coordinates(
        s_touch, x, y, strength, &point_count, 5);
    /* This legacy component API returns bool (touch present), not esp_err_t. */
    if (!touched || point_count == 0) return ESP_OK;
    if (point_count > 1) point_count = 1;
    if (point_count != 0) {
        logical_x[0] = y[0];
        logical_y[0] = (uint16_t)(LCD_LOGICAL_H - 1u - x[0]);
    }
    *count = point_count;
    return ESP_OK;
}

static void audio_worker(void *arg)
{
    (void)arg;
    for (;;) {
        audio_block_t *block = &s_audio_worker_block;
        if (xQueueReceive(s_audio_queue, block, portMAX_DELAY) != pdTRUE) continue;
        if (xSemaphoreTake(s_audio_codec_mutex, portMAX_DELAY) != pdTRUE) continue;
        if (__atomic_load_n(&s_audio_paused, __ATOMIC_ACQUIRE) ||
            block->epoch != __atomic_load_n(&s_audio_epoch, __ATOMIC_ACQUIRE)) {
            xSemaphoreGive(s_audio_codec_mutex);
            continue;
        }
        const int64_t write_start_us = esp_timer_get_time();
        game_bt_audio_write(block->samples, block->count, s_volume_percent);
        game_ext_amp_write(block->samples, block->count, s_volume_percent);
        const int err = esp_codec_dev_write(s_codec, block->samples,
                                            block->count * AUDIO_CHANNELS *
                                                (int)sizeof(int16_t));
        if (err == ESP_CODEC_DEV_OK && s_audio_muted) {
            const int mute_err = esp_codec_dev_set_out_mute(s_codec, false);
            if (mute_err == ESP_CODEC_DEV_OK) s_audio_muted = false;
            else ESP_LOGW(TAG, "Could not unmute ES8311 on fresh PCM: %d", mute_err);
        }
        const uint32_t write_us = (uint32_t)(esp_timer_get_time() - write_start_us);
        xSemaphoreGive(s_audio_codec_mutex);
        portENTER_CRITICAL(&s_audio_stats_mux);
        ++s_audio_written_blocks;
        s_audio_written_samples += block->count;
        if (err != ESP_CODEC_DEV_OK) ++s_audio_write_errors;
        if (write_us > s_audio_max_write_us) s_audio_max_write_us = write_us;
        portEXIT_CRITICAL(&s_audio_stats_mux);
        if (!s_audio_first_write_logged && err == ESP_CODEC_DEV_OK) {
            s_audio_first_write_logged = true;
            ESP_LOGI(TAG, "AUDIO_MARK event=first_codec_write t_us=%lld bytes=%u",
                     (long long)esp_timer_get_time(),
                     (unsigned)(block->count * AUDIO_CHANNELS * sizeof(int16_t)));
        }
        if (err != ESP_CODEC_DEV_OK) ESP_LOGW(TAG, "ES8311 PCM write failed: %d", err);
    }
}

static void audio_log_stats_if_due(void)
{
    const int64_t now_us = esp_timer_get_time();
    if (now_us - s_audio_stats_epoch_us < PERF_LOG_INTERVAL_US) return;
    const uint64_t window_us = (uint64_t)(now_us - s_audio_stats_epoch_us);
    uint64_t submitted;
    uint64_t written;
    uint64_t submitted_samples;
    uint64_t written_samples;
    uint64_t write_errors;
    uint32_t max_write_us;
    portENTER_CRITICAL(&s_audio_stats_mux);
    submitted = s_audio_submitted_blocks;
    written = s_audio_written_blocks;
    submitted_samples = s_audio_submitted_samples;
    written_samples = s_audio_written_samples;
    write_errors = s_audio_write_errors;
    max_write_us = s_audio_max_write_us;
    s_audio_submitted_blocks = 0;
    s_audio_written_blocks = 0;
    s_audio_submitted_samples = 0;
    s_audio_written_samples = 0;
    s_audio_write_errors = 0;
    s_audio_max_write_us = 0;
    portEXIT_CRITICAL(&s_audio_stats_mux);
    ESP_LOGI(TAG, "PCM_STATS submitted=%llu written=%llu dropped=%llu write_err=%llu max_write_us=%u queue=%u/%u",
             (unsigned long long)submitted, (unsigned long long)written,
             (unsigned long long)s_dropped_audio,
             (unsigned long long)write_errors, (unsigned)max_write_us,
             (unsigned)uxQueueMessagesWaiting(s_audio_queue),
             (unsigned)AUDIO_QUEUE_DEPTH);
    ESP_LOGI(TAG, "AUDIO_RATE submitted_samples_per_sec=%llu written_samples_per_sec=%llu expected_samples_per_sec=%u",
             (unsigned long long)(submitted_samples * 1000000u / window_us),
             (unsigned long long)(written_samples * 1000000u / window_us),
             (unsigned)AUDIO_RATE);
    s_audio_stats_epoch_us = now_us;
    s_dropped_audio = 0;
}

static int audio_submit(void *context, const int16_t *samples,
                        uint32_t count, uint32_t sample_rate)
{
    (void)context;
    if (samples == NULL || count == 0 || count > AUDIO_BLOCK_SAMPLES ||
        sample_rate != AUDIO_RATE || s_audio_queue == NULL) return ESP_ERR_INVALID_ARG;
    static bool first = true;
    if (first) {
        ESP_LOGI(TAG, "PCM_START rate=%u mono s16", sample_rate);
        first = false;
    }
    if (s_audio_submit_mutex == NULL ||
        xSemaphoreTake(s_audio_submit_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    if (__atomic_load_n(&s_audio_paused, __ATOMIC_ACQUIRE)) {
        xSemaphoreGive(s_audio_submit_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    audio_block_t *block = &s_audio_submit_block;
    block->epoch = __atomic_load_n(&s_audio_epoch, __ATOMIC_RELAXED);
    portENTER_CRITICAL(&s_audio_stats_mux);
    ++s_audio_submitted_blocks;
    s_audio_submitted_samples += count;
    portEXIT_CRITICAL(&s_audio_stats_mux);
    block->count = (uint16_t)count;
    for (uint32_t i = 0; i < count; ++i) {
        block->samples[i * AUDIO_CHANNELS] = samples[i];
        block->samples[i * AUDIO_CHANNELS + 1u] = samples[i];
    }
    if (xQueueSend(s_audio_queue, block, 0) != pdTRUE) {
        ++s_dropped_audio;
        (void)xQueueReceive(s_audio_queue, &s_audio_stale_block, 0);
        if (xQueueSend(s_audio_queue, block, 0) == pdTRUE) {
            if ((s_dropped_audio % 64u) == 1u)
                ESP_LOGW(TAG, "PCM queue full; discarded oldest block, count=%llu",
                         (unsigned long long)s_dropped_audio);
            audio_log_stats_if_due();
            xSemaphoreGive(s_audio_submit_mutex);
            return ESP_OK;
        }
        if ((s_dropped_audio % 64u) == 1u)
            ESP_LOGW(TAG, "PCM queue full, dropped_blocks=%llu",
                     (unsigned long long)s_dropped_audio);
        audio_log_stats_if_due();
        xSemaphoreGive(s_audio_submit_mutex);
        return ESP_ERR_TIMEOUT;
    }
    if (!s_audio_first_queue_logged) {
        s_audio_first_queue_logged = true;
        ESP_LOGI(TAG, "AUDIO_MARK event=first_queue_fill t_us=%lld depth=%u/%u",
                 (long long)esp_timer_get_time(),
                 (unsigned)uxQueueMessagesWaiting(s_audio_queue),
                 (unsigned)AUDIO_QUEUE_DEPTH);
    }
    audio_log_stats_if_due();
    xSemaphoreGive(s_audio_submit_mutex);
    return ESP_OK;
}

static esp_err_t init_i2c(void)
{
    const i2c_master_bus_config_t config = {
        .i2c_port = I2C_NUM_1,
        .sda_io_num = GPIO_NUM_7,
        .scl_io_num = GPIO_NUM_8,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags = {.enable_internal_pullup = 1},
    };
    esp_err_t err = i2c_new_master_bus(&config, &s_i2c_bus);
    if (err == ESP_OK) ESP_LOGI(TAG, "I2C1 ready SDA=7 SCL=8");
    return err;
}

static void apply_backlight_level(void)
{
    if (!s_backlight_pwm_ready) return;
    const uint32_t max_duty = (1u << LEDC_TIMER_10_BIT) - 1u;
    const uint32_t percent = s_backlight_forced_off ? 0u : s_brightness_percent;
    /* GPIO26 drives an active-low backlight enable. */
    const uint32_t duty = (max_duty * (100u - percent) + 50u) / 100u;
    (void)ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    (void)ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void load_display_brightness(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("display", NVS_READONLY, &handle);
    if (err == ESP_OK) {
        int32_t brightness = 100;
        err = nvs_get_i32(handle, "brightness", &brightness);
        nvs_close(handle);
        if (err == ESP_OK && brightness >= 0 && brightness <= 100) {
            s_brightness_percent = (uint8_t)brightness;
        } else if (err == ESP_OK) {
            ESP_LOGW(TAG, "Saved display/brightness=%" PRId32
                          " out of range; using 100%%", brightness);
        } else if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "Could not read display/brightness: %s; using 100%%",
                     esp_err_to_name(err));
        }
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "Could not open display settings: %s; using 100%%",
                 esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "Shared display/brightness=%u%%", (unsigned)s_brightness_percent);
}

static esp_err_t init_lcd(void)
{
    esp_ldo_channel_handle_t phy_ldo = NULL;
    esp_ldo_channel_config_t ldo_cfg = {.chan_id = 3, .voltage_mv = 2500};
    esp_err_t err = esp_ldo_acquire_channel(&ldo_cfg, &phy_ldo);
    if (err != ESP_OK) return err;
    gpio_config_t backlight = {
        .pin_bit_mask = 1ULL << GPIO_NUM_26,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&backlight);
    if (err != ESP_OK) return err;
    (void)gpio_set_level(GPIO_NUM_26, 1); /* active-low backlight stays off during init */

    const ledc_timer_config_t backlight_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 20000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    err = ledc_timer_config(&backlight_timer);
    if (err != ESP_OK) return err;
    const ledc_channel_config_t backlight_channel = {
        .gpio_num = GPIO_NUM_26,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = (1u << LEDC_TIMER_10_BIT) - 1u,
        .hpoint = 0,
        .flags = {.output_invert = 0},
    };
    err = ledc_channel_config(&backlight_channel);
    if (err != ESP_OK) return err;
    s_backlight_pwm_ready = true;
    apply_backlight_level();

    const esp_lcd_dsi_bus_config_t bus_cfg = {
        .bus_id = 0,
        .num_data_lanes = 2,
        .lane_bit_rate_mbps = 500,
    };
    err = esp_lcd_new_dsi_bus(&bus_cfg, &s_dsi_bus);
    if (err != ESP_OK) return err;
    const esp_lcd_dbi_io_config_t dbi_cfg = {
        .virtual_channel = 0, .lcd_cmd_bits = 8, .lcd_param_bits = 8,
    };
    err = esp_lcd_new_panel_io_dbi(s_dsi_bus, &dbi_cfg, &s_panel_io);
    if (err != ESP_OK) return err;

    const esp_lcd_dpi_panel_config_t dpi_cfg = {
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = 30,
        .in_color_format = LCD_COLOR_FMT_RGB565,
        .out_color_format = LCD_COLOR_FMT_RGB565,
        .num_fbs = 2,
        .video_timing = {
            .h_size = 480, .v_size = 800,
            .hsync_pulse_width = 12, .hsync_back_porch = 42,
            .hsync_front_porch = 42, .vsync_pulse_width = 8,
            .vsync_back_porch = 2, .vsync_front_porch = 60,
        },
    };
    const st7701_vendor_config_t vendor_cfg = {
        .init_cmds = s_st7701_init,
        .init_cmds_size = sizeof(s_st7701_init) / sizeof(s_st7701_init[0]),
        .mipi_config = {.dsi_bus = s_dsi_bus, .dpi_config = &dpi_cfg},
        .flags = {.use_mipi_interface = 1},
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .reset_gpio_num = GPIO_NUM_27,
        .vendor_config = (void *)&vendor_cfg,
    };
    err = esp_lcd_new_panel_st7701(s_panel_io, &panel_cfg, &s_panel);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_reset(s_panel);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_init(s_panel);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_disp_on_off(s_panel, true);
    if (err != ESP_OK) return err;
    err = esp_lcd_dpi_panel_get_frame_buffer(s_panel, 2,
                                              (void **)&s_framebuffers[0],
                                              (void **)&s_framebuffers[1]);
    if (err != ESP_OK || s_framebuffers[0] == NULL || s_framebuffers[1] == NULL)
        return err == ESP_OK ? ESP_ERR_NO_MEM : err;
    s_display_mutex = xSemaphoreCreateMutex();
    if (s_display_mutex == NULL) return ESP_ERR_NO_MEM;
    const ppa_client_config_t ppa_cfg = {
        .oper_type = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,
    };
    err = ppa_register_client(&ppa_cfg, &s_ppa_srm);
    if (err == ESP_OK) {
        s_ppa_done = xSemaphoreCreateBinary();
        const ppa_event_callbacks_t ppa_callbacks = {
            .on_trans_done = on_ppa_transaction_done,
        };
        if (s_ppa_done == NULL ||
            ppa_client_register_event_callbacks(s_ppa_srm, &ppa_callbacks) != ESP_OK) {
            if (s_ppa_done != NULL) vSemaphoreDelete(s_ppa_done);
            s_ppa_done = NULL;
            (void)ppa_unregister_client(s_ppa_srm);
            s_ppa_srm = NULL;
            ESP_LOGW(TAG, "PPA callback unavailable; using software transform");
        } else {
            ESP_LOGI(TAG, "LCD_RENDER_ACCEL path=PPA_rotate270_scale2_direct_fb");
        }
    } else {
        s_ppa_srm = NULL;
        ESP_LOGW(TAG, "PPA unavailable (%s); using software transform",
                 esp_err_to_name(err));
    }
    s_active_fb = 0;
    s_draw_buffer = NULL;
    memset(s_framebuffers[0], 0, LCD_PHYS_W * LCD_PHYS_H * sizeof(uint16_t));
    memset(s_framebuffers[1], 0, LCD_PHYS_W * LCD_PHYS_H * sizeof(uint16_t));
    for (unsigned i = 0; i < 2; ++i) {
        err = cache_writeback_frame(s_framebuffers[i]);
        if (err != ESP_OK) return err;
    }
    s_vsync = xSemaphoreCreateBinary();
    if (s_vsync == NULL) return ESP_ERR_NO_MEM;
    s_fb_switch_done = xSemaphoreCreateBinary();
    if (s_fb_switch_done == NULL) return ESP_ERR_NO_MEM;
    const esp_lcd_dpi_panel_event_callbacks_t callbacks = {
        .on_refresh_done = on_refresh_done,
        .on_fb_switch_done = on_fb_switch_done,
    };
    err = esp_lcd_dpi_panel_register_event_callbacks(s_panel, &callbacks, NULL);
    if (err != ESP_OK) return err;
    ESP_LOGI(TAG, "LCD ready ST7701 DSI lanes=2 rate=500Mbps timing=480x800@30MHz reset=27 bl=26 fb0=%p fb1=%p",
             s_framebuffers[0], s_framebuffers[1]);
    return ESP_OK;
}

static esp_err_t init_touch(void)
{
    esp_err_t err = init_i2c();
    if (err != ESP_OK) return err;
    esp_lcd_panel_io_handle_t touch_io = NULL;
    esp_lcd_panel_io_i2c_config_t io_cfg = {
        .dev_addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS,
        .control_phase_bytes = 1,
        .dc_bit_offset = 0,
        .lcd_cmd_bits = 16,
        .scl_speed_hz = 400000,
        .flags = {.disable_control_phase = 1},
    };
    err = i2c_master_probe(s_i2c_bus, io_cfg.dev_addr, 100);
    if (err != ESP_OK) {
        io_cfg.dev_addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP;
        err = i2c_master_probe(s_i2c_bus, io_cfg.dev_addr, 100);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GT911 not detected at either supported I2C address");
        return err;
    }
    err = esp_lcd_new_panel_io_i2c(s_i2c_bus, &io_cfg, &touch_io);
    if (err != ESP_OK) return err;
    const esp_lcd_touch_config_t touch_cfg = {
        .x_max = LCD_PHYS_W, .y_max = LCD_PHYS_H,
        .rst_gpio_num = GPIO_NUM_NC, .int_gpio_num = GPIO_NUM_NC,
        .levels = {.reset = 0, .interrupt = 0},
        .flags = {.swap_xy = 0, .mirror_x = 0, .mirror_y = 0},
    };
    err = esp_lcd_touch_new_i2c_gt911(touch_io, &touch_cfg, &s_touch);
    if (err == ESP_OK) {
        s_touch_ready = true;
        ESP_LOGI(TAG, "GT911 initialized at 0x%02x; multi-point polling enabled",
                 io_cfg.dev_addr);
    }
    return err;
}

#if CONFIG_ESP_HOSTED_SDIO_HOST_INTERFACE && (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0))
static esp_err_t sdmmc_host_init_dummy(void)
{
    return ESP_OK;
}

static esp_err_t sdmmc_host_deinit_dummy(void)
{
    return ESP_OK;
}
#endif

static esp_err_t init_sd(void)
{
    const sd_pwr_ctrl_ldo_config_t power_cfg = {.ldo_chan_id = 4};
    esp_err_t err = sd_pwr_ctrl_new_on_chip_ldo(&power_cfg, &s_sd_power);
    if (err != ESP_OK) return err;
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
#if CONFIG_ESP_HOSTED_SDIO_HOST_INTERFACE && (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0))
    /* ESP-Hosted owns SDMMC controller initialization on IDF 6.0+.
     * Its SDIO transport is on slot 1; the card remains on slot 0. Avoid a
     * second global host init/deinit while mounting the independent card slot. */
    host.init = sdmmc_host_init_dummy;
    host.deinit = sdmmc_host_deinit_dummy;
#endif
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    host.pwr_ctrl_handle = s_sd_power;
    const sdmmc_slot_config_t slot_cfg = {
        .clk = GPIO_NUM_43, .cmd = GPIO_NUM_44,
        .d0 = GPIO_NUM_39, .d1 = GPIO_NUM_40,
        .d2 = GPIO_NUM_41, .d3 = GPIO_NUM_42,
        .d4 = GPIO_NUM_NC, .d5 = GPIO_NUM_NC,
        .d6 = GPIO_NUM_NC, .d7 = GPIO_NUM_NC,
        .cd = SDMMC_SLOT_NO_CD, .wp = SDMMC_SLOT_NO_WP,
        .width = 4, .flags = 0,
    };
    const esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 4,
        .allocation_unit_size = 64 * 1024,
        .disk_status_check_enable = false,
        .use_one_fat = false,
    };
    s_sd_card = NULL;
    err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot_cfg,
                                  &mount_cfg, &s_sd_card);
    if (err == ESP_OK) {
        s_sd_ready = true;
        ESP_LOGI(TAG, "SD mounted read-only by application at /sdcard; pins CLK43 CMD44 D0-D3=39..42");
    }
    return err;
}

static esp_err_t init_audio(void)
{
    i2s_chan_config_t channel_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel_cfg.auto_clear_after_cb = true;
    channel_cfg.dma_desc_num = AUDIO_DMA_DESC_COUNT;
    channel_cfg.dma_frame_num = AUDIO_DMA_FRAME_COUNT;
    ESP_LOGI(TAG, "I2S TX DMA auto-clear enabled");
    esp_err_t err = i2s_new_channel(&channel_cfg, &s_i2s_tx, NULL);
    if (err != ESP_OK) return err;
    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_13, .bclk = GPIO_NUM_12,
            .ws = GPIO_NUM_10, .dout = GPIO_NUM_9,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {.mclk_inv = false, .bclk_inv = false, .ws_inv = false},
        },
    };
    err = i2s_channel_init_std_mode(s_i2s_tx, &std_cfg);
    if (err != ESP_OK) return err;
    err = i2s_channel_enable(s_i2s_tx);
    if (err != ESP_OK) return err;
    ESP_LOGI(TAG, "AUDIO_MARK event=i2s_tx_enabled t_us=%lld rate=%u",
             (long long)esp_timer_get_time(), (unsigned)AUDIO_RATE);

    const audio_codec_i2s_cfg_t data_cfg = {
        .port = I2S_NUM_0, .tx_handle = s_i2s_tx,
    };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data((audio_codec_i2s_cfg_t *)&data_cfg);
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = I2C_NUM_1, .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = s_i2c_bus, .clock_speed_hz = 400000,
    };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    if (data_if == NULL || ctrl_if == NULL || gpio_if == NULL) return ESP_FAIL;
    es8311_codec_cfg_t codec_cfg = {
        .ctrl_if = ctrl_if, .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = GPIO_NUM_53, .pa_reverted = false,
        .master_mode = false, .use_mclk = true,
        .hw_gain = {.pa_voltage = 5.0, .codec_dac_voltage = 3.3},
    };
    const audio_codec_if_t *codec_if = es8311_codec_new(&codec_cfg);
    if (codec_if == NULL) return ESP_FAIL;
    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = codec_if, .data_if = data_if,
    };
    s_codec = esp_codec_dev_new(&dev_cfg);
    if (s_codec == NULL) return ESP_ERR_NO_MEM;
    esp_codec_dev_sample_info_t sample_cfg = {
        .sample_rate = AUDIO_RATE, .channel = AUDIO_CHANNELS,
        .bits_per_sample = 16, .channel_mask = 0,
    };
    int codec_err = esp_codec_dev_open(s_codec, &sample_cfg);
    if (codec_err != ESP_CODEC_DEV_OK) return ESP_FAIL;
    codec_err = esp_codec_dev_set_out_vol(s_codec, s_volume_percent);
    if (codec_err != ESP_CODEC_DEV_OK) return ESP_FAIL;
    codec_err = esp_codec_dev_set_out_mute(s_codec, true);
    if (codec_err != ESP_CODEC_DEV_OK) return ESP_FAIL;
    game_ext_amp_init(AUDIO_RATE, GPIO_NUM_53);
    game_bt_audio_init(AUDIO_RATE, GPIO_NUM_53);
    s_audio_muted = true;
    s_audio_queue = xQueueCreate(AUDIO_QUEUE_DEPTH, sizeof(audio_block_t));
    if (s_audio_queue == NULL) return ESP_ERR_NO_MEM;
    s_audio_codec_mutex = xSemaphoreCreateMutex();
    if (s_audio_codec_mutex == NULL) return ESP_ERR_NO_MEM;
    s_audio_submit_mutex = xSemaphoreCreateMutex();
    if (s_audio_submit_mutex == NULL) return ESP_ERR_NO_MEM;
    s_audio_paused = false;
    s_audio_epoch = 0;
    if (xTaskCreate(audio_worker, "game_audio", 4096, NULL, 4, NULL) != pdPASS)
        return ESP_ERR_NO_MEM;
    s_audio_first_queue_logged = false;
    s_audio_first_write_logged = false;
    ESP_LOGI(TAG, "ES8311 ready PCM=%uHz stereo s16 I2S MCLK13 BCLK12 WS10 DOUT9 PA53; queue=%u blocks",
             (unsigned)AUDIO_RATE, AUDIO_QUEUE_DEPTH);
    return ESP_OK;
}

esp_err_t waveshare_game_hw_audio_enable(papp_services_v2_t *services)
{
    if (services == NULL) return ESP_ERR_INVALID_ARG;
    if (!s_audio_ready) {
        esp_err_t err = init_audio();
        if (err != ESP_OK) return err;
        s_audio_ready = true;
    }
    services->audio_submit = audio_submit;
    return ESP_OK;
}

esp_err_t waveshare_game_hw_native_audio_start(void)
{
    if (!s_audio_ready) {
        esp_err_t err = init_audio();
        if (err != ESP_OK) return err;
        s_audio_ready = true;
    }
    if (s_audio_codec_mutex == NULL ||
        xSemaphoreTake(s_audio_codec_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    xSemaphoreGive(s_audio_codec_mutex);
    ESP_LOGI(TAG, "AUDIO_START output remains muted until fresh PCM");
    return ESP_OK;
}

esp_err_t waveshare_game_hw_native_audio_submit(const int16_t *samples,
                                                uint32_t count,
                                                uint32_t sample_rate)
{
    return (esp_err_t)audio_submit(NULL, samples, count, sample_rate);
}

#define GB_W 160u
#define GB_H 144u
#define GB_SCALE 3u
#define GB_OUT_W (GB_W * GB_SCALE)   /* 480: along the physical y axis after the rotation */
#define GB_OUT_H (GB_H * GB_SCALE)   /* 432: along the physical x axis */
static uint16_t *s_gb_scaled;        /* 480 x 432 RGB565, nearest-neighbour copy for sharp mode */

esp_err_t waveshare_game_hw_native_present_gb_rgb565(const uint16_t *pixels)
{
    if (pixels == NULL) return ESP_ERR_INVALID_ARG;
    if (s_display_mutex == NULL || s_ppa_srm == NULL || s_ppa_done == NULL)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_display_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (begin_draw_buffer() != ESP_OK) {
        xSemaphoreGive(s_display_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    uint16_t *fb = s_draw_buffer;
    if (!s_game_fb_initialized[s_render_fb]) {
        memset(fb, 0, LCD_PHYS_W * LCD_PHYS_H * sizeof(uint16_t));
        s_game_fb_initialized[s_render_fb] = true;
        s_hud_volume[s_render_fb] = UINT8_MAX;
        control_margins_invalidate(s_render_fb);
    }
    const uint32_t offset_x = (LCD_PHYS_W - GB_OUT_H) / 2u;      /* 24 */
    const uint32_t offset_y = (LCD_PHYS_H - GB_OUT_W) / 2u;      /* 160 */
    const uint32_t bottom_x = offset_x + GB_OUT_H;
    if (s_border_offset[s_render_fb] != offset_x) {
        for (uint32_t y = 0; y < LCD_PHYS_H; ++y) {
            uint16_t *row = fb + y * LCD_PHYS_W;
            memset(row, 0, offset_x * sizeof(uint16_t));
            memset(row + bottom_x, 0, (LCD_PHYS_W - bottom_x) * sizeof(uint16_t));
        }
        s_border_offset[s_render_fb] = offset_x;
        control_margins_invalidate(s_render_fb);
    }

    const bool sharp = s_snes_sharp_pixels;
    const uint16_t *source = pixels;
    uint32_t source_w = GB_W, source_h = GB_H;
    float scale = (float)GB_SCALE;
    if (sharp) {
        if (s_gb_scaled == NULL)
            s_gb_scaled = heap_caps_aligned_alloc(64, GB_OUT_W * GB_OUT_H * sizeof(uint16_t),
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_gb_scaled != NULL) {
            for (uint32_t y = 0; y < GB_H; ++y) {
                uint16_t *row0 = s_gb_scaled + (size_t)y * GB_SCALE * GB_OUT_W;
                const uint16_t *src = pixels + (size_t)y * GB_W;
                for (uint32_t x = 0; x < GB_W; ++x) {
                    const uint16_t color = src[x];
                    row0[x * 3u] = color;
                    row0[x * 3u + 1u] = color;
                    row0[x * 3u + 2u] = color;
                }
                memcpy(row0 + GB_OUT_W, row0, GB_OUT_W * sizeof(uint16_t));
                memcpy(row0 + 2u * GB_OUT_W, row0, GB_OUT_W * sizeof(uint16_t));
            }
            (void)esp_cache_msync(s_gb_scaled, GB_OUT_W * GB_OUT_H * sizeof(uint16_t),
                                  ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
            source = s_gb_scaled;
            source_w = GB_OUT_W;
            source_h = GB_OUT_H;
            scale = 1.0f;
        }
    }
    const ppa_srm_oper_config_t config = {
        .in = {
            .buffer = source,
            .pic_w = source_w,
            .pic_h = source_h,
            .block_w = source_w,
            .block_h = source_h,
            .block_offset_y = 0,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = fb,
            .buffer_size = LCD_PHYS_W * LCD_PHYS_H * sizeof(uint16_t),
            .pic_w = LCD_PHYS_W,
            .pic_h = LCD_PHYS_H,
            .block_offset_x = offset_x,
            .block_offset_y = offset_y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_270,
        .scale_x = scale,
        .scale_y = scale,
        .mode = PPA_TRANS_MODE_NON_BLOCKING,
        .alpha_update_mode = PPA_ALPHA_NO_CHANGE,
    };
    (void)xSemaphoreTake(s_ppa_done, 0);
    esp_err_t result = ppa_do_scale_rotate_mirror(s_ppa_srm, &config);
    if (result == ESP_OK) {
        (void)xSemaphoreTake(s_ppa_done, portMAX_DELAY);
        if (s_hud_volume[s_render_fb] != s_volume_percent) draw_volume_slider(s_render_fb);
        draw_game_controls(offset_y, LCD_LOGICAL_H - bottom_x, GB_OUT_W, GB_OUT_H);
        result = present_draw_buffer();
        if (result == ESP_OK) ++s_frame_count;
    } else {
        ESP_LOGW(TAG, "GB present: PPA failed: %s", esp_err_to_name(result));
    }
    xSemaphoreGive(s_display_mutex);
    return result;
}

esp_err_t waveshare_game_hw_native_present_rgb565(const uint16_t *pixels,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t stride_pixels)
{
    /* Match the proven Game OS display path: PPA rotates/scales the SNES
     * frame directly into the inactive DSI framebuffer before submission. */
    return (esp_err_t)display_frame_internal(NULL, pixels, width, height,
                                             stride_pixels, true);
}

esp_err_t waveshare_game_hw_native_input_read(uint32_t *buttons)
{
    return (esp_err_t)input_read_internal(NULL, buttons, false, 0u);
}

esp_err_t waveshare_game_hw_native_input_read_player(unsigned player_index,
                                                     uint32_t *buttons)
{
    return (esp_err_t)input_read_internal(NULL, buttons, false, player_index);
}

static esp_err_t audio_silence_locked(const char *reason)
{
    (void)xQueueReset(s_audio_queue);
    const int err = esp_codec_dev_set_out_mute(s_codec, true);
    if (err != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "%s failed to mute ES8311: %d", reason, err);
        return ESP_FAIL;
    }
    s_audio_muted = true;

    esp_err_t i2s_err = i2s_channel_disable(s_i2s_tx);
    if (i2s_err != ESP_OK) {
        ESP_LOGE(TAG, "%s I2S TX disable failed: %s", reason, esp_err_to_name(i2s_err));
        return i2s_err;
    }
    bool preload_ok = true;
    for (unsigned desc = 0; desc < AUDIO_DMA_DESC_COUNT; ++desc) {
        size_t bytes_loaded = 0;
        i2s_err = i2s_channel_preload_data(s_i2s_tx, s_audio_dma_silence,
                                           sizeof(s_audio_dma_silence), &bytes_loaded);
        if (i2s_err != ESP_OK || bytes_loaded != sizeof(s_audio_dma_silence)) {
            ESP_LOGE(TAG, "%s silence preload failed desc=%u err=%s bytes=%u",
                     reason,
                     desc, esp_err_to_name(i2s_err), (unsigned)bytes_loaded);
            preload_ok = false;
            break;
        }
    }
    const esp_err_t enable_err = i2s_channel_enable(s_i2s_tx);
    if (enable_err != ESP_OK) {
        ESP_LOGE(TAG, "%s I2S TX re-enable failed: %s", reason, esp_err_to_name(enable_err));
        return enable_err;
    } else if (preload_ok) {
        ESP_LOGI(TAG, "%s discarded PCM; %u I2S DMA descriptors filled with silence",
                 reason, AUDIO_DMA_DESC_COUNT);
    }
    return preload_ok ? ESP_OK : ESP_FAIL;
}

esp_err_t waveshare_game_hw_audio_pause(void)
{
    if (!s_audio_ready || s_audio_queue == NULL || s_audio_codec_mutex == NULL ||
        s_audio_submit_mutex == NULL) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_audio_submit_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    __atomic_store_n(&s_audio_paused, true, __ATOMIC_RELEASE);
    __atomic_add_fetch(&s_audio_epoch, 1u, __ATOMIC_ACQ_REL);
    (void)xQueueReset(s_audio_queue);
    xSemaphoreGive(s_audio_submit_mutex);

    if (xSemaphoreTake(s_audio_codec_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "Timed out synchronizing audio pause");
        return ESP_ERR_TIMEOUT;
    }
    const esp_err_t err = audio_silence_locked("AUDIO_PAUSE");
    xSemaphoreGive(s_audio_codec_mutex);
    return err;
}

esp_err_t waveshare_game_hw_audio_resume(void)
{
    if (!s_audio_ready || s_audio_queue == NULL || s_audio_codec_mutex == NULL ||
        s_audio_submit_mutex == NULL) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_audio_submit_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    (void)xQueueReset(s_audio_queue);
    if (xSemaphoreTake(s_audio_codec_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        xSemaphoreGive(s_audio_submit_mutex);
        return ESP_ERR_TIMEOUT;
    }
    (void)xQueueReset(s_audio_queue);
    const int err = esp_codec_dev_set_out_mute(s_codec, true);
    if (err == ESP_CODEC_DEV_OK) {
        s_audio_muted = true;
        __atomic_store_n(&s_audio_paused, false, __ATOMIC_RELEASE);
    }
    xSemaphoreGive(s_audio_codec_mutex);
    xSemaphoreGive(s_audio_submit_mutex);
    if (err != ESP_CODEC_DEV_OK) return ESP_FAIL;
    ESP_LOGI(TAG, "AUDIO_RESUME queue cleared; ES8311 muted until fresh PCM");
    return ESP_OK;
}

void waveshare_game_hw_audio_stop(void)
{
    if (!s_audio_ready) return;
    const esp_err_t err = waveshare_game_hw_audio_pause();
    if (err != ESP_OK) ESP_LOGE(TAG, "AUDIO_STOP silence sequence failed: %s",
                                esp_err_to_name(err));
}

esp_err_t waveshare_game_hw_init(papp_services_v2_t *services,
                                papp_services_context_t *context)
{
    if (services == NULL || context == NULL)
        return ESP_ERR_INVALID_ARG;
    ESP_LOGI(TAG, "Initializing Waveshare ESP32-P4 4.3-inch hardware");
    load_shared_volume();
    /* Bluetooth headphones that the assistant left connected: the board keeps them for ten seconds only. */
    if (!game_bt_audio_begin() && s_game_bt_speaker_volume >= 0)
        s_volume_percent = (uint8_t)s_game_bt_speaker_volume;
    load_display_brightness();
    load_sharp_pixels();
    esp_err_t err = init_lcd();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LCD init failed: %s", esp_err_to_name(err));
        return err;
    }
    services->display_frame_rgb565 = display_frame;
    services->display_frame_native_rgb565 = display_frame_native_rgb565;
    services->display_frame_indexed_rgb565 = display_frame_indexed;
    services->input_read = input_read;

    err = init_touch();
    if (err != ESP_OK)
        ESP_LOGE(TAG, "GT911 init failed; menu will remain visible but touch is unavailable: %s",
                 esp_err_to_name(err));

    err = init_sd();
    if (err != ESP_OK) {
        s_sd_ready = false;
        ESP_LOGE(TAG, "SD mount failed (no formatting attempted); showing menu without SD: %s",
                 esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "Launcher hardware ready; display and touch callbacks attached; audio is lazy-init");
    ESP_LOGI(TAG, "Heap free=%u PSRAM free=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    return ESP_OK;
}

void waveshare_game_hw_backlight_off_for_ota(void)
{
    s_backlight_forced_off = true;
    if (s_backlight_pwm_ready) {
        apply_backlight_level();
    } else {
        (void)gpio_set_direction(GPIO_NUM_26, GPIO_MODE_OUTPUT);
        (void)gpio_set_level(GPIO_NUM_26, 1);
    }
}

bool waveshare_game_hw_sd_ready(void) { return s_sd_ready; }
