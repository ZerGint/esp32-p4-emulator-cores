#include "waveshare_game_hw.h"
#include "md_ui_font_data.h"
#if defined(MD3_PERF_PROFILE)
#include "md3_pprof.h"
#endif

#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#if defined(MD3_AUDIO_PCM_CAPTURE)
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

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
#include "xbox_ble_report.h"
#include "xbox_ble_host.h"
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
#define MD_HUD_BUTTON_TOP 5u
#define MD_HUD_BUTTON_W 64u
#define MD_HUD_BUTTON_H 26u
#define MD_HUD_START_X 422u
#define MD_HUD_MENU_X 710u
#define NES_X 144u
#define NES_W 512u
#define NES_H 480u
#define AUDIO_RATE_DEFAULT 22050u
/* PicoDrive emits 882 stereo frames per PAL frame at 44.1 kHz. */
#define AUDIO_BLOCK_FRAMES 900u
#define AUDIO_CHANNELS 2u
#define AUDIO_DMA_DESC_COUNT 8u
#define AUDIO_DMA_FRAME_COUNT 256u
#define AUDIO_DMA_BUFFER_BYTES (AUDIO_DMA_FRAME_COUNT * AUDIO_CHANNELS * sizeof(int16_t))
#define AUDIO_QUEUE_DEPTH 4u
#if defined(MD3_AUDIO_PCM_CAPTURE)
#define PCM_CAPTURE_SECONDS 5u
#define PCM_CAPTURE_FRAMES (44100u * PCM_CAPTURE_SECONDS)
#define PCM_CAPTURE_CHANNELS 2u
#define PCM_CAPTURE_DATA_BYTES (PCM_CAPTURE_FRAMES * PCM_CAPTURE_CHANNELS * sizeof(int16_t))
#define PCM_CAPTURE_WAV_BYTES (44u + PCM_CAPTURE_DATA_BYTES)
enum { PCM_CAPTURE_IDLE, PCM_CAPTURE_ARMED, PCM_CAPTURE_ACTIVE,
       PCM_CAPTURE_READY, PCM_CAPTURE_SAVING };
static int16_t *s_pcm_capture;
static uint32_t s_pcm_capture_frames;
static volatile uint32_t s_pcm_capture_state;
static TaskHandle_t s_pcm_capture_task;
#endif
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
    int16_t samples[AUDIO_BLOCK_FRAMES * AUDIO_CHANNELS];
} audio_block_t;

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
static portMUX_TYPE s_audio_diag_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_audio_diag_written_frames;
static uint32_t s_audio_diag_drops;
static uint32_t s_audio_diag_write_errors;
static uint32_t s_audio_diag_queue_starvations;
#if defined(MD3_PERF_PROFILE)
static uint32_t s_audio_diag_queue_high_water;
#endif
static i2s_chan_handle_t s_i2s_tx;
static const uint8_t s_audio_dma_silence[AUDIO_DMA_BUFFER_BYTES] = {0};
static bool s_sd_ready;
static bool s_touch_ready;
static bool s_audio_ready;
static bool s_audio_muted;
static bool s_backlight_pwm_ready;
static bool s_backlight_forced_off = true;
static uint8_t s_brightness_percent = 100u;
/* Set before clearing the PCM queue so an already-dequeued block cannot
 * escape the pause fence and unmute/replay stale audio from the game menu. */
static volatile bool s_audio_pause_requested;
static volatile uint32_t s_audio_epoch;
static uint8_t s_volume_percent = 70;
static uint32_t s_audio_rate = AUDIO_RATE_DEFAULT;
static volatile bool s_nes_button_swap;
static volatile bool s_raw_gamepad;
static uint8_t s_hud_volume[2] = {UINT8_MAX, UINT8_MAX};
static esp_timer_handle_t s_volume_save_timer;
static TaskHandle_t s_volume_save_task;

static esp_err_t present_draw_buffer(void);
static esp_err_t begin_draw_buffer(void);
static esp_err_t apply_codec_volume(uint8_t volume);
static void apply_backlight_level(void);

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
 * still being scanned out; anything erased and redrawn there could flicker.
 * The fb-switch event (the project's IDF patch,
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

static uint16_t menu_color(uint32_t color);
static __attribute__((unused)) void circle(uint32_t cx, uint32_t cy, uint32_t radius, uint16_t color);
static void hud_round_rect_outline(uint32_t x, uint32_t y, uint32_t w,
                                   uint32_t h, uint32_t radius,
                                   uint16_t fill, uint16_t outline);

typedef struct {
    uint8_t cell_w;
    uint8_t cell_h;
    uint16_t packed_glyph_bytes;
    const uint8_t *advance;
    const uint8_t *width;
    const uint8_t *bitmap;
} md_ui_font_t;

static bool md_ui_get_font(uint8_t font_size, md_ui_font_t *font)
{
    if (font == NULL) return false;
    if (font_size == 16u) {
        *font = (md_ui_font_t){
            .cell_w = MD_UI_FONT16_CELL_W,
            .cell_h = MD_UI_FONT16_CELL_H,
            .packed_glyph_bytes = MD_UI_FONT16_PACKED_GLYPH_BYTES,
            .advance = md_ui_font16_advance,
            .width = md_ui_font16_width,
            .bitmap = &md_ui_font16_bitmap[0][0],
        };
        return true;
    }
    if (font_size == 18u) {
        *font = (md_ui_font_t){
            .cell_w = MD_UI_FONT18_CELL_W,
            .cell_h = MD_UI_FONT18_CELL_H,
            .packed_glyph_bytes = MD_UI_FONT18_PACKED_GLYPH_BYTES,
            .advance = md_ui_font18_advance,
            .width = md_ui_font18_width,
            .bitmap = &md_ui_font18_bitmap[0][0],
        };
        return true;
    }
    return false;
}

static int md_ui_glyph_index(char ch)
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
    md_ui_font_t font;
    if (text == NULL || !md_ui_get_font(font_size, &font)) return 0;
    uint32_t width = 0;
    for (const char *p = text; *p != '\0'; ++p) {
        const int glyph = md_ui_glyph_index(*p);
        if (glyph >= 0) width += font.advance[glyph];
    }
    return width;
}

void waveshare_game_hw_menu_text(uint32_t x, uint32_t y, const char *text,
                                uint32_t color, uint8_t font_size)
{
    md_ui_font_t font;
    if (text == NULL || !md_ui_get_font(font_size, &font)) return;
    const uint16_t foreground = menu_color(color);
    for (const char *p = text; *p != '\0'; ++p) {
        const int glyph_index = md_ui_glyph_index(*p);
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
        ? MD_UI_FONT18_CELL_H : MD_UI_FONT16_CELL_H;
    const uint32_t x = cx >= text_width / 2u ? cx - text_width / 2u : 0u;
    const uint32_t y = cy >= text_height / 2u ? cy - text_height / 2u + 1u : 1u;
    gt_hud_text(x, y, text, 0xF2F7FFu, font_size);
}

static void hud_draw_centered_in_rect(uint32_t x, uint32_t y, uint32_t w,
                                      uint32_t h, const char *text,
                                      uint8_t font_size)
{
    const uint32_t text_width = waveshare_game_hw_menu_text_width(text, font_size);
    const uint32_t text_height = font_size == 18u
        ? MD_UI_FONT18_CELL_H : MD_UI_FONT16_CELL_H;
    const uint32_t text_x = x + (w > text_width ? (w - text_width) / 2u : 0u);
    const uint32_t text_y = y + (h > text_height ? (h - text_height) / 2u : 0u) + 1u;
    gt_hud_text(text_x, text_y, text, 0xF2F7FFu, font_size);
}

static uint16_t menu_color(uint32_t color)
{
    if (color <= UINT16_MAX) return (uint16_t)color;
    return rgb565((uint8_t)(color >> 16), (uint8_t)(color >> 8),
                  (uint8_t)color);
}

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

/* Fill one contiguous physical row using aligned RGB565 pairs. memcpy keeps
 * the 32-bit transfer alignment-safe even if a future framebuffer starts at
 * a 16-bit-only boundary; an odd pixel is written as a halfword. */
static void fill_rgb565_span(uint16_t *pixels, uint32_t count, uint16_t color)
{
    const uint32_t pair = (uint32_t)color | ((uint32_t)color << 16);
    if (count != 0u && ((uintptr_t)pixels & 3u) != 0u) {
        *pixels++ = color;
        --count;
    }
    while (count >= 2u) {
        memcpy(pixels, &pair, sizeof(pair));
        pixels += 2;
        count -= 2u;
    }
    if (count != 0u) *pixels = color;
}

/* Logical y maps to a contiguous reverse-ordered run on physical row x. */
static void fill_logical_y_span(uint32_t x, uint32_t y, uint32_t count,
                                uint16_t color)
{
    if (s_draw_buffer == NULL || x >= LCD_LOGICAL_W || y >= LCD_LOGICAL_H ||
        count == 0u) return;
    if (count > LCD_LOGICAL_H - y) count = LCD_LOGICAL_H - y;
    const uint32_t physical_x = LCD_PHYS_W - 1u - y;
    uint16_t *first = s_draw_buffer + x * LCD_PHYS_W + physical_x;
    /* physical_x descends as logical y advances; reverse-fill contiguous RAM. */
    fill_rgb565_span(first - (count - 1u), count, color);
}

/* Logical x advances by one physical row, so an x span is strided in RAM. */
static void fill_logical_x_span(uint32_t x, uint32_t y, uint32_t count,
                                uint16_t color)
{
    if (y >= LCD_LOGICAL_H || count == 0u) return;
    if (x >= LCD_LOGICAL_W) return;
    if (count > LCD_LOGICAL_W - x) count = LCD_LOGICAL_W - x;
    for (uint32_t xx = x; xx < x + count; ++xx)
        logical_pixel(xx, y, color);
}

static void fill_logical_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                              uint16_t color)
{
    if (x >= LCD_LOGICAL_W || y >= LCD_LOGICAL_H || w == 0u || h == 0u)
        return;
    if (w > LCD_LOGICAL_W - x) w = LCD_LOGICAL_W - x;
    if (h > LCD_LOGICAL_H - y) h = LCD_LOGICAL_H - y;
    /* The framebuffer is transposed: x selects its row, while y is contiguous. */
    for (uint32_t xx = x; xx < x + w; ++xx)
        fill_logical_y_span(xx, y, h, color);
}

