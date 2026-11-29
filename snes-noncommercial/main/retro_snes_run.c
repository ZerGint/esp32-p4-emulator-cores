/*
 * snes_run.c — Entry point for SNES (snes9x) emulator on ESP32-P4
 *
 * Loads a .smc/.sfc ROM from SD card into PSRAM, runs the snes9x emulator,
 * handles in-game menu, and returns to the launcher when the user exits.
 */

#include "retro_snes_run.h"
#include "odroid_compat.h"
#include "snes_frameskip_policy.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_log.h"

/* snes9x core headers */
#ifdef MIN
#undef MIN
#endif
#ifdef MAX
#undef MAX
#endif
#include "snes9x.h"
#include "soundux.h"
#include "memmap.h"
#include "apu.h"
#include "display.h"
#include "cpuexec.h"
#include "gfx.h"
#include "ppu.h"
#include "fxemu.h"
#include "fxinst.h"
#include "save.h"

/* Odroid platform */
#include "odroid_settings.h"
#include "odroid_audio.h"
#include "odroid_input.h"
#include "odroid_system.h"
#include "odroid_display.h"
#include "odroid_sdcard.h"
#include "waveshare_game_hw.h"
#include "../../common/game_touch_ui.h"
#include "../../common/game_menu_confirm.h"

static const char *TAG = "SNES_RUN";

/* ─── Configuration ─────────────────────────────────────────────── */
#define SNES_FB_W         256
#define SNES_FB_H         224
#define SNES_FB_H_EXT     239
#define SNES_FB_ALLOC_H   SNES_FB_H_EXT
#define AUDIO_SAMPLE_RATE 32000
#define AUDIO_FRAG_SIZE   512
#define TARGET_FPS        60

/* ─── Globals required by snes9x core ──────────────────────────── */
bool overclock_cycles = false;
int one_c = 4, slow_one_c = 5, two_c = 6;
extern SGFX GFX;

/* ─── Module state ─────────────────────────────────────────────── */
static volatile bool snes_quit_flag = false;
static volatile bool videoTaskRunning = false;
static volatile bool audioTaskRunning = false;
static volatile uint32_t s_audio_requested_frames;
static volatile uint32_t s_audio_completed_frames;

/* Forward declarations */

static uint16_t *snes_fb[2] = { NULL, NULL };  /* double-buffer for SNES output */
static uint8_t  *snes_subscreen = NULL;         /* dedicated SubScreen buffer */
static int snes_fb_write = 0;
static QueueHandle_t vidQueue;
static QueueHandle_t vidFreeQueue;
static SemaphoreHandle_t videoTaskDone;
static SemaphoreHandle_t videoBarrierDone;
static TaskHandle_t videoTaskHandle;
static uint32_t s_video_submit_drops;
static uint32_t s_video_buffer_skips;

typedef struct {
    uint8_t index;
    uint8_t height;
    bool barrier;
} snes_video_frame_t;

/* Audio offload — double-buffered audio, mixed and played on Core 1 */
static TaskHandle_t audioTaskHandle;

#define AUD_QUEUE_DEPTH 2
static int16_t *audio_dma_buf[AUD_QUEUE_DEPTH] = { NULL, NULL };

/* Audio buffer (mixing — used by audio task on Core 1) */
static int16_t *audio_buf = NULL;

/* The DSP advances at the native rate. Distribute fractional samples across
 * frames (e.g. 32000/60 = 533⅓) and select 50 Hz for PAL. */
#define AUDIO_FRAME_MAX  (AUDIO_SAMPLE_RATE / 50) /* PAL: 640 stereo frames */
#define AUD_OUT_MAX      AUDIO_FRAME_MAX
static int16_t *coherent_buf = NULL; /* up to AUDIO_FRAME_MAX frames from MixStereo */


