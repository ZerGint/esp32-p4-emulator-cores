/*
 * retro_gbc_run.c - Game Boy / Game Boy Color (gnuboy) on the Waveshare ESP32-P4.
 *
 * The core is the one of RetroESP32-P4 (components/retro_gnuboy). This file is the platform glue:
 * frame loop, video and audio tasks, input, the in-game menu (same look as the SNES / GBA menus
 * with an extra palette item) and the save state.
 */

#include "retro_gbc_run.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

#include "cpu.h"
#include "fb.h"
#include "gnuboy.h"
#include "hw.h"
#include "input.h"
#include "lcd.h"
#include "loader.h"
#include "mem.h"
#include "pcm.h"
#include "regs.h"
#include "rtc.h"
#include "sound.h"

#include "odroid_audio.h"
#include "odroid_compat.h"
#include "odroid_input.h"
#include "odroid_settings.h"
#include "waveshare_game_hw.h"
#include "../../common/game_touch_ui.h"
#include "../../common/game_menu_confirm.h"

static const char *TAG = "GBC_RUN";

#define GB_WIDTH 160
#define GB_HEIGHT 144
#define GB_AUDIO_RATE 32000
#define GB_FRAME_US 16743 /* 4194304 Hz / 70224 cycles = 59.7275 Hz */

/* Globals the core expects from the platform. */
const char *SD_BASE_PATH = "/sdcard";
struct fb fb;
struct pcm pcm;
int frame = 0;

void odroid_display_lock_gb_display(void) {}
void odroid_display_unlock_gb_display(void) {}
void odroid_display_show_sderr(int error) { ESP_LOGE(TAG, "SD card error %d", error); }

uint16_t *displayBuffer[2];  /* the core clears them when the LCD is switched off */
static int s_current_display;
static int16_t *s_audio[2];
static int s_current_audio;
static volatile int16_t *s_audio_ptr;
static volatile int s_audio_count;
static QueueHandle_t s_video_queue;
static QueueHandle_t s_audio_queue;
static volatile bool s_video_running, s_audio_running;
static volatile bool s_quit;

int pcm_submit(void)
{
    odroid_audio_submit((short *)s_audio_ptr, s_audio_count >> 1);
    return 1;
}

/* ------------------------------------------------------------------ palettes (monochrome games) */

typedef struct {
    const char *name;  /* menu font: A-Z, 0-9 and space only */
    uint32_t rgb[4];   /* lightest to darkest, 0xRRGGBB */
} gb_palette_t;

static const gb_palette_t kPalettes[] = {
    {"CLASSIC GREEN", {0xEFF3D5, 0xA3B67A, 0x37613B, 0x041C16}},
    {"GRAY", {0xFFFFFF, 0xAAAAAA, 0x555555, 0x000000}},
    {"AMBER", {0xFFE9B0, 0xE5A93C, 0x8A5A1A, 0x2B1A06}},
    {"BLUE NIGHT", {0xE6F4FF, 0x6FC3F2, 0x1E6FA8, 0x07203A}},
    {"SEPIA", {0xF2E6C8, 0xBFA374, 0x7A5E3A, 0x2A1E10}},
    {"ICE", {0xF4FBFF, 0xA8D8EA, 0x5B8FB9, 0x1B2A41}},
};
#define GB_PALETTE_COUNT ((int)(sizeof(kPalettes) / sizeof(kPalettes[0])))
static int s_palette;

void gnuboy_set_dmg_palette(const int *colors_bgr);

static void apply_palette(int index)
{
    if (index < 0 || index >= GB_PALETTE_COUNT) index = 0;
    s_palette = index;
    int bgr[4];
    for (int i = 0; i < 4; ++i) {
        const uint32_t c = kPalettes[index].rgb[i];
        bgr[i] = (int)(((c & 0xFFu) << 16) | (c & 0xFF00u) | ((c >> 16) & 0xFFu));
    }
    gnuboy_set_dmg_palette(bgr);
}

