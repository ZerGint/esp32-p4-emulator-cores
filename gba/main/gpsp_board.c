#include "gpsp_board.h"
#include "gpsp_status.h"
#include "gpsp_storage.h"
#include "gpsp_profile.h"
#include "gpsp_stall_trace.h"
#include "gpsp_memory.h"
#include "gpsp_backup.h"
#include "libretro.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "waveshare_game_hw.h"
#include "papp_services.h"
#include "gpsp_ui.h"

static const char *TAG = "gpsp_board";
static uint16_t *s_menu_pixels;
static uint16_t *s_game_frame;
static bool s_game_frame_valid;
static bool s_audio_available;
static volatile bool s_ui_active;
static bool s_menu_overlay_locked;

#define GPSP_VIDEO_BUFFER_COUNT 3u
#define GPSP_VIDEO_QUEUE_DEPTH (GPSP_VIDEO_BUFFER_COUNT - 1u)
#define GPSP_VIDEO_PIXELS (240u * 160u)

typedef struct {
    uint8_t slot;
    bool stop;
} gpsp_video_item_t;

static uint16_t *s_video_buffers[GPSP_VIDEO_BUFFER_COUNT];
static QueueHandle_t s_video_free_queue;
static QueueHandle_t s_video_ready_queue;
static SemaphoreHandle_t s_video_stopped;
static TaskHandle_t s_video_task;
static int s_core_video_slot = -1;
/* The slot of the newest queued frame. It is not reused before a newer
   frame is queued, so it still holds that frame when a menu opens. */
static int s_last_video_slot = -1;
static volatile int32_t s_video_pending;

/* Always-on frame pacing summary, one line per 5 s of play, so the sharp
   and bilinear scaling can be compared on a release build. The core counts
   produced and dropped frames on its core; the worker owns the rest. */
#define GPSP_VIDEO_STATS_WINDOW_US 5000000
#define GPSP_VIDEO_STATS_STUTTER_US 25000
#define GPSP_VIDEO_STATS_PAUSE_US 500000
static volatile bool s_video_sharp;
static volatile bool s_stats_reset = true;
static uint32_t s_stats_core_frames;
static uint32_t s_stats_dropped;
static int64_t s_stats_window_start;
static int64_t s_stats_last_shown;
static uint32_t s_stats_shown;
static uint32_t s_stats_errors;
static uint32_t s_stats_stutters;
static uint32_t s_stats_gap_max;
static uint64_t s_stats_worker_total;
static uint32_t s_stats_worker_max;

static void video_stats_restart(int64_t now)
{
    s_stats_window_start = now;
    s_stats_last_shown = 0;
    s_stats_shown = 0;
    s_stats_errors = 0;
    s_stats_stutters = 0;
    s_stats_gap_max = 0;
    s_stats_worker_total = 0;
    s_stats_worker_max = 0;
    __atomic_store_n(&s_stats_core_frames, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_stats_dropped, 0, __ATOMIC_RELAXED);
}

static void video_stats_frame(int64_t ended, uint32_t elapsed, bool ok)
{
#if !CONFIG_GPSP_PROFILE
    /* The console blocks this worker while it prints; release builds keep
       the summary off. */
    (void)ended;
    (void)elapsed;
    (void)ok;
    return;
#endif
    if (__atomic_exchange_n(&s_stats_reset, false, __ATOMIC_ACQ_REL) ||
        (s_stats_last_shown != 0 &&
         ended - s_stats_last_shown > GPSP_VIDEO_STATS_PAUSE_US)) {
        /* Mode change, or the menu paused play: start a fresh window. */
        video_stats_restart(ended);
    }
    if (ok) {
        if (s_stats_last_shown != 0) {
            const uint32_t gap = (uint32_t)(ended - s_stats_last_shown);
            if (gap > s_stats_gap_max) s_stats_gap_max = gap;
            if (gap > GPSP_VIDEO_STATS_STUTTER_US) ++s_stats_stutters;
        }
        s_stats_last_shown = ended;
        ++s_stats_shown;
    } else {
        ++s_stats_errors;
    }
    s_stats_worker_total += elapsed;
    if (elapsed > s_stats_worker_max) s_stats_worker_max = elapsed;

    const int64_t window = ended - s_stats_window_start;
    if (window < GPSP_VIDEO_STATS_WINDOW_US) return;
    const uint32_t frames = s_stats_shown + s_stats_errors;
    const uint32_t core = __atomic_load_n(&s_stats_core_frames, __ATOMIC_RELAXED);
    const uint32_t dropped = __atomic_load_n(&s_stats_dropped, __ATOMIC_RELAXED);
    const uint32_t core_fps10 = (uint32_t)((uint64_t)core * 10000000u / window);
    const uint32_t shown_fps10 =
            (uint32_t)((uint64_t)s_stats_shown * 10000000u / window);
    ESP_LOGI(TAG, "GBA_VIDEO_STATS mode=%s window_ms=%u core_fps=%u.%u "
             "shown_fps=%u.%u dropped=%u stutters=%u gap_max_ms=%u "
             "worker_avg_us=%u worker_max_us=%u errors=%u",
             s_video_sharp ? "sharp" : "bilinear", (unsigned)(window / 1000),
             (unsigned)(core_fps10 / 10), (unsigned)(core_fps10 % 10),
             (unsigned)(shown_fps10 / 10), (unsigned)(shown_fps10 % 10),
             (unsigned)dropped, (unsigned)s_stats_stutters,
             (unsigned)(s_stats_gap_max / 1000),
             (unsigned)(frames ? s_stats_worker_total / frames : 0),
             (unsigned)s_stats_worker_max, (unsigned)s_stats_errors);
    video_stats_restart(ended);
    s_stats_last_shown = ok ? ended : 0;
}

