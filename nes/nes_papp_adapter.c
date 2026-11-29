#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>

#include "bitmap.h"
#include "gui.h"
#include "nes.h"
#include "nesinput.h"
#include "nofrendo.h"
#include "osd.h"
#include "papp_services.h"
#include "nes_papp_helpers.h"
#include "nes_fused_renderer.h"
#include "vid_drv.h"

#include "ines_parser.h"
#include "nes_perf.h"
#include "nes_timing.h"
#include "nes_mmc3_diag.h"
#include "nes6502.h"
#include "nesstate.h"
#include "libsnss.h"

/* NES pixel art must use the direct integer-scale renderer. The Game OS PPA
 * SRM path is bilinear and softens edges, so this is deliberately not a build
 * option. */
#ifndef NES_PAPP_RENDER_FUSED
#define NES_PAPP_RENDER_FUSED 1
#endif

#define NES_WIDTH 256u
#define NES_HEIGHT 240u
#define NES_SAMPLE_RATE 22050u
#define NES_MAX_ROM_SIZE (8u * 1024u * 1024u)
#ifndef NES_PAPP_ENABLE_FRAME_DIAGNOSTICS
#define NES_PAPP_ENABLE_FRAME_DIAGNOSTICS 0
#endif
#ifndef NES_PAPP_PERF_REPORT_US
#define NES_PAPP_PERF_REPORT_US 600000000LL
#endif
#ifndef NES_PAPP_ENABLE_MMC3_DIAGNOSTICS
#define NES_PAPP_ENABLE_MMC3_DIAGNOSTICS 0
#endif

#if NES_PAPP_ENABLE_FRAME_DIAGNOSTICS
#define NES_FRAME_DIAG_CAPACITY 256u
#define NES_FRAME_DIAG_REPORT_US 300000000LL
#endif

#ifndef NOFRENDO_PAPP_FRAMESKIP_DIVISOR
#define NOFRENDO_PAPP_FRAMESKIP_DIVISOR 0
#endif

typedef struct {
    uint64_t total_us;
    uint32_t max_us;
    uint32_t count;
} nes_perf_stat_t;

#if NES_PAPP_ENABLE_FRAME_DIAGNOSTICS
typedef struct {
    uint32_t id;
    uint32_t sleep_result;
    uint64_t frame_begin_us, core_end_us;
    uint64_t audio_begin_us, audio_end_us;
    uint64_t video_begin_us, video_end_us;
    uint64_t input_begin_us, input_end_us;
    uint64_t pace_begin_us, deadline_us;
    uint64_t sleep_begin_us, sleep_return_us;
    uint64_t frame_end_us, next_begin_us;
} nes_frame_diag_sample_t;
#endif

static const papp_services_v2_t *s_services;
static uint8_t *s_rom_blob;
static size_t s_rom_size;
static bitmap_t *s_surface;
static uint8_t s_indexed_pixels[NES_WIDTH * NES_HEIGHT];
static uint16_t s_rgb565[NES_WIDTH * NES_HEIGHT];
static rgb_t s_palette[256];
static uint16_t s_palette565[256];
static bool s_fused_renderer_available;
static bool s_logged_fused_input_layout;
/* PAL emits 441 samples/frame at 50 Hz; NTSC emits ~368 at 60 Hz. */
static int16_t s_pcm[441];
static void (*s_apu_process)(void *buffer, int size);
static nesinput_t s_pad0 = {INP_JOYPAD0, 0};
static nesinput_t s_pad1 = {INP_JOYPAD1, 0};
static uint32_t s_previous_buttons;
static uint32_t s_previous_buttons_p2;
static uint64_t s_audio_remainder;
static uint64_t s_frame_period_remainder;
static nes_timing_t s_timing;
static int64_t s_next_frame_us;
static int64_t s_perf_window_start_us;
static int64_t s_last_frame_boundary_us;

/* Audio clock tracking. The codec plays exactly NES_SAMPLE_RATE samples per
 * second, but emulation runs at whatever rate the display allows: the host
 * waits for each frame to reach the 59.87 Hz panel, slower than NTSC's
 * 60.10 Hz. Emitting the region's nominal samples per frame then
 * under-produces ~86 samples/s, the I2S buffer drains in ~20 s and the
 * codec plays gaps. Instead each frame's APU block is stretched (linear
 * interpolation, normally well under 1%) to the sample count that keeps the
 * total emitted equal to wall time x NES_SAMPLE_RATE, plus a fixed lead
 * written as silence when tracking starts. The APU itself and emulated
 * timing are unchanged. */
#define NES_AUDIO_OUT_MAX 512u
#define NES_AUDIO_PREFILL_BLOCK 512u
/* ~70 ms of lead: a modelled 30 min of 59.865 Hz display-locked frames with
   +-0.7 ms jitter and one +25 ms frame per 10 s never emptied the codec
   buffer, which 1024 samples did. */
#define NES_AUDIO_PREFILL_BLOCKS 3u
/* A frame gap longer than this (menu, save state, load) restarts tracking. */
#define NES_AUDIO_GAP_US 100000
/* Tracking error that is not worth recovering smoothly, in samples. */
#define NES_AUDIO_RESYNC_SAMPLES 4096
static int16_t s_pcm_out[NES_AUDIO_OUT_MAX];
static int64_t s_audio_anchor_us;
static uint64_t s_audio_out_total;

/* Keep up to this many frame periods of deadline debt, so a late frame is
 * made up by running the next ones without sleep; beyond it the debt is
 * dropped. */
#define NES_PACE_MAX_DEBT_FRAMES 3
static nes_perf_stat_t s_perf_stats[NES_PERF_COUNT];
static uint32_t s_perf_emu_frames;
static uint32_t s_perf_display_frames;
static uint32_t s_perf_skipped_display_frames;
static uint32_t s_perf_profiled_frames;
static uint64_t s_perf_generated_samples;
static uint64_t s_perf_submitted_samples;
static ines_region_t s_rom_region;
static ines_region_t s_rom_header_region;
static bool s_logged_fused_renderer;
static int64_t s_app_entry_us;
static bool s_logged_apu_start;
static bool s_logged_first_pcm;
static bool s_logged_first_submit;
static volatile int s_exit_requested;
static ines_region_t s_region_override;
static uint32_t s_vram_write_warnings;
static uint32_t s_vram_read_warnings;
#if NES_PAPP_ENABLE_MMC3_DIAGNOSTICS
#define NES_MMC3_DIAG_FRAME_PERIOD 120u
#define NES_MMC3_DIAG_REPORT_FRAMES 300u
#define NES_MMC3_DIAG_PIXEL_SAMPLES ((NES_WIDTH * NES_HEIGHT) / 16u)
static uint8_t s_diag_previous_pixels[NES_MMC3_DIAG_PIXEL_SAMPLES];
static bool s_diag_previous_pixels_valid;
static uint32_t s_diag_video_frames;
static uint32_t s_diag_last_frame_hash;
static uint32_t s_diag_nonzero_samples;
static uint32_t s_diag_changed_samples;
static uint32_t s_diag_pcm_peak;
static uint32_t s_diag_pcm_nonzero;
static uint32_t s_diag_pcm_samples;
static bool s_diag_cpu_trace_logged;
static uint64_t s_diag_pcm_abs_sum;
#endif
#if NES_PAPP_ENABLE_FRAME_DIAGNOSTICS
static nes_frame_diag_sample_t s_frame_diag_ring[NES_FRAME_DIAG_CAPACITY];
static nes_frame_diag_sample_t s_frame_diag_current;
static uint32_t s_frame_diag_next_id;
static uint32_t s_frame_diag_ring_count;
static uint32_t s_frame_diag_ring_write;
static uint32_t s_frame_diag_previous_slot;
static int64_t s_frame_diag_report_us;
static bool s_frame_diag_previous_valid;
static uint32_t s_frame_diag_log_cost_us;
static uint32_t s_frame_diag_clock_cost_ns;
#endif
#define NES_ROM_PATH_BUFFER_SIZE 384u
static char s_rom_path[NES_ROM_PATH_BUFFER_SIZE];

static void *snss_open_file(const char *path, int write_mode)
{
    if (s_services == NULL) return NULL;
    if (write_mode) {
        if (!PAPP_SERVICES_HAS_FIELD(s_services, file_open_write) ||
            s_services->file_open_write == NULL ||
            !PAPP_SERVICES_HAS_FIELD(s_services, file_mkdir) ||
            s_services->file_mkdir == NULL) return NULL;
        if (s_services->file_mkdir(s_services->context,
                                   "/sdcard/emulator/saves") != 0 ||
            s_services->file_mkdir(s_services->context,
                                   "/sdcard/emulator/saves/nes") != 0)
            return NULL;
        return s_services->file_open_write(s_services->context, path);
    }
    return s_services->file_open_read != NULL
        ? s_services->file_open_read(s_services->context, path) : NULL;
}

static size_t snss_read_file(void *stream, void *buffer, size_t bytes)
{
    return s_services != NULL && s_services->file_read != NULL
        ? s_services->file_read(s_services->context, stream, buffer, bytes) : 0;
}

static size_t snss_write_file(void *stream, const void *buffer, size_t bytes)
{
    return s_services != NULL &&
           PAPP_SERVICES_HAS_FIELD(s_services, file_write) &&
           s_services->file_write != NULL
        ? s_services->file_write(s_services->context, stream, buffer, bytes) : 0;
}

static int snss_seek_file(void *stream, int64_t offset, int whence)
{
    return s_services != NULL && s_services->file_seek != NULL
        ? s_services->file_seek(s_services->context, stream, offset, whence) : -1;
}