static void load_palette(void)
{
    uint8_t value = 0;
    nvs_handle_t nvs;
    if (nvs_open("gbc", NVS_READONLY, &nvs) == ESP_OK) {
        (void)nvs_get_u8(nvs, "palette", &value);
        nvs_close(nvs);
    }
    apply_palette(value);
}

static void store_palette(void)
{
    nvs_handle_t nvs;
    if (nvs_open("gbc", NVS_READWRITE, &nvs) == ESP_OK) {
        (void)nvs_set_u8(nvs, "palette", (uint8_t)s_palette);
        (void)nvs_commit(nvs);
        nvs_close(nvs);
    }
}

/* ------------------------------------------------------------------ video / audio tasks */

static void video_task(void *arg)
{
    (void)arg;
    s_video_running = true;
    uint16_t *frame_ptr;
    for (;;) {
        xQueuePeek(s_video_queue, &frame_ptr, portMAX_DELAY);
        if (frame_ptr == (uint16_t *)1) break;
        (void)waveshare_game_hw_native_present_gb_rgb565(frame_ptr);
        xQueueReceive(s_video_queue, &frame_ptr, portMAX_DELAY);
    }
    s_video_running = false;
    vTaskDelete(NULL);
}

static void audio_task(void *arg)
{
    (void)arg;
    s_audio_running = true;
    uint16_t *token;
    for (;;) {
        xQueuePeek(s_audio_queue, &token, portMAX_DELAY);
        if (token == (uint16_t *)1) break;
        pcm_submit();
        xQueueReceive(s_audio_queue, &token, portMAX_DELAY);
    }
    s_audio_running = false;
    vTaskDelete(NULL);
}

static void run_to_vblank(void)
{
    cpu_emulate(2280);
    while (R_LY > 0 && R_LY < 144) emu_step();

    /* The picture of this frame goes to the video task, the sound to the audio task. */
    uint16_t *picture = displayBuffer[s_current_display];
    xQueueSend(s_video_queue, &picture, portMAX_DELAY);
    s_current_display ^= 1;
    fb.ptr = (byte *)displayBuffer[s_current_display];

    rtc_tick();
    sound_mix();
    s_audio_ptr = s_audio[s_current_audio];
    s_audio_count = pcm.pos;
    void *token = (void *)0x1234;
    xQueueSend(s_audio_queue, &token, portMAX_DELAY);
    s_current_audio ^= 1;
    pcm.buf = s_audio[s_current_audio];
    pcm.pos = 0;

    if (!(R_LCDC & 0x80)) cpu_emulate(32832);
    while (R_LY > 0) emu_step();
}

/* Wait until the video and audio of the last frame have been handed over. */
static void drain_output(void)
{
    for (int i = 0; i < 200 && (uxQueueMessagesWaiting(s_video_queue) || uxQueueMessagesWaiting(s_audio_queue)); ++i)
        vTaskDelay(pdMS_TO_TICKS(2));
}

/* ------------------------------------------------------------------ save state */

static bool gbc_state_path(char *out, size_t size)
{
    const char *sav = sram_get_savefile_path();
    if (sav == NULL) return false;
    snprintf(out, size, "%s", sav);
    char *dot = strrchr(out, '.');
    if (dot != NULL && strcasecmp(dot, ".sav") == 0) strcpy(dot, ".sta");
    else strncat(out, ".sta", size - strlen(out) - 1);
    return true;
}

static bool gbc_state_exists(void)
{
    char path[512];
    struct stat st;
    return gbc_state_path(path, sizeof(path)) && stat(path, &st) == 0 && st.st_size > 0;
}

static bool gbc_state_save(void)
{
    char path[512];
    if (!gbc_state_path(path, sizeof(path))) return false;
    FILE *f = fopen(path, "wb");
    if (f == NULL) return false;
    savestate(f);
    const bool ok = fflush(f) == 0;
    fclose(f);
    ESP_LOGI(TAG, "STATE_SAVE %s %s", ok ? "ok" : "failed", path);
    return ok;
}