static bool video_evict_oldest(void)
{
    gpsp_video_item_t old;
    if (!s_video_ready_queue ||
        xQueueReceive(s_video_ready_queue, &old, 0) != pdTRUE || old.stop)
        return false;
    __atomic_add_fetch(&s_stats_dropped, 1, __ATOMIC_RELAXED);
    (void)xQueueSend(s_video_free_queue, &old.slot, 0);
    __atomic_sub_fetch(&s_video_pending, 1, __ATOMIC_RELEASE);
    gpsp_profile_record_video_queue(0, 0, false, true);
    return true;
}

static void video_wait_idle(void)
{
    while (__atomic_load_n(&s_video_pending, __ATOMIC_ACQUIRE) != 0)
        vTaskDelay(1);
}

static void video_worker(void *arg)
{
    (void)arg;
    gpsp_video_item_t item;
    for (;;) {
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
        const int64_t wait_start = esp_timer_get_time();
#endif
        if (xQueueReceive(s_video_ready_queue, &item, portMAX_DELAY) != pdTRUE)
            break;
        if (item.stop) break;
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
        gpsp_profile_record_video_worker_wait(
                (uint32_t)(esp_timer_get_time() - wait_start));
#endif
        const int64_t started = esp_timer_get_time();
        const esp_err_t err = waveshare_game_hw_native_present_gba(
                s_video_buffers[item.slot], 240);
        const int64_t ended = esp_timer_get_time();
        const uint32_t elapsed = (uint32_t)(ended - started);
        gpsp_stall_trace_record(GPSP_STALL_DISPLAY_WORKER,
                started, ended, gpsp_profile_frames());
        gpsp_profile_record_display_worker(elapsed, err == ESP_OK);
        video_stats_frame(ended, elapsed, err == ESP_OK);
        (void)xQueueSend(s_video_free_queue, &item.slot, portMAX_DELAY);
        __atomic_sub_fetch(&s_video_pending, 1, __ATOMIC_RELEASE);
    }
    s_video_task = NULL;
    (void)xSemaphoreGive(s_video_stopped);
    vTaskDelete(NULL);
}

esp_err_t gpsp_board_init(void)
{
    gpsp_rv32_set_platform(&gpsp_esp_rv32_platform);
    s_game_frame = heap_caps_malloc(240 * 160 * sizeof(*s_game_frame),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_game_frame) return ESP_ERR_NO_MEM;
    s_video_free_queue = xQueueCreate(GPSP_VIDEO_BUFFER_COUNT, sizeof(uint8_t));
    s_video_ready_queue = xQueueCreate(GPSP_VIDEO_QUEUE_DEPTH,
                                       sizeof(gpsp_video_item_t));
    s_video_stopped = xSemaphoreCreateBinary();
    if (!s_video_free_queue || !s_video_ready_queue || !s_video_stopped)
        return ESP_ERR_NO_MEM;
    for (uint8_t i = 0; i < GPSP_VIDEO_BUFFER_COUNT; ++i) {
        s_video_buffers[i] = heap_caps_malloc(GPSP_VIDEO_PIXELS * sizeof(uint16_t),
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_video_buffers[i]) return ESP_ERR_NO_MEM;
        (void)xQueueSend(s_video_free_queue, &i, 0);
    }
    if (xTaskCreatePinnedToCore(video_worker, "gba_video", 4096, NULL, 3,
                                &s_video_task, 1) != pdPASS)
        return ESP_ERR_NO_MEM;
    s_audio_available = waveshare_game_hw_native_audio_start() == ESP_OK;
    gpsp_status_start();
    return ESP_OK;
}

