#include "picodrive_platform.h"

#include <stdio.h>
#include <stdarg.h>
#include <inttypes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pico/pico_int.h"
#include "pico/state.h"
#include "papp_services.h"
#include "waveshare_game_hw.h"
#include "../../common/game_touch_ui.h"
#include "../../common/game_menu_confirm.h"
#if defined(MD3_PERF_PROFILE)
#include "md3_pprof.h"
#endif

static const char *TAG = "md3_core";
static char s_rom_path[256];
#define MD_WIDTH 320
#define MD_HEIGHT 240
#define MD_PIXELS (MD_WIDTH * MD_HEIGHT)
#define PCM_MAX_FRAMES 900
#define MD_MAX_FRAMESKIP 3u
/* PicoDrive output rate: the game menu's AUDIO 22 KHZ / 44 KHZ setting
   (saved in NVS, 22.05 kHz by default), applied at start and at once from
   the menu while audio is paused. */
static uint32_t s_md_audio_rate = 22050u;
#define MD_VIDEO_BUFFERS 2u

#define MD_AUDIO_MODE_NORMAL 0
#define MD_AUDIO_MODE_TONE_440 1
#define MD_AUDIO_MODE_MONO_TEST 2
/* Change only this value and rebuild to select a hardware A/B test. */
#define MD_AUDIO_TEST_MODE MD_AUDIO_MODE_NORMAL
#define MD_TONE_BLOCK_FRAMES 882u
#define MD_TONE_TABLE_BITS 10u
#define MD_TONE_TABLE_SIZE (1u << MD_TONE_TABLE_BITS)

#if MD_AUDIO_TEST_MODE != MD_AUDIO_MODE_NORMAL && \
    MD_AUDIO_TEST_MODE != MD_AUDIO_MODE_TONE_440 && \
    MD_AUDIO_TEST_MODE != MD_AUDIO_MODE_MONO_TEST
#error "Invalid MD_AUDIO_TEST_MODE"
#endif

static uint16_t *s_draw555;
static uint16_t *s_video_buffers[MD_VIDEO_BUFFERS];
static QueueHandle_t s_video_free_queue;
static QueueHandle_t s_video_ready_queue;
static SemaphoreHandle_t s_video_stopped;
static TaskHandle_t s_video_task;
static uint32_t s_video_dropped;
static uint32_t s_video_completed;
static uint32_t s_video_errors;
static int s_video_x, s_video_y, s_video_w, s_video_h;
static int16_t *s_pcm;
static unsigned long s_frame_count, s_presented, s_skipped;
static int64_t s_run_started_us, s_run_finished_us;
static esp_timer_handle_t s_frame_sleep_timer;
static portMUX_TYPE s_frame_sleep_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_frame_sleep_task;
static uint32_t s_frame_sleep_callbacks;
/* Lightweight pacing attribution counters; no per-frame logging or sorting. */
static uint64_t s_timing_catchup_frames;
static uint32_t s_timing_rebase_count;
typedef struct {
    uint64_t count;
    uint64_t sum_us;
    uint32_t max_us;
} md_profile_duration_t;

static md_profile_duration_t s_pico_render_profile;
static md_profile_duration_t s_pico_skip_profile;
static md_profile_duration_t s_cpu0_video_prep_profile;
/* Written by CPU1's video worker and read after its stopped semaphore. */
static md_profile_duration_t s_cpu1_present_profile;
/* Input polling (gamepad, touch over I2C) before each PicoFrame. */
static md_profile_duration_t s_input_profile;
static uint64_t s_pacing_early_frames;
static uint64_t s_pacing_late_frames;
static uint64_t s_pacing_wait_total_us;
static uint64_t s_pacing_late_total_us;
static uint32_t s_pacing_late_max_us;
static int64_t s_last_timer_callback_us;
static uint32_t s_previous_input;
static uint32_t s_menu_blocked_input;
static bool s_previous_menu_touch;
static bool s_quit;
static bool s_menu_exit_requested;

static inline void md_profile_add_duration(md_profile_duration_t *profile,
                                           uint32_t elapsed_us)
{
    ++profile->count;
    profile->sum_us += elapsed_us;
    if (elapsed_us > profile->max_us) profile->max_us = elapsed_us;
}

static inline uint64_t md_profile_avg_us(const md_profile_duration_t *profile)
{
    return profile->count != 0 ? profile->sum_us / profile->count : 0;
}

static bool quit_requested(void)
{
    return __atomic_load_n(&s_quit, __ATOMIC_ACQUIRE);
}

void picodrive_request_quit(void)
{
    __atomic_store_n(&s_quit, true, __ATOMIC_RELEASE);
}

bool picodrive_menu_exit_requested(void)
{
    return s_menu_exit_requested;
}

static void frame_sleep_timer_cb(void *arg)
{
    (void)arg;
    TaskHandle_t task;
    portENTER_CRITICAL(&s_frame_sleep_mux);
    task = s_frame_sleep_task;
    if (task != NULL) {
        ++s_frame_sleep_callbacks;
        s_last_timer_callback_us = esp_timer_get_time();
    }
    portEXIT_CRITICAL(&s_frame_sleep_mux);
    if (task != NULL) xTaskNotifyGive(task);
    portENTER_CRITICAL(&s_frame_sleep_mux);
    if (task != NULL) --s_frame_sleep_callbacks;
    portEXIT_CRITICAL(&s_frame_sleep_mux);
}

static bool frame_sleep_until(int64_t deadline_us, int64_t *wake_us,
                              int64_t *callback_us)
{
    const int64_t remaining_us = deadline_us - esp_timer_get_time();
    if (remaining_us <= 0 || s_frame_sleep_timer == NULL) {
        *wake_us = esp_timer_get_time();
        return false;
    }

    TaskHandle_t const task = xTaskGetCurrentTaskHandle();
    (void)ulTaskNotifyTake(pdTRUE, 0);
    portENTER_CRITICAL(&s_frame_sleep_mux);
    s_frame_sleep_task = task;
    s_last_timer_callback_us = 0;
    portEXIT_CRITICAL(&s_frame_sleep_mux);

    const esp_err_t start_err = esp_timer_start_once(s_frame_sleep_timer, remaining_us);
    uint32_t notification_count = 0;
    if (start_err == ESP_OK) {
        const TickType_t timeout = pdMS_TO_TICKS((remaining_us + 999) / 1000 + 20);
        if (esp_timer_get_time() < deadline_us && !quit_requested()) {
            while ((notification_count = ulTaskNotifyTake(pdTRUE, timeout)) == 0 &&
                   esp_timer_get_time() < deadline_us && !quit_requested()) {
            }
        } else {
            notification_count = ulTaskNotifyTake(pdTRUE, 0);
        }
        /* Disarm if still pending, then unregister and check callback overlap. */
        (void)esp_timer_stop(s_frame_sleep_timer);
    } else {
    }

    portENTER_CRITICAL(&s_frame_sleep_mux);
    s_frame_sleep_task = NULL;
    const bool callback_active = s_frame_sleep_callbacks != 0;
    *callback_us = s_last_timer_callback_us;
    portEXIT_CRITICAL(&s_frame_sleep_mux);
    if (callback_active) (void)esp_timer_stop(s_frame_sleep_timer);
    (void)ulTaskNotifyTake(pdTRUE, 0);
    *wake_us = esp_timer_get_time();
    return start_err == ESP_OK;
}

typedef struct {
    uint8_t slot;
    bool quit;
    int x, y, width, height;
} md_video_frame_t;