static int64_t snss_tell_file(void *stream)
{
    return s_services != NULL &&
           PAPP_SERVICES_HAS_FIELD(s_services, file_tell) &&
           s_services->file_tell != NULL
        ? s_services->file_tell(s_services->context, stream) : -1;
}

static int snss_close_file(void *stream)
{
    return s_services != NULL && s_services->file_close != NULL
        ? s_services->file_close(s_services->context, stream) : -1;
}

static bool save_path_for_rom(char *path, size_t capacity,
                              const char *rom_path, const char *extension)
{
    static const char save_prefix[] = "/sdcard/emulator/saves/nes/";
    if (path == NULL || capacity == 0 || rom_path == NULL ||
        extension == NULL) return false;
    const char *base = strrchr(rom_path, '/');
    base = base != NULL ? base + 1 : rom_path;
    const char *dot = strrchr(base, '.');
    size_t stem_length = dot != NULL ? (size_t)(dot - base) : strlen(base);
    if (stem_length == 0 || stem_length > 240u) return false;
    const size_t prefix_length = sizeof(save_prefix) - 1u;
    const size_t extension_length = strlen(extension);
    if (prefix_length + stem_length + extension_length + 1u > capacity)
        return false;
    memcpy(path, save_prefix, prefix_length);
    memcpy(path + prefix_length, base, stem_length);
    memcpy(path + prefix_length + stem_length, extension,
           extension_length + 1u);
    return true;
}

static bool save_state_path(char *path, size_t capacity)
{
    return save_path_for_rom(path, capacity, s_rom_path, ".ss0");
}

void *papp_nes_sram_open(const char *rom_path, int write_mode)
{
    char path[320];
    if (!save_path_for_rom(path, sizeof(path), rom_path, ".sav") ||
        s_services == NULL) return NULL;
    if (write_mode) {
        if (!PAPP_SERVICES_HAS_FIELD(s_services, file_open_write) ||
            s_services->file_open_write == NULL ||
            !PAPP_SERVICES_HAS_FIELD(s_services, file_mkdir) ||
            s_services->file_mkdir == NULL ||
            s_services->file_mkdir(s_services->context,
                                   "/sdcard/emulator/saves") != 0 ||
            s_services->file_mkdir(s_services->context,
                                   "/sdcard/emulator/saves/nes") != 0)
            return NULL;
        return s_services->file_open_write(s_services->context, path);
    }
    return s_services->file_open_read != NULL
        ? s_services->file_open_read(s_services->context, path) : NULL;
}

size_t papp_nes_sram_read(void *stream, void *buffer, size_t size, size_t count)
{
    if (size == 0 || count > SIZE_MAX / size || s_services == NULL ||
        s_services->file_read == NULL) return 0;
    return s_services->file_read(s_services->context, stream, buffer,
                                 size * count) / size;
}

size_t papp_nes_sram_write(void *stream, const void *buffer, size_t size,
                           size_t count)
{
    if (size == 0 || count > SIZE_MAX / size || s_services == NULL ||
        !PAPP_SERVICES_HAS_FIELD(s_services, file_write) ||
        s_services->file_write == NULL) return 0;
    return s_services->file_write(s_services->context, stream, buffer,
                                  size * count) / size;
}

int papp_nes_sram_close(void *stream)
{
    return s_services != NULL && s_services->file_close != NULL
        ? s_services->file_close(s_services->context, stream) : -1;
}

static bool save_state_exists(void)
{
    char path[320];
    if (!save_state_path(path, sizeof(path)) ||
        s_services == NULL || s_services->file_open_read == NULL)
        return false;
    void *file = s_services->file_open_read(s_services->context, path);
    if (file == NULL) return false;
    (void)s_services->file_close(s_services->context, file);
    return true;
}

static int nes_save_state(void)
{
    char path[320];
    if (!save_state_path(path, sizeof(path))) return -1;
    return state_save_to_path(path);
}

static int nes_load_state(void)
{
    char path[320];
    if (!save_state_path(path, sizeof(path))) return -1;
    return state_load_from_path(path);
}

static void app_log(const char *message);

static papp_game_menu_action_result_t nes_game_menu_action(
    void *action_context, size_t selection, bool *has_save,
    const char **status_text, bool *status_success)
{
    (void)action_context;
    if (status_text != NULL) *status_text = NULL;
    if (status_success != NULL) *status_success = false;

    if (selection == 1) {
        const int result = nes_save_state();
        if (result == 0) {
            if (has_save != NULL) *has_save = true;
            if (status_text != NULL) *status_text = "SAVED OK";
            if (status_success != NULL) *status_success = true;
            app_log("NES_SAVE_STATE_OK");
        } else {
            if (status_text != NULL) *status_text = "SAVE FAILED";
            app_log("NES_SAVE_STATE_FAILED");
        }
        return PAPP_GAME_MENU_KEEP_OPEN;
    }

    if (selection == 3) {
        /* RESTART GAME: a power-on reset of the running ROM. */
        nes_reset(HARD_RESET);
        app_log("NES_RESTART_ROM");
        return PAPP_GAME_MENU_CLOSE;
    }

    if (selection == 2) {
        const int result = has_save != NULL && *has_save ?
            nes_load_state() : -1;
        if (result == 0) {
            app_log("NES_LOAD_STATE_OK");
            return PAPP_GAME_MENU_CLOSE;
        }
        if (status_text != NULL) *status_text = "LOAD FAILED";
        app_log("NES_LOAD_STATE_FAILED");
    }
    return PAPP_GAME_MENU_KEEP_OPEN;
}

static size_t perf_append_text(char *line, size_t capacity, size_t offset,
                               const char *text);
static size_t perf_append_u32(char *line, size_t capacity, size_t offset,
                              uint32_t value);
volatile int nofrendo_ticks;

static const uint32_t s_nes_button_bits[8] = {
    PAPP_BUTTON_A, PAPP_BUTTON_B, PAPP_BUTTON_SELECT, PAPP_BUTTON_START,
    PAPP_BUTTON_UP, PAPP_BUTTON_DOWN, PAPP_BUTTON_LEFT, PAPP_BUTTON_RIGHT,
};
static const uint8_t s_nes_pad_bits[8] = {
    INP_PAD_A, INP_PAD_B, INP_PAD_SELECT, INP_PAD_START,
    INP_PAD_UP, INP_PAD_DOWN, INP_PAD_LEFT, INP_PAD_RIGHT,
};

static void read_gamepad_player(unsigned player, uint32_t *buttons)
{
    if (buttons == NULL) return;
    *buttons = 0u;
    if (s_services == NULL) return;
    if (PAPP_SERVICES_HAS_FIELD(s_services, input_read_player) &&
        s_services->input_read_player != NULL) {
        if (s_services->input_read_player(s_services->context, player,
                                           buttons) != 0)
            *buttons = 0u;
    } else if (player == 0u && s_services->input_read != NULL) {
        if (s_services->input_read(s_services->context, buttons) != 0)
            *buttons = 0u;
    }
}

static void apply_nes_pad_input(nesinput_t *pad_device,
                                uint32_t *previous_buttons,
                                uint32_t buttons)
{
    if (pad_device == NULL || previous_buttons == NULL) return;
    const uint8_t pad = nes_papp_buttons_to_pad(buttons);
    for (unsigned i = 0; i < 8u; ++i) {
        const bool was_down = (*previous_buttons & s_nes_button_bits[i]) != 0u;
        const bool is_down = (pad & s_nes_pad_bits[i]) != 0u;
        if (was_down != is_down) {
            input_event(pad_device,
                        is_down ? INP_STATE_MAKE : INP_STATE_BREAK,
                        s_nes_pad_bits[i]);
        }
    }
    *previous_buttons = buttons;
}

static void app_log(const char *message)
{
    if (s_services != NULL && s_services->log != NULL) {
        s_services->log(s_services->context, message);
    }
}

void nes_papp_log(const char *message) { app_log(message); }

static void audio_mark(const char *event)
{
    if (s_app_entry_us == 0) return;
    char line[112] = "NES_AUDIO_MARK event=";
    size_t offset = perf_append_text(line, sizeof(line), strlen(line), event);
    offset = perf_append_text(line, sizeof(line), offset, " elapsed_us=");
    const uint64_t elapsed = (uint64_t)(nes_perf_now_us() - s_app_entry_us);
    (void)perf_append_u32(line, sizeof(line), offset,
                          elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed);
    app_log(line);
}

static int video_init(int width, int height)
{
    if (width != (int)NES_WIDTH || height != (int)NES_HEIGHT ||
        s_services == NULL || s_services->display_frame_rgb565 == NULL) {
        return -1;
    }
    const size_t surface_size = sizeof(bitmap_t) + NES_HEIGHT * sizeof(uint8_t *);
    s_surface = s_services->mem_alloc(s_services->context, surface_size);
    if (s_surface == NULL) {
        return -1;
    }
    s_surface->width = (int)NES_WIDTH;
    s_surface->height = (int)NES_HEIGHT;
    s_surface->pitch = (int)NES_WIDTH;
    s_surface->hardware = true;
    s_surface->data = s_indexed_pixels;
    for (uint32_t y = 0; y < NES_HEIGHT; ++y) {
        s_surface->line[y] = s_indexed_pixels + y * NES_WIDTH;
    }
    memset(s_indexed_pixels, 0, sizeof(s_indexed_pixels));
    memset(s_rgb565, 0, sizeof(s_rgb565));
    return 0;
}