void gpsp_board_prepare_core(void)
{
    unsigned rom_mib = CONFIG_GPSP_ROM_BUFFER_SIZE;
    if (!rom_mib) rom_mib = esp_psram_get_size() > 16 * 1024 * 1024 ? 8 : 4;
    ESP_ERROR_CHECK(gpsp_set_rom_buffer_limit(rom_mib) ? ESP_OK : ESP_ERR_INVALID_STATE);
    ESP_LOGI(TAG, "RV32 JIT enabled; ROM buffer maximum=%u MiB", rom_mib);
#if CONFIG_GPSP_AFFINE_PIE
    __asm__ volatile(".option push\n.option arch, +xespv\nesp.zero.q q0\n.option pop" ::: "memory");
#endif
}

bool gpsp_board_video_present(const uint16_t *pixels, unsigned width,
                              unsigned height, size_t pitch)
{
    if (!s_game_frame || width != 240 || height != 160 ||
        pitch < width * sizeof(uint16_t)) return false;

    /* Keep accepting core frames while the menu is open, but do not queue
     * them for display. The saved frame remains the one shown behind UI. */
    if (s_ui_active) {
        return true;
    }
    __atomic_add_fetch(&s_stats_core_frames, 1, __ATOMIC_RELAXED);

    const int64_t queue_start_us = esp_timer_get_time();
    int slot = -1;
    bool borrowed_core_buffer = s_core_video_slot >= 0 &&
            pixels == s_video_buffers[s_core_video_slot];
    if (borrowed_core_buffer) {
        slot = s_core_video_slot;
        s_core_video_slot = -1;
    }

    /* Keep one buffer available for gpSP's next frame. If the renderer is
       behind, discard the oldest not-yet-rendered display frame, never an
       emulated frame. */
    if (uxQueueMessagesWaiting(s_video_free_queue) == 0 &&
        !video_evict_oldest()) {
        if (borrowed_core_buffer) s_core_video_slot = slot;
        return false;
    }
    if (!borrowed_core_buffer) {
        uint8_t snapshot_slot;
        if (xQueueReceive(s_video_free_queue, &snapshot_slot, 0) != pdTRUE) {
            return false;
        }
        slot = snapshot_slot;
        for (unsigned y = 0; y < 160; ++y)
            memcpy(s_video_buffers[slot] + y * 240,
                   (const uint8_t *)pixels + y * pitch, 240 * sizeof(uint16_t));
    }

    /* No per-frame copy for the menu backdrop: 150 KiB of cached PSRAM
       traffic on the emulation core evicts its working set from the 128 KiB
       L2. gpsp_board_ui_begin() copies this slot only when a menu opens. */
    s_last_video_slot = slot;

    /* Make queue room before publishing this frame, retaining a free buffer
       for the producer. The worker may be using one buffer while the other
       two move between this queue and gpSP. */
    while (uxQueueMessagesWaiting(s_video_free_queue) == 0 &&
           video_evict_oldest()) {}
    while (uxQueueMessagesWaiting(s_video_ready_queue) >= GPSP_VIDEO_QUEUE_DEPTH &&
           video_evict_oldest()) {}
    gpsp_video_item_t item = { .slot = (uint8_t)slot, .stop = false };
    __atomic_add_fetch(&s_video_pending, 1, __ATOMIC_RELEASE);
    if (xQueueSend(s_video_ready_queue, &item, 0) != pdTRUE) {
        __atomic_sub_fetch(&s_video_pending, 1, __ATOMIC_RELEASE);
        (void)xQueueSend(s_video_free_queue, &item.slot, 0);
        gpsp_profile_record_video_queue(0, 0, false, false);
        return false;
    }
    uint8_t next_slot;
    if (xQueueReceive(s_video_free_queue, &next_slot, 0) == pdTRUE)
        s_core_video_slot = next_slot;
    const uint32_t queue_depth = (uint32_t)uxQueueMessagesWaiting(s_video_ready_queue);
    gpsp_profile_record_video_queue(
            (uint32_t)(esp_timer_get_time() - queue_start_us), queue_depth,
            true, false);
    return true;
}