#if SNES_RUN_STATS
/* Profiling builds: internal heap left after each start-up stage. */
void snes_heap_mark(const char *where)
{
    printf("SNES_HEAP_MARK %-14s internal free=%6u largest=%6u dma free=%6u\n", where,
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
}
#define HEAP_MARK(w) snes_heap_mark(w)
#else
#define HEAP_MARK(w) ((void)0)
#endif

/* ─── snes9x platform callbacks ─────────────────────────────────── */

/* Pristine copies of GFX buffer pointers — defined in gfx.c, used to
 * detect/repair corruption (Load-access-fault crash on DKC level entry). */
extern uint8_t *saved_ZBuffer;
extern uint8_t *saved_SubZBuffer;

/*
 * Allocate Z-buffers at 512-pixel width (not 256) so that SNES mode 5/6
 * rendering (RenderedScreenWidth = 512) cannot overrun the buffers.
 */
#define ZBUF_WIDTH  512

bool S9xInitDisplay(void)
{
    GFX.Pitch = SNES_FB_W * 2;
    GFX.ZPitch = SNES_FB_W;
    GFX.Screen = (uint8_t *)snes_fb[0];

    /* Dedicated SubScreen buffer — required for color math and OBJ processing.
     * gfx.c uses SubScreen as scratch for OBJ line data and as the color
     * addition/subtraction source. Sharing with Screen causes corruption. */
    GFX.SubScreen = snes_subscreen;

    GFX.ZBuffer = (uint8_t *)heap_caps_malloc(ZBUF_WIDTH * SNES_FB_H_EXT,
                                               MALLOC_CAP_SPIRAM);
    GFX.SubZBuffer = (uint8_t *)heap_caps_malloc(ZBUF_WIDTH * SNES_FB_H_EXT,
                                                  MALLOC_CAP_SPIRAM);
    if (!GFX.ZBuffer || !GFX.SubZBuffer) {
        ESP_LOGE(TAG, "Failed to allocate Z-buffers");
        return false;
    }

    /* Keep pristine copies so we can repair corruption later */
    saved_ZBuffer    = GFX.ZBuffer;
    saved_SubZBuffer = GFX.SubZBuffer;
    ESP_LOGI(TAG, "ZBuffer=%p  SubZBuffer=%p  (512×%d)",
             GFX.ZBuffer, GFX.SubZBuffer, SNES_FB_H_EXT);
    if (S9xRenderStripInit())
        ESP_LOGI(TAG, "Drawing %d-line bands in internal RAM", SNES_RENDER_STRIP);
    return true;
}

void S9xDeinitDisplay(void) {}

void S9xToggleSoundChannel(int32_t channel) {}

bool S9xReadMousePosition(int32_t which, int32_t *x, int32_t *y, uint32_t *buttons)
{
    return false;
}

bool S9xReadSuperScopePosition(int32_t *x, int32_t *y, uint32_t *buttons)
{
    return false;
}

bool JustifierOffscreen(void) { return true; }
void JustifierButtons(uint32_t *justifiers) { (void)justifiers; }

/* ─── Joypad mapping ────────────────────────────────────────────── */
/*
 * Native SNES controller → SNES button masks.
 * The USB adapter reports buttons in SNES label order (A/B/X/Y match the
 * physical SNES face buttons); L1/L2 both map to SNES L, R1/R2 to SNES R.
 * MENU and VOLUME are handled separately (touch shoulder virtual buttons).
 */
uint32_t S9xReadJoypad(int32_t port)
{
    if (port == 1) {
        uint32_t buttons = 0;
        if (waveshare_game_hw_native_input_read_player(1u, &buttons) != ESP_OK)
            return 0;
        uint32_t joy = 0;
        if (buttons & PAPP_BUTTON_UP) joy |= SNES_UP_MASK;
        if (buttons & PAPP_BUTTON_DOWN) joy |= SNES_DOWN_MASK;
        if (buttons & PAPP_BUTTON_LEFT) joy |= SNES_LEFT_MASK;
        if (buttons & PAPP_BUTTON_RIGHT) joy |= SNES_RIGHT_MASK;
        if (buttons & PAPP_BUTTON_A) joy |= SNES_A_MASK;
        if (buttons & PAPP_BUTTON_B) joy |= SNES_B_MASK;
        if (buttons & PAPP_BUTTON_X) joy |= SNES_X_MASK;
        if (buttons & PAPP_BUTTON_Y) joy |= SNES_Y_MASK;
        if (buttons & PAPP_BUTTON_LB) joy |= SNES_TL_MASK;
        if (buttons & PAPP_BUTTON_RB) joy |= SNES_TR_MASK;
        if (buttons & PAPP_BUTTON_SELECT) joy |= SNES_SELECT_MASK;
        if (buttons & PAPP_BUTTON_START) joy |= SNES_START_MASK;
        return joy;
    }
    if (port != 0) return 0;

    odroid_gamepad_state gp;
    odroid_input_gamepad_read(&gp);

    uint32_t joy = 0;

    if (gp.values[ODROID_INPUT_UP])     joy |= SNES_UP_MASK;
    if (gp.values[ODROID_INPUT_DOWN])   joy |= SNES_DOWN_MASK;
    if (gp.values[ODROID_INPUT_LEFT])   joy |= SNES_LEFT_MASK;
    if (gp.values[ODROID_INPUT_RIGHT])  joy |= SNES_RIGHT_MASK;

    if (gp.values[ODROID_INPUT_A])      joy |= SNES_A_MASK;
    if (gp.values[ODROID_INPUT_B])      joy |= SNES_B_MASK;
    if (gp.values[ODROID_INPUT_X])      joy |= SNES_X_MASK;
    if (gp.values[ODROID_INPUT_Y])      joy |= SNES_Y_MASK;

    if (gp.values[ODROID_INPUT_L])      joy |= SNES_TL_MASK;
    if (gp.values[ODROID_INPUT_R])      joy |= SNES_TR_MASK;

    if (gp.values[ODROID_INPUT_SELECT]) joy |= SNES_SELECT_MASK;
    if (gp.values[ODROID_INPUT_START])  joy |= SNES_START_MASK;

    return joy;
}

/* ─── Video Task ────────────────────────────────────────────────── */
/*
 * Runs on Core 1. Receives SNES framebuffers via queue, copies them
 * centered into the 320×240 LCD buffer, and pushes to the display.
 */
static void snes_video_task(void *arg)
{
    snes_video_frame_t item;
    videoTaskRunning = true;

    while (1) {
        if (xQueueReceive(vidQueue, &item, portMAX_DELAY) != pdTRUE) continue;

        if (item.barrier) {
            xSemaphoreGive(videoBarrierDone);
            continue;
        }
        if (item.index == UINT8_MAX) break;  /* Quit sentinel */

        /* BUILD_PIXEL_RGB565 now produces true 6-bit green at render time,
         * so no post-render green expansion loop is needed. */

        /* Direct 2× scale + 270° rotate — no 320×240 staging buffer */
        (void)waveshare_game_hw_native_present_rgb565(snes_fb[item.index], SNES_FB_W,
                                                       item.height, SNES_FB_W);

        /* A buffer is reusable only after PPA and LCD presentation have returned. */
        if (xQueueSend(vidFreeQueue, &item.index, 0) != pdTRUE) {
            ESP_LOGE(TAG, "VIDEO_FREE_QUEUE_FULL index=%u", item.index);
        }
    }

    videoTaskRunning = false;
    xSemaphoreGive(videoTaskDone);
    vTaskDelete(NULL);
}

/* ─── Audio Task ────────────────────────────────────────────────── */
/*
 * Runs on Core 1. Receives mixed audio buffers via queue and submits
 * them to I2S (blocking), keeping the emulation loop on Core 0 unblocked.
 */
static void snes_audio_task(void *arg)
{
    audioTaskRunning = true;
    int dma_idx = 0;
    uint32_t sample_remainder = 0;
    const uint32_t frame_rate = Settings.PAL ? 50u : TARGET_FPS;
    /* Mix and submit exactly one native-rate emulated frame per notification.
     * I2S DMA auto-clear supplies zeroes only if the producer really underruns. */
    while (1) {
        /* Wait for the emu loop's per-frame signal */
        /* Consume one frame signal per mix so pause acknowledgement cannot
         * skip a queued audio tick when notifications briefly accumulate. */
        ulTaskNotifyTake(pdFALSE, portMAX_DELAY);
        if (snes_quit_flag) break;

        /* Fractional accumulator preserves exactly 32 kHz over time for both
         * 50 Hz PAL and 60 Hz NTSC without resampling or pitch changes. */
        uint32_t sample_frames = AUDIO_SAMPLE_RATE / frame_rate;
        sample_remainder += AUDIO_SAMPLE_RATE % frame_rate;
        if (sample_remainder >= frame_rate) {
            ++sample_frames;
            sample_remainder -= frame_rate;
        }
        S9xMixSamples(coherent_buf, (int32_t)(sample_frames * 2u));

        /* Submit the untouched coherent frame at the configured sample rate. */
        int16_t *dest = audio_dma_buf[dma_idx];
        memcpy(dest, coherent_buf, sample_frames * 2u * sizeof(int16_t));
        odroid_audio_submit(dest, (int)sample_frames);
        dma_idx = (dma_idx + 1) % AUD_QUEUE_DEPTH;
        __atomic_add_fetch(&s_audio_completed_frames, 1u, __ATOMIC_RELEASE);
    }

    audioTaskRunning = false;
    vTaskDelete(NULL);
}

/* ─── In-game menu ──────────────────────────────────────────────── */
/* Standard RGB565 color constants (byte_swap=false like SMS/NES path) */
#define DCOL_BLACK  0x0000
#define DCOL_WHITE  0xFFFF
#define DCOL_GREEN  0x07E0   /* standard RGB565 green */
#define DCOL_RED    0xF800   /* standard RGB565 red   */
#define DCOL_YELLOW 0xFFE0   /* standard RGB565 yellow */

/* Minimal 5×5 bitmap font for menu labels (A-Z, space) */
static const uint8_t font5x5[][5] = {
    /* A */ {0x0E,0x11,0x1F,0x11,0x11},
    /* B */ {0x1E,0x11,0x1E,0x11,0x1E},
    /* C */ {0x0F,0x10,0x10,0x10,0x0F},
    /* D */ {0x1E,0x11,0x11,0x11,0x1E},
    /* E */ {0x1F,0x10,0x1E,0x10,0x1F},
    /* F */ {0x1F,0x10,0x1E,0x10,0x10},
    /* G */ {0x0F,0x10,0x13,0x11,0x0F},
    /* H */ {0x11,0x11,0x1F,0x11,0x11},
    /* I */ {0x0E,0x04,0x04,0x04,0x0E},
    /* J */ {0x01,0x01,0x01,0x11,0x0E},
    /* K */ {0x11,0x12,0x1C,0x12,0x11},
    /* L */ {0x10,0x10,0x10,0x10,0x1F},
    /* M */ {0x11,0x1B,0x15,0x11,0x11},
    /* N */ {0x11,0x19,0x15,0x13,0x11},
    /* O */ {0x0E,0x11,0x11,0x11,0x0E},
    /* P */ {0x1E,0x11,0x1E,0x10,0x10},
    /* Q */ {0x0E,0x11,0x15,0x12,0x0D},
    /* R */ {0x1E,0x11,0x1E,0x12,0x11},
    /* S */ {0x0F,0x10,0x0E,0x01,0x1E},
    /* T */ {0x1F,0x04,0x04,0x04,0x04},
    /* U */ {0x11,0x11,0x11,0x11,0x0E},
    /* V */ {0x11,0x11,0x11,0x0A,0x04},
    /* W */ {0x11,0x11,0x15,0x1B,0x11},
    /* X */ {0x11,0x0A,0x04,0x0A,0x11},
    /* Y */ {0x11,0x0A,0x04,0x04,0x04},
    /* Z */ {0x1F,0x02,0x04,0x08,0x1F},
};

static void menu_draw_char(uint16_t *fb, int cx, int cy, char ch, uint16_t color)
{
    int idx = -1;
    if (ch >= 'A' && ch <= 'Z') idx = ch - 'A';
    else if (ch >= 'a' && ch <= 'z') idx = ch - 'a';
    if (idx < 0) return;  /* space or unknown → skip */
    for (int row = 0; row < 5; row++)
        for (int col = 0; col < 5; col++)
            if (font5x5[idx][row] & (0x10 >> col))
                if ((cy + row) < SNES_FB_H && (cx + col) < SNES_FB_W)
                    fb[(cy + row) * SNES_FB_W + (cx + col)] = color;
}

static void menu_draw_str(uint16_t *fb, int x, int y, const char *s, uint16_t color)
{
    while (*s) { menu_draw_char(fb, x, y, *s++, color); x += 6; }
}

/* ─── Save state helpers ───────────────────────────────────────── */

static char *snes_get_save_path(void)
{
    char *romName = odroid_settings_RomFilePath_get();
    if (!romName) return NULL;
    char *fileName = odroid_util_GetFileNameWithoutExtension(romName);
    free(romName);
    if (!fileName) return NULL;
    char pathBuf[256];
    snprintf(pathBuf, sizeof(pathBuf), "/sdcard/odroid/data/snes/%s.sav", fileName);
    free(fileName);
    return strdup(pathBuf);
}

static char *snes_get_sram_path(void)
{
    char *romName = odroid_settings_RomFilePath_get();
    if (!romName) return NULL;
    char *fileName = odroid_util_GetFileNameWithoutExtension(romName);
    free(romName);
    if (!fileName) return NULL;
    char pathBuf[256];
    snprintf(pathBuf, sizeof(pathBuf), "/sdcard/odroid/data/snes/%s.srm", fileName);
    free(fileName);
    return strdup(pathBuf);
}

static void snes_load_sram(void)
{
    if (Memory.SRAMSize == 0) return;  /* ROM has no battery save */

    char *path = snes_get_sram_path();
    if (!path) return;

    int sram_bytes = (Memory.SRAMMask + 1);
    if (sram_bytes <= 0 || sram_bytes > 0x20000) { free(path); return; }

    esp_err_t r = odroid_sdcard_open("/sd");
    if (r != ESP_OK) { free(path); return; }

    FILE *f = fopen(path, "rb");
    if (f) {
        size_t n = fread(Memory.SRAM, 1, sram_bytes, f);
        fclose(f);
        ESP_LOGI(TAG, "SRAM loaded: %d bytes from %s", (int)n, path);
    } else {
        ESP_LOGI(TAG, "No SRAM file found: %s (new game)", path);
    }

    odroid_sdcard_close();
    free(path);
}

static void snes_save_sram(void)
{
    if (Memory.SRAMSize == 0) return;  /* ROM has no battery save */

    char *path = snes_get_sram_path();
    if (!path) return;

    int sram_bytes = (Memory.SRAMMask + 1);
    if (sram_bytes <= 0 || sram_bytes > 0x20000) { free(path); return; }

    esp_err_t r = odroid_sdcard_open("/sd");
    if (r != ESP_OK) { free(path); return; }

    mkdir("/sdcard/odroid", 0775);
    mkdir("/sdcard/odroid/data", 0775);
    mkdir("/sdcard/odroid/data/snes", 0775);

    FILE *f = fopen(path, "wb");
    if (f) {
        size_t n = fwrite(Memory.SRAM, 1, sram_bytes, f);
        fclose(f);
        ESP_LOGI(TAG, "SRAM saved: %d bytes to %s", (int)n, path);
    } else {
        ESP_LOGE(TAG, "Failed to write SRAM: %s", path);
    }

    odroid_sdcard_close();
    free(path);
}

static bool snes_check_save_exists(void)
{
    char *path = snes_get_save_path();
    if (!path) return false;
    struct stat st;
    bool exists = (stat(path, &st) == 0);
    free(path);
    return exists;
}

static bool snes_do_save_state(void)
{
    char *path = snes_get_save_path();
    if (!path) return false;

    esp_err_t r = odroid_sdcard_open("/sd");
    if (r != ESP_OK) { free(path); return false; }

    mkdir("/sdcard/odroid", 0775);
    mkdir("/sdcard/odroid/data", 0775);
    mkdir("/sdcard/odroid/data/snes", 0775);

    bool ok = S9xSaveState(path);
    free(path);
    odroid_sdcard_close();
    return ok;
}

static bool snes_do_load_state(void)
{
    char *path = snes_get_save_path();
    if (!path) return false;

    esp_err_t r = odroid_sdcard_open("/sd");
    if (r != ESP_OK) { free(path); return false; }

    bool ok = S9xLoadState(path);
    free(path);
    odroid_sdcard_close();
    return ok;
}

/* ─── Volume overlay ───────────────────────────────────────────── */
static void __attribute__((unused)) snes_show_volume(void)
{
    static const char * const level_names[] = { "MUTE", "25%", "50%", "75%", "100%" };

    int level = (int)odroid_audio_volume_get();
    /* Cycle to next level on press */
    level = (level + 1) % ODROID_VOLUME_LEVEL_COUNT;
    odroid_audio_volume_set(level);
    odroid_settings_Volume_set(level);

    int timeout = 25;  /* ~2 s at 80 ms per poll */

    uint16_t *fb = snes_fb[snes_fb_write];
    if (!fb) return;

    odroid_gamepad_state prev;
    odroid_input_gamepad_read(&prev);

    /* Debounce: wait for volume button release */
    for (int i = 0; i < 100; i++) {
        odroid_gamepad_state tmp;
        odroid_input_gamepad_read(&tmp);
        if (!tmp.values[ODROID_INPUT_VOLUME]) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    odroid_input_gamepad_read(&prev);

    while (timeout > 0) {
        /* Draw overlay on the write framebuffer */
        int box_w = 140, box_h = 34;
        int box_x = (SNES_FB_W - box_w) / 2;
        int box_y = 4;

        /* Dark background + border */
        for (int r = box_y; r < box_y + box_h && r < SNES_FB_H; r++)
            for (int c = box_x; c < box_x + box_w && c < SNES_FB_W; c++)
                fb[r * SNES_FB_W + c] = DCOL_BLACK;
        for (int c = box_x; c < box_x + box_w; c++) {
            if (box_y < SNES_FB_H) fb[box_y * SNES_FB_W + c] = DCOL_WHITE;
            if (box_y + box_h - 1 < SNES_FB_H) fb[(box_y + box_h - 1) * SNES_FB_W + c] = DCOL_WHITE;
        }
        for (int r = box_y; r < box_y + box_h && r < SNES_FB_H; r++) {
            fb[r * SNES_FB_W + box_x] = DCOL_WHITE;
            fb[r * SNES_FB_W + box_x + box_w - 1] = DCOL_WHITE;
        }

        /* Title */
        char title[32];
        snprintf(title, sizeof(title), "VOL %s", level_names[level]);
        menu_draw_str(fb, box_x + 8, box_y + 4, title, DCOL_YELLOW);

        /* Volume bar */
        int bar_x = box_x + 6;
        int bar_y = box_y + 16;
        int bar_w = box_w - 12;
        int bar_h = 10;
        for (int r = bar_y; r < bar_y + bar_h && r < SNES_FB_H; r++)
            for (int c = bar_x; c < bar_x + bar_w && c < SNES_FB_W; c++)
                fb[r * SNES_FB_W + c] = 0x2104; /* dark grey */
        if (level > 0) {
            int fill = (bar_w * level) / (ODROID_VOLUME_LEVEL_COUNT - 1);
            uint16_t bar_col = (level <= 1) ? 0x07E0 : (level <= 3) ? 0x07FF : DCOL_YELLOW;
            for (int r = bar_y; r < bar_y + bar_h && r < SNES_FB_H; r++)
                for (int c = bar_x; c < bar_x + fill && c < SNES_FB_W; c++)
                    fb[r * SNES_FB_W + c] = bar_col;
        }

        (void)waveshare_game_hw_native_present_rgb565(fb, SNES_FB_W,
                                                      SNES_FB_H, SNES_FB_W);

        vTaskDelay(pdMS_TO_TICKS(80));
        odroid_gamepad_state state;
        odroid_input_gamepad_read(&state);

        /* Left/right adjust volume while overlay is visible */
        if (state.values[ODROID_INPUT_LEFT] && !prev.values[ODROID_INPUT_LEFT]) {
            if (level > 0) level--;
            odroid_audio_volume_set(level);
            odroid_settings_Volume_set(level);
            timeout = 25;
        }
        if (state.values[ODROID_INPUT_RIGHT] && !prev.values[ODROID_INPUT_RIGHT]) {
            if (level < ODROID_VOLUME_LEVEL_COUNT - 1) level++;
            odroid_audio_volume_set(level);
            odroid_settings_Volume_set(level);
            timeout = 25;
        }
        /* Another press of volume cycles forward */
        if (state.values[ODROID_INPUT_VOLUME] && !prev.values[ODROID_INPUT_VOLUME]) {
            level = (level + 1) % ODROID_VOLUME_LEVEL_COUNT;
            odroid_audio_volume_set(level);
            odroid_settings_Volume_set(level);
            timeout = 25;
        }
        /* A or B dismisses immediately */
        if ((state.values[ODROID_INPUT_A] && !prev.values[ODROID_INPUT_A]) ||
            (state.values[ODROID_INPUT_B] && !prev.values[ODROID_INPUT_B])) {
            break;
        }

        prev = state;
        timeout--;
    }
}

static bool snes_wait_for_audio_boundary(void)
{
    const uint32_t target = __atomic_load_n(&s_audio_requested_frames, __ATOMIC_ACQUIRE);
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(2000);
    while (__atomic_load_n(&s_audio_completed_frames, __ATOMIC_ACQUIRE) < target) {
        if (!audioTaskRunning || snes_quit_flag ||
            (int32_t)(xTaskGetTickCount() - deadline) >= 0) {
            ESP_LOGE(TAG, "Audio boundary timeout requested=%u completed=%u",
                     (unsigned)target,
                     (unsigned)__atomic_load_n(&s_audio_completed_frames, __ATOMIC_RELAXED));
            return false;
        }
        vTaskDelay(1);
    }
    return true;
}

static bool snes_wait_for_video_boundary(void)
{
    if (vidQueue == NULL || videoBarrierDone == NULL || !videoTaskRunning) return false;
    while (xSemaphoreTake(videoBarrierDone, 0) == pdTRUE) {}
    const snes_video_frame_t barrier = {.index = UINT8_MAX, .height = 0, .barrier = true};
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(1500);
    if (xQueueSend(vidQueue, &barrier, pdMS_TO_TICKS(250)) != pdTRUE) return false;
    while (xSemaphoreTake(videoBarrierDone, pdMS_TO_TICKS(20)) != pdTRUE) {
        if (!videoTaskRunning || (int32_t)(xTaskGetTickCount() - deadline) >= 0)
            return false;
    }
    return true;
}

static bool snes_menu_wait_for_release(void)
{
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(1500);
    for (;;) {
        odroid_gamepad_state state;
        odroid_input_gamepad_read(&state);
        uint16_t touch_x = 0, touch_y = 0;
        uint8_t touch_count = 0;
        const bool touch_down =
            waveshare_game_hw_touch_read(&touch_x, &touch_y, &touch_count) == ESP_OK &&
            touch_count != 0;
        if (!state.values[ODROID_INPUT_MENU] && !state.values[ODROID_INPUT_UP] &&
            !state.values[ODROID_INPUT_DOWN] && !state.values[ODROID_INPUT_A] &&
            !state.values[ODROID_INPUT_B] && !touch_down) return true;
        if ((int32_t)(xTaskGetTickCount() - deadline) >= 0) return false;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

#define SNES_MENU_ITEMS 6
#define SNES_MENU_ITEM_SHARP 3
#define SNES_MENU_ITEM_RESTART 4
#define SNES_MENU_ITEM_EXIT 5
#define SNES_MENU_FIRST_Y 138u
#define SNES_MENU_HIT_TOP (SNES_MENU_FIRST_Y - 5u)

static bool snes_menu_touch_item(uint16_t x, uint16_t y, int *item)
{
    if (item == NULL || x < 274u || x >= 526u || y < SNES_MENU_HIT_TOP ||
        y >= SNES_MENU_HIT_TOP + SNES_MENU_ITEMS * 40u)
        return false;
    const uint16_t row_y = (uint16_t)(y - SNES_MENU_HIT_TOP);
    if (row_y % 40u >= 34u) return false;
    *item = row_y / 40u;
    return *item < SNES_MENU_ITEMS;
}

/* Pad input for the YES / NO question of the menu. */
static uint32_t snes_confirm_buttons(void)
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
static void snes_restart_game(void)
{
    S9xReset();
    if (Settings.SuperFX) {
        S9xResetSuperFX();
        GSU.pvRam = SuperFX.pvRam;
        GSU.nRamBanks = SuperFX.nRamBanks;
    }
    ESP_LOGI(TAG, "MENU_RESTART_GAME");
}

static bool snes_show_menu(const odroid_gamepad_state *opening_state)
{
    if (!snes_wait_for_audio_boundary() || !snes_wait_for_video_boundary()) {
        ESP_LOGE(TAG, "Menu entry aborted: audio/video boundary unavailable");
        return false;
    }
    if (waveshare_game_hw_audio_pause() != ESP_OK) {
        /* Keep the UI usable if codec silence fails; the audio layer reports
         * the fault, while the emulation and save/load state remain fenced. */
        ESP_LOGE(TAG, "Audio pause failed; showing menu anyway");
    }
    esp_err_t overlay_err = ESP_OK;

    int sel = 0;
    bool has_save = snes_check_save_exists();
    const int ITEMS = SNES_MENU_ITEMS;
    const char *labels[] = { "RESUME", "SAVE STATE", "LOAD STATE", NULL, "RESTART GAME", "EXIT GAME" };
    odroid_gamepad_state prev = {0};
    if (opening_state != NULL) prev = *opening_state;
    else odroid_input_gamepad_read(&prev);
    const char *status_msg = NULL;
    uint16_t status_color = DCOL_GREEN;
    int status_timeout = 0;
    bool exit_game = false;
    bool finished = false;
    uint16_t touch_x = 0, touch_y = 0;
    uint8_t touch_count = 0;
    bool touch_was_down =
        waveshare_game_hw_touch_read(&touch_x, &touch_y, &touch_count) == ESP_OK &&
        touch_count != 0;

    while (!finished) {
        if (odroid_compat_exit_requested()) {
            exit_game = true;
            finished = true;
            break;
        }
        overlay_err = waveshare_game_hw_menu_overlay_begin();
        if (overlay_err != ESP_OK) {
            ESP_LOGE(TAG, "Save menu overlay begin failed: %s",
                     esp_err_to_name(overlay_err));
            break;
        }
        waveshare_game_hw_menu_round_rect(250, 76, 300, 328, 18, GT_BORDER);
        waveshare_game_hw_menu_round_rect(254, 80, 292, 320, 15, GT_PANEL);
        const char *title = "GAME MENU";
        const uint32_t title_width =
            waveshare_game_hw_menu_text_width(title, 18);
        waveshare_game_hw_menu_text((800u - title_width) / 2u, 98, title,
                                    GT_TEXT, 18);
        const bool sharp = waveshare_game_hw_sharp_pixels();
        for (int i = 0; i < ITEMS; ++i) {
            const bool disabled = i == 2 && !has_save;
            const bool toggle = i == SNES_MENU_ITEM_SHARP;
            const uint32_t y = SNES_MENU_FIRST_Y + (uint32_t)i * 40u;
            const char *label = toggle
                ? (sharp ? "SHARP PIXELS ON" : "SHARP PIXELS OFF") : labels[i];
            /* The toggle shows its state: green when on, dim when off. */
            const uint32_t color = disabled ? GT_MUTED :
                                   i == sel ? GT_ACCENT :
                                   toggle ? (sharp ? 0x36D9A0u : GT_MUTED) : GT_TEXT;
            if (i == sel) {
                waveshare_game_hw_menu_round_rect(274, y - 5u, 252, 34, 8, GT_PLATE);
                waveshare_game_hw_menu_round_rect(284, y + 6u, 8, 8, 4, GT_ACCENT);
            }
            if (toggle)
                waveshare_game_hw_menu_round_rect(506, y + 6u, 8, 8, 4,
                                                  sharp ? 0x36D9A0u : 0x3A4B5Cu);
            const uint32_t label_width =
                waveshare_game_hw_menu_text_width(label, 18);
            const uint32_t label_x = 400u - label_width / 2u;
            waveshare_game_hw_menu_text(label_x, y + 3u, label, color, 18);
        }
        if (status_msg != NULL && status_timeout > 0) {
            const uint32_t status_width =
                waveshare_game_hw_menu_text_width(status_msg, 16);
            waveshare_game_hw_menu_text((800u - status_width) / 2u, 376,
                                        status_msg,
                                        status_color == DCOL_RED ? 0xF800 : 0x07E0,
                                        16);
            --status_timeout;
        }
        overlay_err = waveshare_game_hw_menu_overlay_present();
        if (overlay_err != ESP_OK) {
            ESP_LOGE(TAG, "Save menu overlay present failed: %s",
                     esp_err_to_name(overlay_err));
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));

        odroid_gamepad_state gp;
        odroid_input_gamepad_read(&gp);
        touch_count = 0;
        const bool touch_read_ok = waveshare_game_hw_touch_read(
            &touch_x, &touch_y, &touch_count) == ESP_OK;
        const bool touch_down = touch_read_ok && touch_count != 0;
        int tapped_item = -1;
        const bool item_tapped = touch_down && !touch_was_down &&
            snes_menu_touch_item(touch_x, touch_y, &tapped_item);

        if (gp.values[ODROID_INPUT_UP] && !prev.values[ODROID_INPUT_UP])
            sel = (sel - 1 + ITEMS) % ITEMS;
        if (gp.values[ODROID_INPUT_DOWN] && !prev.values[ODROID_INPUT_DOWN])
            sel = (sel + 1) % ITEMS;
        if (item_tapped) sel = tapped_item;
        if ((gp.values[ODROID_INPUT_A] && !prev.values[ODROID_INPUT_A]) ||
            item_tapped) {
            if (sel == 0) finished = true;
            else if (sel == 1) {
                if (snes_do_save_state()) {
                    status_msg = "SAVED OK"; status_color = DCOL_GREEN; has_save = true;
                } else { status_msg = "SAVE FAILED"; status_color = DCOL_RED; }
                status_timeout = 15;
            } else if (sel == 2 && has_save) {
                if (!game_menu_confirm("LOAD THE SAVED STATE?", "CURRENT PROGRESS WILL BE LOST", snes_confirm_buttons)) {
                    /* declined: back to the menu */
                } else if (snes_do_load_state()) finished = true;
                else { status_msg = "LOAD FAILED"; status_color = DCOL_RED; status_timeout = 15; }
            } else if (sel == SNES_MENU_ITEM_SHARP) {
                const bool on = !waveshare_game_hw_sharp_pixels();
                waveshare_game_hw_set_sharp_pixels(on);
                ESP_LOGI(TAG, "MENU_SHARP_PIXELS enabled=%d", on ? 1 : 0);
            } else if (sel == SNES_MENU_ITEM_RESTART) {
                if (game_menu_confirm("RESTART THE GAME?", "UNSAVED PROGRESS WILL BE LOST", snes_confirm_buttons)) {
                    snes_restart_game();
                    finished = true;
                }
            } else if (sel == SNES_MENU_ITEM_EXIT) { exit_game = true; finished = true; }
        }
        if ((gp.values[ODROID_INPUT_MENU] && !prev.values[ODROID_INPUT_MENU]) ||
            (gp.values[ODROID_INPUT_B] && !prev.values[ODROID_INPUT_B]))
            finished = true;
        prev = gp;
        touch_was_down = touch_down;
    }

    if (!snes_menu_wait_for_release())
        ESP_LOGW(TAG, "Menu closed with held input after release timeout");
    if (overlay_err == ESP_OK) overlay_err = waveshare_game_hw_menu_overlay_restore();
    else (void)waveshare_game_hw_menu_overlay_restore();
    if (overlay_err != ESP_OK)
        ESP_LOGE(TAG, "Could not restore clean game frame after menu: %s",
                 esp_err_to_name(overlay_err));
    if (!exit_game && waveshare_game_hw_audio_resume() != ESP_OK)
        ESP_LOGE(TAG, "Audio resume failed; codec remains muted");
    return exit_game;
}

/* ─── Sidebar button labels ───────────────────────────────────── */
/*
 * Draw "MENU" and "VOL" button labels in the black side bars.
 *
 * LCD portrait: 480 wide (x) × 800 tall (y).
 * Device held landscape with portrait-top on LEFT:
 *   landscape_x = portrait_y          (small portrait_y → landscape LEFT)
 *   landscape_y = 479 − portrait_x    (small portrait_x → landscape BOTTOM)
 *
 * Touch zone: portrait y < 170 = landscape LEFT  = MENU
 *             portrait y > 630 = landscape RIGHT = VOL
 *
 * SNES game area on LCD: portrait (16, 144) to (463, 655).
 *   LEFT sidebar  = portrait y   0..143  → MENU
 *   RIGHT sidebar = portrait y 656..799  → VOL
 *
 * Glyph rendering (upright text, reading L→R in landscape):
 *   font_col (left=0..right=4)    → portrait_y INCREASES (landscape L→R)
 *   font_row (top=0..bottom=4)    → portrait_x DECREASES (landscape top→bottom)
 *   Characters march in portrait +y direction (= landscape L→R).
 */

/* Persistent sidebar button buffers — allocated once, reused every frame */
static uint16_t *s_sidebar_buf[2] = { NULL, NULL };
static const struct { const char *text; int px, py, pw, ph; } s_sidebar_btns[] = {
    { "MENU", 200, 22,  80, 100 },       /* landscape LEFT  sidebar (portrait y < 144) */
    { "VOL",  200, 700, 80,  84 },       /* landscape RIGHT sidebar (portrait y > 656) */
};

static void snes_init_sidebar_buttons(void)
{
    enum { SC = 3 };
    enum { CW = 5 * SC, CH = 5 * SC, GAP = SC };
    const uint16_t COL_BG  = 0x18E3;
    const uint16_t COL_BRD = 0x6B4D;
    const uint16_t COL_TXT = 0xFFFF;

    for (int b = 0; b < 2; b++) {
        const int pw = s_sidebar_btns[b].pw, ph = s_sidebar_btns[b].ph;

        s_sidebar_buf[b] = (uint16_t *)heap_caps_aligned_calloc(
            64, pw * ph, sizeof(uint16_t),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
        if (!s_sidebar_buf[b]) { ESP_LOGE(TAG, "Sidebar buf alloc failed b=%d", b); continue; }

        uint16_t *buf = s_sidebar_buf[b];

        /* Background fill */
        for (int i = 0; i < pw * ph; i++) buf[i] = COL_BG;

        /* 2-pixel border */
        for (int t = 0; t < 2; t++) {
            for (int x = 0; x < pw; x++) {
                buf[t * pw + x] = COL_BRD;
                buf[(ph - 1 - t) * pw + x] = COL_BRD;
            }
            for (int y = 0; y < ph; y++) {
                buf[y * pw + t] = COL_BRD;
                buf[y * pw + pw - 1 - t] = COL_BRD;
            }
        }

        /* Render upright text reading L→R in landscape */
        const char *s = s_sidebar_btns[b].text;
        int nch = 0;
        for (const char *p = s; *p; p++) nch++;
        int txt_pw = CH;
        int txt_ph = nch * (CW + GAP) - GAP;
        int ox = (pw - txt_pw) / 2;
        int oy = (ph - txt_ph) / 2;
        int glyph_top_x = ox + txt_pw - 1;

        for (int ci = 0; ci < nch; ci++) {
            int idx = -1;
            char ch = s[ci];
            if (ch >= 'A' && ch <= 'Z') idx = ch - 'A';
            else if (ch >= 'a' && ch <= 'z') idx = ch - 'a';
            if (idx < 0) continue;

            int char_by = oy + ci * (CW + GAP);

            for (int fr = 0; fr < 5; fr++)
                for (int fc = 0; fc < 5; fc++)
                    if (font5x5[idx][fr] & (0x10 >> fc))
                        for (int sr = 0; sr < SC; sr++)
                            for (int sc = 0; sc < SC; sc++) {
                                int bx = glyph_top_x - (fr * SC + sr);
                                int by = char_by + fc * SC + sc;
                                if (bx >= 0 && bx < pw && by >= 0 && by < ph)
                                    buf[by * pw + bx] = COL_TXT;
                            }
        }

        ESP_LOGI(TAG, "Sidebar btn[%d] '%s' rendered, portrait (%d,%d) %dx%d",
                 b, s_sidebar_btns[b].text, s_sidebar_btns[b].px, s_sidebar_btns[b].py, pw, ph);
    }
}

/* Blit pre-rendered sidebar buttons to LCD (called from video task AFTER each game frame).
 * Uses direct CPU memcpy to the DPI framebuffer, bypassing the async DMA2D
 * pipeline to avoid contention with the game-frame draw_bitmap (which holds
 * a non-blocking semaphore while its DMA transfer is in-flight). */
/* ─── Main emulation logic ──────────────────────────────────────── */

static void snes_init_core(void)
{
    Settings.CyclesPercentage = 100;
    Settings.H_Max = SNES_CYCLES_PER_SCANLINE;
    Settings.FrameTimePAL = 20000;
    Settings.FrameTimeNTSC = 16667;
    Settings.ControllerOption = SNES_JOYPAD;
    ESP_LOGI(TAG, "SNES_CONTROLLER_PORTS p1=enabled p2=enabled");
    Settings.HBlankStart = (256 * Settings.H_Max) / SNES_HCOUNTER_MAX;
    Settings.SoundPlaybackRate = AUDIO_SAMPLE_RATE;
    Settings.DisableSoundEcho = false;  /* echo/reverb — many games need it (DKC, FF6, etc.) */
    Settings.InterpolatedSound = true;  /* linear interpolation — removes aliasing */

    HEAP_MARK("core_begin");
    if (!S9xInitMemory()) {
        ESP_LOGE(TAG, "S9xInitMemory failed");
        return;
    }
    HEAP_MARK("memory");
    if (!S9xInitAPU()) {
        ESP_LOGE(TAG, "S9xInitAPU failed");
        return;
    }
    HEAP_MARK("apu");
    if (!S9xInitSound(0, 0)) {
        ESP_LOGE(TAG, "S9xInitSound failed");
        return;
    }

    /* S9xInitDisplay MUST be called before S9xInitGFX so that
       GFX.Screen, GFX.SubScreen, GFX.Pitch, ZBuffer etc. are
       set before S9xInitGFX reads them to compute GFX.Delta. */
    HEAP_MARK("sound");
    if (!S9xInitDisplay()) {
        ESP_LOGE(TAG, "S9xInitDisplay failed");
        return;
    }

    HEAP_MARK("display");
    if (!S9xInitGFX()) {
        ESP_LOGE(TAG, "S9xInitGFX failed");
        return;
    }

    HEAP_MARK("gfx");
    S9xSetPlaybackRate(Settings.SoundPlaybackRate);

    ESP_LOGI(TAG, "snes9x core initialized");
}

void snes_run(const char *rom_path)
{
    ESP_LOGI(TAG, "Starting SNES emulator, ROM=%s", rom_path);

    snes_quit_flag = false;
    __atomic_store_n(&s_audio_requested_frames, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_completed_frames, 0u, __ATOMIC_RELAXED);

    /* ── Allocate buffers ── */
    /* SNES double-buffer framebuffers */
    for (int i = 0; i < 2; i++) {
        snes_fb[i] = (uint16_t *)heap_caps_calloc(1,
            SNES_FB_W * SNES_FB_ALLOC_H * sizeof(uint16_t),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!snes_fb[i]) {
            ESP_LOGE(TAG, "Failed to allocate SNES FB %d", i);
            return;
        }
    }
    snes_fb_write = 0;
    s_video_submit_drops = 0;
    s_video_buffer_skips = 0;

    /* SubScreen buffer — needed for color math and OBJ processing.
     * Kept in PSRAM: internal SRAM has no room for it after WRAM+VRAM (~192 KB),
     * and pushing it internal starves the APU init (S9xInitAPU) → crash. */
    snes_subscreen = (uint8_t *)heap_caps_calloc(1,
        SNES_FB_W * SNES_FB_ALLOC_H * sizeof(uint16_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!snes_subscreen) {
        ESP_LOGE(TAG, "Failed to allocate SubScreen buffer");
        return;
    }

    /* Audio buffer (mixing side — used by audio task on Core 1) */
    audio_buf = (int16_t *)heap_caps_malloc(AUDIO_FRAG_SIZE * 4,
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!audio_buf) {
        ESP_LOGE(TAG, "Failed to allocate audio buffer");
        goto cleanup;
    }

    /* Audio DMA double-buffers — sized for one native PCM frame each */
    for (int i = 0; i < AUD_QUEUE_DEPTH; i++) {
        audio_dma_buf[i] = (int16_t *)heap_caps_malloc(AUD_OUT_MAX * 4,
            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!audio_dma_buf[i]) {
            ESP_LOGE(TAG, "Failed to allocate audio DMA buffer %d", i);
            goto cleanup;
        }
    }

    /* Coherent-mix source — one emulated frame of DSP output (not DMA → PSRAM) */
    coherent_buf = (int16_t *)heap_caps_malloc(AUDIO_FRAME_MAX * 4,
                                               MALLOC_CAP_SPIRAM);
    if (!coherent_buf) {
        ESP_LOGE(TAG, "Failed to allocate coherent audio buffer");
        goto cleanup;
    }

    /* ── Initialize snes9x core ── */
    snes_init_core();

    /* Verify critical GFX buffers were allocated — snes_init_core returns void */
    if (!GFX.ZBuffer || !GFX.SubZBuffer || !Memory.VRAM) {
        ESP_LOGE(TAG, "Core init failed: ZBuffer=%p SubZBuffer=%p VRAM=%p",
                 GFX.ZBuffer, GFX.SubZBuffer, Memory.VRAM);
        goto cleanup;
    }

    /* ── Load ROM from SD card ── */
    esp_err_t r = odroid_sdcard_open("/sd");
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "SD card open failed (%d)", (int)r);
        goto cleanup;
    }

    /* Read ROM file into Memory.ROM (allocated by S9xInitMemory) */
    {
        /* S9xInitMemory allocates Memory.ROM but doesn't set ROM_Size.
         * We need to allocate enough space for the ROM. */
        FILE *f = fopen(rom_path, "rb");
        if (!f) {
            ESP_LOGE(TAG, "Failed to open ROM: %s", rom_path);
            odroid_sdcard_close();
            goto cleanup;
        }

        fseek(f, 0, SEEK_END);
        long rom_size = ftell(f);
        fseek(f, 0, SEEK_SET);

        ESP_LOGI(TAG, "ROM size: %ld bytes", rom_size);

        if (rom_size > MAX_ROM_SIZE) {
            ESP_LOGE(TAG, "ROM too large (%ld > %d)", rom_size, MAX_ROM_SIZE);
            fclose(f);
            odroid_sdcard_close();
            goto cleanup;
        }

        /* Memory.ROM was allocated by S9xInitMemory — check it */
        if (!Memory.ROM) {
            Memory.ROM = (uint8_t *)heap_caps_calloc(1, MAX_ROM_SIZE,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!Memory.ROM) {
                ESP_LOGE(TAG, "Failed to allocate ROM buffer");
                fclose(f);
                odroid_sdcard_close();
                goto cleanup;
            }
        }

        size_t bytes_read = fread(Memory.ROM, 1, rom_size, f);
        fclose(f);

        /* Skip 512-byte SMC copier header if present.
         * LoadROM() detects it but the memmove is commented out in this
         * fork, so we strip it here before calling LoadROM(). */
        if ((bytes_read & 0x7FF) == 512) {
            ESP_LOGI(TAG, "Stripping 512-byte SMC header");
            memmove(Memory.ROM, Memory.ROM + 512, bytes_read - 512);
            bytes_read -= 512;
        }

        Memory.ROM_Size = bytes_read;

        ESP_LOGI(TAG, "ROM loaded: %d bytes", (int)bytes_read);
    }

    odroid_sdcard_close();

    /* Initialize ROM (detect type, apply fixes, etc.) */
    if (!LoadROM(NULL)) {
        ESP_LOGE(TAG, "LoadROM failed — ROM format not recognized");
        goto cleanup;
    }

    ESP_LOGI(TAG, "ROM: %s (%s, %s)", Memory.ROMName,
             Memory.HiROM ? "HiROM" : "LoROM",
             Settings.PAL ? "PAL" : "NTSC");
    ESP_LOGI(TAG, "ROMType=0x%02X, SuperFX=%d", Memory.ROMType, Settings.SuperFX);

    /* ── SuperFX / GSU co-processor init ── */
    if (Settings.SuperFX) {
        ESP_LOGI(TAG, "SuperFX ROM detected — using Memory.SRAM as GSU RAM");
        ESP_LOGI(TAG, "Pre-init SRAMSize=%d SRAMMask=0x%lX",
                 Memory.SRAMSize, (unsigned long)Memory.SRAMMask);
        /* Use Memory.SRAM (128KB, already allocated) as GSU RAM.
         * CPU accesses banks $60-$7D via MAP_LOROM_SRAM → Memory.SRAM.
         * GSU accesses via pvRam → also Memory.SRAM.
         * Both CPU and GSU share the same physical buffer. */
        S9xInitSuperFX();
        SuperFX.pvRam = Memory.SRAM;
        SuperFX.nRamBanks = 2;  /* 128KB = 2 x 64KB banks */
        /* Ensure SRAMMask covers full 128KB for GSU bank access */
        /* RetroESP's SRAMMask is uint16_t; it cannot represent 128 KiB-1.
         * The GSU has its own 17-bit RAM mask, so leave the core mask intact. */
        S9xResetSuperFX();
        /* Ensure GSU.pvRam matches after reset */
        GSU.pvRam = SuperFX.pvRam;
        GSU.nRamBanks = SuperFX.nRamBanks;
        ESP_LOGI(TAG, "SuperFX initialized, %d KB GSU RAM (shared SRAM), SRAMMask=0x%lX",
                 SuperFX.nRamBanks * 64, (unsigned long)Memory.SRAMMask);
        ESP_LOGI(TAG, "FillRAM[3030]=%02X [3031]=%02X [303B]=%02X after reset",
                 Memory.FillRAM[0x3030], Memory.FillRAM[0x3031], Memory.FillRAM[0x303B]);
    }

    /* S9xInitDisplay already called inside snes_init_core() */

    /* ── Load SRAM (battery saves) from SD — skip for SuperFX (uses SRAM as GSU RAM) ── */
    if (!Settings.SuperFX) {
        snes_load_sram();
    }

    /* ── Initialize audio ── */
    odroid_audio_init(AUDIO_SAMPLE_RATE);

    /* ── Pre-render sidebar button bitmaps ── */
#ifndef CONFIG_HDMI_OUTPUT
    snes_init_sidebar_buttons();
#endif

    /* SNES has native X/Y face buttons — don't alias them to Menu/Volume */
    odroid_input_xy_menu_disable = true;

    /* ── Create video queue and task ── */
    vidQueue = xQueueCreate(1, sizeof(snes_video_frame_t));
    vidFreeQueue = xQueueCreate(2, sizeof(uint8_t));
    videoTaskDone = xSemaphoreCreateBinary();
    videoBarrierDone = xSemaphoreCreateBinary();
    if (vidQueue == NULL || vidFreeQueue == NULL || videoTaskDone == NULL ||
        videoBarrierDone == NULL) {
        ESP_LOGE(TAG, "Failed to create video queues");
        goto cleanup;
    }
    {
        const uint8_t free_index = 1;
        (void)xQueueSend(vidFreeQueue, &free_index, 0);
    }
    if (xTaskCreatePinnedToCore(snes_video_task, "snes_video", 4096,
                                NULL, 5, &videoTaskHandle, 1) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create video task");
        goto cleanup;
    }

    /* ── Create audio task (Core 1, signal-based) ── */
    if (xTaskCreatePinnedToCore(snes_audio_task, "snes_audio", 4096,
                                NULL, 6, &audioTaskHandle, 1) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create audio task");
        audioTaskHandle = NULL;
        const snes_video_frame_t sentinel = {
            .index = UINT8_MAX, .height = 0, .barrier = false,
        };
        (void)xQueueSend(vidQueue, &sentinel, pdMS_TO_TICKS(250));
        (void)xSemaphoreTake(videoTaskDone, pdMS_TO_TICKS(1000));
        goto cleanup;
    }

    /* ── Auto-resume: load save state if launcher requested it ── */
    if (odroid_settings_StartAction_get() == ODROID_START_ACTION_RESTART) {
        odroid_settings_StartAction_set(ODROID_START_ACTION_NORMAL);
        if (snes_check_save_exists()) {
            ESP_LOGI(TAG, "Auto-resuming from save state");
            snes_do_load_state();
        }
    }

    /* Report memory headroom after all allocations (Phase 50 tuning) */
    printf("SNES HEAP: internal free=%u B (largest block=%u B), PSRAM free=%u B\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    /* ── Emulation loop ── */
    int frame_no = 0;
    int64_t fps_timer = esp_timer_get_time();
    const int64_t target_frame_us = Settings.PAL ? 20000 : 16667;
    int64_t frame_deadline = esp_timer_get_time() + target_frame_us;  /* real-time schedule */
    int consec_skips = 0;
#if SNES_FRAMESKIP_POLICY == SNES_FRAMESKIP_POLICY_PREV_RENDER_WORK
    int deadline_late_streak = 0;
#endif

    IPPU.RenderThisFrame = true;

    ESP_LOGI(TAG, "Entering emulation loop (%s, target %lld us/frame)",
             Settings.PAL ? "PAL" : "NTSC", target_frame_us);
    if (Settings.SuperFX) {
        ESP_LOGI(TAG, "PRE-LOOP FillRAM[3030]=%02X [3031]=%02X [303B]=%02X",
                 Memory.FillRAM[0x3030], Memory.FillRAM[0x3031], Memory.FillRAM[0x303B]);
    }

    /* Profiling accumulators */
    int64_t prof_cpu_acc = 0, prof_audio_acc = 0, prof_vid_acc = 0;
    int prof_cnt = 0, prof_skip = 0;
    /* Core time of rendered and skipped frames apart, and the input poll
       before each frame (gamepad, touch over I2C). */
    int64_t prof_cpu_render = 0, prof_cpu_skipped = 0, prof_input_acc = 0;
    int64_t prof_cpu_render_max = 0;

    odroid_gamepad_state gp_prev;
    odroid_input_gamepad_read(&gp_prev);

    while (!snes_quit_flag) {
        if (odroid_compat_exit_requested()) {
            snes_quit_flag = true;
            break;
        }
        /* Acquire a producer slot without waiting. If both buffers are owned
         * by the display path, skip only this render; emulation/audio proceed. */
        if (snes_fb_write < 0) {
            uint8_t free_index;
            if (xQueueReceive(vidFreeQueue, &free_index, 0) == pdTRUE) {
                snes_fb_write = free_index;
                GFX.Screen = (uint8_t *)snes_fb[snes_fb_write];
            } else if (IPPU.RenderThisFrame) {
                IPPU.RenderThisFrame = false;
                ++s_video_buffer_skips;
            }
        }

        /* Share/menu opens save, load, and exit. Volume is controlled by the
         * live screen slider; the legacy volume overlay is not invoked. */
        const int64_t t_in0 = esp_timer_get_time();
        odroid_gamepad_state gp;
        odroid_input_gamepad_read(&gp);

        if (snes_fb_write >= 0 && gp.values[ODROID_INPUT_MENU] &&
            !gp_prev.values[ODROID_INPUT_MENU]) {
            if (snes_show_menu(&gp)) {
                snes_quit_flag = true;
                break;
            }
            /* After resume, re-seed the game frame pacing timers. */
            fps_timer = esp_timer_get_time();
            frame_deadline = esp_timer_get_time() + target_frame_us;
            consec_skips = 0;
#if SNES_FRAMESKIP_POLICY == SNES_FRAMESKIP_POLICY_PREV_RENDER_WORK
            deadline_late_streak = 0;
#endif
            frame_no = 0;
        }

        gp_prev = gp;

        /* Run one SNES frame */
        int64_t t_cpu0 = esp_timer_get_time();
        prof_input_acc += t_cpu0 - t_in0;
        S9xMainLoop();
        int64_t t_cpu1 = esp_timer_get_time();

        /* Audio — signal Core 1 audio task to mix and play */
        __atomic_add_fetch(&s_audio_requested_frames, 1u, __ATOMIC_RELEASE);
        xTaskNotifyGive(audioTaskHandle);
        int64_t t_aud1 = esp_timer_get_time();

        /* Video — send frame to display task */
        if (IPPU.RenderThisFrame) {
            const uint8_t height = (IPPU.RenderedScreenHeight == SNES_FB_H_EXT)
                ? SNES_FB_H_EXT : SNES_FB_H;
            snes_video_frame_t item = {
                .index = (uint8_t)snes_fb_write,
                .height = height,
                .barrier = false,
            };
            if (snes_fb_write >= 0 &&
                xQueueSend(vidQueue, &item, 0) == pdTRUE) {
                /* Ownership transfers to the consumer until presentation ends. */
                snes_fb_write = -1;
                GFX.Screen = NULL;
            } else if (snes_fb_write >= 0) {
                /* Keep the producer-owned buffer; only this display frame drops. */
                ++s_video_submit_drops;
            }
        }
        int64_t t_vid1 = esp_timer_get_time();

        /* Accumulate profiling */
        prof_cpu_acc   += (t_cpu1 - t_cpu0);
        prof_audio_acc += (t_aud1 - t_cpu1);
        prof_vid_acc   += (t_vid1 - t_aud1);
        prof_cnt++;
        if (!IPPU.RenderThisFrame) {
            prof_skip++;
            prof_cpu_skipped += t_cpu1 - t_cpu0;
        } else {
            prof_cpu_render += t_cpu1 - t_cpu0;
            if (t_cpu1 - t_cpu0 > prof_cpu_render_max)
                prof_cpu_render_max = t_cpu1 - t_cpu0;
        }

        /* Select next-tick rendering independently from wall-clock pacing. */
        frame_deadline += target_frame_us;
        int64_t now = esp_timer_get_time();
#if SNES_FRAMESKIP_POLICY == SNES_FRAMESKIP_POLICY_PREV_RENDER_WORK
        const snes_frameskip_decision_t fs_decision =
            snes_frameskip_decide_previous_core_work(
                (uint64_t)(t_cpu1 - t_cpu0), (uint64_t)target_frame_us,
                (unsigned)consec_skips);
        IPPU.RenderThisFrame = fs_decision.render_next;
        consec_skips = (int)fs_decision.next_skip_streak;
        /* Preserve pacing recovery without letting lateness change the render
         * decision or the policy's three-skip streak. */
        if (now < frame_deadline) {
            deadline_late_streak = 0;
            int64_t d;
            while ((d = frame_deadline - esp_timer_get_time()) > 0) {
                if (d > 1500) vTaskDelay(1);
            }
        } else {
            if (deadline_late_streak < SNES_MAX_FRAMESKIP) {
                ++deadline_late_streak;
            } else {
                frame_deadline = now;
                deadline_late_streak = 0;
            }
        }
#else
        const snes_frameskip_decision_t fs_decision =
            snes_frameskip_decide_deadline(now >= frame_deadline,
                                           (unsigned)consec_skips);
        IPPU.RenderThisFrame = fs_decision.render_next;
        consec_skips = (int)fs_decision.next_skip_streak;
        if (now < frame_deadline) {
            int64_t d;
            while ((d = frame_deadline - esp_timer_get_time()) > 0) {
                if (d > 1500) vTaskDelay(1);
            }
        } else if (fs_decision.forced_render_after_max_skips) {
            frame_deadline = now;
        }
#endif
        now = esp_timer_get_time();                   /* real frame-end time for the FPS calc */

        /* FPS + profiling log (every ~2 seconds) */
        frame_no++;
        if (now - fps_timer > 2000000) {
#if SNES_RUN_STATS
            /* Profiling builds only: the console blocks this loop while it
               prints (~10 ms per line). */
            int fps = (int)(frame_no * 1000000LL / (now - fps_timer));
            const int rendered = prof_cnt - prof_skip;
            printf("SNES_STATS fps=%d frames=%d skipped=%d render_ms_avg/max=%.1f/%.1f "
                   "skip_ms_avg=%.1f input_ms_avg=%.2f\n", fps, prof_cnt, prof_skip,
                   rendered ? prof_cpu_render / (rendered * 1000.0f) : 0.0f,
                   prof_cpu_render_max / 1000.0f,
                   prof_skip ? prof_cpu_skipped / (prof_skip * 1000.0f) : 0.0f,
                   prof_input_acc / (prof_cnt * 1000.0f));
            printf("SNES_MEM internal free=%u largest=%u emu_stack_unused=%u B\n",
                   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                   (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                   (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
#if SNES_RENDER_PROF
            {
                /* Per rendered frame, in ms at the 400 MHz CPU clock. */
                const snes_render_prof_t rp = snes_render_prof;
                memset(&snes_render_prof, 0, sizeof(snes_render_prof));
                const float k = rendered ? 1.0f / (rendered * 400000.0f) : 0.0f;
                const uint32_t layers = rp.obj + rp.bg + rp.mode7 + rp.copy;
                printf("SNES_RENDER draw=%.2f bg=%.2f obj=%.2f mode7=%.2f copy=%.2f "
                       "other=%.2f bands=%.1f direct=%.1f\n",
                       rp.update * k, rp.bg * k, rp.obj * k, rp.mode7 * k, rp.copy * k,
                       (rp.update > layers ? rp.update - layers : 0) * k,
                       rendered ? (float)rp.bands / rendered : 0.0f,
                       rendered ? (float)rp.direct / rendered : 0.0f);
            }
#endif
            printf("SNES PROF (%d frames, %d skip): CPU=%.1fms  AUD=%.1fms  VID=%.1fms  total=%.1fms  FPS=%d\n",
                   prof_cnt, prof_skip,
                   prof_cpu_acc / (prof_cnt * 1000.0f),
                   prof_audio_acc / (prof_cnt * 1000.0f),
                   prof_vid_acc / (prof_cnt * 1000.0f),
                   (prof_cpu_acc + prof_audio_acc + prof_vid_acc) / (prof_cnt * 1000.0f),
                   fps);
            if (Settings.SuperFX) {
                printf("  SFX: GO=%d SFR=0x%04X R15=0x%04lX PBR=%lu R12=0x%04lX R13=0x%04lX PC=%02X:%04X Bright=%d Blank=%d\n",
                       (Memory.FillRAM[0x3030] & 0x20) ? 1 : 0,
                       Memory.FillRAM[0x3030] | (Memory.FillRAM[0x3031] << 8),
                       (unsigned long)GSU.avReg[15], (unsigned long)GSU.vPrgBankReg,
                       (unsigned long)GSU.avReg[12], (unsigned long)GSU.avReg[13],
                       ICPU.Registers.PB, ICPU.Registers.PC,
                       PPU.Brightness, PPU.ForcedBlanking);
                /* One-time diagnostics */
                {
                    static int dump_count = 0;
                    if (dump_count < 5) {
                        dump_count++;
                        uint8_t nmitimen = Memory.FillRAM[0x4200];
                        printf("  NMITIMEN=$%02X NMI=%s SP=$%04X DB=%02X\n",
                            nmitimen, (nmitimen & 0x80) ? "ON" : "OFF",
                            ICPU.Registers.S.W, ICPU.Registers.DB);
                        /* Dump SRAM around $4CB0 (what the game's loop reads at $704CB4) */
                        printf("  SRAM@4CB0: ");
                        for (int i = 0; i < 32; i++)
                            printf("%02X", Memory.SRAM[0x4CB0 + i]);
                        printf("\n");
                        /* Dump first 32 bytes of SRAM to see if anything got written */
                        printf("  SRAM@0000: ");
                        for (int i = 0; i < 32; i++)
                            printf("%02X", Memory.SRAM[i]);
                        printf("\n");
                        /* Key SFX control regs */
                        printf("  SFX regs: SCMR=%02X RAMBR=%02X CFGR=%02X CLSR=%02X SCBR=%02X\n",
                            Memory.FillRAM[0x303A], Memory.FillRAM[0x303C],
                            Memory.FillRAM[0x3037], Memory.FillRAM[0x3039],
                            Memory.FillRAM[0x3038]);
                        /* Dump raw ROM around $553A (GSU code at $D53A mirror) */
                        printf("  ROM@553A: ");
                        for (int i = 0; i < 32; i++)
                            printf("%02X ", Memory.ROM[0x553A + i]);
                        printf("\n");
                        printf("  SRAMSize=%d SRAMMask=0x%lX\n",
                            Memory.SRAMSize, (unsigned long)Memory.SRAMMask);
                    }
                }
            }
#endif
            prof_cpu_acc = prof_audio_acc = prof_vid_acc = 0;
            prof_cnt = prof_skip = 0;
            prof_cpu_render = prof_cpu_skipped = prof_input_acc = 0;
            prof_cpu_render_max = 0;
            frame_no = 0;
            fps_timer = now;
        }
    }

    /* ── Shutdown ── */
    ESP_LOGI(TAG, "Exiting emulation loop");

    /* Save SRAM (battery saves) to SD before cleanup — skip for SuperFX */
    if (!Settings.SuperFX) {
        snes_save_sram();
    }

    /* Signal video task to exit */
    {
        snes_video_frame_t sentinel = {.index = UINT8_MAX, .height = 0, .barrier = false};
        (void)xQueueSend(vidQueue, &sentinel, portMAX_DELAY);
        (void)xSemaphoreTake(videoTaskDone, portMAX_DELAY);
    }
    ESP_LOGI(TAG, "VIDEO_QUEUE_STATS submit_drops=%u buffer_skips=%u",
             (unsigned)s_video_submit_drops, (unsigned)s_video_buffer_skips);

    /* Signal audio task to exit */
    {
        xTaskNotifyGive(audioTaskHandle);  /* snes_quit_flag is set, task will exit */
        for (int i = 0; i < 50 && audioTaskRunning; i++)
            vTaskDelay(pdMS_TO_TICKS(20));
    }

    vQueueDelete(vidQueue);
    vidQueue = NULL;
    vQueueDelete(vidFreeQueue);
    vidFreeQueue = NULL;

    odroid_audio_terminate();
    S9xDeinitGFX();
    S9xDeinitAPU();
    S9xDeinitMemory();

cleanup:
    if (vidQueue != NULL) { vQueueDelete(vidQueue); vidQueue = NULL; }
    if (vidFreeQueue != NULL) { vQueueDelete(vidFreeQueue); vidFreeQueue = NULL; }
    if (videoTaskDone != NULL) {
        vSemaphoreDelete(videoTaskDone);
        videoTaskDone = NULL;
    }
    if (videoBarrierDone != NULL) {
        vSemaphoreDelete(videoBarrierDone);
        videoBarrierDone = NULL;
    }
    for (int i = 0; i < 2; i++) {
        if (snes_fb[i]) { heap_caps_free(snes_fb[i]); snes_fb[i] = NULL; }
    }
    if (snes_subscreen) { heap_caps_free(snes_subscreen); snes_subscreen = NULL; }
    if (audio_buf) { heap_caps_free(audio_buf); audio_buf = NULL; }
    if (coherent_buf) { heap_caps_free(coherent_buf); coherent_buf = NULL; }
    for (int i = 0; i < AUD_QUEUE_DEPTH; i++) {
        if (audio_dma_buf[i]) { heap_caps_free(audio_dma_buf[i]); audio_dma_buf[i] = NULL; }
    }
    if (GFX.ZBuffer) { heap_caps_free(GFX.ZBuffer); GFX.ZBuffer = NULL; }
    if (GFX.SubZBuffer) { heap_caps_free(GFX.SubZBuffer); GFX.SubZBuffer = NULL; }
    saved_ZBuffer = NULL;
    saved_SubZBuffer = NULL;
    S9xRenderStripDeinit();

    ESP_LOGI(TAG, "SNES emulator shutdown complete");
}