static void video_shutdown(void)
{
    if (s_surface != NULL && s_services != NULL &&
        s_services->mem_free != NULL) {
        s_services->mem_free(s_services->context, s_surface);
    }
    s_surface = NULL;
}

static int video_set_mode(int width, int height)
{
    return (width == (int)NES_WIDTH && height == (int)NES_HEIGHT) ? 0 : -1;
}

static void video_set_palette(rgb_t *palette)
{
    if (palette != NULL) {
        memcpy(s_palette, palette, sizeof(s_palette));
        for (size_t i = 0; i < 256; ++i) {
            s_palette565[i] = nes_papp_rgb565((uint8_t)s_palette[i].r,
                                              (uint8_t)s_palette[i].g,
                                              (uint8_t)s_palette[i].b);
        }
    }
}

static void video_clear(uint8_t color)
{
    memset(s_indexed_pixels, color, sizeof(s_indexed_pixels));
}

static bitmap_t *video_lock(void)
{
    return s_surface;
}

#if NES_PAPP_ENABLE_MMC3_DIAGNOSTICS
static void mmc3_diag_capture_frame(bitmap_t *source)
{
    uint32_t hash = 2166136261u;
    uint32_t nonzero = 0;
    uint32_t changed = 0;
    for (uint32_t i = 0; i < NES_MMC3_DIAG_PIXEL_SAMPLES; ++i) {
        const uint32_t pixel_offset = i * 16u;
        const uint32_t y = pixel_offset / NES_WIDTH;
        const uint32_t x = pixel_offset % NES_WIDTH;
        const uint8_t pixel = source->line[y][x];
        hash = (hash ^ pixel) * 16777619u;
        if (pixel != 0) ++nonzero;
        if (s_diag_previous_pixels_valid &&
            pixel != s_diag_previous_pixels[i]) {
            ++changed;
        }
        s_diag_previous_pixels[i] = pixel;
    }
    s_diag_last_frame_hash = hash;
    s_diag_nonzero_samples = nonzero;
    s_diag_changed_samples = s_diag_previous_pixels_valid ? changed : 0;
    s_diag_previous_pixels_valid = true;
}

static void mmc3_diag_report(void)
{
    nes6502_context cpu;
    nes_mmc3_diag_state_t mapper = {0};
    nes_t *machine = nes_getcontextptr();
    uint32 nmi_count = 0, irq_count = 0, apu_irq_count = 0;
    if (machine == NULL || machine->cpu == NULL || machine->ppu == NULL)
        return;
    nes6502_getcontext(&cpu);
    nes_get_interrupt_counts(&nmi_count, &irq_count);
    nes_get_apu_irq_count(&apu_irq_count);
    nes_mmc3_diag_snapshot(&mapper);
    const ppu_t *ppu = machine->ppu;
    char line[512] = "NES_MMC3_DIAG frames=";
    size_t off = strlen(line);
#define DIAG_FIELD(name, value) do { \
    off = perf_append_text(line, sizeof(line), off, name); \
    off = perf_append_u32(line, sizeof(line), off, (uint32_t)(value)); \
} while (0)
    DIAG_FIELD("", s_diag_video_frames);
    DIAG_FIELD(" pc=", cpu.pc_reg);
    DIAG_FIELD(" opcode=", nes6502_getbyte(cpu.pc_reg));
    DIAG_FIELD(" a=", cpu.a_reg);
    DIAG_FIELD(" x=", cpu.x_reg);
    DIAG_FIELD(" y=", cpu.y_reg);
    DIAG_FIELD(" p=", cpu.p_reg);
    DIAG_FIELD(" sp=", cpu.s_reg);
    DIAG_FIELD(" jam=", cpu.jammed);
    DIAG_FIELD(" pending=", cpu.int_pending);
    DIAG_FIELD(" cycles=", (uint32_t)cpu.total_cycles);
    DIAG_FIELD(" nmi=", nmi_count);
    DIAG_FIELD(" irq=", irq_count);
    DIAG_FIELD(" apu_irq=", apu_irq_count);
    DIAG_FIELD(" irq_ptr=", ((uint32)cpu.mem_page[0][0xA4] << 8) |
                             cpu.mem_page[0][0xA3]);
    DIAG_FIELD(" nmi_ptr=", ((uint32)cpu.mem_page[0][0xA6] << 8) |
                             cpu.mem_page[0][0xA5]);
    DIAG_FIELD(" scanline=", machine->scanline);
    DIAG_FIELD(" ppu_ctrl=", ppu->ctrl0);
    DIAG_FIELD(" ppu_mask=", ppu->ctrl1);
    DIAG_FIELD(" ppu_status=", ppu->stat);
    DIAG_FIELD(" ppu_vaddr=", ppu->vaddr);
    DIAG_FIELD(" mmc3=", mapper.active);
    DIAG_FIELD(" cmd=", mapper.command);
    DIAG_FIELD(" latch=", mapper.irq_latch);
    DIAG_FIELD(" counter=", (uint32_t)mapper.irq_counter);
    DIAG_FIELD(" irq_en=", mapper.irq_enabled);
    DIAG_FIELD(" reload=", mapper.reload_pending);
    DIAG_FIELD(" fires=", mapper.irq_fires);
    DIAG_FIELD(" writes=", mapper.register_writes);
    DIAG_FIELD(" r0=", mapper.bank_regs[0]);
    DIAG_FIELD(" r1=", mapper.bank_regs[1]);
    DIAG_FIELD(" r2=", mapper.bank_regs[2]);
    DIAG_FIELD(" r3=", mapper.bank_regs[3]);
    DIAG_FIELD(" r4=", mapper.bank_regs[4]);
    DIAG_FIELD(" r5=", mapper.bank_regs[5]);
    DIAG_FIELD(" r6=", mapper.bank_regs[6]);
    DIAG_FIELD(" r7=", mapper.bank_regs[7]);
    DIAG_FIELD(" frame_hash=", s_diag_last_frame_hash);
    DIAG_FIELD(" nonzero16=", s_diag_nonzero_samples);
    DIAG_FIELD(" changed16=", s_diag_changed_samples);
    DIAG_FIELD(" pcm_peak=", s_diag_pcm_peak);
    DIAG_FIELD(" pcm_nonzero=", s_diag_pcm_nonzero);
    DIAG_FIELD(" pcm_abs_avg=", s_diag_pcm_samples != 0
        ? s_diag_pcm_abs_sum / s_diag_pcm_samples : 0);
#undef DIAG_FIELD
    app_log(line);
    if (cpu.jammed && !s_diag_cpu_trace_logged) {
        uint32 pcs[16];
        uint8 opcodes[16];
        uint32 trace_count = 0;
        char trace_line[512] = "NES_CPU_TRACE count=";
        size_t trace_offset = strlen(trace_line);
        nes6502_get_instruction_trace(pcs, opcodes, 16, &trace_count);
        trace_offset = perf_append_u32(trace_line, sizeof(trace_line),
                                       trace_offset, trace_count);
        for (uint32 i = 0; i < trace_count; ++i) {
            trace_offset = perf_append_text(trace_line, sizeof(trace_line),
                                            trace_offset, " pc=");
            trace_offset = perf_append_u32(trace_line, sizeof(trace_line),
                                           trace_offset, pcs[i]);
            trace_offset = perf_append_text(trace_line, sizeof(trace_line),
                                            trace_offset, "/op=");
            trace_offset = perf_append_u32(trace_line, sizeof(trace_line),
                                           trace_offset, opcodes[i]);
        }
        app_log(trace_line);
        s_diag_cpu_trace_logged = true;
    }
    s_diag_pcm_peak = 0;
    s_diag_pcm_nonzero = 0;
    s_diag_pcm_abs_sum = 0;
    s_diag_pcm_samples = 0;
}
#endif

static void video_blit(bitmap_t *source, int dirty_count, rect_t *dirty)
{
    (void)dirty_count;
    (void)dirty;
    if (source == NULL || s_services == NULL ||
        s_services->display_frame_rgb565 == NULL) {
        return;
    }
    const int64_t display_start_us = nes_perf_now_us();
    nes_perf_frame_video_begin();
#if NES_PAPP_ENABLE_MMC3_DIAGNOSTICS
    if ((++s_diag_video_frames % NES_MMC3_DIAG_FRAME_PERIOD) == 0)
        mmc3_diag_capture_frame(source);
#endif
#if defined(NES_PAPP_RENDER_FUSED)
    if (s_fused_renderer_available) {
        if (!s_logged_fused_input_layout) {
            char layout[128] = "NES_INPUT_LAYOUT width=";
            size_t layout_offset = perf_append_u32(
                layout, sizeof(layout), strlen(layout), (uint32_t)source->width);
            layout_offset = perf_append_text(layout, sizeof(layout), layout_offset,
                                              " height=");
            layout_offset = perf_append_u32(layout, sizeof(layout), layout_offset,
                                            (uint32_t)source->height);
            layout_offset = perf_append_text(layout, sizeof(layout), layout_offset,
                                              " pitch_pixels=");
            layout_offset = perf_append_u32(layout, sizeof(layout), layout_offset,
                                            (uint32_t)source->pitch);
            layout_offset = perf_append_text(layout, sizeof(layout), layout_offset,
                                              " line0_offset_bytes=");
            (void)perf_append_u32(
                layout, sizeof(layout), layout_offset,
                (uint32_t)(source->line[0] - source->data));
            app_log(layout);
            s_logged_fused_input_layout = true;
        }
        const int result = s_services->display_frame_indexed_rgb565(
            s_services->context, source->line[0], s_palette565,
            NES_WIDTH, NES_HEIGHT, (uint32_t)source->pitch);
        nes_perf_record(NES_PERF_FUSED_RENDER,
                        (uint32_t)(nes_perf_now_us() - display_start_us));
        nes_perf_record(NES_PERF_DISPLAY_CALLBACK,
                        (uint32_t)(nes_perf_now_us() - display_start_us));
        nes_perf_record_display_frame();
        nes_perf_frame_video_end();
        (void)result;
        return;
    }
#endif
    const int64_t convert_start_us = nes_perf_now_us();
    for (uint32_t y = 0; y < NES_HEIGHT; ++y) {
        const uint8_t *src = source->line[y];
        uint16_t *dst = s_rgb565 + y * NES_WIDTH;
        for (uint32_t x = 0; x < NES_WIDTH; ++x) {
#if defined(NES_PAPP_PALETTE_LUT)
            dst[x] = s_palette565[src[x] & 0x3fu];
#else
            const rgb_t color = s_palette[src[x] & 0x3fu];
            dst[x] = nes_papp_rgb565((uint8_t)color.r, (uint8_t)color.g,
                                     (uint8_t)color.b);
#endif
        }
    }
    nes_perf_record(NES_PERF_RGB565,
                    (uint32_t)(nes_perf_now_us() - convert_start_us));
    (void)s_services->display_frame_rgb565(s_services->context, s_rgb565,
                                            NES_WIDTH, NES_HEIGHT, NES_WIDTH);
    nes_perf_record(NES_PERF_LEGACY_RENDER,
                    (uint32_t)(nes_perf_now_us() - display_start_us));
    nes_perf_record(NES_PERF_DISPLAY_CALLBACK,
                    (uint32_t)(nes_perf_now_us() - display_start_us));
    nes_perf_record_display_frame();
    nes_perf_frame_video_end();
}