uint16_t *gpsp_board_video_buffer(void)
{
    return s_core_video_slot >= 0 ? s_video_buffers[s_core_video_slot] : NULL;
}
uint32_t gpsp_board_video_pending(void)
{
    const int32_t pending = __atomic_load_n(&s_video_pending, __ATOMIC_ACQUIRE);
    return pending > 0 ? (uint32_t)pending : 0;
}
void gpsp_board_video_frameskip(int frameskip) { (void)frameskip; }
void gpsp_board_video_sharp_pixels(bool enabled)
{
    waveshare_game_hw_set_gba_sharp_pixels(enabled);
    s_video_sharp = enabled;
    __atomic_store_n(&s_stats_reset, true, __ATOMIC_RELEASE);
}
uint32_t gpsp_board_input_read(void)
{
    uint32_t buttons = 0, raw = 0;
    (void)waveshare_game_hw_native_input_read(&raw);
    if (raw & PAPP_BUTTON_UP) buttons |= 1u << RETRO_DEVICE_ID_JOYPAD_UP;
    if (raw & PAPP_BUTTON_DOWN) buttons |= 1u << RETRO_DEVICE_ID_JOYPAD_DOWN;
    if (raw & PAPP_BUTTON_LEFT) buttons |= 1u << RETRO_DEVICE_ID_JOYPAD_LEFT;
    if (raw & PAPP_BUTTON_RIGHT) buttons |= 1u << RETRO_DEVICE_ID_JOYPAD_RIGHT;
    if (raw & PAPP_BUTTON_A) buttons |= 1u << RETRO_DEVICE_ID_JOYPAD_A;
    if (raw & PAPP_BUTTON_B) buttons |= 1u << RETRO_DEVICE_ID_JOYPAD_B;
    if (raw & PAPP_BUTTON_LB) buttons |= 1u << RETRO_DEVICE_ID_JOYPAD_L;
    if (raw & PAPP_BUTTON_RB) buttons |= 1u << RETRO_DEVICE_ID_JOYPAD_R;
    if (raw & PAPP_BUTTON_START) buttons |= 1u << RETRO_DEVICE_ID_JOYPAD_START;
    if (raw & PAPP_BUTTON_SELECT) buttons |= 1u << RETRO_DEVICE_ID_JOYPAD_SELECT;
    /* Guide and HUD Menu are handled by the frontend's custom overlay.
       Keep explicit EXIT separate so it cannot open or select that menu. */
    if (raw & PAPP_BUTTON_EXIT)
        buttons |= GPSP_BOARD_INPUT_HOME;
    return buttons;
}

int gpsp_board_touch_read(uint16_t *x, uint16_t *y, uint8_t *count)
{
    return waveshare_game_hw_touch_read(x, y, count);
}

bool gpsp_board_ui_begin(uint16_t **pixels, const uint16_t **frame)
{
    s_ui_active = true;
    video_wait_idle();
    if (s_audio_available && waveshare_game_hw_audio_pause() != ESP_OK) {
        s_ui_active = false;
        return false;
    }
    if (!s_menu_pixels)
        s_menu_pixels = heap_caps_malloc(320 * 240 * sizeof(uint16_t),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_menu_pixels) {
        if (s_audio_available) (void)waveshare_game_hw_audio_resume();
        s_ui_active = false;
        return false;
    }
    if (waveshare_game_hw_menu_overlay_begin() != ESP_OK) {
        if (s_audio_available) (void)waveshare_game_hw_audio_resume();
        s_ui_active = false;
        return false;
    }
    s_menu_overlay_locked = true;
    if (s_last_video_slot >= 0) {
        memcpy(s_game_frame, s_video_buffers[s_last_video_slot],
               GPSP_VIDEO_PIXELS * sizeof(uint16_t));
        s_game_frame_valid = true;
    }
    *pixels = s_menu_pixels;
    *frame = s_game_frame_valid ? s_game_frame : NULL;
    return true;
}