static bool gbc_state_load(void)
{
    char path[512];
    if (!gbc_state_path(path, sizeof(path))) return false;
    FILE *f = fopen(path, "rb");
    if (f == NULL) return false;
    loadstate(f);
    fclose(f);
    vram_dirty();
    pal_dirty();
    sound_dirty();
    mem_updatemap();
    ESP_LOGI(TAG, "STATE_LOAD ok %s", path);
    return true;
}

/* ------------------------------------------------------------------ in-game menu */

#define MENU_ITEMS 7
#define MENU_ITEM_SHARP 3
#define MENU_ITEM_PALETTE 4
#define MENU_ITEM_RESTART 5
#define MENU_ITEM_EXIT 6
#define MENU_PANEL_Y 56u
#define MENU_FIRST_Y 118u

static bool menu_touch_item(uint16_t x, uint16_t y, int *item)
{
    if (x < 274u || x >= 526u || y < MENU_FIRST_Y - 5u || y >= MENU_FIRST_Y - 5u + MENU_ITEMS * 40u) return false;
    const uint16_t row_y = (uint16_t)(y - (MENU_FIRST_Y - 5u));
    if (row_y % 40u >= 34u) return false;
    *item = row_y / 40u;
    return *item < MENU_ITEMS;
}

static bool menu_wait_for_release(void)
{
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(1500);
    for (;;) {
        odroid_gamepad_state state;
        odroid_input_gamepad_read(&state);
        uint16_t tx = 0, ty = 0;
        uint8_t count = 0;
        const bool touch = waveshare_game_hw_touch_read(&tx, &ty, &count) == ESP_OK && count != 0;
        if (!state.values[ODROID_INPUT_MENU] && !state.values[ODROID_INPUT_UP] &&
            !state.values[ODROID_INPUT_DOWN] && !state.values[ODROID_INPUT_A] &&
            !state.values[ODROID_INPUT_B] && !touch) return true;
        if ((int32_t)(xTaskGetTickCount() - deadline) >= 0) return false;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* Returns true when the user chose "exit game". */
/* Pad input for the YES / NO question of the menu. */
static uint32_t gbc_confirm_buttons(void)
{
    odroid_gamepad_state g;
    odroid_input_gamepad_read(&g);
    uint32_t b = 0;
    if (g.values[ODROID_INPUT_UP]) b |= GM_UP;
    if (g.values[ODROID_INPUT_DOWN]) b |= GM_DOWN;
    if (g.values[ODROID_INPUT_LEFT]) b |= GM_LEFT;
    if (g.values[ODROID_INPUT_RIGHT]) b |= GM_RIGHT;
    if (g.values[ODROID_INPUT_A] || g.values[ODROID_INPUT_START]) b |= GM_OK;
    if (g.values[ODROID_INPUT_B] || g.values[ODROID_INPUT_MENU]) b |= GM_BACK;
    return b;
}

/* RESTART GAME: a power-on reset of the core; the cartridge RAM stays as it is. */
static void gbc_restart_game(void)
{
    emu_reset();
    apply_palette(s_palette);  /* emu_reset rebuilt the palette tables */
    ESP_LOGI(TAG, "MENU_RESTART_GAME");
}

static bool show_menu(void)
{
    drain_output();
    if (waveshare_game_hw_audio_pause() != ESP_OK) ESP_LOGE(TAG, "Audio pause failed; showing the menu anyway");

    int sel = 0;
    bool has_state = gbc_state_exists();
    odroid_gamepad_state prev;
    odroid_input_gamepad_read(&prev);
    const char *status = NULL;
    uint32_t status_color = 0x36D9A0;
    int status_timeout = 0;
    bool exit_game = false, finished = false;
    uint16_t tx = 0, ty = 0;
    uint8_t tcount = 0;
    bool touch_was_down = waveshare_game_hw_touch_read(&tx, &ty, &tcount) == ESP_OK && tcount != 0;
    esp_err_t overlay_err = ESP_OK;

    while (!finished) {
        if (odroid_compat_exit_requested()) {
            exit_game = finished = true;
            break;
        }
        overlay_err = waveshare_game_hw_menu_overlay_begin();
        if (overlay_err != ESP_OK) break;
        waveshare_game_hw_menu_round_rect(250, MENU_PANEL_Y, 300, 368, 18, GT_BORDER);
        waveshare_game_hw_menu_round_rect(254, MENU_PANEL_Y + 4, 292, 360, 15, GT_PANEL);
        const char *title = "GAME MENU";
        waveshare_game_hw_menu_text((800u - waveshare_game_hw_menu_text_width(title, 18)) / 2u,
                                    MENU_PANEL_Y + 22u, title, GT_TEXT, 18);
        const bool sharp = waveshare_game_hw_sharp_pixels();
        char palette_label[40];
        snprintf(palette_label, sizeof(palette_label), "PALETTE %s", kPalettes[s_palette].name);
        const char *labels[MENU_ITEMS] = {"RESUME", "SAVE STATE", "LOAD STATE", NULL, palette_label, "RESTART GAME", "EXIT GAME"};
        for (int i = 0; i < MENU_ITEMS; ++i) {
            const bool disabled = i == 2 && !has_state;
            const bool toggle = i == MENU_ITEM_SHARP;
            const uint32_t y = MENU_FIRST_Y + (uint32_t)i * 40u;
            const char *label = toggle ? (sharp ? "SHARP PIXELS ON" : "SHARP PIXELS OFF") : labels[i];
            const uint32_t color = disabled ? GT_MUTED : i == sel ? GT_ACCENT
                                   : toggle ? (sharp ? 0x36D9A0u : GT_MUTED) : GT_TEXT;
            if (i == sel) {
                waveshare_game_hw_menu_round_rect(274, y - 5u, 252, 34, 8, GT_PLATE);
                waveshare_game_hw_menu_round_rect(284, y + 6u, 8, 8, 4, GT_ACCENT);
            }
            if (toggle) waveshare_game_hw_menu_round_rect(506, y + 6u, 8, 8, 4, sharp ? 0x36D9A0u : 0x3A4B5Cu);
            waveshare_game_hw_menu_text(400u - waveshare_game_hw_menu_text_width(label, 18) / 2u, y + 3u, label,
                                        color, 18);
        }
        if (status != NULL && status_timeout > 0) {
            waveshare_game_hw_menu_text((800u - waveshare_game_hw_menu_text_width(status, 16)) / 2u,
                                        MENU_PANEL_Y + 336u, status, status_color, 16);
            --status_timeout;
        }
        overlay_err = waveshare_game_hw_menu_overlay_present();
        if (overlay_err != ESP_OK) break;
        vTaskDelay(pdMS_TO_TICKS(100));

        odroid_gamepad_state gp;
        odroid_input_gamepad_read(&gp);
        tcount = 0;
        const bool touch_ok = waveshare_game_hw_touch_read(&tx, &ty, &tcount) == ESP_OK;
        const bool touch_down = touch_ok && tcount != 0;
        int tapped = -1;
        const bool item_tapped = touch_down && !touch_was_down && menu_touch_item(tx, ty, &tapped);

        if (gp.values[ODROID_INPUT_UP] && !prev.values[ODROID_INPUT_UP]) sel = (sel - 1 + MENU_ITEMS) % MENU_ITEMS;
        if (gp.values[ODROID_INPUT_DOWN] && !prev.values[ODROID_INPUT_DOWN]) sel = (sel + 1) % MENU_ITEMS;
        if (item_tapped) sel = tapped;
        if ((gp.values[ODROID_INPUT_A] && !prev.values[ODROID_INPUT_A]) || item_tapped) {
            if (sel == 0) {
                finished = true;
            } else if (sel == 1) {
                if (gbc_state_save()) { status = "SAVED OK"; status_color = 0x36D9A0; has_state = true; }
                else { status = "SAVE FAILED"; status_color = 0xFF6B6B; }
                status_timeout = 15;
            } else if (sel == 2 && has_state) {
                if (!game_menu_confirm("LOAD THE SAVED STATE?", "CURRENT PROGRESS WILL BE LOST", gbc_confirm_buttons)) {
                    /* declined: back to the menu */
                } else if (gbc_state_load()) finished = true;
                else { status = "LOAD FAILED"; status_color = 0xFF6B6B; status_timeout = 15; }
            } else if (sel == MENU_ITEM_SHARP) {
                waveshare_game_hw_set_sharp_pixels(!waveshare_game_hw_sharp_pixels());
            } else if (sel == MENU_ITEM_PALETTE) {
                apply_palette((s_palette + 1) % GB_PALETTE_COUNT);
                store_palette();
                if (hw.cgb) { status = "COLOR GAME USES OWN COLORS"; status_color = GT_MUTED; status_timeout = 15; }
            } else if (sel == MENU_ITEM_RESTART) {
                if (game_menu_confirm("RESTART THE GAME?", "UNSAVED PROGRESS WILL BE LOST", gbc_confirm_buttons)) {
                    gbc_restart_game();
                    finished = true;
                }
            } else if (sel == MENU_ITEM_EXIT) {
                exit_game = finished = true;
            }
        }
        if ((gp.values[ODROID_INPUT_MENU] && !prev.values[ODROID_INPUT_MENU]) ||
            (gp.values[ODROID_INPUT_B] && !prev.values[ODROID_INPUT_B]))
            finished = true;
        prev = gp;
        touch_was_down = touch_down;
    }

    if (!menu_wait_for_release()) ESP_LOGW(TAG, "Menu closed with held input after the release timeout");
    (void)waveshare_game_hw_menu_overlay_restore();
    if (!exit_game && waveshare_game_hw_audio_resume() != ESP_OK) ESP_LOGE(TAG, "Audio resume failed");
    return exit_game;
}

/* ------------------------------------------------------------------ main entry */

static void shutdown_tasks(void)
{
    void *discard;
    uint16_t *stop = (uint16_t *)1;
    while (xQueueReceive(s_audio_queue, &discard, 0) == pdTRUE) {}
    xQueueOverwrite(s_audio_queue, &stop);
    for (int i = 0; i < 500 && s_audio_running; ++i) vTaskDelay(1);
    while (xQueueReceive(s_video_queue, &discard, 0) == pdTRUE) {}
    xQueueOverwrite(s_video_queue, &stop);
    for (int i = 0; i < 500 && s_video_running; ++i) vTaskDelay(1);
}

void gbc_run(const char *rom_path)
{
    ESP_LOGI(TAG, "Starting Game Boy emulator, ROM=%s", rom_path);
    s_quit = false;
    const size_t picture_bytes = GB_WIDTH * GB_HEIGHT * sizeof(uint16_t);
    for (int i = 0; i < 2; ++i) {
        displayBuffer[i] = heap_caps_aligned_alloc(64, picture_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
        if (displayBuffer[i] == NULL) { ESP_LOGE(TAG, "No memory for the picture buffers"); return; }
        memset(displayBuffer[i], 0, picture_bytes);
    }
    const int audio_length = GB_AUDIO_RATE / 10 + 1;
    const size_t audio_bytes = (size_t)audio_length * sizeof(int16_t) * 2;
    s_audio[0] = heap_caps_malloc(audio_bytes, MALLOC_CAP_SPIRAM);
    s_audio[1] = heap_caps_malloc(audio_bytes, MALLOC_CAP_SPIRAM);
    if (s_audio[0] == NULL || s_audio[1] == NULL) { ESP_LOGE(TAG, "No memory for the audio buffers"); return; }

    odroid_audio_init(GB_AUDIO_RATE);
    memset(&pcm, 0, sizeof(pcm));
    pcm.hz = GB_AUDIO_RATE;
    pcm.stereo = 1;
    pcm.len = audio_length;
    pcm.buf = s_audio[0];
    s_current_audio = 0;
    s_current_display = 0;

    loader_init(NULL);
    load_palette();

    memset(&fb, 0, sizeof(fb));
    fb.w = GB_WIDTH;
    fb.h = GB_HEIGHT;
    fb.pelsize = 2;
    fb.pitch = fb.w * fb.pelsize;
    fb.indexed = 0;
    fb.ptr = (byte *)displayBuffer[0];
    fb.enabled = 1;
    fb.dirty = 0;

    s_video_queue = xQueueCreate(1, sizeof(uint16_t *));
    s_audio_queue = xQueueCreate(1, sizeof(uint16_t *));
    xTaskCreatePinnedToCore(video_task, "gbc_video", 4096, NULL, 5, NULL, 1);
    xTaskCreatePinnedToCore(audio_task, "gbc_audio", 4096, NULL, 5, NULL, 1);

    emu_reset();
    rtc.d = rtc.h = rtc.m = rtc.s = rtc.t = 1;
    sound_reset();
    lcd_begin();
    apply_palette(s_palette);  /* emu_reset rebuilt the palette tables */

    int64_t next_deadline = esp_timer_get_time();
    uint32_t frames = 0, sram_check = 0;
    bool menu_was_down = true;  /* ignore a MENU still held from the launcher */
    for (;;) {
        odroid_gamepad_state joy;
        odroid_input_gamepad_read(&joy);
        if (odroid_compat_exit_requested()) break;
        if (joy.values[ODROID_INPUT_MENU] && !menu_was_down) {
            if (show_menu()) break;
            odroid_input_gamepad_read(&joy);
            next_deadline = esp_timer_get_time();
        }
        menu_was_down = joy.values[ODROID_INPUT_MENU];

        pad_set(PAD_UP, joy.values[ODROID_INPUT_UP]);
        pad_set(PAD_RIGHT, joy.values[ODROID_INPUT_RIGHT]);
        pad_set(PAD_DOWN, joy.values[ODROID_INPUT_DOWN]);
        pad_set(PAD_LEFT, joy.values[ODROID_INPUT_LEFT]);
        pad_set(PAD_SELECT, joy.values[ODROID_INPUT_SELECT]);
        pad_set(PAD_START, joy.values[ODROID_INPUT_START]);
        pad_set(PAD_A, joy.values[ODROID_INPUT_A] || joy.values[ODROID_INPUT_X]);
        pad_set(PAD_B, joy.values[ODROID_INPUT_B] || joy.values[ODROID_INPUT_Y]);

        run_to_vblank();
        ++frames;
        frame = (int)frames;

        /* Battery RAM: write it out a few seconds after the game changed it. */
        if (++sram_check >= 300) {
            sram_check = 0;
            if (ram.sram_dirty) { sram_save(); ram.sram_dirty = 0; }
        }

        /* Pace to the real Game Boy frame rate (the audio output does not block). */
        next_deadline += GB_FRAME_US;
        const int64_t now = esp_timer_get_time();
        if (next_deadline > now) {
            const int64_t wait_us = next_deadline - now;
            if (wait_us > 2000) vTaskDelay(pdMS_TO_TICKS((wait_us - 1000) / 1000));
            while (esp_timer_get_time() < next_deadline) {}
        } else if (now - next_deadline > 100000) {
            next_deadline = now;  /* far behind: do not try to catch up */
        }
    }

    ESP_LOGI(TAG, "Shutting down the Game Boy emulator");
    drain_output();
    shutdown_tasks();
    loader_unload();
    {
        extern FILE *RomFile;
        if (RomFile) { fclose(RomFile); RomFile = NULL; }
    }
    vQueueDelete(s_video_queue);
    vQueueDelete(s_audio_queue);
    for (int i = 0; i < 2; ++i) {
        heap_caps_free(displayBuffer[i]);
        heap_caps_free(s_audio[i]);
        displayBuffer[i] = NULL;
        s_audio[i] = NULL;
    }
    pcm.buf = NULL;
}