int64_t nes_perf_now_us(void)
{
    if (s_services == NULL || s_services->time_us == NULL) return 0;
    return s_services->time_us(s_services->context);
}

bool nes_perf_profile_core_frame(void)
{
    ++s_perf_emu_frames;
    const bool profile = (s_perf_emu_frames & 3u) == 1u;
    if (profile) ++s_perf_profiled_frames;
    return profile;
}

bool nes_perf_should_draw_frame(void)
{
#if defined(NOFRENDO_PAPP_ADAPTIVE_FRAMESKIP)
    if (s_services == NULL || s_services->time_us == NULL ||
        s_next_frame_us == 0) return true;
    const uint32_t frame_period_us = s_timing.nominal_refresh_hz != 0
        ? 1000000u / s_timing.nominal_refresh_hz : 16667u;
    const int64_t now_us = nes_perf_now_us();
    if (now_us - s_next_frame_us > (int64_t)(frame_period_us / 4u)) {
        ++s_perf_skipped_display_frames;
        return false;
    }
#endif
    return true;
}

void nes_perf_record(nes_perf_metric_t metric, uint32_t elapsed_us)
{
    if ((unsigned)metric >= NES_PERF_COUNT) return;
    nes_perf_stat_t *stat = &s_perf_stats[metric];
    stat->total_us += elapsed_us;
    ++stat->count;
    if (elapsed_us > stat->max_us) stat->max_us = elapsed_us;
}

void nes_perf_record_display_frame(void)
{
    ++s_perf_display_frames;
}

void nes_perf_add_audio_samples(uint32_t generated, uint32_t submitted)
{
    s_perf_generated_samples += generated;
    s_perf_submitted_samples += submitted;
}

static uint32_t perf_average(nes_perf_metric_t metric)
{
    const nes_perf_stat_t *stat = &s_perf_stats[metric];
    return stat->count == 0 ? 0 : (uint32_t)(stat->total_us / stat->count);
}

static size_t perf_append_text(char *line, size_t capacity, size_t offset,
                               const char *text)
{
    while (*text != '\0' && offset + 1 < capacity) line[offset++] = *text++;
    line[offset] = '\0';
    return offset;
}

static size_t perf_append_u32(char *line, size_t capacity, size_t offset,
                              uint32_t value)
{
    char digits[10];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0 && count < sizeof(digits));
    while (count != 0 && offset + 1 < capacity) line[offset++] = digits[--count];
    line[offset] = '\0';
    return offset;
}

#if NES_PAPP_ENABLE_FRAME_DIAGNOSTICS
static uint32_t frame_diag_delta(uint64_t start, uint64_t end)
{
    return start != 0 && end >= start && end - start <= UINT32_MAX
        ? (uint32_t)(end - start) : 0;
}

typedef enum {
    DIAG_INTERVAL, DIAG_CORE, DIAG_AUDIO, DIAG_VIDEO, DIAG_INPUT,
    DIAG_PACE, DIAG_SLEEP_REQUESTED, DIAG_SLEEP_ACTUAL,
    DIAG_WAKE_LATE, DIAG_LATE_BEFORE_SLEEP, DIAG_METRIC_COUNT,
} frame_diag_metric_t;

static uint32_t frame_diag_value(const nes_frame_diag_sample_t *sample,
                                 frame_diag_metric_t metric)
{
    switch (metric) {
    case DIAG_INTERVAL:
        return frame_diag_delta(sample->frame_begin_us, sample->next_begin_us);
    case DIAG_CORE:
        return frame_diag_delta(sample->frame_begin_us, sample->core_end_us);
    case DIAG_AUDIO:
        return frame_diag_delta(sample->audio_begin_us, sample->audio_end_us);
    case DIAG_VIDEO:
        return frame_diag_delta(sample->video_begin_us, sample->video_end_us);
    case DIAG_INPUT:
        return frame_diag_delta(sample->input_begin_us, sample->input_end_us);
    case DIAG_PACE:
        return frame_diag_delta(sample->pace_begin_us, sample->sleep_return_us);
    case DIAG_SLEEP_REQUESTED:
        return sample->deadline_us > sample->sleep_begin_us
            ? frame_diag_delta(sample->sleep_begin_us, sample->deadline_us) : 0;
    case DIAG_SLEEP_ACTUAL:
        return frame_diag_delta(sample->sleep_begin_us, sample->sleep_return_us);
    case DIAG_WAKE_LATE:
        return sample->sleep_return_us >= sample->deadline_us
            ? frame_diag_delta(sample->deadline_us, sample->sleep_return_us) : 0;
    case DIAG_LATE_BEFORE_SLEEP:
        return sample->sleep_begin_us > sample->deadline_us
            ? frame_diag_delta(sample->deadline_us, sample->sleep_begin_us) : 0;
    default:
        return 0;
    }
}

static void frame_diag_sort(uint32_t *values, uint32_t count)
{
    for (uint32_t i = 1; i < count; ++i) {
        const uint32_t value = values[i];
        uint32_t j = i;
        while (j > 0 && values[j - 1] > value) {
            values[j] = values[j - 1];
            --j;
        }
        values[j] = value;
    }
}

static size_t frame_diag_append(char *line, size_t capacity, size_t offset,
                                const char *name, frame_diag_metric_t metric,
                                uint32_t *values, uint32_t count)
{
    uint64_t total = 0;
    uint32_t maximum = 0, valid = 0, late_count = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t slot = (s_frame_diag_ring_write + NES_FRAME_DIAG_CAPACITY - count + i) % NES_FRAME_DIAG_CAPACITY;
        const nes_frame_diag_sample_t *sample = &s_frame_diag_ring[slot];
        if (metric == DIAG_INTERVAL && sample->next_begin_us == 0) continue;
        const uint32_t value = frame_diag_value(sample, metric);
        values[valid++] = value;
        total += value;
        if (value > maximum) maximum = value;
        if (metric == DIAG_LATE_BEFORE_SLEEP && value != 0) ++late_count;
    }
    if (valid == 0) return offset;
    frame_diag_sort(values, valid);
    offset = perf_append_text(line, capacity, offset, name);
    offset = perf_append_u32(line, capacity, offset, (uint32_t)(total / valid));
    offset = perf_append_text(line, capacity, offset, "/");
    const uint32_t median = valid % 2u != 0
        ? values[valid / 2u]
        : (uint32_t)(((uint64_t)values[valid / 2u - 1u] + values[valid / 2u]) / 2u);
    offset = perf_append_u32(line, capacity, offset, median);
    offset = perf_append_text(line, capacity, offset, "/");
    offset = perf_append_u32(line, capacity, offset, values[((valid * 95u + 99u) / 100u) - 1u]);
    offset = perf_append_text(line, capacity, offset, "/");
    offset = perf_append_u32(line, capacity, offset, values[((valid * 99u + 99u) / 100u) - 1u]);
    offset = perf_append_text(line, capacity, offset, "/");
    offset = perf_append_u32(line, capacity, offset, maximum);
    if (metric == DIAG_LATE_BEFORE_SLEEP) {
        offset = perf_append_text(line, capacity, offset, " misses=");
        offset = perf_append_u32(line, capacity, offset, late_count);
    }
    return offset;
}