void gpsp_board_ui_draw(unsigned y0, unsigned y1)
{
    (void)y0; (void)y1;
    if (!s_menu_pixels) return;
    if (!s_menu_overlay_locked) {
        if (waveshare_game_hw_menu_overlay_begin() != ESP_OK) return;
        s_menu_overlay_locked = true;
    }
    for (unsigned y = 0; y < 240; ++y) {
        for (unsigned x = 0; x < 320; ++x) {
            const uint16_t color = s_menu_pixels[y * 320 + x];
            if (color == 0) continue;
            const unsigned lx = 40u + x * 2u;
            const unsigned ly = y * 2u;
            for (unsigned dy = 0; dy < 2; ++dy)
                for (unsigned dx = 0; dx < 2; ++dx)
                    waveshare_game_hw_menu_pixel(lx + dx, ly + dy, color);
        }
    }
    (void)waveshare_game_hw_menu_overlay_present();
    s_menu_overlay_locked = false;
}

void gpsp_board_ui_end(void)
{
    /* Restore the captured frame and wait for queued display work before
       allowing the live renderer to submit frames again. */
    video_wait_idle();
    s_menu_overlay_locked = false;
    (void)waveshare_game_hw_menu_overlay_restore();
    s_ui_active = false;
    if (s_audio_available) (void)waveshare_game_hw_audio_resume();
}

void gpsp_board_shutdown(void)
{
    if (s_video_task && s_video_ready_queue && s_video_stopped) {
        gpsp_video_item_t stop = { .stop = true };
        while (xQueueSend(s_video_ready_queue, &stop, pdMS_TO_TICKS(100)) != pdTRUE)
            vTaskDelay(1);
        if (xSemaphoreTake(s_video_stopped, pdMS_TO_TICKS(5000)) != pdTRUE)
            ESP_LOGE(TAG, "GBA video worker did not drain before shutdown");
    }
    waveshare_game_hw_audio_stop();
    gpsp_status_stop();
}
void gpsp_board_audio_set_enabled(bool enabled) { (void)enabled; }
size_t gpsp_board_audio_write(const int16_t *samples, size_t frames)
{
    /* gpSP emits interleaved stereo at 32,768 Hz; the shared ES8311 path is
       configured for 32 kHz mono. Mix pairs and keep the established I2S
       format rather than mislabeling the input rate. */
    int16_t mono[768];
    size_t written = 0;
    while (written < frames) {
        size_t n = frames - written;
        if (n > sizeof(mono) / sizeof(mono[0])) n = sizeof(mono) / sizeof(mono[0]);
        for (size_t i = 0; i < n; ++i) {
            int32_t l = samples[(written + i) * 2];
            int32_t r = samples[(written + i) * 2 + 1];
            mono[i] = (int16_t)((l + r) / 2);
        }
        if (waveshare_game_hw_native_audio_submit(mono, (uint32_t)n, 32768) != ESP_OK)
            break;
        written += n;
    }
    return written;
}
uint32_t gpsp_board_audio_submit_wait_take_us(void)
{
    return waveshare_game_hw_native_audio_submit_wait_take_us();
}
float gpsp_board_audio_balance(void)
{
    float balance = waveshare_game_hw_native_audio_fill() - 1.0f;
    if (balance < -1.0f) balance = -1.0f;
    if (balance > 1.0f) balance = 1.0f;
    return balance;
}
float gpsp_board_audio_fill(void)
{ return waveshare_game_hw_native_audio_fill(); }
int gpsp_board_audio_volume_step(int steps)
{ return waveshare_game_hw_native_volume_step(steps); }
void gpsp_board_status_report(void) { gpsp_status_print_tasks(); }
void gpsp_board_profile_report(void) {}
void gpsp_board_profile_frame(uint32_t run_us, uint32_t wait_us)
{ gpsp_profile_record_frame(run_us, wait_us); }
struct gpsp_board_request gpsp_board_command_read(void)
{ return (struct gpsp_board_request){ .command = GPSP_BOARD_COMMAND_NONE }; }
bool gpsp_board_command_valid(struct gpsp_board_request request) { (void)request; return false; }
void gpsp_board_command_report(struct gpsp_board_request request, bool success)
{ (void)request; (void)success; }

#if CONFIG_GPSP_BENCHMARK
bool gpsp_board_ready(void) { return true; }
void gpsp_board_output_stats(struct gpsp_board_output_stats *stats)
{ if (stats) *stats = (struct gpsp_board_output_stats){0}; }
#endif