static void md_video_worker(void *arg)
{
    (void)arg;
    md_video_frame_t item;
    while (xQueueReceive(s_video_ready_queue, &item, portMAX_DELAY) == pdTRUE) {
        if (item.quit) break;
        /* PicoDrive drew straight into this slot (stride MD_WIDTH). */
        const uint16_t *pixels = s_video_buffers[item.slot] +
            (size_t)item.y * MD_WIDTH + (size_t)item.x;
        const int64_t present_started_us = esp_timer_get_time();
        const esp_err_t err = waveshare_game_hw_native_present_rgb565(
            pixels, (uint32_t)item.width, (uint32_t)item.height, MD_WIDTH);
        const uint32_t present_elapsed_us = (uint32_t)(
            esp_timer_get_time() - present_started_us);
        md_profile_add_duration(&s_cpu1_present_profile, present_elapsed_us);
        if (err == ESP_OK)
            __atomic_fetch_add(&s_video_completed, 1u, __ATOMIC_RELAXED);
        else
            __atomic_fetch_add(&s_video_errors, 1u, __ATOMIC_RELAXED);
        (void)xQueueSend(s_video_free_queue, &item.slot, portMAX_DELAY);
    }
    s_video_task = NULL;
    (void)xSemaphoreGive(s_video_stopped);
    vTaskDelete(NULL);
}

/* PicoDrive draws each frame straight into a free video slot, so the core
 * no longer copies the frame (~140 KiB read + write through the shared PSRAM
 * L2 cache, ~3 ms per frame on the emulation core). A new output buffer sets
 * PDRAW_SYNC_NEEDED, so PicoDrive redraws every line of a frame drawn into
 * a different slot; frame start recomputes the line pointer from it. */
static int md_video_acquire(void)
{
    uint8_t slot;
    if (xQueueReceive(s_video_free_queue, &slot, 0) != pdTRUE) {
        __atomic_fetch_add(&s_video_dropped, 1u, __ATOMIC_RELAXED);
        return -1;
    }
    PicoDrawSetOutBuf(s_video_buffers[slot], MD_WIDTH * sizeof(uint16_t));
    return slot;
}

static bool md_video_submit(int slot)
{
    if (s_video_w <= 0 || s_video_h <= 0) {
        (void)xQueueSend(s_video_free_queue, &(uint8_t){(uint8_t)slot}, 0);
        return false;
    }
    const md_video_frame_t item = {
        .slot = (uint8_t)slot, .quit = false, .x = s_video_x, .y = s_video_y,
        .width = s_video_w, .height = s_video_h,
    };
    if (xQueueSend(s_video_ready_queue, &item, 0) != pdTRUE) {
        (void)xQueueSend(s_video_free_queue, &item.slot, 0);
        __atomic_fetch_add(&s_video_dropped, 1u, __ATOMIC_RELAXED);
        return false;
    }
    return true;
}

static void md_video_wait_until_idle(void)
{
    while (s_video_free_queue != NULL &&
           uxQueueMessagesWaiting(s_video_free_queue) < MD_VIDEO_BUFFERS)
        vTaskDelay(1);
}

typedef struct {
    uint64_t sum_sq_l;
    uint64_t sum_sq_r;
    uint64_t sum_abs_lr;
    uint32_t frames;
    uint32_t zero_samples;
    uint32_t clipped_samples;
    uint32_t peak_l;
    uint32_t peak_r;
} pcm_stats_t;

static pcm_stats_t s_pcm_stats;
static int64_t s_pcm_stats_start_us;
static bool s_pcm_stats_reported;
static int16_t s_tone_table[MD_TONE_TABLE_SIZE];

static const char *audio_mode_name(void)
{
#if MD_AUDIO_TEST_MODE == MD_AUDIO_MODE_TONE_440
    return "TONE_440";
#elif MD_AUDIO_TEST_MODE == MD_AUDIO_MODE_MONO_TEST
    return "MONO_TEST";
#else
    return "NORMAL";
#endif
}

void *plat_mmap(unsigned long addr, size_t size, int need_exec, int is_fixed)
{
    (void)addr; (void)need_exec; (void)is_fixed;
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
void *plat_mremap(void *ptr, size_t oldsize, size_t newsize)
{
    (void)oldsize;
    void *next = plat_mmap(0, newsize, 0, 0);
    if (next != NULL && ptr != NULL) memcpy(next, ptr, oldsize);
    if (next != NULL) heap_caps_free(ptr);
    return next;
}
void plat_munmap(void *ptr, size_t size) { (void)size; heap_caps_free(ptr); }
void *plat_mem_get_for_drc(size_t size) { (void)size; return NULL; }
int plat_mem_set_exec(void *ptr, size_t size) { (void)ptr; (void)size; return 0; }
void cache_flush_d_inval_i(void *start, void *end) { (void)start; (void)end; }
void emu_32x_startup(void) { ESP_LOGE(TAG, "32X is not part of MD OTA 3"); }

void emu_video_mode_change(int start_line, int line_count, int start_col, int col_count)
{
    s_video_x = start_col;
    s_video_y = start_line;
    s_video_w = col_count;
    s_video_h = line_count;
}

static void pcm_stats_accumulate(const int16_t *samples, uint32_t frames)
{
    if (s_pcm_stats_reported || samples == NULL) return;
    const int64_t now = esp_timer_get_time();
    if (s_pcm_stats_start_us == 0) s_pcm_stats_start_us = now;

    for (uint32_t i = 0; i < frames; ++i) {
        const int32_t left = samples[2u * i];
        const int32_t right = samples[2u * i + 1u];
        const uint32_t abs_left = (uint32_t)(left < 0 ? -left : left);
        const uint32_t abs_right = (uint32_t)(right < 0 ? -right : right);
        s_pcm_stats.sum_sq_l += (uint64_t)((int64_t)left * left);
        s_pcm_stats.sum_sq_r += (uint64_t)((int64_t)right * right);
        s_pcm_stats.sum_abs_lr +=
            (uint32_t)(left > right ? left - right : right - left);
        s_pcm_stats.zero_samples += (left == 0) + (right == 0);
        s_pcm_stats.clipped_samples +=
            (left == INT16_MIN || left == INT16_MAX) +
            (right == INT16_MIN || right == INT16_MAX);
        if (abs_left > s_pcm_stats.peak_l) s_pcm_stats.peak_l = abs_left;
        if (abs_right > s_pcm_stats.peak_r) s_pcm_stats.peak_r = abs_right;
    }
    s_pcm_stats.frames += frames;

    if (now - s_pcm_stats_start_us >= 1000000LL) {
        const uint64_t sample_count = (uint64_t)s_pcm_stats.frames * 2u;
        const uint32_t rms_l = s_pcm_stats.frames
            ? (uint32_t)(sqrt((double)s_pcm_stats.sum_sq_l /
                              s_pcm_stats.frames) + 0.5) : 0u;
        const uint32_t rms_r = s_pcm_stats.frames
            ? (uint32_t)(sqrt((double)s_pcm_stats.sum_sq_r /
                              s_pcm_stats.frames) + 0.5) : 0u;
        const uint32_t zero_percent_x100 = sample_count
            ? (uint32_t)((uint64_t)s_pcm_stats.zero_samples * 10000u /
                         sample_count) : 0u;
        const uint32_t mean_abs_lr = s_pcm_stats.frames
            ? (uint32_t)(s_pcm_stats.sum_abs_lr / s_pcm_stats.frames) : 0u;
        ESP_LOGI(TAG, "PCM_STATS mode=%s window_ms=1000 frames=%" PRIu32
                 " peak_l=%" PRIu32 " peak_r=%" PRIu32
                 " rms_l=%" PRIu32 " rms_r=%" PRIu32
                 " clipped_samples=%" PRIu32 " zero_percent_x100=%" PRIu32
                 " mean_abs_lr=%" PRIu32,
                 audio_mode_name(), s_pcm_stats.frames,
                 s_pcm_stats.peak_l, s_pcm_stats.peak_r, rms_l, rms_r,
                 s_pcm_stats.clipped_samples, zero_percent_x100, mean_abs_lr);
        s_pcm_stats_reported = true;
    }
}

static void audio_write(int bytes)
{
    if (bytes <= 0 || s_pcm == NULL) return;
    if ((bytes % (2 * (int)sizeof(int16_t))) != 0) {
        ESP_LOGW(TAG, "PCM callback byte count is not stereo-frame aligned: %d", bytes);
        return;
    }
    const uint32_t frames = (uint32_t)bytes / (2u * sizeof(int16_t));
    if (frames > PCM_MAX_FRAMES) return;
    pcm_stats_accumulate(s_pcm, frames);
#if MD_AUDIO_TEST_MODE == MD_AUDIO_MODE_MONO_TEST
    for (uint32_t i = 0; i < frames; ++i) {
        const int32_t left = s_pcm[2u * i];
        const int32_t right = s_pcm[2u * i + 1u];
        const int16_t mono = (int16_t)((left + right) / 2);
        s_pcm[2u * i] = mono;
        s_pcm[2u * i + 1u] = mono;
    }
#endif
    if (waveshare_game_hw_native_audio_submit_stereo(s_pcm, frames, s_md_audio_rate) != ESP_OK)
        ESP_LOGW(TAG, "PCM submit failed frames=%" PRIu32, frames);
}

static void run_tone_440(void)
{
    const double two_pi = 6.28318530717958647692;
    for (uint32_t i = 0; i < MD_TONE_TABLE_SIZE; ++i) {
        const double angle = two_pi * i / MD_TONE_TABLE_SIZE;
        s_tone_table[i] = (int16_t)(sin(angle) * 4000.0);
    }
    uint32_t phase = 0;
    const uint32_t phase_step = (uint32_t)(((uint64_t)440u << 32) / 44100u);
    uint32_t submitted_frames = 0;
    int64_t stats_at = esp_timer_get_time();

    for (;;) {
        for (uint32_t i = 0; i < MD_TONE_BLOCK_FRAMES; ++i) {
            const uint32_t index = phase >> (32u - MD_TONE_TABLE_BITS);
            const int16_t sample = s_tone_table[index];
            s_pcm[2u * i] = sample;
            s_pcm[2u * i + 1u] = sample;
            phase += phase_step;
        }
        const esp_err_t err = waveshare_game_hw_native_audio_submit_stereo_blocking(
            s_pcm, MD_TONE_BLOCK_FRAMES, 44100);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "MD_AUDIO_TEST tone submit failed: %s", esp_err_to_name(err));
            return;
        }
        submitted_frames += MD_TONE_BLOCK_FRAMES;

        const int64_t now = esp_timer_get_time();
        if (now - stats_at >= 1000000LL) {
            waveshare_audio_diag_t audio = {0};
            waveshare_game_hw_audio_diag_take(&audio);
            const uint32_t elapsed_us = (uint32_t)(now - stats_at);
            ESP_LOGI(TAG, "MD_AUDIO_TEST mode=TONE_440 submit_fps=%" PRIu32
                     " codec_fps=%" PRIu32 " audio_drop=%" PRIu32
                     " i2s_err=%" PRIu32 " q=%" PRIu32,
                     (uint32_t)((uint64_t)submitted_frames * 1000000u / elapsed_us),
                     (uint32_t)((uint64_t)audio.written_sample_frames * 1000000u /
                                elapsed_us),
                     audio.drops, audio.write_errors, audio.queue_depth);
            submitted_frames = 0;
            stats_at = now;
        }
    }
}