static void frame_diag_log_if_due(void)
{
    const int64_t now_us = nes_perf_now_us();
    if (s_frame_diag_report_us == 0) {
        s_frame_diag_report_us = now_us;
        return;
    }
    if (now_us - s_frame_diag_report_us < NES_FRAME_DIAG_REPORT_US ||
        s_frame_diag_ring_count == 0 || s_services == NULL ||
        s_services->log == NULL) return;
    const uint32_t count = s_frame_diag_ring_count < NES_FRAME_DIAG_CAPACITY
        ? s_frame_diag_ring_count : NES_FRAME_DIAG_CAPACITY;
    uint32_t values[NES_FRAME_DIAG_CAPACITY];
    const uint32_t first = (s_frame_diag_ring_write + NES_FRAME_DIAG_CAPACITY - count) % NES_FRAME_DIAG_CAPACITY;
    char line[768] = "NES_FRAME_DIAG seq=";
    size_t offset = perf_append_u32(line, sizeof(line), strlen(line), s_frame_diag_ring[first].id);
    offset = perf_append_text(line, sizeof(line), offset, "..");
    offset = perf_append_u32(line, sizeof(line), offset,
        s_frame_diag_ring[(s_frame_diag_ring_write + NES_FRAME_DIAG_CAPACITY - 1u) % NES_FRAME_DIAG_CAPACITY].id);
    offset = perf_append_text(line, sizeof(line), offset, " n=");
    offset = perf_append_u32(line, sizeof(line), offset, count);
    offset = frame_diag_append(line, sizeof(line), offset, " interval_avg/p50/p95/p99/max=", DIAG_INTERVAL, values, count);
    offset = frame_diag_append(line, sizeof(line), offset, " core=", DIAG_CORE, values, count);
    offset = frame_diag_append(line, sizeof(line), offset, " audio=", DIAG_AUDIO, values, count);
    offset = frame_diag_append(line, sizeof(line), offset, " video_cb=", DIAG_VIDEO, values, count);
    offset = frame_diag_append(line, sizeof(line), offset, " input=", DIAG_INPUT, values, count);
    offset = frame_diag_append(line, sizeof(line), offset, " pace=", DIAG_PACE, values, count);
    uint64_t interval_total = 0;
    uint32_t interval_count = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t slot = (s_frame_diag_ring_write + NES_FRAME_DIAG_CAPACITY - count + i) % NES_FRAME_DIAG_CAPACITY;
        const nes_frame_diag_sample_t *sample = &s_frame_diag_ring[slot];
        if (sample->next_begin_us != 0) {
            interval_total += frame_diag_value(sample, DIAG_INTERVAL);
            ++interval_count;
        }
    }
    if (interval_total != 0) {
        const uint32_t fps_milli = (uint32_t)(((uint64_t)interval_count * 1000000000u) / interval_total);
        offset = perf_append_text(line, sizeof(line), offset, " rate_millifps=");
        offset = perf_append_u32(line, sizeof(line), offset, fps_milli);
    }
    offset = perf_append_text(line, sizeof(line), offset, " prev_diag_log_us=");
    offset = perf_append_u32(line, sizeof(line), offset, s_frame_diag_log_cost_us);
    app_log(line);

    strcpy(line, "NES_SLEEP_DIAG req_avg/p50/p95/p99/max=");
    offset = frame_diag_append(line, sizeof(line), strlen(line), "", DIAG_SLEEP_REQUESTED, values, count);
    offset = frame_diag_append(line, sizeof(line), offset, " actual=", DIAG_SLEEP_ACTUAL, values, count);
    offset = frame_diag_append(line, sizeof(line), offset, " wake_late=", DIAG_WAKE_LATE, values, count);
    offset = frame_diag_append(line, sizeof(line), offset, " late_before=", DIAG_LATE_BEFORE_SLEEP, values, count);
    offset = perf_append_text(line, sizeof(line), offset, " sleep_errs=");
    uint32_t errors = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t slot = (s_frame_diag_ring_write + NES_FRAME_DIAG_CAPACITY - count + i) % NES_FRAME_DIAG_CAPACITY;
        if (s_frame_diag_ring[slot].sleep_result != 0) ++errors;
    }
    (void)perf_append_u32(line, sizeof(line), offset, errors);
    app_log(line);
    s_frame_diag_log_cost_us = frame_diag_delta((uint64_t)now_us,
                                                 (uint64_t)nes_perf_now_us());
    s_frame_diag_report_us = now_us;
}

static void frame_diag_measure_clock_cost(void)
{
    const uint32_t calls = 1024;
    volatile int64_t sink = 0;
    const int64_t start_us = nes_perf_now_us();
    for (uint32_t i = 0; i < calls; ++i) sink ^= nes_perf_now_us();
    const uint32_t elapsed_us = (uint32_t)(nes_perf_now_us() - start_us);
    s_frame_diag_clock_cost_ns = (elapsed_us * 1000u) / calls;
    char line[112] = "NES_DIAG_CLOCK_COST calls=1024 avg_ns=";
    size_t offset = perf_append_u32(line, sizeof(line), strlen(line),
                                    s_frame_diag_clock_cost_ns);
    offset = perf_append_text(line, sizeof(line), offset, " frame_est_ns=");
    (void)perf_append_u32(line, sizeof(line), offset,
                          s_frame_diag_clock_cost_ns * 12u);
    (void)sink;
    app_log(line);
}

void nes_perf_frame_begin(void)
{
    const uint64_t now_us = (uint64_t)nes_perf_now_us();
    if (s_frame_diag_previous_valid) {
        s_frame_diag_ring[s_frame_diag_previous_slot].next_begin_us = now_us;
    }
    memset(&s_frame_diag_current, 0, sizeof(s_frame_diag_current));
    s_frame_diag_current.id = ++s_frame_diag_next_id;
    s_frame_diag_current.frame_begin_us = now_us;
}

void nes_perf_frame_core_end(void) { s_frame_diag_current.core_end_us = (uint64_t)nes_perf_now_us(); }
void nes_perf_frame_audio_begin(void) { s_frame_diag_current.audio_begin_us = (uint64_t)nes_perf_now_us(); }
void nes_perf_frame_audio_end(void) { s_frame_diag_current.audio_end_us = (uint64_t)nes_perf_now_us(); }
void nes_perf_frame_video_begin(void) { s_frame_diag_current.video_begin_us = (uint64_t)nes_perf_now_us(); }
void nes_perf_frame_video_end(void) { s_frame_diag_current.video_end_us = (uint64_t)nes_perf_now_us(); }
void nes_perf_frame_input_begin(void) { s_frame_diag_current.input_begin_us = (uint64_t)nes_perf_now_us(); }
void nes_perf_frame_input_end(void) { s_frame_diag_current.input_end_us = (uint64_t)nes_perf_now_us(); }
void nes_perf_frame_pace_begin(void) { s_frame_diag_current.pace_begin_us = (uint64_t)nes_perf_now_us(); }
void nes_perf_frame_deadline(int64_t deadline_us) { s_frame_diag_current.deadline_us = deadline_us > 0 ? (uint64_t)deadline_us : 0; }
void nes_perf_frame_sleep_begin(void) { s_frame_diag_current.sleep_begin_us = (uint64_t)nes_perf_now_us(); }
void nes_perf_frame_sleep_end(int sleep_result)
{
    s_frame_diag_current.sleep_return_us = (uint64_t)nes_perf_now_us();
    s_frame_diag_current.sleep_result = (uint32_t)sleep_result;
}
void nes_perf_frame_end(void)
{
    s_frame_diag_current.frame_end_us = (uint64_t)nes_perf_now_us();
    s_frame_diag_ring[s_frame_diag_ring_write] = s_frame_diag_current;
    s_frame_diag_previous_slot = s_frame_diag_ring_write;
    s_frame_diag_previous_valid = true;
    s_frame_diag_ring_write = (s_frame_diag_ring_write + 1u) % NES_FRAME_DIAG_CAPACITY;
    if (s_frame_diag_ring_count < NES_FRAME_DIAG_CAPACITY) ++s_frame_diag_ring_count;
    frame_diag_log_if_due();
}
#else
void nes_perf_frame_begin(void) {}
void nes_perf_frame_core_end(void) {}
void nes_perf_frame_audio_begin(void) {}
void nes_perf_frame_audio_end(void) {}
void nes_perf_frame_video_begin(void) {}
void nes_perf_frame_video_end(void) {}
void nes_perf_frame_input_begin(void) {}
void nes_perf_frame_input_end(void) {}
void nes_perf_frame_pace_begin(void) {}
void nes_perf_frame_deadline(int64_t deadline_us) { (void)deadline_us; }
void nes_perf_frame_sleep_begin(void) {}
void nes_perf_frame_sleep_end(int sleep_result) { (void)sleep_result; }
void nes_perf_frame_end(void) {}
#endif

static size_t perf_append_metric(char *line, size_t capacity, size_t offset,
                                 const char *name, nes_perf_metric_t metric)
{
    offset = perf_append_text(line, capacity, offset, name);
    offset = perf_append_u32(line, capacity, offset, perf_average(metric));
    offset = perf_append_text(line, capacity, offset, "/");
    return perf_append_u32(line, capacity, offset, s_perf_stats[metric].max_us);
}