esp_err_t waveshare_game_hw_menu_begin(uint32_t background)
{
    esp_err_t err = begin_draw_buffer();
    if (err != ESP_OK) return err;
    s_game_fb_initialized[0] = false;
    s_game_fb_initialized[1] = false;
    fill_logical_rect(0, 0, LCD_LOGICAL_W, LCD_LOGICAL_H,
                      menu_color(background));
    return ESP_OK;
}

/* Snapshot the settled, already-scaled LCD image once. Each refresh starts
 * from that immutable image and renders into the inactive panel framebuffer. */
esp_err_t waveshare_game_hw_menu_overlay_begin(void)
{
    if (s_display_mutex == NULL ||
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
    if (begin_draw_buffer() != ESP_OK) {
        xSemaphoreGive(s_display_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_active_fb > 1u || s_framebuffers[s_active_fb] == NULL ||
        s_draw_buffer == NULL) {
        s_draw_buffer = NULL;
        xSemaphoreGive(s_display_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_menu_snapshot_valid) {
        memcpy(s_menu_snapshot, s_framebuffers[s_active_fb],
               LCD_PHYS_W * LCD_PHYS_H * sizeof(*s_menu_snapshot));
        s_menu_snapshot_valid = true;
    }
    memcpy(s_draw_buffer, s_menu_snapshot,
           LCD_PHYS_W * LCD_PHYS_H * sizeof(*s_menu_snapshot));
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
    if (radius == 0 || radius > w / 2u || radius > h / 2u) {
        fill_logical_rect(x, y, w, h, pixel_color);
        return;
    }
    if (x >= LCD_LOGICAL_W || y >= LCD_LOGICAL_H || w == 0u || h == 0u)
        return;
    const int32_t r = (int32_t)radius;
    const int32_t r2 = r * r;
    const uint32_t x_end = w > UINT32_MAX - x ? UINT32_MAX : x + w;
    const uint32_t y_end = h > UINT32_MAX - y ? UINT32_MAX : y + h;
    const uint32_t clipped_x0 = x < LCD_LOGICAL_W ? x : LCD_LOGICAL_W;
    const uint32_t clipped_x1 = x_end < LCD_LOGICAL_W ? x_end : LCD_LOGICAL_W;
    const uint32_t clipped_y0 = y < LCD_LOGICAL_H ? y : LCD_LOGICAL_H;
    const uint32_t clipped_y1 = y_end < LCD_LOGICAL_H ? y_end : LCD_LOGICAL_H;
    for (uint32_t py = clipped_y0; py < clipped_y1; ++py) {
        int32_t cy = (int32_t)py;
        if (py < y + radius) cy = (int32_t)(y + radius);
        else if (py >= y_end - radius)
            cy = (int32_t)(y_end - radius - 1u);
        const int32_t dy = (int32_t)py - cy;
        const int32_t remaining = r2 - dy * dy;
        if (remaining < 0) continue;
        int32_t dx = 0;
        while ((dx + 1) * (dx + 1) <= remaining) ++dx;

        uint32_t span_x0 = x;
        uint32_t span_x1 = x_end;
        if (py < y + radius || py >= y_end - radius) {
            span_x0 += radius - (uint32_t)dx;
            span_x1 -= radius - (uint32_t)dx;
        }
        if (span_x0 < clipped_x0) span_x0 = clipped_x0;
        if (span_x1 > clipped_x1) span_x1 = clipped_x1;
        if (span_x0 < span_x1)
            fill_logical_x_span(span_x0, py, span_x1 - span_x0, pixel_color);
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
    if (s_menu_snapshot == NULL) return ESP_OK;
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

void waveshare_game_hw_menu_overlay_discard(void)
{
    if (s_menu_snapshot != NULL) {
        heap_caps_free(s_menu_snapshot);
        s_menu_snapshot = NULL;
    }
    s_menu_snapshot_valid = false;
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

static bool xbox_hid_ready(void)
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
    const uint32_t x_end = x + w, y_end = y + h;
    const uint32_t gx_end = game_x + game_w, gy_end = game_y + game_h;
    const uint32_t ix0 = x > game_x ? x : game_x;
    const uint32_t iy0 = y > game_y ? y : game_y;
    const uint32_t ix1 = x_end < gx_end ? x_end : gx_end;
    const uint32_t iy1 = y_end < gy_end ? y_end : gy_end;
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
    hud_round_rect_outline(MD_HUD_MENU_X, MD_HUD_BUTTON_TOP,
                           MD_HUD_BUTTON_W, MD_HUD_BUTTON_H, 7, tile, border);
    hud_draw_centered_in_rect(MD_HUD_MENU_X, MD_HUD_BUTTON_TOP,
                              MD_HUD_BUTTON_W, MD_HUD_BUTTON_H, "MENU", 16);
}

/* The touch gamepad (everything except MENU). */
static void draw_pad_controls(void)
{
    const uint16_t tile = menu_color(GT_PANEL);
    const uint16_t border = menu_color(GT_BORDER);
    const uint16_t halo = menu_color(gt_theme()->bg);
    gt_plus_frame(GT_DPAD_CX, GT_DPAD_CY, GT_DPAD_HALF, GT_DPAD_ARM, 2, border, halo);
    /* Keep Genesis A/B/C and their positions; match the SNES two-pixel rim. */
    gt_ring(GT_MD_A_X, GT_MD_A_Y, GT_FACE_R, 2, border, halo);
    gt_ring(GT_MD_B_X, GT_MD_B_Y, GT_FACE_R, 2, border, halo);
    gt_ring(GT_MD_C_X, GT_MD_C_Y, GT_FACE_R, 2, border, halo);
    /* Match NES utility buttons: same size and 5 px top margin. */
    hud_round_rect_outline(MD_HUD_START_X, MD_HUD_BUTTON_TOP,
                           MD_HUD_BUTTON_W, MD_HUD_BUTTON_H, 7, tile, border);
    hud_draw_centered(GT_MD_A_X, GT_MD_A_Y, "A", 16);
    hud_draw_centered(GT_MD_B_X, GT_MD_B_Y, "B", 16);
    hud_draw_centered(GT_MD_C_X, GT_MD_C_Y, "C", 16);
    hud_draw_centered_in_rect(MD_HUD_START_X, MD_HUD_BUTTON_TOP,
                              MD_HUD_BUTTON_W, MD_HUD_BUTTON_H, "START", 16);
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
    const bool connected = xbox_hid_ready();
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
    esp_err_t err = cache_writeback_frame(s_draw_buffer);
    if (err != ESP_OK) return err;
    s_fb_requested = s_render_fb;
    if (s_fb_switch_done != NULL) {
        (void)xSemaphoreTake(s_fb_switch_done, 0);
        s_fb_switch_pending = true;
    }
    err = esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_PHYS_W, LCD_PHYS_H,
                                    s_draw_buffer);
    if (err != ESP_OK) s_fb_switch_pending = false;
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
        const int64_t wait_started_us = esp_timer_get_time();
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
#if defined(MD3_PERF_PROFILE)
        md3_pprof_add_external_us(MD3_PPROF_DISPLAY_WAIT,
            (uint32_t)(esp_timer_get_time() - wait_started_us));
#else
        (void)wait_started_us;
#endif
    } else if (s_vsync != NULL) {
        const int64_t wait_started_us = esp_timer_get_time();
        const BaseType_t got_boundary =
            xSemaphoreTake(s_vsync, pdMS_TO_TICKS(100));
#if defined(MD3_PERF_PROFILE)
        md3_pprof_add_external_us(MD3_PPROF_DISPLAY_WAIT,
            (uint32_t)(esp_timer_get_time() - wait_started_us));
#endif
        if (got_boundary != pdTRUE) {
            ESP_LOGW(TAG, "LCD frame boundary wait timed out; drawing into inactive framebuffer");
        }
    }
    s_render_fb = (uint8_t)(1u - s_active_fb);
    s_draw_buffer = s_framebuffers[s_render_fb];
    return s_draw_buffer != NULL ? ESP_OK : ESP_ERR_INVALID_STATE;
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

static int display_frame_internal(void *context, const uint16_t *pixels,
                                  uint32_t width, uint32_t height,
                                  uint32_t stride, bool allow_ppa)
{
    (void)context;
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

    bool used_ppa = false;
    const uint32_t offset_x = (LCD_PHYS_W - height * 2u) / 2u;
    const uint32_t bottom_x = offset_x + height * 2u;
    for (uint32_t y = 0; y < LCD_PHYS_H; ++y) {
        uint16_t *row = fb + y * LCD_PHYS_W;
        if (offset_x != 0) memset(row, 0, offset_x * sizeof(uint16_t));
        if (bottom_x < LCD_PHYS_W)
            memset(row + bottom_x, 0,
                   (LCD_PHYS_W - bottom_x) * sizeof(uint16_t));
    }

    if (allow_ppa && s_ppa_srm != NULL && s_ppa_done != NULL &&
        stride == width) {
        /* Rotate and 2x-scale directly into the inactive LCD framebuffer.
         * This removes the intermediate image and the CPU pixel-duplication
         * pass; the PPA's SRM scaling is bilinear, so verify pixel-art
         * sharpness on hardware before keeping this path in production. */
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
        (void)xSemaphoreTake(s_ppa_done, 0);
        const esp_err_t ppa_err = ppa_do_scale_rotate_mirror(s_ppa_srm, &config);
        if (ppa_err == ESP_OK) {
            (void)xSemaphoreTake(s_ppa_done, portMAX_DELAY);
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
    if (s_hud_volume[s_render_fb] != s_volume_percent)
        draw_volume_slider(s_render_fb);
    /* Keep touch controls visible: the NES image covers their screen area. */
    draw_game_controls(NES_X, offset_x, 2u * width, bottom_x - offset_x);
    const esp_err_t result = present_draw_buffer();
    xSemaphoreGive(s_display_mutex);
    return result;
}

static int display_frame(void *context, const uint16_t *pixels,
                         uint32_t width, uint32_t height, uint32_t stride)
{
    return display_frame_internal(context, pixels, width, height, stride, true);
}

/* Sharp (integer nearest-neighbour) 2x scaling. The PPA SRM scaler is
 * bilinear only, which blurs pixel art. In sharp mode the PPA rotates
 * (scale 1.0, an exact copy) into a small buffer; the display worker (core 1)
 * doubles every pixel into a few full framebuffer rows at a time, and the PPA
 * copies each chunk (scale 1.0, no rotation) into the PSRAM framebuffer.
 *
 * Writing the ~600 KiB image from the CPU would stream it through the shared
 * 128 KiB PSRAM L2 cache and slow the emulation core (measured in the GBA
 * port). GDMA async memcpy is not used: it allocates link descriptors from
 * internal DMA RAM for every copy, and MD leaves almost none (ESP_ERR_NO_MEM
 * mid-frame gave half-sharp frames, i.e. flicker). The PPA client already
 * exists and allocates nothing per frame. The two chunk buffers live in PSRAM:
 * 2 x 15 KiB, reused every chunk, so they stay cached. */
#define MD_SHARP_MAX_W 240u /* rotated: source height */
#define MD_SHARP_MAX_H 320u /* rotated: source width */
#define MD_SHARP_CHUNK_ROWS 8u /* rotated rows per chunk = 16 fb rows */
#define MD_SHARP_CHUNK_FB_ROWS (2u * MD_SHARP_CHUNK_ROWS)
#define MD_SHARP_CHUNK_PIXELS (MD_SHARP_CHUNK_FB_ROWS * LCD_PHYS_W)
#define MD_SHARP_CHUNK_BYTES (MD_SHARP_CHUNK_PIXELS * sizeof(uint16_t))
#define MD_SHARP_ALIGN 128u
#define MD_SHARP_NVS_NAMESPACE "md3"
#define MD_SHARP_NVS_KEY "sharp_pixels"

static volatile bool s_md_sharp_pixels;
static bool s_md_sharp_unavailable;
static uint16_t *s_md_rotated;
static size_t s_md_rotated_size;
static uint16_t *s_md_chunk[2];
/* Geometry the chunk borders were last cleared for. */
static uint32_t s_md_chunk_x = UINT32_MAX, s_md_chunk_w = UINT32_MAX;
static uint32_t s_md_sharp_failures;
/* Chunks live in internal RAM when available (2 x 15 KiB, allocated once
 * when sharp mode first draws) and GDMA copies them to the framebuffer
 * (~11-14 ms per frame on core 1). GDMA async memcpy allocates link
 * descriptors from internal DMA RAM for every copy; when that fails (seen in
 * the first seconds of play, while BLE and Hosted start), the same frame is
 * copied by the PPA from the same chunks instead, so no frame falls back to
 * the bilinear path. Without internal RAM the chunks live in PSRAM and only
 * the (slower) PPA copy is used. */
static bool s_md_chunks_internal;
static async_memcpy_handle_t s_md_mcp;
static SemaphoreHandle_t s_md_mcp_done;

static bool IRAM_ATTR md_sharp_dma_done(async_memcpy_handle_t mcp,
                                        async_memcpy_event_t *event, void *arg)
{
    (void)mcp;
    (void)event;
    (void)arg;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_md_mcp_done, &woken);
    return woken == pdTRUE;
}

static void md_sharp_install_gdma(void)
{
    s_md_mcp_done = xSemaphoreCreateCounting(2, 0);
    async_memcpy_config_t config = ASYNC_MEMCPY_DEFAULT_CONFIG();
    config.backlog = 4;
    config.dma_burst_size = 64;
    if (s_md_mcp_done != NULL &&
        esp_async_memcpy_install_gdma_axi(&config, &s_md_mcp) == ESP_OK) {
        /* A copy without DMA RAM for its link list is handled by the PPA
           fallback; the driver's own error line per copy would block on
           the console (~7 ms each) during the first seconds of play. */
        esp_log_level_set("async_mcp.gdma", ESP_LOG_NONE);
        return;
    }
    s_md_mcp = NULL;
    if (s_md_mcp_done != NULL) vSemaphoreDelete(s_md_mcp_done);
    s_md_mcp_done = NULL;
}

bool waveshare_game_hw_sharp_pixels(void)
{
    return s_md_sharp_pixels;
}

void waveshare_game_hw_set_sharp_pixels(bool enabled)
{
    if (s_md_sharp_pixels != enabled)
        ESP_LOGI(TAG, "MD_SCALE mode=%s", enabled ? "sharp" : "bilinear");
    s_md_sharp_pixels = enabled;
    nvs_handle_t handle;
    esp_err_t err = nvs_open(MD_SHARP_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, MD_SHARP_NVS_KEY, enabled ? 1u : 0u);
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }
    if (err != ESP_OK)
        ESP_LOGW(TAG, "Could not save %s/%s: %s", MD_SHARP_NVS_NAMESPACE,
                 MD_SHARP_NVS_KEY, esp_err_to_name(err));
}

static void load_sharp_pixels(void)
{
    nvs_handle_t handle;
    uint8_t value = 0;
    if (nvs_open(MD_SHARP_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        (void)nvs_get_u8(handle, MD_SHARP_NVS_KEY, &value);
        nvs_close(handle);
    }
    s_md_sharp_pixels = value != 0;
    ESP_LOGI(TAG, "MD_SCALE mode=%s (saved)",
             s_md_sharp_pixels ? "sharp" : "bilinear");
}

/* Output sample rate chosen in the game menu, saved in NVS md3/audio_hz.
   22.05 kHz by default: it halves the YM2612/PSG synthesis work (+6-10 shown
   fps in heavy scenes) and Mega Drive music sits mostly below its 11 kHz
   limit; 44.1 kHz keeps the top octave of cymbals and hiss. */
#define MD_AUDIO_NVS_KEY "audio_hz"
#define MD_AUDIO_RATE_DEFAULT 22050u
static uint32_t s_md_audio_rate_setting = MD_AUDIO_RATE_DEFAULT;

uint32_t waveshare_game_hw_audio_rate_setting(void)
{
    return s_md_audio_rate_setting;
}

void waveshare_game_hw_set_audio_rate_setting(uint32_t sample_rate)
{
    if (sample_rate != 22050u && sample_rate != 44100u) return;
    s_md_audio_rate_setting = sample_rate;
    nvs_handle_t handle;
    esp_err_t err = nvs_open(MD_SHARP_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_u32(handle, MD_AUDIO_NVS_KEY, sample_rate);
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }
    if (err != ESP_OK)
        ESP_LOGW(TAG, "Could not save %s/%s: %s", MD_SHARP_NVS_NAMESPACE,
                 MD_AUDIO_NVS_KEY, esp_err_to_name(err));
}

static void load_audio_rate_setting(void)
{
    nvs_handle_t handle;
    uint32_t value = 0;
    if (nvs_open(MD_SHARP_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        (void)nvs_get_u32(handle, MD_AUDIO_NVS_KEY, &value);
        nvs_close(handle);
    }
    s_md_audio_rate_setting = (value == 22050u || value == 44100u)
        ? value : MD_AUDIO_RATE_DEFAULT;
    ESP_LOGI(TAG, "MD_AUDIO rate=%u Hz (saved)", (unsigned)s_md_audio_rate_setting);
}

void waveshare_game_hw_log_internal_heap(const char *where)
{
    ESP_LOGI(TAG, "MEM %s internal free=%u largest=%u dma free=%u largest=%u "
             "psram free=%u", where,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static bool md_sharp_ready(void)
{
    if (s_md_rotated != NULL) return true;
    if (s_md_sharp_unavailable) return false;
    s_md_rotated_size = (MD_SHARP_MAX_W * MD_SHARP_MAX_H * sizeof(uint16_t) +
                         MD_SHARP_ALIGN - 1u) & ~(MD_SHARP_ALIGN - 1u);
    for (unsigned i = 0; i < 2u; ++i)
        s_md_chunk[i] = heap_caps_aligned_calloc(MD_SHARP_ALIGN, 1,
                MD_SHARP_CHUNK_BYTES,
                MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    s_md_chunks_internal = s_md_chunk[0] != NULL && s_md_chunk[1] != NULL;
    if (s_md_chunks_internal) md_sharp_install_gdma();
    if (!s_md_chunks_internal) {
        heap_caps_free(s_md_chunk[0]);
        heap_caps_free(s_md_chunk[1]);
        for (unsigned i = 0; i < 2u; ++i)
            s_md_chunk[i] = heap_caps_aligned_calloc(MD_SHARP_ALIGN, 1,
                    MD_SHARP_CHUNK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    }
    uint16_t *rotated = heap_caps_aligned_calloc(MD_SHARP_ALIGN, 1,
            s_md_rotated_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (s_md_chunk[0] == NULL || s_md_chunk[1] == NULL || rotated == NULL) {
        heap_caps_free(s_md_chunk[0]);
        heap_caps_free(s_md_chunk[1]);
        heap_caps_free(rotated);
        s_md_chunk[0] = s_md_chunk[1] = NULL;
        s_md_sharp_unavailable = true;
        ESP_LOGW(TAG, "MD sharp scaling unavailable: no PSRAM buffers; using bilinear");
        return false;
    }
    s_md_rotated = rotated;
    ESP_LOGI(TAG, "MD sharp scaling ready: copy=%s chunk_rows=%u",
             s_md_mcp != NULL ? "gdma_internal+ppa_fallback" :
             s_md_chunks_internal ? "ppa_internal" : "ppa_psram",
             (unsigned)MD_SHARP_CHUNK_ROWS);
    waveshare_game_hw_log_internal_heap("sharp_ready");
    return true;
}

/* Expand rotated rows [first, first + MD_SHARP_CHUNK_ROWS) into chunk: each
 * pixel becomes 2x2 at columns [x, x + 2 * w) of two full framebuffer rows.
 * The columns outside stay black (cleared when the geometry changes). */
static void md_expand_chunk(uint16_t *chunk, const uint16_t *rotated,
                            uint32_t w, uint32_t first, uint32_t x)
{
    for (uint32_t r = 0; r < MD_SHARP_CHUNK_ROWS; ++r) {
        const uint16_t *src = rotated + (first + r) * w;
        uint16_t *row0 = chunk + r * 2u * LCD_PHYS_W;
        uint32_t *dst = (uint32_t *)(row0 + x);
        for (uint32_t c = 0; c < w; ++c) {
            const uint32_t a = src[c];
            dst[c] = a | (a << 16);
        }
        memcpy(row0 + LCD_PHYS_W, row0, LCD_PHYS_W * sizeof(uint16_t));
    }
}

/* Copy one expanded chunk into framebuffer rows starting at fb_row. */
static esp_err_t md_sharp_copy_chunk(uint16_t *fb, const uint16_t *chunk,
                                     uint32_t fb_row)
{
    const ppa_srm_oper_config_t config = {
        .in = {
            .buffer = chunk,
            .pic_w = LCD_PHYS_W,
            .pic_h = MD_SHARP_CHUNK_FB_ROWS,
            .block_w = LCD_PHYS_W,
            .block_h = MD_SHARP_CHUNK_FB_ROWS,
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

static void md_sharp_failed(const char *stage, esp_err_t err,
                            const char *fallback)
{
    /* Rate-limit: a persistent failure would otherwise log every frame. */
    if ((s_md_sharp_failures++ % 300u) == 0u)
        ESP_LOGW(TAG, "MD sharp %s failed: %s; %s (count=%u)", stage,
                 esp_err_to_name(err), fallback, (unsigned)s_md_sharp_failures);
}

/* Draw the frame into fb at roi with exact 2x pixels. ESP_OK when drawn;
 * any error lets the caller use the bilinear PPA path for the whole frame. */
static esp_err_t md_present_sharp(const papp_video_frame_rgb565_t *frame,
                                  const md_native_video_roi_t *roi, uint16_t *fb)
{
    const uint32_t w = roi->source_height; /* rotated width */
    const uint32_t h = roi->source_width;  /* rotated height */
    const uint32_t x = roi->physical_x;
    if (w > MD_SHARP_MAX_W || h > MD_SHARP_MAX_H || (h % MD_SHARP_CHUNK_ROWS) != 0 ||
        (x & 1u) != 0 || x + 2u * w > LCD_PHYS_W ||
        roi->physical_y + 2u * h > LCD_PHYS_H)
        return ESP_ERR_INVALID_SIZE;
    if (!md_sharp_ready()) return ESP_ERR_NO_MEM;

    const ppa_srm_oper_config_t config = {
        .in = {
            .buffer = frame->pixels,
            .pic_w = frame->stride_pixels,
            .pic_h = frame->height,
            .block_w = roi->source_width,
            .block_h = roi->source_height,
            .block_offset_x = roi->source_x,
            .block_offset_y = roi->source_y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = s_md_rotated,
            .buffer_size = s_md_rotated_size,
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
        md_sharp_failed("rotate", err, "bilinear frame");
        return err;
    }
    (void)xSemaphoreTake(s_ppa_done, portMAX_DELAY);
    /* The driver invalidates the output before DMA; invalidate again so no
     * line prefetched during the transfer is read stale. */
    (void)esp_cache_msync(s_md_rotated, s_md_rotated_size,
                          ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);

    if (x != s_md_chunk_x || w != s_md_chunk_w) {
        memset(s_md_chunk[0], 0, MD_SHARP_CHUNK_BYTES);
        memset(s_md_chunk[1], 0, MD_SHARP_CHUNK_BYTES);
        s_md_chunk_x = x;
        s_md_chunk_w = w;
    }
    const uint32_t chunks = h / MD_SHARP_CHUNK_ROWS;
    const size_t first_row_bytes = (size_t)roi->physical_y * LCD_PHYS_W *
                                   sizeof(uint16_t);
    if (s_md_mcp != NULL && (first_row_bytes % MD_SHARP_ALIGN) == 0 &&
        ((uintptr_t)fb % MD_SHARP_ALIGN) == 0) {
        /* GDMA: expand chunk k + 1 while chunk k is copied; at most two
           copies in flight, one per chunk buffer, completed in order. */
        uint16_t *active = fb + (size_t)roi->physical_y * LCD_PHYS_W;
        unsigned in_flight = 0;
        for (uint32_t k = 0; k < chunks; ++k) {
            uint16_t *chunk = s_md_chunk[k & 1u];
            if (in_flight == 2u) {
                (void)xSemaphoreTake(s_md_mcp_done, portMAX_DELAY);
                --in_flight;
            }
            md_expand_chunk(chunk, s_md_rotated, w, k * MD_SHARP_CHUNK_ROWS, x);
            err = esp_async_memcpy(s_md_mcp, active + k * MD_SHARP_CHUNK_PIXELS,
                                   chunk, MD_SHARP_CHUNK_BYTES,
                                   md_sharp_dma_done, NULL);
            if (err != ESP_OK) break;
            ++in_flight;
        }
        while (in_flight > 0u) {
            (void)xSemaphoreTake(s_md_mcp_done, portMAX_DELAY);
            --in_flight;
        }
        if (err == ESP_OK) {
            (void)esp_cache_msync(active,
                                  (size_t)h * 2u * LCD_PHYS_W * sizeof(uint16_t),
                                  ESP_CACHE_MSYNC_FLAG_DIR_M2C |
                                      ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
            return ESP_OK;
        }
        /* No DMA RAM for a link list: copy this whole frame with the PPA. */
        md_sharp_failed("gdma copy", err, "PPA copies this frame");
        err = ESP_OK;
    }
    /* PPA: expand chunk k + 1 while the PPA copies chunk k. The PPA takes one
       transaction at a time; it writes back the chunk from the cache before
       reading it. */
    bool copying = false;
    for (uint32_t k = 0; k < chunks; ++k) {
        uint16_t *chunk = s_md_chunk[k & 1u];
        md_expand_chunk(chunk, s_md_rotated, w, k * MD_SHARP_CHUNK_ROWS, x);
        if (copying) (void)xSemaphoreTake(s_ppa_done, portMAX_DELAY);
        copying = false;
        err = md_sharp_copy_chunk(fb, chunk,
                                  roi->physical_y + k * MD_SHARP_CHUNK_FB_ROWS);
        if (err != ESP_OK) break;
        copying = true;
    }
    if (copying) (void)xSemaphoreTake(s_ppa_done, portMAX_DELAY);
    if (err != ESP_OK) {
        md_sharp_failed("copy", err, "bilinear frame");
        return err;
    }
    /* The overlays drawn next read and write this area through the cache. */
    (void)esp_cache_msync(fb + (size_t)roi->physical_y * LCD_PHYS_W,
                          (size_t)h * 2u * LCD_PHYS_W * sizeof(uint16_t),
                          ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
    return ESP_OK;
}

static int display_frame_native_rgb565_impl(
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
#if defined(MD3_RUN_STATS)
    {
        /* Profiling builds: log the frame geometry whenever it changes. */
        static uint32_t last[8];
        const uint32_t now[8] = { frame->width, frame->height, frame->viewport.x,
            frame->viewport.y, frame->viewport.width, frame->viewport.height,
            roi.physical_x, roi.physical_y };
        if (memcmp(last, now, sizeof(now)) != 0) {
            memcpy(last, now, sizeof(now));
            ESP_LOGI(TAG, "MD_VIDEO_GEOMETRY frame=%ux%u viewport=%u,%u %ux%u "
                     "physical=%u,%u sharp=%d", (unsigned)now[0], (unsigned)now[1],
                     (unsigned)now[2], (unsigned)now[3], (unsigned)now[4],
                     (unsigned)now[5], (unsigned)now[6], (unsigned)now[7],
                     s_md_sharp_pixels ? 1 : 0);
        }
    }
#endif
    if (begin_draw_buffer() != ESP_OK) return ESP_ERR_INVALID_STATE;
    uint16_t *fb = s_draw_buffer;
    /* The bilinear PPA path writes only the picture area: when a game
       switches between 320 and 256 columns (Contra's intro does), the old
       wider picture would stay beside the new one. Clear each framebuffer
       once per picture placement. */
    static uint32_t s_fb_picture[2][2] = {
        { UINT32_MAX, UINT32_MAX }, { UINT32_MAX, UINT32_MAX } };
    if (s_game_fb_initialized[s_render_fb] &&
        (s_fb_picture[s_render_fb][0] != (roi.physical_x << 16 | roi.physical_y) ||
         s_fb_picture[s_render_fb][1] != (roi.physical_width << 16 | roi.physical_height)))
        s_game_fb_initialized[s_render_fb] = false;
    if (!s_game_fb_initialized[s_render_fb]) {
        memset(fb, 0, LCD_PHYS_W * LCD_PHYS_H * sizeof(uint16_t));
        s_game_fb_initialized[s_render_fb] = true;
        s_hud_volume[s_render_fb] = UINT8_MAX;
        control_margins_invalidate(s_render_fb);
    }
    s_fb_picture[s_render_fb][0] = roi.physical_x << 16 | roi.physical_y;
    s_fb_picture[s_render_fb][1] = roi.physical_width << 16 | roi.physical_height;

    bool used_ppa = false;
    if (s_md_sharp_pixels && s_ppa_srm != NULL && s_ppa_done != NULL &&
        md_present_sharp(frame, &roi, fb) == ESP_OK)
        used_ppa = true;
    if (!used_ppa && s_ppa_srm != NULL && s_ppa_done != NULL &&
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
        const int64_t ppa_started_us = esp_timer_get_time();
        const esp_err_t ppa_err = ppa_do_scale_rotate_mirror(s_ppa_srm, &config);
#if defined(MD3_PERF_PROFILE)
        md3_pprof_add_external_us(MD3_PPROF_PPA,
            (uint32_t)(esp_timer_get_time() - ppa_started_us));
#endif
        if (ppa_err == ESP_OK) {
            const int64_t wait_started_us = esp_timer_get_time();
            (void)xSemaphoreTake(s_ppa_done, portMAX_DELAY);
#if defined(MD3_PERF_PROFILE)
            md3_pprof_add_external_us(MD3_PPROF_DISPLAY_WAIT,
                (uint32_t)(esp_timer_get_time() - wait_started_us));
#endif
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
    const int64_t display_submit_started_us = esp_timer_get_time();
    const int result = present_draw_buffer();
#if defined(MD3_PERF_PROFILE)
    md3_pprof_add_external_us(MD3_PPROF_DISPLAY_SUBMIT,
        (uint32_t)(esp_timer_get_time() - display_submit_started_us));
#endif
    return result;
}

static int display_frame_native_rgb565(
    void *context, const papp_video_frame_rgb565_t *frame)
{
    const int result = display_frame_native_rgb565_impl(context, frame);
    return result;
}

static int display_frame_indexed(void *context, const uint8_t *pixels,
                                 const uint16_t *palette, uint32_t width,
                                 uint32_t height, uint32_t stride)
{
    (void)context;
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
    if (!rendered) return ESP_ERR_INVALID_SIZE;
    if (s_hud_volume[s_render_fb] != s_volume_percent)
        draw_volume_slider(s_render_fb);
    draw_game_controls(0, 0, LCD_LOGICAL_W, LCD_LOGICAL_H);
    const esp_err_t result = present_draw_buffer();
    return result;
}

static uint32_t button_from_point(uint16_t px, uint16_t py)
{
    if (px >= LCD_PHYS_W || py >= LCD_PHYS_H) return 0;
    const uint16_t x = py;
    const uint16_t y = LCD_LOGICAL_H - 1u - px;
    if (x >= MD_HUD_MENU_X && x < MD_HUD_MENU_X + MD_HUD_BUTTON_W &&
        y >= MD_HUD_BUTTON_TOP && y < MD_HUD_BUTTON_TOP + MD_HUD_BUTTON_H)
        return PAPP_BUTTON_SHARE;
    if (x >= MD_HUD_START_X && x < MD_HUD_START_X + MD_HUD_BUTTON_W &&
        y >= MD_HUD_BUTTON_TOP && y < MD_HUD_BUTTON_TOP + MD_HUD_BUTTON_H)
        return PAPP_BUTTON_START;
    { const uint32_t dpad = gt_dpad_hit((int)x, (int)y); if (dpad != 0u) return dpad; }

    if (gt_in_circle(x, y, GT_MD_A_X, GT_MD_A_Y, GT_FACE_HIT_R)) return PAPP_BUTTON_X; /* Genesis A */
    if (gt_in_circle(x, y, GT_MD_B_X, GT_MD_B_Y, GT_FACE_HIT_R)) return PAPP_BUTTON_A; /* Genesis B */
    if (gt_in_circle(x, y, GT_MD_C_X, GT_MD_C_Y, GT_FACE_HIT_R)) return PAPP_BUTTON_B; /* Genesis C */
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

/* Touch points from the last GT911 read, physical panel coordinates. A
 * GT911 read over I2C costs ~0.65 ms of the emulation core; the frame loop
 * used to read it twice per frame (~1.35 ms, 8% of a 60 Hz frame). Now the
 * panel is read on every other input poll (~30 Hz) and the menu check uses
 * these cached points. */
static uint16_t s_touch_cache_x[5], s_touch_cache_y[5];
static uint8_t s_touch_cache_count;
static uint32_t s_touch_polls;

static void touch_cache_refresh(bool force)
{
    if (!s_touch_ready) return;
    if (!force && (s_touch_polls++ & 1u) != 0u) return;
    if (esp_lcd_touch_read_data(s_touch) != ESP_OK) return;
    uint16_t strength[5] = {0};
    uint8_t count = 0;
    (void)esp_lcd_touch_get_coordinates(s_touch, s_touch_cache_x, s_touch_cache_y,
                                        strength, &count, 5);
    s_touch_cache_count = count > 5u ? 5u : count;
}

esp_err_t waveshare_game_hw_touch_cached(uint16_t *logical_x,
                                         uint16_t *logical_y, uint8_t *count)
{
    if (logical_x == NULL || logical_y == NULL || count == NULL)
        return ESP_ERR_INVALID_ARG;
    *count = 0;
    if (!s_touch_ready) return ESP_ERR_INVALID_STATE;
    if (s_touch_cache_count == 0u) return ESP_OK;
    logical_x[0] = s_touch_cache_y[0];
    logical_y[0] = (uint16_t)(LCD_LOGICAL_H - 1u - s_touch_cache_x[0]);
    *count = 1;
    return ESP_OK;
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
                               bool apply_papp_controls, unsigned player_index)
{
    (void)context;
    if (buttons == NULL || player_index > 1u) return ESP_ERR_INVALID_ARG;
    uint32_t state = 0;
    const bool controller_ready = xbox_hid_ready();
    if (player_index == 0u && s_touch_ready) {
        touch_cache_refresh(false);
        const uint16_t *x = s_touch_cache_x, *y = s_touch_cache_y;
        const uint8_t count = s_touch_cache_count;
        {
            for (uint8_t i = 0; i < count; ++i) {
                /* Volume is an independent slider; never alias it to the
                 * Share/menu control. */
                if (!update_volume_from_touch(x[i], y[i])) {
                    const uint32_t touch_button = button_from_point(x[i], y[i]);
                    if (touch_button == PAPP_BUTTON_SHARE || !controller_ready)
                        state |= touch_button;
                }
            }
        }
    }
    game_input_state_t player_state = {0};
    game_input_get_player_state((uint8_t)(player_index + 1u), &player_state);
    if (player_index == 0u) gt_stick_apply(&player_state);
    const uint32_t gamepad_buttons = player_state.buttons;
    uint32_t mapped;
    if (player_index != 0u) {
        /* P2 only reaches the emulated controller. It cannot drive touch
         * controls, the launcher/menu action, or the global Guide action. */
        mapped = player_state.connected
            ? gamepad_buttons & ~(PAPP_BUTTON_GUIDE | PAPP_BUTTON_EXIT)
            : 0u;
    } else if (apply_papp_controls && s_raw_gamepad) {
        mapped = state | (gamepad_buttons & ~PAPP_BUTTON_GUIDE);
        if (gamepad_buttons & PAPP_BUTTON_GUIDE)
            mapped |= PAPP_BUTTON_SHARE;
    } else if (apply_papp_controls) {
        const int turbo_on =
            ((uint64_t)esp_timer_get_time() / 50000u & 1u) == 0u;
        mapped = state | (s_nes_button_swap
            ? xbox_ble_report_apply_nes_controls(gamepad_buttons, turbo_on)
            : xbox_ble_report_apply_game_controls(gamepad_buttons, turbo_on));
        if (!s_nes_button_swap && (gamepad_buttons & PAPP_BUTTON_GUIDE))
            mapped |= PAPP_BUTTON_SHARE;
    } else {
        /* Native MD input keeps Guide distinct from the on-screen Menu key. */
        mapped = state | gamepad_buttons;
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
    bool submitted_audio_once = false;
    for (;;) {
        audio_block_t *block = &s_audio_worker_block;
        const int64_t receive_start_us = esp_timer_get_time();
        if (xQueueReceive(s_audio_queue, block, portMAX_DELAY) != pdTRUE) continue;
        const int64_t queue_wait_us = esp_timer_get_time() - receive_start_us;
        if (submitted_audio_once &&
            queue_wait_us >= (int64_t)AUDIO_DMA_FRAME_COUNT * 1000000LL / s_audio_rate) {
            portENTER_CRITICAL(&s_audio_diag_mux);
            ++s_audio_diag_queue_starvations;
            portEXIT_CRITICAL(&s_audio_diag_mux);
        }
        if (xSemaphoreTake(s_audio_codec_mutex, portMAX_DELAY) != pdTRUE) continue;
        if (__atomic_load_n(&s_audio_pause_requested, __ATOMIC_ACQUIRE) ||
            block->epoch != __atomic_load_n(&s_audio_epoch, __ATOMIC_ACQUIRE)) {
            xSemaphoreGive(s_audio_codec_mutex);
            continue;
        }
        game_bt_audio_write(block->samples, block->count, s_volume_percent);
        game_ext_amp_write(block->samples, block->count, s_volume_percent);
        const int err = esp_codec_dev_write(s_codec, block->samples,
                                            block->count * AUDIO_CHANNELS *
                                                (int)sizeof(int16_t));
        if (err == ESP_CODEC_DEV_OK) {
            submitted_audio_once = true;
            portENTER_CRITICAL(&s_audio_diag_mux);
            s_audio_diag_written_frames += block->count;
            portEXIT_CRITICAL(&s_audio_diag_mux);
        } else {
            portENTER_CRITICAL(&s_audio_diag_mux);
            ++s_audio_diag_write_errors;
            portEXIT_CRITICAL(&s_audio_diag_mux);
        }
        if (err == ESP_CODEC_DEV_OK &&
            !__atomic_load_n(&s_audio_pause_requested, __ATOMIC_ACQUIRE) &&
            s_audio_muted && s_volume_percent != 0u) {
            const int mute_err = esp_codec_dev_set_out_mute(s_codec, false);
            if (mute_err == ESP_CODEC_DEV_OK) s_audio_muted = false;
            else ESP_LOGW(TAG, "Could not unmute ES8311 on fresh PCM: %d", mute_err);
        }
        xSemaphoreGive(s_audio_codec_mutex);
        if (err != ESP_CODEC_DEV_OK) ESP_LOGW(TAG, "ES8311 PCM write failed: %d", err);
    }
}

#if defined(MD3_AUDIO_PCM_CAPTURE)
static void pcm_capture_put_le16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void pcm_capture_put_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static uint32_t pcm_capture_crc32_update(uint32_t crc, const uint8_t *data,
                                         size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return crc;
}

static uint32_t pcm_capture_crc32(const uint8_t *data, size_t size)
{
    return pcm_capture_crc32_update(0xffffffffu, data, size) ^ 0xffffffffu;
}

static bool pcm_capture_make_path(char path[96])
{
    struct stat st;
    if (mkdir("/sdcard/emulator/captures", 0775) != 0 && errno != EEXIST) {
        ESP_LOGE(TAG, "PCM_CAPTURE SD mkdir failed errno=%d", errno);
        return false;
    }
    if (stat("/sdcard/emulator/captures", &st) != 0 || !S_ISDIR(st.st_mode)) {
        ESP_LOGE(TAG, "PCM_CAPTURE SD path is not a directory");
        return false;
    }
    for (unsigned index = 1; index < 1000; ++index) {
        (void)snprintf(path, 96, "/sdcard/emulator/captures/picodrive_%03u.wav", index);
        if (stat(path, &st) != 0 && errno == ENOENT) return true;
    }
    ESP_LOGE(TAG, "PCM_CAPTURE no unused picodrive_NNN.wav name available");
    return false;
}

static bool pcm_capture_verify(const char *path, const uint8_t expected_header[44],
                               uint32_t expected_crc)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        ESP_LOGE(TAG, "PCM_CAPTURE SD readback open failed errno=%d", errno);
        return false;
    }
    uint8_t header[44];
    bool ok = fread(header, 1, sizeof(header), file) == sizeof(header) &&
              memcmp(header, expected_header, sizeof(header)) == 0;
    uint8_t chunk[4096];
    size_t read_total = 0;
    uint32_t crc = 0xffffffffu;
    while (ok && read_total < PCM_CAPTURE_DATA_BYTES) {
        const size_t want = PCM_CAPTURE_DATA_BYTES - read_total < sizeof(chunk)
            ? PCM_CAPTURE_DATA_BYTES - read_total : sizeof(chunk);
        const size_t got = fread(chunk, 1, want, file);
        if (got != want) {
            ok = false;
            break;
        }
        crc = pcm_capture_crc32_update(crc, chunk, got);
        read_total += got;
    }
    crc ^= 0xffffffffu;
    if (ok && (fgetc(file) != EOF || ferror(file) || crc != expected_crc)) ok = false;
    if (fclose(file) != 0) ok = false;
    ESP_LOGI(TAG, "PCM_CAPTURE readback bytes=%u pcm_crc32=%08" PRIx32
             " expected=%08" PRIx32 " result=%s",
             (unsigned)read_total, crc, expected_crc, ok ? "pass" : "fail");
    return ok;
}

static bool pcm_capture_save(void)
{
    if (!s_sd_ready || s_pcm_capture == NULL ||
        s_pcm_capture_frames != PCM_CAPTURE_FRAMES) {
        ESP_LOGE(TAG, "PCM_CAPTURE save precondition failed sd=%u frames=%u",
                 (unsigned)s_sd_ready, (unsigned)s_pcm_capture_frames);
        return false;
    }

    uint8_t header[44] = {0};
    memcpy(header, "RIFF", 4);
    pcm_capture_put_le32(header + 4, PCM_CAPTURE_WAV_BYTES - 8u);
    memcpy(header + 8, "WAVEfmt ", 8);
    pcm_capture_put_le32(header + 16, 16u);
    pcm_capture_put_le16(header + 20, 1u);
    pcm_capture_put_le16(header + 22, PCM_CAPTURE_CHANNELS);
    pcm_capture_put_le32(header + 24, 44100u);
    pcm_capture_put_le32(header + 28, 44100u * PCM_CAPTURE_CHANNELS * 2u);
    pcm_capture_put_le16(header + 32, PCM_CAPTURE_CHANNELS * 2u);
    pcm_capture_put_le16(header + 34, 16u);
    memcpy(header + 36, "data", 4);
    pcm_capture_put_le32(header + 40, PCM_CAPTURE_DATA_BYTES);
    const uint32_t pcm_crc = pcm_capture_crc32((const uint8_t *)s_pcm_capture,
                                               PCM_CAPTURE_DATA_BYTES);
    ESP_LOGI(TAG, "PCM_CAPTURE SD write begin frames=%u samples=%u wav_bytes=%u pcm_crc32=%08" PRIx32,
             (unsigned)PCM_CAPTURE_FRAMES, (unsigned)(PCM_CAPTURE_FRAMES * 2u),
             (unsigned)PCM_CAPTURE_WAV_BYTES, pcm_crc);

    char path[96];
    if (!pcm_capture_make_path(path)) return false;
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) {
        ESP_LOGE(TAG, "PCM_CAPTURE SD create failed path=%s errno=%d", path, errno);
        return false;
    }
    FILE *file = fdopen(fd, "wb");
    if (file == NULL) {
        const int saved_errno = errno;
        (void)close(fd);
        ESP_LOGE(TAG, "PCM_CAPTURE fdopen failed errno=%d", saved_errno);
        return false;
    }
    const size_t header_bytes = fwrite(header, 1, sizeof(header), file);
    const size_t data_bytes = header_bytes == sizeof(header)
        ? fwrite(s_pcm_capture, 1, PCM_CAPTURE_DATA_BYTES, file) : 0u;
    bool ok = header_bytes == sizeof(header) && data_bytes == PCM_CAPTURE_DATA_BYTES &&
              fflush(file) == 0 && ferror(file) == 0;
    const int sync_result = fsync(fd);
    if (sync_result != 0) ok = false;
    const int close_result = fclose(file);
    if (close_result != 0) ok = false;
    const size_t written = header_bytes + data_bytes;
    ESP_LOGI(TAG, "PCM_CAPTURE SD write done path=%s written_bytes=%u fsync=%d close=%d result=%s",
             path, (unsigned)written, sync_result, close_result, ok ? "pass" : "fail");
    if (!ok) {
        ESP_LOGE(TAG, "PCM_CAPTURE SD write failed errno=%d", errno);
        return false;
    }
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size != (off_t)PCM_CAPTURE_WAV_BYTES) {
        ESP_LOGE(TAG, "PCM_CAPTURE size verification failed path=%s expected=%u errno=%d",
                 path, (unsigned)PCM_CAPTURE_WAV_BYTES, errno);
        return false;
    }
    if (!pcm_capture_verify(path, header, pcm_crc)) {
        ESP_LOGE(TAG, "PCM_CAPTURE readback verification failed path=%s", path);
        return false;
    }
    ESP_LOGI(TAG, "PCM_CAPTURE SD save complete result=pass path=%s bytes=%u rate=44100 channels=2 bits=16 pcm_crc32=%08" PRIx32
             " card_safe_to_remove_after_power_off=1",
             path, (unsigned)PCM_CAPTURE_WAV_BYTES, pcm_crc);
    return true;
}

static void pcm_capture_task(void *arg)
{
    (void)arg;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (__atomic_load_n(&s_pcm_capture_state, __ATOMIC_ACQUIRE) != PCM_CAPTURE_READY)
            continue;
        __atomic_store_n(&s_pcm_capture_state, PCM_CAPTURE_SAVING, __ATOMIC_RELEASE);
        (void)pcm_capture_save();
        s_pcm_capture_frames = 0;
        __atomic_store_n(&s_pcm_capture_state, PCM_CAPTURE_IDLE, __ATOMIC_RELEASE);
    }
}
#endif

static esp_err_t apply_codec_volume(uint8_t volume)
{
    if (s_codec == NULL || s_audio_codec_mutex == NULL) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_audio_codec_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    const int codec_err = esp_codec_dev_set_out_vol(s_codec, volume);
    xSemaphoreGive(s_audio_codec_mutex);
    return codec_err == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
}

static int audio_queue_submit(const int16_t *samples, uint32_t count,
                              uint32_t sample_rate, bool stereo,
                              bool wait_for_space)
{
    if (__atomic_load_n(&s_audio_pause_requested, __ATOMIC_ACQUIRE))
        return ESP_OK;
    if (samples == NULL || count == 0 || count > AUDIO_BLOCK_FRAMES ||
        sample_rate != s_audio_rate || s_audio_queue == NULL ||
        s_audio_submit_mutex == NULL) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_audio_submit_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    if (__atomic_load_n(&s_audio_pause_requested, __ATOMIC_ACQUIRE)) {
        xSemaphoreGive(s_audio_submit_mutex);
        return ESP_OK;
    }
#if defined(MD3_AUDIO_PCM_CAPTURE)
    uint32_t capture_state = __atomic_load_n(&s_pcm_capture_state, __ATOMIC_ACQUIRE);
    if (capture_state == PCM_CAPTURE_ARMED) {
        uint32_t expected = PCM_CAPTURE_ARMED;
        if (__atomic_compare_exchange_n(&s_pcm_capture_state, &expected,
                                       PCM_CAPTURE_ACTIVE, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            ESP_LOGI(TAG, "PCM_CAPTURE started rate=44100 channels=2 bits=16 target_frames=%u",
                     (unsigned)PCM_CAPTURE_FRAMES);
            capture_state = PCM_CAPTURE_ACTIVE;
        } else {
            capture_state = expected;
        }
    }
    if (capture_state == PCM_CAPTURE_ACTIVE && s_pcm_capture != NULL) {
        const uint32_t remaining = PCM_CAPTURE_FRAMES - s_pcm_capture_frames;
        const uint32_t copy_frames = count < remaining ? count : remaining;
        memcpy(s_pcm_capture + (size_t)s_pcm_capture_frames * 2u,
               samples, (size_t)copy_frames * 2u * sizeof(int16_t));
        s_pcm_capture_frames += copy_frames;
        if (s_pcm_capture_frames == PCM_CAPTURE_FRAMES) {
            __atomic_store_n(&s_pcm_capture_state, PCM_CAPTURE_READY, __ATOMIC_RELEASE);
            ESP_LOGI(TAG, "PCM_CAPTURE complete frames=%u pcm_bytes=%u",
                     (unsigned)s_pcm_capture_frames, (unsigned)PCM_CAPTURE_DATA_BYTES);
            if (s_pcm_capture_task != NULL) xTaskNotifyGive(s_pcm_capture_task);
        }
    }
#endif
    audio_block_t *block = &s_audio_submit_block;
    block->count = (uint16_t)count;
    block->epoch = __atomic_load_n(&s_audio_epoch, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < count; ++i) {
        if (stereo) {
            block->samples[i * AUDIO_CHANNELS] = samples[i * AUDIO_CHANNELS];
            block->samples[i * AUDIO_CHANNELS + 1u] =
                samples[i * AUDIO_CHANNELS + 1u];
        } else {
            const int16_t sample = samples[i];
            block->samples[i * AUDIO_CHANNELS] = sample;
            block->samples[i * AUDIO_CHANNELS + 1u] = sample;
        }
    }
    if (wait_for_space) {
        if (xQueueSend(s_audio_queue, block, portMAX_DELAY) != pdTRUE) {
            xSemaphoreGive(s_audio_submit_mutex);
            return ESP_ERR_TIMEOUT;
        }
#if defined(MD3_PERF_PROFILE)
        const uint32_t depth = (uint32_t)uxQueueMessagesWaiting(s_audio_queue);
        portENTER_CRITICAL(&s_audio_diag_mux);
        if (depth > s_audio_diag_queue_high_water)
            s_audio_diag_queue_high_water = depth;
        portEXIT_CRITICAL(&s_audio_diag_mux);
#endif
        xSemaphoreGive(s_audio_submit_mutex);
        return ESP_OK;
    }
    if (xQueueSend(s_audio_queue, block, 0) != pdTRUE) {
        const BaseType_t removed = xQueueReceive(s_audio_queue,
                                                  &s_audio_stale_block, 0);
        if (removed == pdTRUE) {
            portENTER_CRITICAL(&s_audio_diag_mux);
            ++s_audio_diag_drops;
            portEXIT_CRITICAL(&s_audio_diag_mux);
        }
        if (xQueueSend(s_audio_queue, block, 0) == pdTRUE) {
#if defined(MD3_PERF_PROFILE)
            const uint32_t depth = (uint32_t)uxQueueMessagesWaiting(s_audio_queue);
            portENTER_CRITICAL(&s_audio_diag_mux);
            if (depth > s_audio_diag_queue_high_water)
                s_audio_diag_queue_high_water = depth;
            portEXIT_CRITICAL(&s_audio_diag_mux);
#endif
            xSemaphoreGive(s_audio_submit_mutex);
            return ESP_OK;
        }
        portENTER_CRITICAL(&s_audio_diag_mux);
        ++s_audio_diag_drops;
        portEXIT_CRITICAL(&s_audio_diag_mux);
        xSemaphoreGive(s_audio_submit_mutex);
        return ESP_ERR_TIMEOUT;
    }
#if defined(MD3_PERF_PROFILE)
    const uint32_t depth = (uint32_t)uxQueueMessagesWaiting(s_audio_queue);
    portENTER_CRITICAL(&s_audio_diag_mux);
    if (depth > s_audio_diag_queue_high_water)
        s_audio_diag_queue_high_water = depth;
    portEXIT_CRITICAL(&s_audio_diag_mux);
#endif
    xSemaphoreGive(s_audio_submit_mutex);
    return ESP_OK;
}

static int audio_submit(void *context, const int16_t *samples,
                        uint32_t count, uint32_t sample_rate)
{
    (void)context;
    return audio_queue_submit(samples, count, sample_rate, false, false);
}

void waveshare_game_hw_audio_diag_take(waveshare_audio_diag_t *stats)
{
    if (stats == NULL) return;
    portENTER_CRITICAL(&s_audio_diag_mux);
    stats->written_sample_frames = s_audio_diag_written_frames;
    stats->drops = s_audio_diag_drops;
    stats->write_errors = s_audio_diag_write_errors;
    stats->queue_starvations = s_audio_diag_queue_starvations;
#if defined(MD3_PERF_PROFILE)
    stats->queue_high_water = s_audio_diag_queue_high_water;
#endif
    s_audio_diag_written_frames = 0;
    s_audio_diag_drops = 0;
    s_audio_diag_write_errors = 0;
    s_audio_diag_queue_starvations = 0;
#if defined(MD3_PERF_PROFILE)
    s_audio_diag_queue_high_water = 0;
#endif
    portEXIT_CRITICAL(&s_audio_diag_mux);
    stats->queue_depth = s_audio_queue != NULL
        ? (uint32_t)uxQueueMessagesWaiting(s_audio_queue) : 0u;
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
#if defined(MD3_AUDIO_PCM_CAPTURE)
        ESP_LOGI(TAG, "SD mounted at /sdcard; diagnostic PCM WAV writes enabled; format_if_mount_failed=false");
#else
        ESP_LOGI(TAG, "SD mounted read-only by application at /sdcard; pins CLK43 CMD44 D0-D3=39..42");
#endif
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
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(s_audio_rate),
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
        .sample_rate = s_audio_rate, .channel = AUDIO_CHANNELS,
        .bits_per_sample = 16, .channel_mask = 0,
    };
    int codec_err = esp_codec_dev_open(s_codec, &sample_cfg);
    if (codec_err != ESP_CODEC_DEV_OK) return ESP_FAIL;
    codec_err = esp_codec_dev_set_out_vol(s_codec, s_volume_percent);
    if (codec_err != ESP_CODEC_DEV_OK) return ESP_FAIL;
    codec_err = esp_codec_dev_set_out_mute(s_codec, true);
    if (codec_err != ESP_CODEC_DEV_OK) return ESP_FAIL;
    game_ext_amp_init(s_audio_rate, GPIO_NUM_53);
    game_bt_audio_init(s_audio_rate, GPIO_NUM_53);
    s_audio_muted = true;
    s_audio_queue = xQueueCreate(AUDIO_QUEUE_DEPTH, sizeof(audio_block_t));
    if (s_audio_queue == NULL) return ESP_ERR_NO_MEM;
    s_audio_codec_mutex = xSemaphoreCreateMutex();
    if (s_audio_codec_mutex == NULL) return ESP_ERR_NO_MEM;
    s_audio_submit_mutex = xSemaphoreCreateMutex();
    if (s_audio_submit_mutex == NULL) return ESP_ERR_NO_MEM;
    __atomic_store_n(&s_audio_pause_requested, false, __ATOMIC_RELEASE);
    __atomic_store_n(&s_audio_epoch, 0u, __ATOMIC_RELEASE);
    if (xTaskCreate(audio_worker, "game_audio", 4096, NULL, 4, NULL) != pdPASS)
        return ESP_ERR_NO_MEM;
#if defined(MD3_AUDIO_PCM_CAPTURE)
    s_pcm_capture = heap_caps_malloc(PCM_CAPTURE_DATA_BYTES,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_pcm_capture == NULL) {
        ESP_LOGE(TAG, "PCM_CAPTURE PSRAM allocation failed bytes=%u",
                 (unsigned)PCM_CAPTURE_DATA_BYTES);
    } else if (xTaskCreate(pcm_capture_task, "pcm_capture", 6144, NULL, 3,
                           &s_pcm_capture_task) != pdPASS) {
        heap_caps_free(s_pcm_capture);
        s_pcm_capture = NULL;
        ESP_LOGE(TAG, "PCM_CAPTURE export task creation failed");
    } else {
        ESP_LOGI(TAG, "PCM_CAPTURE ready trigger=gamepad_A seconds=%u rate=44100 channels=2 bits=16 bytes=%u",
                 (unsigned)PCM_CAPTURE_SECONDS, (unsigned)PCM_CAPTURE_DATA_BYTES);
    }
#endif
    ESP_LOGI(TAG, "ES8311 ready PCM=%uHz stereo s16 I2S MCLK13 BCLK12 WS10 DOUT9 PA53; queue=%u blocks",
             (unsigned)s_audio_rate, AUDIO_QUEUE_DEPTH);
    if (s_volume_percent == 0) {
        s_audio_muted = true;
        ESP_LOGI(TAG, "Audio output volume is 0%%; output remains muted");
    } else {
        codec_err = esp_codec_dev_set_out_mute(s_codec, false);
        if (codec_err != ESP_CODEC_DEV_OK) return ESP_FAIL;
        s_audio_muted = false;
    }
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

esp_err_t waveshare_game_hw_native_audio_start(uint32_t sample_rate)
{
    if (sample_rate < 8000u || sample_rate > 48000u) return ESP_ERR_INVALID_ARG;
    if (s_audio_ready && sample_rate != s_audio_rate)
        return ESP_ERR_INVALID_STATE;
    s_audio_rate = sample_rate;
    if (!s_audio_ready) {
        esp_err_t err = init_audio();
        if (err != ESP_OK) return err;
        s_audio_ready = true;
    }
    if (s_audio_codec_mutex == NULL || s_audio_submit_mutex == NULL ||
        xSemaphoreTake(s_audio_submit_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    (void)xQueueReset(s_audio_queue);
    if (xSemaphoreTake(s_audio_codec_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        xSemaphoreGive(s_audio_submit_mutex);
        return ESP_ERR_TIMEOUT;
    }
    (void)xQueueReset(s_audio_queue);
    const int codec_err = esp_codec_dev_set_out_mute(s_codec, true);
    if (codec_err == ESP_CODEC_DEV_OK) {
        s_audio_muted = true;
        __atomic_store_n(&s_audio_pause_requested, false, __ATOMIC_RELEASE);
    }
    xSemaphoreGive(s_audio_codec_mutex);
    xSemaphoreGive(s_audio_submit_mutex);
    if (codec_err != ESP_CODEC_DEV_OK) return ESP_FAIL;
    ESP_LOGI(TAG, "AUDIO_START output remains muted until fresh PCM");
    return ESP_OK;
}

/* Change the output rate between games or while the game menu has audio
 * paused. Closing the codec device turns off the codec and the I2S channel;
 * opening it sets the new I2S clock, enables the channel and programs the
 * ES8311 dividers. Output stays muted until fresh PCM arrives, as after any
 * pause, so the change is a short silence rather than a click. */
esp_err_t waveshare_game_hw_native_audio_set_rate(uint32_t sample_rate)
{
    if (sample_rate < 8000u || sample_rate > 48000u) return ESP_ERR_INVALID_ARG;
    if (!s_audio_ready) {
        s_audio_rate = sample_rate;
        return ESP_OK;
    }
    if (sample_rate == s_audio_rate) return ESP_OK;
    if (s_audio_codec_mutex == NULL || s_audio_submit_mutex == NULL ||
        xSemaphoreTake(s_audio_submit_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    const bool was_paused =
        __atomic_load_n(&s_audio_pause_requested, __ATOMIC_ACQUIRE);
    __atomic_store_n(&s_audio_pause_requested, true, __ATOMIC_RELEASE);
    __atomic_add_fetch(&s_audio_epoch, 1u, __ATOMIC_ACQ_REL);
    (void)xQueueReset(s_audio_queue);
    if (xSemaphoreTake(s_audio_codec_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        __atomic_store_n(&s_audio_pause_requested, was_paused, __ATOMIC_RELEASE);
        xSemaphoreGive(s_audio_submit_mutex);
        return ESP_ERR_TIMEOUT;
    }
    (void)xQueueReset(s_audio_queue);
    (void)esp_codec_dev_close(s_codec);
    esp_codec_dev_sample_info_t sample_cfg = {
        .sample_rate = sample_rate, .channel = AUDIO_CHANNELS,
        .bits_per_sample = 16, .channel_mask = 0,
    };
    int codec_err = esp_codec_dev_open(s_codec, &sample_cfg);
    if (codec_err == ESP_CODEC_DEV_OK) {
        s_audio_rate = sample_rate;
        (void)esp_codec_dev_set_out_vol(s_codec, s_volume_percent);
    } else {
        /* Keep the device usable at the old rate. */
        sample_cfg.sample_rate = s_audio_rate;
        (void)esp_codec_dev_open(s_codec, &sample_cfg);
        (void)esp_codec_dev_set_out_vol(s_codec, s_volume_percent);
    }
    game_ext_amp_set_rate(s_audio_rate, GPIO_NUM_53);
    game_bt_audio_set_rate(s_audio_rate, GPIO_NUM_53);
    (void)esp_codec_dev_set_out_mute(s_codec, true);
    s_audio_muted = true;
    __atomic_store_n(&s_audio_pause_requested, was_paused, __ATOMIC_RELEASE);
    xSemaphoreGive(s_audio_codec_mutex);
    xSemaphoreGive(s_audio_submit_mutex);
    if (codec_err != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "AUDIO_RATE change to %u Hz failed: %d; kept %u Hz",
                 (unsigned)sample_rate, codec_err, (unsigned)s_audio_rate);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "AUDIO_RATE now %u Hz", (unsigned)s_audio_rate);
    return ESP_OK;
}

esp_err_t waveshare_game_hw_native_audio_submit(const int16_t *samples,
                                                uint32_t count,
                                                uint32_t sample_rate)
{
    return (esp_err_t)audio_submit(NULL, samples, count, sample_rate);
}

esp_err_t waveshare_game_hw_native_audio_submit_stereo(
    const int16_t *samples, uint32_t frames, uint32_t sample_rate)
{
    return (esp_err_t)audio_queue_submit(samples, frames, sample_rate, true, false);
}

esp_err_t waveshare_game_hw_native_audio_submit_stereo_blocking(
    const int16_t *samples, uint32_t frames, uint32_t sample_rate)
{
    return (esp_err_t)audio_queue_submit(samples, frames, sample_rate, true, true);
}

esp_err_t waveshare_game_hw_native_audio_capture_request(void)
{
#if defined(MD3_AUDIO_PCM_CAPTURE)
    if (s_pcm_capture == NULL || s_pcm_capture_task == NULL || !s_sd_ready)
        return ESP_ERR_INVALID_STATE;
    if (__atomic_load_n(&s_pcm_capture_state, __ATOMIC_ACQUIRE) != PCM_CAPTURE_IDLE)
        return ESP_ERR_INVALID_STATE;
    s_pcm_capture_frames = 0;
    uint32_t expected = PCM_CAPTURE_IDLE;
    if (!__atomic_compare_exchange_n(&s_pcm_capture_state, &expected,
                                     PCM_CAPTURE_ARMED, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return ESP_ERR_INVALID_STATE;
    ESP_LOGI(TAG, "PCM_CAPTURE request accepted; will capture next 5 seconds of full PicoDrive PCM");
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t waveshare_game_hw_native_present_rgb565(const uint16_t *pixels,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t stride_pixels)
{
    papp_video_frame_rgb565_t frame = {
        .pixels = pixels,
        .buffer_size_bytes = (size_t)stride_pixels * height * sizeof(uint16_t),
        .width = width,
        .height = height,
        .stride_pixels = stride_pixels,
        .viewport = {.x = 0, .y = 0, .width = width, .height = height},
        .geometry = PAPP_VIDEO_GEOMETRY_INTEGER_2X_CENTERED,
    };
    return (esp_err_t)display_frame_native_rgb565_impl(NULL, &frame);
}

uint8_t waveshare_game_hw_native_volume_get(void)
{
    return s_volume_percent;
}

esp_err_t waveshare_game_hw_native_volume_set(uint8_t volume)
{
    if (volume > 100u) return ESP_ERR_INVALID_ARG;
    s_volume_percent = volume;
    if (s_audio_ready) {
        const esp_err_t volume_err = apply_codec_volume(volume);
        if (volume_err != ESP_OK) return volume_err;
        if (s_audio_codec_mutex != NULL &&
            xSemaphoreTake(s_audio_codec_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
            const int mute_err = esp_codec_dev_set_out_mute(s_codec, volume == 0u);
            if (mute_err == ESP_CODEC_DEV_OK) s_audio_muted = volume == 0u;
            xSemaphoreGive(s_audio_codec_mutex);
            if (mute_err != ESP_CODEC_DEV_OK) return ESP_FAIL;
        }
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open("audio", NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_i32(handle, "output_volume", volume);
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }
    return err;
}

esp_err_t waveshare_game_hw_native_input_read(uint32_t *buttons)
{
    return (esp_err_t)input_read_internal(NULL, buttons, false, 0u);
}

esp_err_t waveshare_game_hw_native_input_read_player(unsigned player,
                                                     uint32_t *buttons)
{
    if (player > 1u) {
        if (buttons != NULL) *buttons = 0u;
        return buttons != NULL ? ESP_OK : ESP_ERR_INVALID_ARG;
    }
    return (esp_err_t)input_read_internal(NULL, buttons, false, player);
}

static esp_err_t audio_set_silent(void)
{
    if (!s_audio_ready || s_audio_queue == NULL || s_audio_codec_mutex == NULL ||
        s_audio_submit_mutex == NULL)
        return ESP_ERR_INVALID_STATE;

    if (xSemaphoreTake(s_audio_submit_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    __atomic_store_n(&s_audio_pause_requested, true, __ATOMIC_RELEASE);
    __atomic_add_fetch(&s_audio_epoch, 1u, __ATOMIC_ACQ_REL);
    (void)xQueueReset(s_audio_queue);
    xSemaphoreGive(s_audio_submit_mutex);

    /* Serialize with any codec/DMA write already in flight. */
    if (xSemaphoreTake(s_audio_codec_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "Timed out synchronizing audio stop");
        return ESP_ERR_TIMEOUT;
    }
    (void)xQueueReset(s_audio_queue);
    const int err = esp_codec_dev_set_out_mute(s_codec, true);
    if (err != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Failed to mute ES8311 after app exit: %d", err);
        xSemaphoreGive(s_audio_codec_mutex);
        return ESP_FAIL;
    }
    s_audio_muted = true;

    esp_err_t i2s_err = i2s_channel_disable(s_i2s_tx);
    if (i2s_err != ESP_OK) {
        ESP_LOGE(TAG, "AUDIO_STOP I2S TX disable failed: %s", esp_err_to_name(i2s_err));
        xSemaphoreGive(s_audio_codec_mutex);
        return i2s_err;
    }
    bool preload_ok = true;
    for (unsigned desc = 0; desc < AUDIO_DMA_DESC_COUNT; ++desc) {
        size_t bytes_loaded = 0;
        i2s_err = i2s_channel_preload_data(s_i2s_tx, s_audio_dma_silence,
                                           sizeof(s_audio_dma_silence), &bytes_loaded);
        if (i2s_err != ESP_OK || bytes_loaded != sizeof(s_audio_dma_silence)) {
            ESP_LOGE(TAG, "AUDIO_STOP silence preload failed desc=%u err=%s bytes=%u",
                     desc, esp_err_to_name(i2s_err), (unsigned)bytes_loaded);
            preload_ok = false;
            break;
        }
    }
    const esp_err_t enable_err = i2s_channel_enable(s_i2s_tx);
    if (enable_err != ESP_OK) {
        ESP_LOGE(TAG, "AUDIO_STOP I2S TX re-enable failed: %s", esp_err_to_name(enable_err));
    } else if (preload_ok) {
        ESP_LOGI(TAG, "AUDIO_STOP discarded PCM; %u I2S DMA descriptors filled with silence",
                 AUDIO_DMA_DESC_COUNT);
    }
    xSemaphoreGive(s_audio_codec_mutex);
    return enable_err != ESP_OK ? enable_err :
           preload_ok ? ESP_OK : ESP_FAIL;
}

esp_err_t waveshare_game_hw_audio_pause(void)
{
    const esp_err_t err = audio_set_silent();
    if (err == ESP_OK)
        ESP_LOGI(TAG, "AUDIO_PAUSE discarded PCM; ES8311 muted and I2S DMA primed with silence");
    return err;
}

esp_err_t waveshare_game_hw_audio_resume(void)
{
    if (!s_audio_ready || s_audio_queue == NULL || s_audio_codec_mutex == NULL ||
        s_audio_submit_mutex == NULL)
        return ESP_ERR_INVALID_STATE;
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
        __atomic_store_n(&s_audio_pause_requested, false, __ATOMIC_RELEASE);
        ESP_LOGI(TAG, "AUDIO_RESUME waiting for fresh PCM before unmute");
    }
    xSemaphoreGive(s_audio_codec_mutex);
    xSemaphoreGive(s_audio_submit_mutex);
    return err == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
}

void waveshare_game_hw_audio_stop(void)
{
    (void)audio_set_silent();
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
    load_sharp_pixels();
    load_audio_rate_setting();
    load_display_brightness();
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

bool waveshare_game_hw_sd_ready(void) { return s_sd_ready; }