void picodrive_platform_init(void)
{
    s_draw555 = heap_caps_calloc(MD_PIXELS, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_pcm = heap_caps_calloc(PCM_MAX_FRAMES * 2u, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    for (unsigned int i = 0; i < MD_VIDEO_BUFFERS; ++i)
        s_video_buffers[i] = heap_caps_malloc(MD_PIXELS * sizeof(uint16_t),
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_video_free_queue = xQueueCreate(MD_VIDEO_BUFFERS, sizeof(uint8_t));
    s_video_ready_queue = xQueueCreate(MD_VIDEO_BUFFERS, sizeof(md_video_frame_t));
    s_video_stopped = xSemaphoreCreateBinary();
    if (!s_draw555 || !s_pcm || !s_video_buffers[0] || !s_video_buffers[1] ||
        s_video_free_queue == NULL || s_video_ready_queue == NULL ||
        s_video_stopped == NULL) abort();
    const esp_timer_create_args_t sleep_timer_args = {
        .callback = frame_sleep_timer_cb,
        .name = "md3_frame_sleep",
    };
    if (esp_timer_create(&sleep_timer_args, &s_frame_sleep_timer) != ESP_OK) abort();
    for (uint8_t i = 0; i < MD_VIDEO_BUFFERS; ++i)
        (void)xQueueSend(s_video_free_queue, &i, 0);
    if (xTaskCreatePinnedToCore(md_video_worker, "md_video", 4096, NULL, 3,
                                &s_video_task, 1) != pdPASS) abort();
    s_md_audio_rate = waveshare_game_hw_audio_rate_setting();
    PicoIn.sndRate = (int)s_md_audio_rate;
    PicoIn.sndFilterAlpha = 0;
    PicoIn.opt = POPT_EN_FM | POPT_EN_PSG | POPT_EN_Z80 | POPT_EN_STEREO;
    PicoIn.sndOut = (MD_AUDIO_TEST_MODE == MD_AUDIO_MODE_TONE_440) ? NULL : s_pcm;
    PicoIn.writeSound = audio_write;
    PicoInit();
    /* Match Gwenesis' USA > Europe > Japan preference for multi-region ROMs.
     * PicoDrive stores priority candidates in successive 4-bit nibbles. */
    PicoIn.autoRgnOrder = 0x184;
    PicoDrawSetOutFormat(PDF_RGB555, 0);
    PicoDrawSetOutBuf(s_draw555, MD_WIDTH * sizeof(uint16_t));
    PicoSetInputDevice(0, PICO_INPUT_PAD_6BTN);
    ESP_LOGI(TAG, "PicoDrive init FAME/C + CZ80, %u Hz stereo, PSRAM video/PCM",
             (unsigned)s_md_audio_rate);
    ESP_LOGI(TAG, "MD_AUDIO_TEST mode=%s", audio_mode_name());
}

int picodrive_load_rom(const char *path)
{
    if (path == NULL) return -1;
    (void)snprintf(s_rom_path, sizeof(s_rom_path), "%s", path);
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < 512 || st.st_size > 16 * 1024 * 1024)
        return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    unsigned char *raw = heap_caps_malloc((size_t)st.st_size,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!raw) { fclose(f); return -1; }
    const size_t got = fread(raw, 1, (size_t)st.st_size, f);
    fclose(f);
    if (got != (size_t)st.st_size) { heap_caps_free(raw); return -1; }
    unsigned char *cart = NULL;
    unsigned int cart_size = 0;
    const int err = PicoCartLoad(NULL, raw, (unsigned int)got, &cart, &cart_size, 0);
    heap_caps_free(raw);
    if (err != 0) return -1;
    if (PicoCartInsert(cart, cart_size, NULL) != 0) { PicoCartUnload(); return -1; }
    PicoLoopPrepare();
    PicoDrawSetOutFormat(PDF_RGB555, 0);
    PicoDrawSetOutBuf(s_draw555, MD_WIDTH * sizeof(uint16_t));
    ESP_LOGI(TAG, "ROM loaded path=%s bytes=%u region=%s", path, cart_size,
             Pico.m.pal ? "PAL" : "NTSC");
    waveshare_game_hw_log_internal_heap("rom_loaded");
    return 0;
}

/* Match MD OTA1's per-ROM save path and PicoDrive's native state format. */
static void md_state_path(char *path, size_t capacity)
{
    const char *base = s_rom_path;
    const char *name = base != NULL ? strrchr(base, '/') : NULL;
    name = name != NULL ? name + 1 : base;
    if (name == NULL) name = "game";
    size_t length = strlen(name);
    if (length > 4u && (!strcasecmp(name + length - 4u, ".gen") ||
                        !strcasecmp(name + length - 4u, ".bin")))
        length -= 4u;
    else if (length > 3u && !strcasecmp(name + length - 3u, ".md"))
        length -= 3u;
    if (length > 96u) length = 96u;
    (void)snprintf(path, capacity,
                   "/sdcard/emulator/saves/megadrive/%.*s.sav",
                   (int)length, name);
}

static size_t md_state_read(void *buffer, size_t size, size_t count, void *file)
{ return fread(buffer, size, count, (FILE *)file); }
static size_t md_state_write(void *buffer, size_t size, size_t count, void *file)
{ return fwrite(buffer, size, count, (FILE *)file); }
static size_t md_state_eof(void *file)
{ return (size_t)feof((FILE *)file); }
static int md_state_seek(void *file, long offset, int whence)
{ return fseek((FILE *)file, offset, whence); }

static bool md_state_exists(void)
{
    char path[160];
    md_state_path(path, sizeof(path));
    FILE *file = fopen(path, "rb");
    if (file == NULL) return false;
    fclose(file);
    return true;
}

static bool md_state_save(void)
{
    char path[160];
    md_state_path(path, sizeof(path));
    (void)mkdir("/sdcard/emulator", 0775);
    (void)mkdir("/sdcard/emulator/saves", 0775);
    (void)mkdir("/sdcard/emulator/saves/megadrive", 0775);
    FILE *file = fopen(path, "wb");
    if (file == NULL) return false;
    const int state_err = PicoStateFP(file, 1, md_state_read, md_state_write,
                                      md_state_eof, md_state_seek);
    bool ok = state_err == 0 && fflush(file) == 0 && ferror(file) == 0;
    if (fclose(file) != 0) ok = false;
    return ok;
}

static bool md_state_load(void)
{
    char path[160];
    md_state_path(path, sizeof(path));
    FILE *file = fopen(path, "rb");
    if (file == NULL) return false;
    const int state_err = PicoStateFP(file, 0, md_state_read, md_state_write,
                                      md_state_eof, md_state_seek);
    const bool ok = state_err == 0 && ferror(file) == 0;
    fclose(file);
    return ok;
}

static void md_menu_draw_centered(uint32_t center_x, uint32_t y,
                                  const char *text, uint32_t color,
                                  uint8_t font_size)
{
    const uint32_t width = waveshare_game_hw_menu_text_width(text, font_size);
    waveshare_game_hw_menu_text(center_x >= width / 2u ? center_x - width / 2u : 0u,
                                y, text, color, font_size);
}

/* RESUME, SAVE STATE, LOAD STATE, SHARP PIXELS, AUDIO, RESTART GAME, EXIT GAME. */
#define MD_MENU_ITEMS 7u
#define MD_MENU_ITEM_SHARP 3
#define MD_MENU_ITEM_AUDIO 4
#define MD_MENU_ITEM_RESTART 5
#define MD_MENU_ITEM_EXIT 6
#define MD_MENU_FIRST_Y 118u

/* Switch the output rate while the menu has audio paused: PicoDrive
   recomputes its YM2612/PSG/resampler steps for the new rate keeping the
   chip state, and the codec and I2S are reopened at that rate. Emulation
   timing does not depend on the output rate. */
static void md_apply_audio_rate(uint32_t sample_rate)
{
    if (sample_rate == s_md_audio_rate) return;
    if (waveshare_game_hw_native_audio_set_rate(sample_rate) != ESP_OK) return;
    s_md_audio_rate = sample_rate;
    PicoIn.sndRate = (int)sample_rate;
    PsndRerate(1);
    waveshare_game_hw_set_audio_rate_setting(sample_rate);
    ESP_LOGI(TAG, "MENU_AUDIO_RATE hz=%u", (unsigned)sample_rate);
}
#define MD_MENU_HIT_TOP (MD_MENU_FIRST_Y - 5u)

static bool md_menu_item_at(uint16_t x, uint16_t y, int *item)
{
    if (item == NULL || x < 274u || x >= 526u ||
        y < MD_MENU_HIT_TOP || y >= MD_MENU_HIT_TOP + MD_MENU_ITEMS * 40u)
        return false;
    const uint16_t row_y = (uint16_t)(y - MD_MENU_HIT_TOP);
    if (row_y % 40u >= 34u) return false;
    *item = row_y / 40u;
    return *item < (int)MD_MENU_ITEMS;
}

static uint32_t md_menu_touch_button(uint16_t x, uint16_t y)
{
    if (x >= 710u && x < 774u && y >= 5u && y < 31u)
        return PAPP_BUTTON_SHARE;
    if (x >= 32u && x < 60u && y >= 316u && y < 344u)
        return PAPP_BUTTON_LEFT;
    if (x >= 88u && x < 116u && y >= 316u && y < 344u)
        return PAPP_BUTTON_RIGHT;
    if (x >= 60u && x < 88u && y >= 288u && y < 316u)
        return PAPP_BUTTON_UP;
    if (x >= 60u && x < 88u && y >= 344u && y < 372u)
        return PAPP_BUTTON_DOWN;
    const int ax = (int)x - 680, ay = (int)y - 358;
    const int bx = (int)x - 728, by = (int)y - 358;
    const int cx = (int)x - 776, cy = (int)y - 358;
    if (ax * ax + ay * ay <= 24 * 24) return PAPP_BUTTON_X;
    if (bx * bx + by * by <= 24 * 24) return PAPP_BUTTON_A;
    if (cx * cx + cy * cy <= 24 * 24) return PAPP_BUTTON_B;
    return 0;
}

/* Pad input for the YES / NO question of the menu. */
static uint32_t md_confirm_buttons(void)
{
    uint32_t pressed = 0;
    (void)waveshare_game_hw_native_input_read(&pressed);
    uint32_t b = 0;
    if (pressed & PAPP_BUTTON_UP) b |= GM_UP;
    if (pressed & PAPP_BUTTON_DOWN) b |= GM_DOWN;
    if (pressed & PAPP_BUTTON_LEFT) b |= GM_LEFT;
    if (pressed & PAPP_BUTTON_RIGHT) b |= GM_RIGHT;
    if (pressed & (PAPP_BUTTON_A | PAPP_BUTTON_START)) b |= GM_OK;
    if (pressed & (PAPP_BUTTON_B | PAPP_BUTTON_SHARE)) b |= GM_BACK;
    return b;
}

/* RESTART GAME: a power-on reset of the machine (what a cartridge insert does); the save RAM
 * file is not touched. */
static void md_restart_game(void)
{
    PicoPower();
    PicoLoopPrepare();
    ESP_LOGI(TAG, "MENU_RESTART_GAME");
}

/* The core task owns PicoFrame. This modal loop blocks it completely while
 * OTA1's overlay is shown; the existing LCD and audio workers stay alive. */
static bool md_game_menu(bool *loaded_state)
{
    int selected = 0;
    uint32_t previous = 0;
    (void)waveshare_game_hw_native_input_read(&previous);
    uint16_t touch_x = 0, touch_y = 0;
    uint8_t touch_count = 0;
    bool touch_was_down =
        waveshare_game_hw_touch_read(&touch_x, &touch_y, &touch_count) == ESP_OK &&
        touch_count != 0;
    uint32_t touch_previous = touch_was_down
        ? md_menu_touch_button(touch_x, touch_y) : 0;
    bool has_save = md_state_exists();
    static const char *const labels[MD_MENU_ITEMS] = {
        "RESUME", "SAVE STATE", "LOAD STATE", NULL, NULL, "RESTART GAME", "EXIT GAME"
    };
    const char *status = NULL;
    uint32_t status_color = 0x36D9A0u;
    int status_timeout = 0;
    bool should_exit = false;
    bool exit_touch_selected = false;
    *loaded_state = false;

    for (;;) {
        esp_err_t err = waveshare_game_hw_menu_overlay_begin();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Save menu overlay begin failed: %s", esp_err_to_name(err));
            break;
        }
        waveshare_game_hw_menu_round_rect(250, 56, 300, 368, 18, GT_BORDER);
        waveshare_game_hw_menu_round_rect(254, 60, 292, 360, 15, GT_PANEL);
        md_menu_draw_centered(400, 78, "GAME MENU", GT_TEXT, 18);
        const bool sharp = waveshare_game_hw_sharp_pixels();
        for (unsigned i = 0; i < MD_MENU_ITEMS; ++i) {
            const bool disabled = i == 2 && !has_save;
            const bool active = i == (unsigned)selected;
            const bool toggle = i == (unsigned)MD_MENU_ITEM_SHARP;
            const bool audio = i == (unsigned)MD_MENU_ITEM_AUDIO;
            const char *label = toggle
                ? (sharp ? "SHARP PIXELS ON" : "SHARP PIXELS OFF")
                : audio ? (s_md_audio_rate == 44100u ? "AUDIO 44 KHZ"
                                                     : "AUDIO 22 KHZ")
                : labels[i];
            /* The toggle shows its state: green when on, dim when off. */
            const uint32_t color = disabled ? GT_MUTED :
                active ? GT_ACCENT :
                toggle ? (sharp ? 0x36D9A0u : GT_MUTED) : GT_TEXT;
            const unsigned y = MD_MENU_FIRST_Y + i * 40u;
            if (active)
                waveshare_game_hw_menu_round_rect(274, y - 5u, 252, 34, 8,
                                                  GT_PLATE);
            const uint32_t width = waveshare_game_hw_menu_text_width(label, 18);
            if (active)
                waveshare_game_hw_menu_round_rect(284, y + 6u, 8, 8, 4,
                                                  GT_ACCENT);
            if (toggle)
                waveshare_game_hw_menu_round_rect(506, y + 6u, 8, 8, 4,
                                                  sharp ? 0x36D9A0u : 0x3A4B5Cu);
            waveshare_game_hw_menu_text(400u - width / 2u, y + 3u,
                                        label, color, 18);
        }
        if (status != NULL && status_timeout > 0) {
            md_menu_draw_centered(400, 396, status, status_color, 16);
            --status_timeout;
        }
        err = waveshare_game_hw_menu_overlay_present();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Save menu overlay present failed: %s", esp_err_to_name(err));
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));

        uint32_t buttons = 0;
        (void)waveshare_game_hw_native_input_read(&buttons);
        const uint32_t rising = buttons & ~previous;
        touch_count = 0;
        const bool touch_ok = waveshare_game_hw_touch_read(
            &touch_x, &touch_y, &touch_count) == ESP_OK;
        const bool touch_down = touch_ok && touch_count != 0;
        const uint32_t touch_buttons = touch_down
            ? md_menu_touch_button(touch_x, touch_y) : 0;
        const uint32_t touch_rising = touch_buttons & ~touch_previous;
        int tapped_item = -1;
        const bool item_tapped = touch_down && !touch_was_down &&
            md_menu_item_at(touch_x, touch_y, &tapped_item);
        if (item_tapped) selected = tapped_item;
        if ((rising & PAPP_BUTTON_UP) || (touch_rising & PAPP_BUTTON_UP))
            selected = (selected + (int)MD_MENU_ITEMS - 1) % (int)MD_MENU_ITEMS;
        if ((rising & PAPP_BUTTON_DOWN) || (touch_rising & PAPP_BUTTON_DOWN))
            selected = (selected + 1) % (int)MD_MENU_ITEMS;

        bool finish = false;
        if ((rising & (PAPP_BUTTON_GUIDE | PAPP_BUTTON_B)) ||
            (touch_rising & PAPP_BUTTON_SHARE))
            finish = true;
        if ((rising & PAPP_BUTTON_A) ||
            (touch_rising & PAPP_BUTTON_X) || item_tapped) {
            if (selected == 0) finish = true;
            else if (selected == 1) {
                if (md_state_save()) {
                    status = "SAVED OK"; status_color = 0x07E0u; has_save = true;
                } else {
                    status = "SAVE FAILED"; status_color = 0xF800u;
                }
                status_timeout = 15;
            } else if (selected == 2 && has_save) {
                if (!game_menu_confirm("LOAD THE SAVED STATE?", "CURRENT PROGRESS WILL BE LOST", md_confirm_buttons)) {
                    /* declined: back to the menu */
                } else if (md_state_load()) {
                    *loaded_state = true;
                    finish = true;
                } else {
                    status = "LOAD FAILED"; status_color = 0xF800u;
                    status_timeout = 15;
                }
            } else if (selected == MD_MENU_ITEM_SHARP) {
                const bool on = !waveshare_game_hw_sharp_pixels();
                waveshare_game_hw_set_sharp_pixels(on);
                ESP_LOGI(TAG, "MENU_SHARP_PIXELS enabled=%d", on ? 1 : 0);
            } else if (selected == MD_MENU_ITEM_AUDIO) {
                md_apply_audio_rate(s_md_audio_rate == 44100u ? 22050u : 44100u);
            } else if (selected == MD_MENU_ITEM_RESTART) {
                if (game_menu_confirm("RESTART THE GAME?", "UNSAVED PROGRESS WILL BE LOST", md_confirm_buttons)) {
                    md_restart_game();
                    *loaded_state = true;   /* the picture changed: do not restore the old frame */
                    finish = true;
                }
            } else if (selected == MD_MENU_ITEM_EXIT) {
                should_exit = true;
                exit_touch_selected = item_tapped;
                finish = true;
            }
        }
        previous = buttons;
        touch_previous = touch_buttons;
        touch_was_down = touch_down;
        if (finish) break;
    }

    if (should_exit && exit_touch_selected) {
        const TickType_t touch_release_deadline =
            xTaskGetTickCount() + pdMS_TO_TICKS(5000);
        bool touch_released = false;
        for (;;) {
            touch_count = 0;
            const esp_err_t touch_err = waveshare_game_hw_touch_read(
                &touch_x, &touch_y, &touch_count);
            if (touch_err == ESP_OK && touch_count == 0) {
                touch_released = true;
                break;
            }
            if ((int32_t)(xTaskGetTickCount() - touch_release_deadline) >= 0)
                break;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (!touch_released) {
            should_exit = false;
            ESP_LOGW(TAG, "EXIT_TOUCH_CANCELLED reason=release_timeout");
        } else {
            ESP_LOGI(TAG, "EXIT_TOUCH_RELEASED before_return=1");
        }
    }

    const uint32_t nav_mask = PAPP_BUTTON_A | PAPP_BUTTON_B | PAPP_BUTTON_START |
        PAPP_BUTTON_SELECT | PAPP_BUTTON_UP | PAPP_BUTTON_DOWN |
        PAPP_BUTTON_LEFT | PAPP_BUTTON_RIGHT | PAPP_BUTTON_EXIT |
        PAPP_BUTTON_X | PAPP_BUTTON_Y | PAPP_BUTTON_LB | PAPP_BUTTON_RB |
        PAPP_BUTTON_GUIDE | PAPP_BUTTON_SHARE | PAPP_BUTTON_L3 | PAPP_BUTTON_R3;
    const TickType_t release_deadline = xTaskGetTickCount() + pdMS_TO_TICKS(1500);
    for (;;) {
        uint32_t buttons = 0;
        (void)waveshare_game_hw_native_input_read(&buttons);
        touch_count = 0;
        const bool touch_held = waveshare_game_hw_touch_read(
            &touch_x, &touch_y, &touch_count) == ESP_OK && touch_count != 0;
        if ((buttons & nav_mask) == 0 && !touch_held) break;
        if ((int32_t)(xTaskGetTickCount() - release_deadline) >= 0) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    uint32_t held = 0;
    (void)waveshare_game_hw_native_input_read(&held);
    s_menu_blocked_input = held & nav_mask;
    if (*loaded_state)
        waveshare_game_hw_menu_overlay_discard();
    else {
        const esp_err_t err = waveshare_game_hw_menu_overlay_restore();
        if (err != ESP_OK)
            ESP_LOGE(TAG, "Could not restore clean game frame: %s", esp_err_to_name(err));
    }
    return should_exit;
}

#if defined(MD3_RUN_STATS)
/* Profiling builds only: one summary line per 5 s of play, built from the
 * counters the shutdown summary uses. The console blocks this task while it
 * prints (~25 ms per line), so release builds keep it off. */
#define MD_RUN_STATS_WINDOW_US 5000000LL
typedef struct {
    int64_t start_us;
    unsigned long frames, presented, skipped;
    md_profile_duration_t render, skip, prep, present, input;
    uint64_t late, rebase;
    uint32_t video_drops;
} md_run_stats_t;
static md_run_stats_t s_run_stats;

static void md_run_stats_snapshot(md_run_stats_t *snap, int64_t now_us)
{
    snap->start_us = now_us;
    snap->frames = s_frame_count;
    snap->presented = s_presented;
    snap->skipped = s_skipped;
    snap->render = s_pico_render_profile;
    snap->skip = s_pico_skip_profile;
    snap->prep = s_cpu0_video_prep_profile;
    snap->present = s_cpu1_present_profile;
    snap->input = s_input_profile;
    snap->late = s_pacing_late_frames;
    snap->rebase = s_timing_rebase_count;
    snap->video_drops = __atomic_load_n(&s_video_dropped, __ATOMIC_RELAXED);
    /* Window maxima: restart them; the shutdown summary then reports the
       last window's maximum. */
    s_pico_render_profile.max_us = 0;
    s_pico_skip_profile.max_us = 0;
    s_cpu0_video_prep_profile.max_us = 0;
    s_cpu1_present_profile.max_us = 0;
    s_input_profile.max_us = 0;
}

static uint32_t md_run_stats_avg(const md_profile_duration_t *now,
                                 const md_profile_duration_t *then)
{
    const uint64_t n = now->count - then->count;
    return n != 0 ? (uint32_t)((now->sum_us - then->sum_us) / n) : 0;
}

static void md_run_stats_poll(void)
{
    const int64_t now_us = esp_timer_get_time();
    if (s_run_stats.start_us == 0) {
        md_run_stats_snapshot(&s_run_stats, now_us);
        waveshare_audio_diag_t discard;
        waveshare_game_hw_audio_diag_take(&discard);
        return;
    }
    const int64_t window_us = now_us - s_run_stats.start_us;
    if (window_us < MD_RUN_STATS_WINDOW_US) return;
    md_run_stats_t *then = &s_run_stats;
    waveshare_audio_diag_t audio = {0};
    waveshare_game_hw_audio_diag_take(&audio);
    const unsigned long frames = s_frame_count - then->frames;
    const uint32_t emu_fps10 = (uint32_t)((uint64_t)frames * 10000000u / window_us);
    const uint32_t shown_fps10 = (uint32_t)((uint64_t)(s_presented - then->presented) *
                                            10000000u / window_us);
    const uint32_t audio_rate = (uint32_t)((uint64_t)audio.written_sample_frames *
                                           1000000u / window_us);
    ESP_LOGI(TAG, "MD_RUN_STATS window_ms=%u emu_fps=%u.%u submit_fps=%u.%u "
             "skipped=%lu late=%u rebase=%u render_us_avg/max=%u/%u "
             "skip_us_avg=%u copy_us_avg/max=%u/%u present_us_avg/max=%u/%u "
             "video_drops=%u audio_hz=%u audio_drops=%u starved=%u",
             (unsigned)(window_us / 1000),
             (unsigned)(emu_fps10 / 10), (unsigned)(emu_fps10 % 10),
             (unsigned)(shown_fps10 / 10), (unsigned)(shown_fps10 % 10),
             s_skipped - then->skipped,
             (unsigned)(s_pacing_late_frames - then->late),
             (unsigned)(s_timing_rebase_count - then->rebase),
             (unsigned)md_run_stats_avg(&s_pico_render_profile, &then->render),
             (unsigned)s_pico_render_profile.max_us,
             (unsigned)md_run_stats_avg(&s_pico_skip_profile, &then->skip),
             (unsigned)md_run_stats_avg(&s_cpu0_video_prep_profile, &then->prep),
             (unsigned)s_cpu0_video_prep_profile.max_us,
             (unsigned)md_run_stats_avg(&s_cpu1_present_profile, &then->present),
             (unsigned)s_cpu1_present_profile.max_us,
             (unsigned)(__atomic_load_n(&s_video_dropped, __ATOMIC_RELAXED) -
                        then->video_drops),
             (unsigned)audio_rate, (unsigned)audio.drops,
             (unsigned)audio.queue_starvations);
    ESP_LOGI(TAG, "MD_RUN_INPUT input_us_avg/max=%u/%u",
             (unsigned)md_run_stats_avg(&s_input_profile, &then->input),
             (unsigned)s_input_profile.max_us);
    ESP_LOGI(TAG, "MD_RUN_MEM emu_stack_unused=%u B",
             (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
    waveshare_game_hw_log_internal_heap("in_game");
#if defined(MD3_PERF_PROFILE)
    /* Per-frame PicoDrive stage times from its pprof probes (nested: m68k
       and z80 include the memory/VDP work they trigger; sound includes
       ym2612/psg/dac/mixer). */
    md3_pprof_window_t pp;
    md3_pprof_take(&pp);
    ESP_LOGI(TAG, "MD_PPROF frames=%u frame=%u m68k=%u z80=%u draw=%u sound=%u "
             "ym2612=%u psg=%u dac=%u mixer=%u (avg us; max frame=%u m68k=%u draw=%u)",
             (unsigned)pp.frames,
             (unsigned)pp.stage[MD3_PPROF_FRAME].avg_us,
             (unsigned)pp.stage[MD3_PPROF_M68K].avg_us,
             (unsigned)pp.stage[MD3_PPROF_Z80].avg_us,
             (unsigned)pp.stage[MD3_PPROF_DRAW].avg_us,
             (unsigned)pp.stage[MD3_PPROF_SOUND].avg_us,
             (unsigned)pp.stage[MD3_PPROF_YM2612].avg_us,
             (unsigned)pp.stage[MD3_PPROF_PSG].avg_us,
             (unsigned)pp.stage[MD3_PPROF_DAC].avg_us,
             (unsigned)pp.stage[MD3_PPROF_MIXER].avg_us,
             (unsigned)pp.stage[MD3_PPROF_FRAME].max_us,
             (unsigned)pp.stage[MD3_PPROF_M68K].max_us,
             (unsigned)pp.stage[MD3_PPROF_DRAW].max_us);
#endif
    md_run_stats_snapshot(&s_run_stats, esp_timer_get_time());
}
#endif

void picodrive_run(void)
{
    /* PicoDrive renders sound for 50/60 Hz frames (sound.c: 882/735 samples
       per frame at 44.1 kHz). Pace NTSC at exactly 60 Hz, alternating 16666
       and 16667 us; the former 59.94 Hz cadence under-produced ~44
       samples/s, draining the I2S buffer into periodic gaps. */
    const int64_t frame_period_us = Pico.m.pal ? 20000LL : 16667LL;
    const uint32_t period_fraction = Pico.m.pal ? 0u : 2u;  /* thirds of a us */
    uint32_t period_remainder = 0;
    int64_t frame_deadline = esp_timer_get_time() + frame_period_us;
    unsigned int skip_streak = 0;
    unsigned int deadline_late_streak = 0;
    bool skip_this_frame = false;
    (void)waveshare_game_hw_native_audio_start(s_md_audio_rate);
#if MD_AUDIO_TEST_MODE == MD_AUDIO_MODE_TONE_440
    /* Keep one PicoDrive frame for a valid display, then isolate the hardware
     * audio path with a continuous tone submitted through the normal queue. */
    PicoIn.skipFrame = 0;
    PicoFrame();
    if (s_video_w > 0 && s_video_h > 0) {
        const uint16_t *frame = s_draw555 + (size_t)s_video_y * MD_WIDTH + s_video_x;
        (void)waveshare_game_hw_native_present_rgb565(
            frame, s_video_w, s_video_h, MD_WIDTH);
    }
    run_tone_440();
    return;
#endif
    s_run_started_us = esp_timer_get_time();
    while (!quit_requested()) {
        int64_t frame_start = esp_timer_get_time();
        uint32_t raw_input = 0;
        uint32_t player2_input = 0;
        (void)waveshare_game_hw_native_input_read(&raw_input);
        (void)waveshare_game_hw_native_input_read_player(1u, &player2_input);
        s_menu_blocked_input &= raw_input;
        uint32_t input = raw_input & ~s_menu_blocked_input;
        uint16_t menu_touch_x = 0, menu_touch_y = 0;
        uint8_t menu_touch_count = 0;
        /* The input read above already polled the panel; reuse its points
           instead of a second I2C read on the emulation core. */
        const bool touch_read_ok = waveshare_game_hw_touch_cached(
            &menu_touch_x, &menu_touch_y, &menu_touch_count) == ESP_OK;
        const bool menu_touch = touch_read_ok && menu_touch_count != 0 &&
            menu_touch_x >= 710u && menu_touch_x < 774u &&
            menu_touch_y >= 5u && menu_touch_y < 31u;
        const bool open_menu =
            ((raw_input & PAPP_BUTTON_GUIDE) != 0 &&
             (s_previous_input & PAPP_BUTTON_GUIDE) == 0) ||
            (menu_touch && !s_previous_menu_touch);
        s_previous_input = raw_input;
        s_previous_menu_touch = menu_touch;
        if (open_menu) {
            const esp_err_t pause_err = waveshare_game_hw_audio_pause();
            if (pause_err != ESP_OK) {
                ESP_LOGW(TAG, "Could not silence audio for save menu: %s",
                         esp_err_to_name(pause_err));
                (void)waveshare_game_hw_audio_resume();
            } else {
                md_video_wait_until_idle();
                bool loaded_state = false;
                const bool should_exit = md_game_menu(&loaded_state);
                if (should_exit) {
                    s_menu_exit_requested = true;
                    picodrive_request_quit();
                    break;
                }
                const esp_err_t resume_err = waveshare_game_hw_audio_resume();
                if (resume_err != ESP_OK)
                    ESP_LOGW(TAG, "Audio resume will wait for next launch: %s",
                             esp_err_to_name(resume_err));
                (void)loaded_state;
                frame_deadline = esp_timer_get_time();
                frame_start = frame_deadline;
#if defined(MD3_RUN_STATS)
                s_run_stats.start_us = 0; /* the menu paused play */
#endif
                skip_this_frame = false;
                skip_streak = 0;
                deadline_late_streak = 0;
                input = 0;
                player2_input = 0;
            }
        }
#if defined(MD3_AUDIO_PCM_CAPTURE)
        if ((input & PAPP_BUTTON_A) != 0u &&
            (s_previous_input & PAPP_BUTTON_A) == 0u) {
            const esp_err_t capture_err = waveshare_game_hw_native_audio_capture_request();
            if (capture_err != ESP_OK)
                ESP_LOGW(TAG, "PCM_CAPTURE request rejected: %s",
                         esp_err_to_name(capture_err));
        }
#endif
        /* PicoDrive bits are MXYZ SACB RLDU; each BLE slot feeds one
         * independent Genesis controller port. */
        unsigned short pads[2] = {0u, 0u};
        const uint32_t player_buttons[2] = {input, player2_input};
        for (unsigned player = 0; player < 2u; ++player) {
            const uint32_t buttons = player_buttons[player];
#define MAP(src, dst) do { if (buttons & (src)) pads[player] |= (1u << (dst)); } while (0)
            MAP(PAPP_BUTTON_UP, 0); MAP(PAPP_BUTTON_DOWN, 1);
            MAP(PAPP_BUTTON_LEFT, 2); MAP(PAPP_BUTTON_RIGHT, 3);
            MAP(PAPP_BUTTON_A, 4); MAP(PAPP_BUTTON_B, 5);
            MAP(PAPP_BUTTON_X, 6); MAP(PAPP_BUTTON_START, 7);
            MAP(PAPP_BUTTON_RB, 8); MAP(PAPP_BUTTON_Y, 9);
            MAP(PAPP_BUTTON_LB, 10); MAP(PAPP_BUTTON_SHARE, 11);
#undef MAP
        }
        PicoIn.pad[0] = pads[0];
        PicoIn.pad[1] = pads[1];
        int render_slot = -1;
        if (!skip_this_frame) {
            render_slot = md_video_acquire();
            /* Both slots still with the display: emulate without drawing. */
            if (render_slot < 0) skip_this_frame = true;
        }
        if (skip_this_frame) {
            /* Never leave PicoDrive pointed at a slot the display owns. */
            PicoDrawSetOutBuf(s_draw555, MD_WIDTH * sizeof(uint16_t));
        }
        PicoIn.skipFrame = skip_this_frame;
        const int64_t pico_frame_started_us = esp_timer_get_time();
        md_profile_add_duration(&s_input_profile,
                                (uint32_t)(pico_frame_started_us - frame_start));
        PicoFrame();
        const uint32_t pico_frame_elapsed_us = (uint32_t)(
            esp_timer_get_time() - pico_frame_started_us);
        md_profile_add_duration(skip_this_frame ? &s_pico_skip_profile :
                                                   &s_pico_render_profile,
                                pico_frame_elapsed_us);
        ++s_frame_count;
        if (skip_this_frame) {
            ++s_skipped;
        } else if (render_slot >= 0) {
            /* PicoDrive's PDF_RGB555 finalizer has already converted the
             * Genesis CRAM palette to RGB565 (PXCONV + f_pal); the slot holds
             * the native output. */
            const int64_t video_prep_started_us = esp_timer_get_time();
            const bool submitted = md_video_submit(render_slot);
            const uint32_t video_prep_elapsed_us = (uint32_t)(
                esp_timer_get_time() - video_prep_started_us);
            md_profile_add_duration(&s_cpu0_video_prep_profile,
                                    video_prep_elapsed_us);
            if (submitted)
                ++s_presented;
        }

        /* Include synchronous input and presentation work in the next render
         * decision. PicoFrame still runs for every emulated frame, so CPU and
         * audio generation continue when only the next draw is skipped. */
        const int64_t active_frame_us = esp_timer_get_time() - frame_start;
        if (active_frame_us > frame_period_us && skip_streak < MD_MAX_FRAMESKIP) {
            skip_this_frame = true;
            ++skip_streak;
        } else {
            skip_this_frame = false;
            skip_streak = 0;
        }

        /* Keep an absolute cadence but discard accumulated lag after the same
         * bounded late streak used by SNES PREV_RENDER_WORK. */
#if defined(MD3_RUN_STATS)
        md_run_stats_poll();
#endif
        /* 1000000 / 60 = 16666 + 2/3 us. */
        int64_t period_us = frame_period_us;
        if (period_fraction != 0u) {
            period_us = 16666LL;
            period_remainder += period_fraction;
            if (period_remainder >= 3u) {
                period_remainder -= 3u;
                ++period_us;
            }
        }
        frame_deadline += period_us;
        int64_t current_time = esp_timer_get_time();
        if (current_time < frame_deadline) {
            ++s_pacing_early_frames;
            deadline_late_streak = 0;
            int64_t wake_time = current_time;
            int64_t callback_time = 0;
            const int64_t wait_started_us = esp_timer_get_time();
            const bool timer_started = frame_sleep_until(frame_deadline, &wake_time,
                                                          &callback_time);
            if (timer_started && wake_time > wait_started_us)
                s_pacing_wait_total_us += (uint64_t)(wake_time - wait_started_us);
            (void)callback_time;
        } else if (deadline_late_streak < MD_MAX_FRAMESKIP) {
            ++s_pacing_late_frames;
            const uint32_t late_us = (uint32_t)(current_time - frame_deadline);
            s_pacing_late_total_us += late_us;
            if (late_us > s_pacing_late_max_us) s_pacing_late_max_us = late_us;
            ++deadline_late_streak;
            ++s_timing_catchup_frames;
        } else {
            ++s_pacing_late_frames;
            const uint32_t late_us = (uint32_t)(current_time - frame_deadline);
            s_pacing_late_total_us += late_us;
            if (late_us > s_pacing_late_max_us) s_pacing_late_max_us = late_us;
            frame_deadline = current_time;
            deadline_late_streak = 0;
            ++s_timing_rebase_count;
        }
    }
    s_run_finished_us = esp_timer_get_time();
}

void picodrive_shutdown(void)
{
    picodrive_request_quit();
    if (s_frame_sleep_timer != NULL) {
        portENTER_CRITICAL(&s_frame_sleep_mux);
        s_frame_sleep_task = NULL;
        const bool callback_active = s_frame_sleep_callbacks != 0;
        portEXIT_CRITICAL(&s_frame_sleep_mux);
        (void)esp_timer_stop(s_frame_sleep_timer);
        if (callback_active) (void)esp_timer_stop(s_frame_sleep_timer);
        (void)ulTaskNotifyTake(pdTRUE, 0);
        (void)esp_timer_delete(s_frame_sleep_timer);
        s_frame_sleep_timer = NULL;
    }
    if (s_video_ready_queue != NULL && s_video_stopped != NULL) {
        const md_video_frame_t quit = {.quit = true};
        (void)xQueueSend(s_video_ready_queue, &quit, portMAX_DELAY);
        (void)xSemaphoreTake(s_video_stopped, portMAX_DELAY);
        vQueueDelete(s_video_ready_queue);
        vQueueDelete(s_video_free_queue);
        vSemaphoreDelete(s_video_stopped);
        s_video_ready_queue = NULL;
        s_video_free_queue = NULL;
        s_video_stopped = NULL;
    }
    if (s_run_started_us != 0 && s_run_finished_us >= s_run_started_us) {
        const uint64_t elapsed_us = (uint64_t)(s_run_finished_us - s_run_started_us);
        const uint64_t emu_fps_milli = elapsed_us != 0
            ? (uint64_t)s_frame_count * 1000000000ULL / elapsed_us : 0;
        const uint64_t submit_fps_milli = elapsed_us != 0
            ? (uint64_t)s_presented * 1000000000ULL / elapsed_us : 0;
        ESP_LOGI(TAG, "MD_SUMMARY region=%s elapsed_us=%" PRIu64
                 " emulated=%lu emu_fps=%" PRIu64 ".%03" PRIu64
                 " submitted=%lu submit_fps=%" PRIu64 ".%03" PRIu64
                 " completed=%" PRIu32 " skipped=%lu"
                 " video_busy_drops=%" PRIu32 " video_errors=%" PRIu32
                 " catchup_frames=%" PRIu64 " rebase=%" PRIu32,
                 Pico.m.pal ? "PAL" : "NTSC", elapsed_us,
                 s_frame_count, emu_fps_milli / 1000u, emu_fps_milli % 1000u,
                 s_presented, submit_fps_milli / 1000u, submit_fps_milli % 1000u,
                 __atomic_load_n(&s_video_completed, __ATOMIC_RELAXED), s_skipped,
                 __atomic_load_n(&s_video_dropped, __ATOMIC_RELAXED),
                 __atomic_load_n(&s_video_errors, __ATOMIC_RELAXED),
                 s_timing_catchup_frames, s_timing_rebase_count);

        waveshare_audio_diag_t audio = {0};
        waveshare_game_hw_audio_diag_take(&audio);
        const uint64_t late_avg_us = s_pacing_late_frames != 0
            ? s_pacing_late_total_us / s_pacing_late_frames : 0;
        ESP_LOGI(TAG, "MD_PROFILE_CORE render_n=%" PRIu64
                 " render_sum_us=%" PRIu64 " render_avg_us=%" PRIu64
                 " render_max_us=%" PRIu32 " skip_n=%" PRIu64
                 " skip_sum_us=%" PRIu64 " skip_avg_us=%" PRIu64
                 " skip_max_us=%" PRIu32,
                 s_pico_render_profile.count,
                 s_pico_render_profile.sum_us,
                 md_profile_avg_us(&s_pico_render_profile),
                 s_pico_render_profile.max_us,
                 s_pico_skip_profile.count,
                 s_pico_skip_profile.sum_us,
                 md_profile_avg_us(&s_pico_skip_profile),
                 s_pico_skip_profile.max_us);
        ESP_LOGI(TAG, "MD_PROFILE_VIDEO cpu0_prep_n=%" PRIu64
                 " cpu0_prep_sum_us=%" PRIu64 " cpu0_prep_avg_us=%" PRIu64
                 " cpu0_prep_max_us=%" PRIu32 " cpu1_present_n=%" PRIu64
                 " cpu1_present_sum_us=%" PRIu64
                 " cpu1_present_avg_us=%" PRIu64 " cpu1_present_max_us=%" PRIu32
                 " indexed_convert=na source=RGB565 busy_drops=%" PRIu32
                 " errors=%" PRIu32,
                 s_cpu0_video_prep_profile.count,
                 s_cpu0_video_prep_profile.sum_us,
                 md_profile_avg_us(&s_cpu0_video_prep_profile),
                 s_cpu0_video_prep_profile.max_us,
                 s_cpu1_present_profile.count,
                 s_cpu1_present_profile.sum_us,
                 md_profile_avg_us(&s_cpu1_present_profile),
                 s_cpu1_present_profile.max_us,
                 __atomic_load_n(&s_video_dropped, __ATOMIC_RELAXED),
                 __atomic_load_n(&s_video_errors, __ATOMIC_RELAXED));
        ESP_LOGI(TAG, "MD_PROFILE_PACE early=%" PRIu64 " late=%" PRIu64
                 " wait_total_us=%" PRIu64 " late_sum_us=%" PRIu64
                 " late_avg_us=%" PRIu64
                 " late_max_us=%" PRIu32 " catchup=%" PRIu64
                 " rebase=%" PRIu32,
                 s_pacing_early_frames, s_pacing_late_frames,
                 s_pacing_wait_total_us, s_pacing_late_total_us, late_avg_us,
                 s_pacing_late_max_us,
                 s_timing_catchup_frames, s_timing_rebase_count);
        ESP_LOGI(TAG, "MD_PROFILE_AUDIO rate_hz=%u written_frames=%" PRIu32
                 " drops=%" PRIu32 " write_errors=%" PRIu32
                 " underrun_proxy=%" PRIu32 " queue_depth=%" PRIu32,
                 (unsigned)s_md_audio_rate, audio.written_sample_frames, audio.drops, audio.write_errors,
                 audio.queue_starvations, audio.queue_depth);
    }
    PicoExit();
    if (s_pcm) heap_caps_free(s_pcm);
    if (s_draw555) heap_caps_free(s_draw555);
    for (unsigned int i = 0; i < MD_VIDEO_BUFFERS; ++i) {
        if (s_video_buffers[i]) heap_caps_free(s_video_buffers[i]);
        s_video_buffers[i] = NULL;
    }
    s_pcm = NULL; s_draw555 = NULL;
}

// Minimal platform compatibility hooks required by PicoDrive's shared core.
void lprintf(const char *fmt, ...)
{
    (void)fmt; // Upstream core diagnostics are intentionally quiet in the frame path.
}