void nes_perf_log_window(void)
{
    if (s_services == NULL || s_services->log == NULL) return;
    const int64_t now_us = nes_perf_now_us();
    if (s_perf_window_start_us == 0) {
        s_perf_window_start_us = now_us;
        return;
    }
    const int64_t window_us = now_us - s_perf_window_start_us;
    if (window_us < NES_PAPP_PERF_REPORT_US) return;

    const uint32_t emu_fps = (uint32_t)
        (((uint64_t)s_perf_emu_frames * 1000000u) / (uint64_t)window_us);
    const uint32_t display_fps = (uint32_t)
        (((uint64_t)s_perf_display_frames * 1000000u) / (uint64_t)window_us);
    char line[768] = "NES_PERF emu_fps=";
    size_t offset = perf_append_u32(line, sizeof(line), strlen(line), emu_fps);
    offset = perf_append_text(line, sizeof(line), offset, " display_fps=");
    offset = perf_append_u32(line, sizeof(line), offset, display_fps);
    offset = perf_append_text(line, sizeof(line), offset, " profiled_frames=");
    offset = perf_append_u32(line, sizeof(line), offset, s_perf_profiled_frames);
    offset = perf_append_text(line, sizeof(line), offset, " skipped_display_frames=");
    offset = perf_append_u32(line, sizeof(line), offset,
                             s_perf_skipped_display_frames);
    static const struct {
        const char *name;
        nes_perf_metric_t metric;
    } metric_fields[] = {
        {" cpu_us_avg/max=", NES_PERF_CPU},
        {" ppu_us_avg/max=", NES_PERF_PPU},
        {" core_us_avg/max=", NES_PERF_CORE_FRAME},
        {" rgb565_us_avg/max=", NES_PERF_RGB565},
        {" fused_render_us_avg/max=", NES_PERF_FUSED_RENDER},
        {" legacy_render_us_avg/max=", NES_PERF_LEGACY_RENDER},
        {" display_cb_us_avg/max=", NES_PERF_DISPLAY_CALLBACK},
        {" apu_us_avg/max=", NES_PERF_APU},
        {" audio_submit_us_avg/max=", NES_PERF_AUDIO_SUBMIT},
        {" input_us_avg/max=", NES_PERF_INPUT},
        {" pace_wait_us_avg/max=", NES_PERF_PACE_WAIT},
        {" frame_total_us_avg/max=", NES_PERF_FRAME_INTERVAL},
    };
    for (size_t i = 0; i < sizeof(metric_fields) / sizeof(metric_fields[0]); ++i) {
        offset = perf_append_metric(line, sizeof(line), offset,
                                    metric_fields[i].name,
                                    metric_fields[i].metric);
    }
    s_services->log(s_services->context, line);

    const uint32_t apu_rate = (uint32_t)
        ((s_perf_generated_samples * 1000000u) / (uint64_t)window_us);
    const uint32_t submitted_rate = (uint32_t)
        ((s_perf_submitted_samples * 1000000u) / (uint64_t)window_us);
    const bool underrun_suspected = submitted_rate < NES_SAMPLE_RATE * 95u / 100u;
    offset = 0;
    line[0] = '\0';
    offset = perf_append_text(line, sizeof(line), offset,
                              "AUDIO_RATE apu_source_samples_per_sec=");
    offset = perf_append_u32(line, sizeof(line), offset, apu_rate);
    offset = perf_append_text(line, sizeof(line), offset,
                              " submitted_samples_per_sec=");
    offset = perf_append_u32(line, sizeof(line), offset, submitted_rate);
    offset = perf_append_text(line, sizeof(line), offset,
                              " expected_samples_per_sec=");
    offset = perf_append_u32(line, sizeof(line), offset, NES_SAMPLE_RATE);
    offset = perf_append_text(line, sizeof(line), offset,
                              " underrun_suspected=");
    (void)perf_append_text(line, sizeof(line), offset,
                           underrun_suspected ? "yes" : "no");
    s_services->log(s_services->context, line);

    memset(s_perf_stats, 0, sizeof(s_perf_stats));
    s_perf_emu_frames = 0;
    s_perf_display_frames = 0;
    s_perf_skipped_display_frames = 0;
    s_perf_profiled_frames = 0;
    s_perf_generated_samples = 0;
    s_perf_submitted_samples = 0;
    s_perf_window_start_us = now_us;
}

static viddriver_t s_video_driver = {
    .name = "papp-rgb565",
    .init = video_init,
    .shutdown = video_shutdown,
    .set_mode = video_set_mode,
    .set_palette = video_set_palette,
    .clear = video_clear,
    .lock_write = video_lock,
    .free_write = NULL,
    .custom_blit = video_blit,
    .invalidate = true,
};

void osd_getvideoinfo(vidinfo_t *info)
{
    if (info != NULL) {
        info->default_width = NES_WIDTH;
        info->default_height = NES_HEIGHT;
        info->driver = &s_video_driver;
    }
}

void osd_getsoundinfo(sndinfo_t *info)
{
    if (info != NULL) {
        info->sample_rate = NES_SAMPLE_RATE;
        info->bps = 16;
    }
}

int osd_init(void)
{
    input_strobe();
    input_register(&s_pad0);
    input_register(&s_pad1);
    return 0;
}

void osd_shutdown(void)
{
    input_unregister(&s_pad1);
    input_unregister(&s_pad0);
}

char *osd_getromdata(void)
{
    return (char *)s_rom_blob;
}

void osd_setsound(void (*playfunc)(void *buffer, int size))
{
    s_apu_process = playfunc;
    if (!s_logged_apu_start && playfunc != NULL) {
        s_logged_apu_start = true;
        audio_mark("apu_start");
    }
}

static const char *region_name(ines_region_t region)
{
    switch (region) {
    case INES_REGION_NTSC: return "NTSC";
    case INES_REGION_PAL: return "PAL";
    case INES_REGION_MULTI: return "MULTI";
    case INES_REGION_DENDY: return "DENDY";
    default: return "UNKNOWN";
    }
}

static bool parse_launch_path(const char *launch_path, char *rom_path,
                              size_t rom_path_capacity,
                              ines_region_t *region_override)
{
    if (launch_path == NULL || rom_path == NULL || rom_path_capacity == 0 ||
        region_override == NULL) return false;
    *region_override = INES_REGION_UNKNOWN;
    const char *marker = strstr(launch_path, "?region=");
    const size_t path_length = marker != NULL
        ? (size_t)(marker - launch_path) : strlen(launch_path);
    if (path_length == 0 || path_length >= rom_path_capacity) return false;
    memcpy(rom_path, launch_path, path_length);
    rom_path[path_length] = '\0';
    if (marker == NULL) return true;

    const char *value = marker + sizeof("?region=") - 1u;
    if (strcmp(value, "auto") == 0) return true;
    if (strcmp(value, "ntsc") == 0) {
        *region_override = INES_REGION_NTSC;
        return true;
    }
    if (strcmp(value, "pal") == 0) {
        *region_override = INES_REGION_PAL;
        return true;
    }
    return false;
}

static int load_rom(const papp_services_v2_t *services, const char *path,
                    ines_region_t region_override)
{
    if (services->file_open_read == NULL || services->file_read == NULL ||
        services->file_seek == NULL || services->file_close == NULL ||
        services->file_size == NULL ||
        services->mem_alloc == NULL || services->mem_free == NULL) {
        return -1;
    }
    void *file = services->file_open_read(services->context, path);
    if (file == NULL) return -2;
    int result = -3;
    const int64_t length = services->file_size(services->context, file);
    if (length < 16 || length > NES_MAX_ROM_SIZE ||
        services->file_seek(services->context, file, 0, 0) != 0) goto done;
    s_rom_blob = services->mem_alloc(services->context, (size_t)length);
    if (s_rom_blob == NULL) { result = -4; goto done; }
    s_rom_size = (size_t)length;
    if (services->file_read(services->context, file, s_rom_blob, s_rom_size) != s_rom_size) {
        result = -5;
        goto done;
    }
    ines_rom_info_t info;
    result = ines_parse_supported(s_rom_blob, s_rom_size, &info);
    if (result == 0) {
        s_rom_header_region = info.region;
        const char *selection_source = "header";
        if (region_override == INES_REGION_NTSC ||
            region_override == INES_REGION_PAL) {
            s_rom_region = region_override;
            selection_source = "manual_override";
        } else if (info.region == INES_REGION_NTSC ||
                   info.region == INES_REGION_PAL) {
            s_rom_region = info.region;
        } else {
            /* Dendy and multi-region timing are not implemented by this
             * Nofrendo port; ambiguous metadata safely defaults to NTSC. */
            s_rom_region = INES_REGION_NTSC;
            selection_source = "auto_default_ntsc";
        }
        if (!nes_timing_init(s_rom_region, NES_SAMPLE_RATE, &s_timing)) {
            result = -6;
            goto done;
        }
        s_audio_remainder = 0;
        s_frame_period_remainder = 0;
        char line[192] = "NES_ROM mapper=";
        size_t offset = perf_append_u32(line, sizeof(line), strlen(line),
                                         info.mapper);
        offset = perf_append_text(line, sizeof(line), offset, " prg_banks=");
        offset = perf_append_u32(line, sizeof(line), offset, info.prg_banks);
        offset = perf_append_text(line, sizeof(line), offset, " chr_banks=");
        offset = perf_append_u32(line, sizeof(line), offset, info.chr_banks);
        offset = perf_append_text(line, sizeof(line), offset, " header_region=");
        offset = perf_append_text(line, sizeof(line), offset,
                                  region_name(s_rom_header_region));
        offset = perf_append_text(line, sizeof(line), offset, " selected_region=");
        offset = perf_append_text(line, sizeof(line), offset,
                                  region_name(s_rom_region));
        offset = perf_append_text(line, sizeof(line), offset, " source=");
        (void)perf_append_text(line, sizeof(line), offset, selection_source);
        app_log(line);
        result = 1;
    }
done:
    (void)services->file_close(services->context, file);
    return result;
}

static void service_frame_boundary(void)
{
#if NES_PAPP_ENABLE_MMC3_DIAGNOSTICS
    static uint32_t diag_frames;
    if (++diag_frames >= NES_MMC3_DIAG_REPORT_FRAMES) {
        mmc3_diag_report();
        diag_frames = 0;
    }
#endif
    uint32_t buttons = 0;
    uint32_t player2_buttons = 0;
    nes_perf_frame_input_begin();
    if (s_services->input_read != NULL ||
        (PAPP_SERVICES_HAS_FIELD(s_services, input_read_player) &&
         s_services->input_read_player != NULL)) {
        const int64_t input_start_us = nes_perf_now_us();
        read_gamepad_player(0u, &buttons);
        read_gamepad_player(1u, &player2_buttons);
        nes_perf_record(NES_PERF_INPUT,
                        (uint32_t)(nes_perf_now_us() - input_start_us));
    }
    if ((buttons & PAPP_BUTTON_EXIT) != 0 &&
        (s_previous_buttons & PAPP_BUTTON_EXIT) == 0) {
        app_log("NES_GAME_MENU_OPEN guide_or_menu_edge=1");
        const bool has_save = save_state_exists();
        const char *const menu_items[] = {
            "RESUME", "SAVE STATE", has_save ? "LOAD STATE" : "NO STATE",
            "RESTART GAME", "EXIT GAME"
        };
        int selection = -1;
        if (PAPP_SERVICES_HAS_FIELD(s_services, game_menu_run) &&
            s_services->game_menu_run != NULL) {
            selection = s_services->game_menu_run(
                s_services->context, "NES GAME MENU", menu_items,
                sizeof(menu_items) / sizeof(menu_items[0]), 0, has_save,
                nes_game_menu_action, NULL);
        } else if (PAPP_SERVICES_HAS_FIELD(s_services, game_menu_select) &&
            s_services->game_menu_select != NULL) {
            selection = s_services->game_menu_select(
                s_services->context, "NES GAME MENU", menu_items,
                sizeof(menu_items) / sizeof(menu_items[0]), 0);
        } else {
            selection = 4;
        }
        s_previous_buttons = 0;
        if (selection == 1 &&
            !(PAPP_SERVICES_HAS_FIELD(s_services, game_menu_run) &&
              s_services->game_menu_run != NULL)) {
            const int save_result = nes_save_state();
            app_log(save_result == 0 ? "NES_SAVE_STATE_OK" :
                                      "NES_SAVE_STATE_FAILED");
        } else if (selection == 2 &&
                   !(PAPP_SERVICES_HAS_FIELD(s_services, game_menu_run) &&
                     s_services->game_menu_run != NULL)) {
            const int load_result = has_save ? nes_load_state() : -1;
            app_log(load_result == 0 ? "NES_LOAD_STATE_OK" :
                                      "NES_LOAD_STATE_FAILED");
        } else if (selection == 4) {
            nes_perf_frame_input_end();
            s_exit_requested = 1;
            nes_poweroff();
            if (s_services->request_exit != NULL)
                s_services->request_exit(s_services->context);
            return;
        }
    }

    if ((buttons & PAPP_BUTTON_SHARE) != 0 &&
        (s_previous_buttons & PAPP_BUTTON_SHARE) == 0) {
        app_log("NES_SOFT_RESET button=share");
        nes_reset(SOFT_RESET);
    }

    apply_nes_pad_input(&s_pad0, &s_previous_buttons, buttons);
    apply_nes_pad_input(&s_pad1, &s_previous_buttons_p2, player2_buttons);

    nes_perf_frame_input_end();
    nes_perf_frame_pace_begin();
    const int64_t frame_period_us = (int64_t)
        nes_timing_next_frame_period_us(&s_timing,
                                       &s_frame_period_remainder);
    const int64_t next_deadline_us = s_next_frame_us + frame_period_us;
    const int64_t wait_start_us = nes_perf_now_us();
    nes_perf_frame_deadline(next_deadline_us);
    nes_perf_frame_sleep_begin();
    if (next_deadline_us <= wait_start_us) {
        /* Late: run the next frame at once. Keep a bounded debt so short
           overruns are made up; drop it after a long stall. */
        s_next_frame_us = wait_start_us - next_deadline_us <=
                NES_PACE_MAX_DEBT_FRAMES * frame_period_us
            ? next_deadline_us : wait_start_us;
        nes_perf_frame_sleep_end(0);
    } else {
        s_next_frame_us = next_deadline_us;
        if (s_services->sleep_until_us != NULL) {
            const int sleep_result = s_services->sleep_until_us(
                s_services->context, next_deadline_us);
            nes_perf_frame_sleep_end(sleep_result);
        }
    }
    nes_perf_record(NES_PERF_PACE_WAIT,
                    (uint32_t)(nes_perf_now_us() - wait_start_us));
    nes_perf_log_window();
    nofrendo_ticks++;
}

/* Stretch n source samples to m output samples, keeping both ends. */
static void audio_stretch(const int16_t *src, uint32_t n, int16_t *dst,
                          uint32_t m)
{
    if (m == 0) return;
    if (n < 2u || m < 2u) {
        for (uint32_t i = 0; i < m; ++i) dst[i] = n != 0 ? src[0] : 0;
        return;
    }
    const uint32_t step = (uint32_t)(((uint64_t)(n - 1u) << 16) / (m - 1u));
    uint32_t position = 0;
    for (uint32_t i = 0; i < m; ++i, position += step) {
        uint32_t index = position >> 16;
        if (index >= n - 1u) {
            dst[i] = src[n - 1u];
            continue;
        }
        const int32_t a = src[index];
        const int32_t b = src[index + 1u];
        /* |b - a| <= 65535 and the 15-bit fraction keep this in int32. */
        dst[i] = (int16_t)(a + (((b - a) * (int32_t)((position & 0xffffu) >> 1)) >> 15));
    }
}

/* Start audio tracking now: queue a short silent lead so frame-to-frame
   jitter never empties the codec buffer. */
static void audio_tracking_start(int64_t now_us)
{
    memset(s_pcm_out, 0, NES_AUDIO_PREFILL_BLOCK * sizeof(s_pcm_out[0]));
    for (uint32_t i = 0; i < NES_AUDIO_PREFILL_BLOCKS; ++i)
        (void)s_services->audio_submit(s_services->context, s_pcm_out,
                                       NES_AUDIO_PREFILL_BLOCK,
                                       NES_SAMPLE_RATE);
    s_audio_anchor_us = now_us;
    s_audio_out_total = 0;
}

/* Output samples for this frame's block of source_count samples. */
static uint32_t audio_output_count(uint32_t source_count, int64_t now_us)
{
    const int64_t elapsed_us = now_us - s_audio_anchor_us;
    const int64_t due = elapsed_us > 0
        ? elapsed_us * (int64_t)NES_SAMPLE_RATE / 1000000 : 0;
    const int64_t error = due - (int64_t)s_audio_out_total;
    if (error > NES_AUDIO_RESYNC_SAMPLES || error < -NES_AUDIO_RESYNC_SAMPLES) {
        s_audio_anchor_us = 0;
        return source_count;
    }
    /* Close 1/16 of the error per frame, at most ~2% of the block: a pitch
       change far below hearing, while a steady 0.4% deficit settles at an
       error of a few tens of samples. */
    const int32_t limit = (int32_t)(source_count / 50u) + 1;
    int32_t adjust = (int32_t)(error / 16);
    if (adjust > limit) adjust = limit;
    if (adjust < -limit) adjust = -limit;
    int32_t count = (int32_t)source_count + adjust;
    if (count < 1) count = 1;
    if (count > (int32_t)NES_AUDIO_OUT_MAX) count = (int32_t)NES_AUDIO_OUT_MAX;
    return (uint32_t)count;
}

void osd_process_audio(void)
{
    nes_perf_frame_audio_begin();
    const int64_t boundary_start_us = nes_perf_now_us();
    uint32_t elapsed_frame_us = 0;
    bool frame_gap = s_last_frame_boundary_us == 0;
    if (s_last_frame_boundary_us != 0) {
        if (boundary_start_us > s_last_frame_boundary_us) {
            const int64_t elapsed = boundary_start_us - s_last_frame_boundary_us;
            elapsed_frame_us = elapsed > 100000 ? 100000u : (uint32_t)elapsed;
            frame_gap = elapsed > NES_AUDIO_GAP_US;
        }
        nes_perf_record(NES_PERF_FRAME_INTERVAL, elapsed_frame_us);
    }
    s_last_frame_boundary_us = boundary_start_us;

    if (s_apu_process != NULL && s_services->audio_submit != NULL) {
        const uint32_t count = nes_timing_next_audio_sample_count(
            &s_timing, &s_audio_remainder);
        const int64_t apu_start_us = nes_perf_now_us();
        s_apu_process(s_pcm, (int)count);
#if NES_PAPP_ENABLE_MMC3_DIAGNOSTICS
        for (uint32_t i = 0; i < count; ++i) {
            const int32_t sample = s_pcm[i];
            const uint32_t magnitude = (uint32_t)(sample < 0 ? -sample : sample);
            if (magnitude > s_diag_pcm_peak) s_diag_pcm_peak = magnitude;
            if (magnitude != 0) ++s_diag_pcm_nonzero;
            s_diag_pcm_abs_sum += magnitude;
        }
        s_diag_pcm_samples += count;
#endif
        nes_perf_record(NES_PERF_APU,
                        (uint32_t)(nes_perf_now_us() - apu_start_us));
        if (!s_logged_first_pcm) {
            s_logged_first_pcm = true;
            audio_mark("first_pcm_generated");
        }
        const int64_t submit_start_us = nes_perf_now_us();
        if (!s_logged_first_submit) {
            s_logged_first_submit = true;
            audio_mark("first_audio_submit");
        }
        if (frame_gap || s_audio_anchor_us == 0)
            audio_tracking_start(submit_start_us);
        const uint32_t out_count = audio_output_count(count, submit_start_us);
        const int16_t *out = s_pcm;
        if (out_count != count) {
            audio_stretch(s_pcm, count, s_pcm_out, out_count);
            out = s_pcm_out;
        }
        const int submit_result = s_services->audio_submit(
            s_services->context, out, out_count, NES_SAMPLE_RATE);
        s_audio_out_total += out_count;
        nes_perf_record(NES_PERF_AUDIO_SUBMIT,
                        (uint32_t)(nes_perf_now_us() - submit_start_us));
        nes_perf_add_audio_samples(count, submit_result == 0 ? out_count : 0);
    }
    nes_perf_frame_audio_end();
}

void osd_getinput(void)
{
    service_frame_boundary();
}

int log_init(void) { return 0; }
void log_shutdown(void) {}
int log_print(const char *message) { app_log(message); return 0; }
int log_printf(const char *format, ...)
{
    if (format == NULL) return -1;
    uint32_t *counter = NULL;
    if (strncmp(format, "VRAM write to $", 15) == 0) {
        counter = &s_vram_write_warnings;
    } else if (strncmp(format, "VRAM read at $", 14) == 0) {
        counter = &s_vram_read_warnings;
    }
    if (counter == NULL) {
        app_log(format);
        return 0;
    }
    if (*counter >= 8u) return 0;
    va_list args;
    va_start(args, format);
    const unsigned address = va_arg(args, unsigned int);
    const int scanline = va_arg(args, int);
    va_end(args);
    char line[96] = "VRAM ";
    size_t offset = perf_append_text(line, sizeof(line), strlen(line),
                                     counter == &s_vram_write_warnings
                                     ? "write addr=0x" : "read addr=0x");
    static const char hex[] = "0123456789ABCDEF";
    for (unsigned shift = 12u; ; shift -= 4u) {
        if (offset + 1u >= sizeof(line)) break;
        line[offset++] = hex[(address >> shift) & 0x0fu];
        line[offset] = '\0';
        if (shift == 0u) break;
    }
    offset = perf_append_text(line, sizeof(line), offset, " scanline=");
    (void)perf_append_u32(line, sizeof(line), offset, (uint32_t)scanline);
    app_log(line);
    ++*counter;
    if (*counter == 8u) app_log("NES_VRAM_WARNINGS further messages suppressed");
    return 0;
}
void log_chain_logfunc(int (*func)(const char *string)) { (void)func; }
void log_assert(int expr, int line, const char *file, char *message)
{
    if (!expr) {
        (void)line; (void)file;
        app_log(message != NULL ? message : "Nofrendo assertion failed");
        s_exit_requested = 1;
        nes_poweroff();
    }
}

/* Dynamic Nofrendo allocations are routed through the Game OS PSRAM service. */
void *papp_nof_malloc(size_t size)
{
    return (s_services != NULL && s_services->mem_alloc != NULL)
        ? s_services->mem_alloc(s_services->context, size) : NULL;
}
void papp_nof_free(void *ptr)
{
    if (ptr != NULL && s_services != NULL && s_services->mem_free != NULL) {
        s_services->mem_free(s_services->context, ptr);
    }
}

int papp_nof_rand(void)
{
    static uint32_t state = 0x6d2b79f5u;
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return (int)(state & 0x7fffffffu);
}

__attribute__((section(".text.entry")))
int app_entry(const papp_services_v2_t *services)
{
    if (services == NULL || services->abi_version != PAPP_SERVICES_ABI ||
        services->struct_size < PAPP_SERVICES_V2_BASE_SIZE || services->time_us == NULL ||
        services->sleep_until_us == NULL || services->display_frame_rgb565 == NULL ||
        services->audio_submit == NULL || services->input_read == NULL) {
        return -1;
    }
    s_services = services;
    const SNSS_FILE_OPS snss_ops = {
        .open = snss_open_file,
        .read = snss_read_file,
        .write = snss_write_file,
        .seek = snss_seek_file,
        .tell = snss_tell_file,
        .close = snss_close_file,
    };
    SNSS_SetFileOps(&snss_ops);
    s_exit_requested = 0;
    s_previous_buttons = 0;
    s_previous_buttons_p2 = 0;
    s_audio_remainder = 0;
    s_audio_anchor_us = 0;
    s_audio_out_total = 0;
    s_perf_window_start_us = 0;
    s_last_frame_boundary_us = 0;
    memset(s_perf_stats, 0, sizeof(s_perf_stats));
    s_perf_emu_frames = 0;
    s_perf_display_frames = 0;
    s_perf_skipped_display_frames = 0;
    s_perf_profiled_frames = 0;
    s_perf_generated_samples = 0;
    s_perf_submitted_samples = 0;
#if NES_PAPP_ENABLE_FRAME_DIAGNOSTICS
    memset(s_frame_diag_ring, 0, sizeof(s_frame_diag_ring));
    memset(&s_frame_diag_current, 0, sizeof(s_frame_diag_current));
    s_frame_diag_next_id = 0;
    s_frame_diag_ring_count = 0;
    s_frame_diag_ring_write = 0;
    s_frame_diag_previous_slot = 0;
    s_frame_diag_report_us = 0;
    s_frame_diag_previous_valid = false;
    s_frame_diag_log_cost_us = 0;
    s_frame_diag_clock_cost_ns = 0;
#endif
    s_apu_process = NULL;
    s_logged_apu_start = false;
    s_logged_first_pcm = false;
    s_logged_first_submit = false;
    s_rom_region = INES_REGION_UNKNOWN;
    s_rom_header_region = INES_REGION_UNKNOWN;
    s_region_override = INES_REGION_UNKNOWN;
    s_vram_write_warnings = 0;
    s_vram_read_warnings = 0;
    s_frame_period_remainder = 0;
    memset(&s_timing, 0, sizeof(s_timing));
    s_logged_fused_renderer = false;
    s_logged_fused_input_layout = false;
    s_rom_blob = NULL;
    s_rom_size = 0;
    s_fused_renderer_available = false;
    s_app_entry_us = services->time_us(services->context);
#if NES_PAPP_ENABLE_FRAME_DIAGNOSTICS
    frame_diag_measure_clock_cost();
#endif
    audio_mark("papp_entry");

    const char *launch_path = services->rom_path;
    char mode[96] = "NES_PROFILE sample_every=4 frameskip_divisor=";
    size_t mode_offset = perf_append_u32(mode, sizeof(mode), strlen(mode),
                                         (unsigned)NOFRENDO_PAPP_FRAMESKIP_DIVISOR);
    if (launch_path == NULL || launch_path[0] == '\0') return -2;
    if (services->file_open_read == NULL) return -2;
    if (!parse_launch_path(launch_path, s_rom_path, sizeof(s_rom_path),
                           &s_region_override)) {
        app_log("NES invalid region selector in launch path");
        return -2;
    }
    int loaded = load_rom(services, s_rom_path, s_region_override);
    if (loaded != 1) {
        app_log("NES ROM load/format validation failed");
        goto cleanup_rom;
    }

    const size_t fused_field_end =
        offsetof(papp_services_v2_t, display_frame_indexed_rgb565) +
        sizeof(services->display_frame_indexed_rgb565);
    s_fused_renderer_available = services->struct_size >= fused_field_end &&
        services->display_frame_indexed_rgb565 != NULL;
    if (!s_fused_renderer_available) {
        app_log("NES sharp renderer unavailable; refusing bilinear legacy fallback");
        loaded = -9;
        goto cleanup_rom;
    }
    app_log("NES_RENDER_MODE mode=FUSED destination_rows PPA=disabled sharp=1");

    nes_set_pal_mode(s_rom_region == INES_REGION_PAL);
    mode_offset = perf_append_text(mode, sizeof(mode), mode_offset, " region=");
    mode_offset = perf_append_text(mode, sizeof(mode), mode_offset,
                                  region_name(s_rom_region));
    mode_offset = perf_append_text(mode, sizeof(mode), mode_offset, " rate=");
    (void)perf_append_u32(mode, sizeof(mode), mode_offset,
                          (unsigned)nes_get_refresh_rate());
    app_log(mode);
    app_log("NES_AUDIO_PROFILE mode=native_frame_pcm_i2s_dma_underrun_zero_fill");

    if (gui_init() != 0 || vid_init(NES_WIDTH, NES_HEIGHT, &s_video_driver) != 0 ||
        vid_setmode(NES_WIDTH, NES_HEIGHT) != 0 || osd_init() != 0) {
        app_log("NES video/input initialization failed");
        loaded = -6;
        goto cleanup_video;
    }
    nes_t *machine = nes_create();
    if (machine == NULL) {
        app_log("Nofrendo NES machine allocation failed");
        loaded = -7;
        goto cleanup_video;
    }
    if (nes_insertcart(s_rom_path, machine) != 0) {
        app_log("Nofrendo rejected unsupported NES ROM format or mapper");
        nes_destroy(&machine);
        loaded = -8;
        goto cleanup_video;
    }
    s_next_frame_us = services->time_us(services->context);
    nes_emulate();
    nes_destroy(&machine);
    loaded = s_exit_requested ? 0 : 0;

cleanup_video:
    osd_shutdown();
    vid_shutdown();
    gui_shutdown();
cleanup_rom:
    if (s_rom_blob != NULL && services->mem_free != NULL) {
        services->mem_free(services->context, s_rom_blob);
    }
    s_rom_blob = NULL;
    s_rom_size = 0;
    s_services = NULL;
    return loaded;
}
