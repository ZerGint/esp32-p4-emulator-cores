#include "gpsp_profile.h"

#include <string.h>
#include <inttypes.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#if CONFIG_GPSP_RV32_SMC_STAGE_PROFILE
#define GPSP_RV32_SMC_STAGE_PROFILE 1
#endif
#include "gpsp_stall_trace.h"
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
#include "gpsp_board.h"
#endif
#if CONFIG_GPSP_PROFILE
#include "gpsp_frame_stats.h"
#include "gpsp_jit_diag.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"

#define PROFILE_WINDOW_FRAMES 120u
#define PROFILE_WINDOW_US 2000000LL
#define PROFILE_TAG "gpsp_profile"

static uint32_t s_total_frames;

#if CONFIG_GPSP_PROFILE
typedef struct {
    uint32_t values[PROFILE_WINDOW_FRAMES];
    uint32_t count;
    uint64_t total;
    uint32_t min;
    uint32_t max;
} profile_metric_t;

static profile_metric_t s_run, s_wait, s_wall, s_audio_cb, s_video_cb;
static profile_metric_t s_copy, s_vsync;
static profile_metric_t s_video_enqueue, s_video_queue_depth, s_video_worker;
static profile_metric_t s_ppa_submit, s_ppa_wait, s_lcd_submit;
static uint32_t s_frame_count, s_display_count, s_replaced_frames;
static uint32_t s_core_frames_window;
static uint32_t s_skipped_video, s_late_frames;
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
static uint32_t s_video_callbacks, s_video_accepted, s_video_rejected;
static uint32_t s_video_queued, s_worker_started, s_worker_ok, s_worker_err;
static uint32_t s_worker_inflight, s_queue_max;
static uint32_t s_video_pending_window_start;
static profile_metric_t s_worker_wait;
#endif
static uint64_t s_audio_generated, s_audio_submitted;
static int64_t s_window_start_us;
static int64_t s_previous_frame_us;
static uint32_t s_jit_blocks, s_jit_cycles, s_video_cycles;
static uint32_t s_rom_loads, s_rom_reloads, s_rom_remaps, s_rom_cycles;
#if defined(GPSP_JIT_DIAGNOSTICS)
static struct gpsp_rv32_jit_diag_stats s_jit_diag_previous;
#endif
#if CONFIG_GPSP_RV32_CPU_PHASE_PROFILE
static struct gpsp_rv32_cpu_phase_stats s_cpu_phase_previous;
#endif
static portMUX_TYPE s_profile_mux = portMUX_INITIALIZER_UNLOCKED;

static void core_stats_snapshot(uint32_t *jit_blocks, uint32_t *jit_cycles,
                                uint32_t *video_cycles, uint32_t *rom_loads,
                                uint32_t *rom_reloads, uint32_t *rom_remaps,
                                uint32_t *rom_cycles)
{
    gpsp_jit_translation_stats(jit_blocks, jit_cycles);
    *video_cycles = gpsp_video_render_cycles();
    gpsp_rom_page_stats(rom_loads, rom_reloads, rom_remaps, rom_cycles);
}

static void metric_add(profile_metric_t *m, uint32_t value)
{
    m->values[(m->count) % PROFILE_WINDOW_FRAMES] = value;
    ++m->count;
    m->total += value;
    if (m->count == 1 || value < m->min) m->min = value;
    if (value > m->max) m->max = value;
}

static uint32_t metric_percentile95(const profile_metric_t *m)
{
    uint32_t sorted[PROFILE_WINDOW_FRAMES];
    uint32_t count = m->count < PROFILE_WINDOW_FRAMES ?
            m->count : PROFILE_WINDOW_FRAMES;
    if (count == 0) return 0;
    memcpy(sorted, m->values, count * sizeof(sorted[0]));
    for (uint32_t i = 1; i < count; ++i) {
        uint32_t value = sorted[i], j = i;
        while (j && sorted[j - 1] > value) {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = value;
    }
    uint32_t index = (count * 95u + 99u) / 100u;
    return sorted[index ? index - 1u : 0u];
}

static const char *smc_reason_name(uint32_t reason)
{
    switch (reason) {
    case 1: return "wait_flush";
    case 2: return "dirty_overflow";
    case 3: return "units_full";
    case 4: return "unit_limit";
    case 5: return "patch_sync";
    case 6: return "unlink";
    default: return "other";
    }
}

static const char *smc_source_name(uint32_t source)
{
    switch (source) {
    case 0: return "cpu";
    case 1: return "dma";
    case 2: return "thumb_slow";
    default: return "other";
    }
}

typedef struct {
    profile_metric_t audio_cb, video_cb, copy, enqueue, queue_depth, worker;
    profile_metric_t ppa_submit, ppa_wait, lcd_submit, vsync;
    profile_metric_t run, wall;
    uint32_t display_count, replaced_frames, core_frames;
    uint32_t skipped_video, late_frames;
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
    uint32_t video_callbacks, video_accepted, video_rejected, video_queued;
    uint32_t worker_started, worker_ok, worker_err, worker_inflight;
    uint32_t video_pending_start, video_pending_end;
    uint32_t queue_max;
    profile_metric_t worker_wait;
#endif
    uint64_t audio_generated, audio_submitted;
    int64_t window_start_us;
} profile_window_snapshot_t;

static void report_window(int64_t now_us)
{
    profile_window_snapshot_t snapshot;
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
    const uint32_t video_pending = gpsp_board_video_pending();
#endif
    portENTER_CRITICAL(&s_profile_mux);
    snapshot.audio_cb = s_audio_cb;
    snapshot.video_cb = s_video_cb;
    snapshot.copy = s_copy;
    snapshot.enqueue = s_video_enqueue;
    snapshot.queue_depth = s_video_queue_depth;
    snapshot.worker = s_video_worker;
    snapshot.ppa_submit = s_ppa_submit;
    snapshot.ppa_wait = s_ppa_wait;
    snapshot.lcd_submit = s_lcd_submit;
    snapshot.vsync = s_vsync;
    snapshot.display_count = s_display_count;
    snapshot.replaced_frames = s_replaced_frames;
    snapshot.core_frames = s_core_frames_window;
    snapshot.audio_generated = s_audio_generated;
    snapshot.audio_submitted = s_audio_submitted;
    snapshot.run = s_run;
    snapshot.wall = s_wall;
    snapshot.skipped_video = s_skipped_video;
    snapshot.late_frames = s_late_frames;
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
    snapshot.video_callbacks = s_video_callbacks;
    snapshot.video_accepted = s_video_accepted;
    snapshot.video_rejected = s_video_rejected;
    snapshot.video_queued = s_video_queued;
    snapshot.worker_started = s_worker_started;
    snapshot.worker_ok = s_worker_ok;
    snapshot.worker_err = s_worker_err;
    snapshot.worker_inflight = s_worker_inflight;
    snapshot.video_pending_start = s_video_pending_window_start;
    snapshot.video_pending_end = video_pending;
    s_video_pending_window_start = video_pending;
    snapshot.queue_max = s_queue_max;
    snapshot.worker_wait = s_worker_wait;
#endif
    snapshot.window_start_us = s_window_start_us;
    memset(&s_audio_cb, 0, sizeof(s_audio_cb));
    memset(&s_video_cb, 0, sizeof(s_video_cb));
    memset(&s_copy, 0, sizeof(s_copy));
    memset(&s_video_enqueue, 0, sizeof(s_video_enqueue));
    memset(&s_video_queue_depth, 0, sizeof(s_video_queue_depth));
    memset(&s_video_worker, 0, sizeof(s_video_worker));
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
    memset(&s_worker_wait, 0, sizeof(s_worker_wait));
#endif
    memset(&s_ppa_submit, 0, sizeof(s_ppa_submit));
    memset(&s_ppa_wait, 0, sizeof(s_ppa_wait));
    memset(&s_lcd_submit, 0, sizeof(s_lcd_submit));
    memset(&s_vsync, 0, sizeof(s_vsync));
    memset(&s_run, 0, sizeof(s_run));
    memset(&s_wait, 0, sizeof(s_wait));
    memset(&s_wall, 0, sizeof(s_wall));
    s_display_count = s_replaced_frames = 0;
    s_core_frames_window = 0;
    s_frame_count = 0;
    s_skipped_video = s_late_frames = 0;
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
    s_video_callbacks = s_video_accepted = s_video_rejected = 0;
    s_video_queued = s_worker_started = s_worker_ok = s_worker_err = 0;
    s_queue_max = 0;
#endif
    s_audio_generated = s_audio_submitted = 0;
    s_window_start_us = now_us;
    s_previous_frame_us = now_us;
    portEXIT_CRITICAL(&s_profile_mux);

    uint64_t elapsed = (uint64_t)(now_us - snapshot.window_start_us);
    if (!elapsed) elapsed = 1;
    const uint64_t emu_fps_x100 =
            (uint64_t)snapshot.core_frames * 100000000u / elapsed;
    const uint64_t display_fps_x100 =
            (uint64_t)snapshot.display_count * 100000000u / elapsed;
    const uint64_t audio_generated_sps =
            snapshot.audio_generated * 1000000u / elapsed;
    const uint64_t audio_submitted_sps =
            snapshot.audio_submitted * 1000000u / elapsed;
    const uint32_t frame_avg = snapshot.wall.count ?
            (uint32_t)(snapshot.wall.total / snapshot.wall.count) : 0;
    const uint32_t work_avg = snapshot.run.count ?
            (uint32_t)(snapshot.run.total / snapshot.run.count) : 0;
    const uint32_t frame_p95 = metric_percentile95(&snapshot.wall);
    const uint32_t work_p95 = metric_percentile95(&snapshot.run);
    uint32_t jit_blocks, jit_cycles, video_cycles;
    uint32_t rom_loads, rom_reloads, rom_remaps, rom_cycles;
    core_stats_snapshot(&jit_blocks, &jit_cycles, &video_cycles,
            &rom_loads, &rom_reloads, &rom_remaps, &rom_cycles);
    const uint32_t divisor = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ ?
            CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ : 1;
    const uint32_t jit_us_avg = snapshot.core_frames ?
            (jit_cycles - s_jit_cycles) / divisor / snapshot.core_frames : 0;
    const uint32_t render_us_avg = snapshot.core_frames ?
            (video_cycles - s_video_cycles) / divisor / snapshot.core_frames : 0;
    const uint32_t rom_us_avg = snapshot.core_frames ?
            (rom_cycles - s_rom_cycles) / divisor / snapshot.core_frames : 0;
    const uint32_t jit_blocks_delta = jit_blocks - s_jit_blocks;
    const uint32_t rom_loads_delta = rom_loads - s_rom_loads;
    const uint32_t rom_reloads_delta = rom_reloads - s_rom_reloads;
    const uint32_t rom_remaps_delta = rom_remaps - s_rom_remaps;
    ESP_LOGI(PROFILE_TAG,
             "GBA_PERF emu_fps=%llu.%02llu display_fps=%llu.%02llu frame_us_avg/p95/max=%u/%u/%u work_us_avg/p95/max=%u/%u/%u ppu_us_avg=%u jit_blocks=%u jit_us_avg=%u rom_load/reload/remap=%u/%u/%u rom_cache_us_avg=%u skips=%u late=%u audio_gen/submit_sps=%llu/%llu",
             (unsigned long long)(emu_fps_x100 / 100u),
             (unsigned long long)(emu_fps_x100 % 100u),
             (unsigned long long)(display_fps_x100 / 100u),
             (unsigned long long)(display_fps_x100 % 100u),
             (unsigned)frame_avg, (unsigned)frame_p95,
             (unsigned)snapshot.wall.max,
             (unsigned)work_avg, (unsigned)work_p95,
             (unsigned)snapshot.run.max, (unsigned)render_us_avg,
             (unsigned)jit_blocks_delta, (unsigned)jit_us_avg,
             (unsigned)rom_loads_delta, (unsigned)rom_reloads_delta,
             (unsigned)rom_remaps_delta, (unsigned)rom_us_avg,
             (unsigned)snapshot.skipped_video,
             (unsigned)snapshot.late_frames,
             (unsigned long long)audio_generated_sps,
             (unsigned long long)audio_submitted_sps);
#if CONFIG_GPSP_RV32_CPU_PHASE_PROFILE
    struct gpsp_rv32_cpu_phase_stats phase;
    gpsp_rv32_block_get_cpu_phase_stats(&phase);
#define CPU_PHASE_DELTA(field) (phase.field - s_cpu_phase_previous.field)
    const uint64_t phase_total = CPU_PHASE_DELTA(execute_cycles);
    const uint64_t phase_translated = CPU_PHASE_DELTA(translated_call_cycles);
    const uint64_t phase_lookup = CPU_PHASE_DELTA(lookup_cycles);
    const uint64_t phase_scheduler = CPU_PHASE_DELTA(scheduler_cycles);
    const uint64_t phase_smc = CPU_PHASE_DELTA(smc_cycles);
    const uint64_t phase_interpreter = CPU_PHASE_DELTA(interpreter_cycles);
    const uint64_t phase_accounted = phase_translated + phase_lookup +
            phase_scheduler + phase_smc + phase_interpreter;
    const uint64_t phase_other = phase_total > phase_accounted ?
            phase_total - phase_accounted : 0;
    const uint64_t phase_frames = snapshot.core_frames ?
            snapshot.core_frames : 1;
    const uint64_t phase_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ ?
            CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ : 1;
    ESP_LOGI(PROFILE_TAG,
             "GBA_CPU_PHASE start_us=%lld window_us=%llu frames=%u execute_us_avg=%llu translated_call_us_avg=%llu lookup_us_avg=%llu scheduler_us_avg=%llu smc_us_avg=%llu interpreter_us_avg=%llu other_us_avg=%llu translated_calls=%llu lookup_calls=%llu scheduler_calls=%llu budget_updates=%llu interpreter_calls=%llu smc_calls=%llu translated_pct=%u lookup_pct=%u scheduler_pct=%u smc_pct=%u interpreter_pct=%u other_pct=%u",
             (long long)snapshot.window_start_us,
             (unsigned long long)elapsed, (unsigned)snapshot.core_frames,
             (unsigned long long)(phase_total / phase_mhz / phase_frames),
             (unsigned long long)(phase_translated / phase_mhz / phase_frames),
             (unsigned long long)(phase_lookup / phase_mhz / phase_frames),
             (unsigned long long)(phase_scheduler / phase_mhz / phase_frames),
             (unsigned long long)(phase_smc / phase_mhz / phase_frames),
             (unsigned long long)(phase_interpreter / phase_mhz / phase_frames),
             (unsigned long long)(phase_other / phase_mhz / phase_frames),
             (unsigned long long)CPU_PHASE_DELTA(translated_calls),
             (unsigned long long)CPU_PHASE_DELTA(lookup_calls),
             (unsigned long long)CPU_PHASE_DELTA(scheduler_calls),
             (unsigned long long)CPU_PHASE_DELTA(budget_updates),
             (unsigned long long)CPU_PHASE_DELTA(interpreter_calls),
             (unsigned long long)CPU_PHASE_DELTA(smc_calls),
             phase_total ? (unsigned)(phase_translated * 100u / phase_total) : 0,
             phase_total ? (unsigned)(phase_lookup * 100u / phase_total) : 0,
             phase_total ? (unsigned)(phase_scheduler * 100u / phase_total) : 0,
             phase_total ? (unsigned)(phase_smc * 100u / phase_total) : 0,
             phase_total ? (unsigned)(phase_interpreter * 100u / phase_total) : 0,
             phase_total ? (unsigned)(phase_other * 100u / phase_total) : 0);
    s_cpu_phase_previous = phase;
#undef CPU_PHASE_DELTA
#endif
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
    ESP_LOGI(PROFILE_TAG,
             "GBA_VIDEO_DIAG start_us=%lld window_us=%llu core=%u skip=%u callback=%u accepted=%u rejected=%u queued=%u replaced=%u worker_started=%u worker_ok=%u worker_err=%u inflight=%u pending_in/out=%u/%u queue_max=%u queue_depth_avg/max=%u/%u admit_us_avg/max=%u/%u worker_wait_us_avg/max=%u/%u worker_us_avg/max=%u/%u",
             (long long)snapshot.window_start_us,
             (unsigned long long)elapsed, (unsigned)snapshot.core_frames,
             (unsigned)snapshot.skipped_video,
             (unsigned)snapshot.video_callbacks,
             (unsigned)snapshot.video_accepted,
             (unsigned)snapshot.video_rejected,
             (unsigned)snapshot.video_queued,
             (unsigned)snapshot.replaced_frames,
             (unsigned)snapshot.worker_started, (unsigned)snapshot.worker_ok,
             (unsigned)snapshot.worker_err,
             (unsigned)snapshot.worker_inflight,
             (unsigned)snapshot.video_pending_start,
             (unsigned)snapshot.video_pending_end,
             (unsigned)snapshot.queue_max,
             snapshot.queue_depth.count ?
                 (unsigned)(snapshot.queue_depth.total / snapshot.queue_depth.count) : 0,
             (unsigned)snapshot.queue_depth.max,
             snapshot.enqueue.count ?
                 (unsigned)(snapshot.enqueue.total / snapshot.enqueue.count) : 0,
             (unsigned)snapshot.enqueue.max,
             snapshot.worker_wait.count ?
                 (unsigned)(snapshot.worker_wait.total / snapshot.worker_wait.count) : 0,
             (unsigned)snapshot.worker_wait.max,
             snapshot.worker.count ?
                 (unsigned)(snapshot.worker.total / snapshot.worker.count) : 0,
             (unsigned)snapshot.worker.max);
#endif
#if defined(GPSP_JIT_DIAGNOSTICS)
    struct gpsp_rv32_jit_diag_stats diag;
    gpsp_rv32_block_get_jit_diag_stats(&diag);
#define JIT_DELTA(field) (diag.field - s_jit_diag_previous.field)
    const uint32_t lookups = JIT_DELTA(lookup_hits) +
            JIT_DELTA(lookup_misses);
    const uint32_t miss_pct = lookups ?
            (JIT_DELTA(lookup_misses) * 100u) / lookups : 0;
    const uint32_t rom_flushes = JIT_DELTA(rom_flushes);
    const uint32_t ram_flushes = JIT_DELTA(ram_flushes);
    const uint32_t rom_other_flushes = rom_flushes -
            JIT_DELTA(rom_capacity_flushes) -
            JIT_DELTA(rom_smc_flushes);
    const uint32_t ram_other_flushes = ram_flushes -
            JIT_DELTA(ram_capacity_flushes) -
            JIT_DELTA(ram_smc_full);
    ESP_LOGI(PROFILE_TAG,
             "GBA_JIT_DIAG arm=%u/%u thumb=%u/%u rom=%u/%u ram=%u/%u lookup_hit/miss=%u/%u miss_pct=%u flush_rom(total/cap/smc/other)=%u/%u/%u/%u flush_ram(total/cap/smc/other)=%u/%u/%u/%u smc_partial/full=%u/%u chunk_retry_rom/ram=%u/%u cache_rom_used/cap=%u/%u cache_ram_used/cap=%u/%u",
             (unsigned)JIT_DELTA(arm_attempts),
             (unsigned)JIT_DELTA(arm_successes),
             (unsigned)JIT_DELTA(thumb_attempts),
             (unsigned)JIT_DELTA(thumb_successes),
             (unsigned)JIT_DELTA(rom_attempts),
             (unsigned)JIT_DELTA(rom_successes),
             (unsigned)JIT_DELTA(ram_attempts),
             (unsigned)JIT_DELTA(ram_successes),
             (unsigned)JIT_DELTA(lookup_hits),
             (unsigned)JIT_DELTA(lookup_misses), (unsigned)miss_pct,
             (unsigned)rom_flushes,
             (unsigned)JIT_DELTA(rom_capacity_flushes),
             (unsigned)JIT_DELTA(rom_smc_flushes),
             (unsigned)rom_other_flushes,
             (unsigned)ram_flushes,
             (unsigned)JIT_DELTA(ram_capacity_flushes),
             (unsigned)JIT_DELTA(ram_smc_full),
             (unsigned)ram_other_flushes,
             (unsigned)JIT_DELTA(ram_smc_partial),
             (unsigned)JIT_DELTA(ram_smc_full),
             (unsigned)JIT_DELTA(chunk_retries_rom),
             (unsigned)JIT_DELTA(chunk_retries_ram),
             (unsigned)diag.rom_used_bytes,
             (unsigned)diag.rom_capacity_bytes,
             (unsigned)diag.ram_used_bytes,
             (unsigned)diag.ram_capacity_bytes);
    s_jit_diag_previous = diag;
#undef JIT_DELTA
    struct gpsp_rv32_smc_diag_stats smc;
    gpsp_rv32_block_get_smc_diag_stats(&smc);
    ESP_LOGI(PROFILE_TAG,
             "GBA_SMC_DIAG writes=%u dirty_ranges=%u dirty_ranges_max=%u pages=%u overlap_units=%u patched_units=%u dropped_units=%u repeat_write_pc=%u full=%u invalidation_us=%u recompiled_blocks=%u recompile_us=%u dirty_overflows=%u bitmap_marks=%u bitmap_units=%u bitmap_recoveries=%u bitmap_recovery_us=%u partial_invalidations=%u full_ram_flushes=%u event_count=%u event_dropped=%u",
             (unsigned)smc.write_events, (unsigned)smc.dirty_ranges,
             (unsigned)smc.dirty_ranges_max,
             (unsigned)smc.dirty_pages, (unsigned)smc.overlap_units,
             (unsigned)smc.patched_units, (unsigned)smc.dropped_units,
             (unsigned)smc.repeated_write_pcs, (unsigned)smc.full_flushes,
             (unsigned)(smc.invalidation_cycles / divisor),
             (unsigned)smc.recompiled_blocks,
             (unsigned)(smc.recompile_cycles / divisor),
             (unsigned)smc.dirty_overflows,
             (unsigned)smc.bitmap_mark_count,
             (unsigned)smc.bitmap_dirty_units,
             (unsigned)smc.bitmap_recovery_count,
             (unsigned)(smc.bitmap_recovery_cycles / divisor),
             (unsigned)smc.partial_invalidation_count,
             (unsigned)smc.full_ram_flush_count,
             (unsigned)smc.event_count, (unsigned)smc.event_dropped);
#if CONFIG_GPSP_RV32_SMC_STAGE_PROFILE
    struct gpsp_rv32_smc_stage_profile stage;
    gpsp_rv32_block_take_smc_stage_profile(&stage);
#define SMC_STAGE_CYCLES(id) (stage.stage[(id)].cycles)
#define SMC_STAGE_CALLS(id) (stage.stage[(id)].calls)
#define SMC_STAGE_AVG(id) (SMC_STAGE_CALLS(id) ? \
        SMC_STAGE_CYCLES(id) / SMC_STAGE_CALLS(id) : 0)
#define SMC_STAGE_MAX(id) (stage.stage[(id)].max_cycles)
#define SMC_STAGE_PCT(id) (stage.invalidation_cycles ? \
        (unsigned)(SMC_STAGE_CYCLES(id) * 100u / \
        stage.invalidation_cycles) : 0)
    const uint64_t measured_stages =
            SMC_STAGE_CYCLES(GPSP_RV32_SMC_STAGE_DIRTY_PREPARE) +
            SMC_STAGE_CYCLES(GPSP_RV32_SMC_STAGE_UNIT_COLLECT) +
            SMC_STAGE_CYCLES(GPSP_RV32_SMC_STAGE_BITMAP_RECOVERY) +
            SMC_STAGE_CYCLES(GPSP_RV32_SMC_STAGE_IMMEDIATE_PATCH) +
            SMC_STAGE_CYCLES(GPSP_RV32_SMC_STAGE_RETAG_METADATA) +
            SMC_STAGE_CYCLES(GPSP_RV32_SMC_STAGE_NATIVE_UNLINK) +
            stage.sweep_cycles;
    const uint64_t other_cycles = stage.invalidation_cycles > measured_stages ?
            stage.invalidation_cycles - measured_stages : 0;
    const unsigned other_pct = stage.invalidation_cycles ?
            (unsigned)(other_cycles * 100u / stage.invalidation_cycles) : 0;
    ESP_LOGI(PROFILE_TAG,
             "GBA_SMC_STAGE frames=%u calls=%" PRIu64 " empty=%" PRIu64
             " range=%" PRIu64 " bitmap=%" PRIu64 " zero=%" PRIu64
             " patch_only=%" PRIu64 " drop=%" PRIu64 " full=%" PRIu64
             " ranges=%" PRIu64 " pages=%" PRIu64
             " units=%" PRIu64 "/%" PRIu64 "/%" PRIu64
             " sweeps=%" PRIu64 " slots=%" PRIu64 " reject=%" PRIu64
             " candidate=%" PRIu64 " exact=%" PRIu64 " cleared=%" PRIu64,
             snapshot.core_frames,
             stage.calls_total, stage.empty_dirty_returns,
             stage.range_path_calls, stage.bitmap_recovery_calls,
             stage.zero_live_units, stage.patched_only_batches,
             stage.drop_batches, stage.full_flush_fallbacks,
             stage.dirty_ranges_total, stage.dirty_pages_total,
             stage.units_found_total, stage.units_patched_total,
             stage.units_dropped_total,
             stage.sweep_calls, stage.slots_examined,
             stage.range_rejects, stage.range_candidates,
             stage.exact_membership_checks, stage.slots_cleared);
    ESP_LOGI(PROFILE_TAG,
             "GBA_SMC_STAGE_CYCLES total=%" PRIu64 "/%u"
             " prep=%u/%" PRIu64 "/%" PRIu64 "/%u/%u%%"
             " collect=%u/%" PRIu64 "/%" PRIu64 "/%u/%u%%"
             " bitmap_c=%u/%" PRIu64 "/%" PRIu64 "/%u/%u%%"
             " patch=%u/%" PRIu64 "/%" PRIu64 "/%u/%u%%"
             " retag=%u/%" PRIu64 "/%" PRIu64 "/%u/%u%%"
             " unlink=%u/%" PRIu64 "/%" PRIu64 "/%u/%u%%"
             " sweep_c=%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%u/%u%%"
             " other=%" PRIu64 "/%u%%",
             stage.invalidation_cycles, stage.invalidation_max_cycles,
             SMC_STAGE_CALLS(GPSP_RV32_SMC_STAGE_DIRTY_PREPARE),
             SMC_STAGE_CYCLES(GPSP_RV32_SMC_STAGE_DIRTY_PREPARE),
             SMC_STAGE_AVG(GPSP_RV32_SMC_STAGE_DIRTY_PREPARE),
             SMC_STAGE_MAX(GPSP_RV32_SMC_STAGE_DIRTY_PREPARE),
             SMC_STAGE_PCT(GPSP_RV32_SMC_STAGE_DIRTY_PREPARE),
             SMC_STAGE_CALLS(GPSP_RV32_SMC_STAGE_UNIT_COLLECT),
             SMC_STAGE_CYCLES(GPSP_RV32_SMC_STAGE_UNIT_COLLECT),
             SMC_STAGE_AVG(GPSP_RV32_SMC_STAGE_UNIT_COLLECT),
             SMC_STAGE_MAX(GPSP_RV32_SMC_STAGE_UNIT_COLLECT),
             SMC_STAGE_PCT(GPSP_RV32_SMC_STAGE_UNIT_COLLECT),
             SMC_STAGE_CALLS(GPSP_RV32_SMC_STAGE_BITMAP_RECOVERY),
             SMC_STAGE_CYCLES(GPSP_RV32_SMC_STAGE_BITMAP_RECOVERY),
             SMC_STAGE_AVG(GPSP_RV32_SMC_STAGE_BITMAP_RECOVERY),
             SMC_STAGE_MAX(GPSP_RV32_SMC_STAGE_BITMAP_RECOVERY),
             SMC_STAGE_PCT(GPSP_RV32_SMC_STAGE_BITMAP_RECOVERY),
             SMC_STAGE_CALLS(GPSP_RV32_SMC_STAGE_IMMEDIATE_PATCH),
             SMC_STAGE_CYCLES(GPSP_RV32_SMC_STAGE_IMMEDIATE_PATCH),
             SMC_STAGE_AVG(GPSP_RV32_SMC_STAGE_IMMEDIATE_PATCH),
             SMC_STAGE_MAX(GPSP_RV32_SMC_STAGE_IMMEDIATE_PATCH),
             SMC_STAGE_PCT(GPSP_RV32_SMC_STAGE_IMMEDIATE_PATCH),
             SMC_STAGE_CALLS(GPSP_RV32_SMC_STAGE_RETAG_METADATA),
             SMC_STAGE_CYCLES(GPSP_RV32_SMC_STAGE_RETAG_METADATA),
             SMC_STAGE_AVG(GPSP_RV32_SMC_STAGE_RETAG_METADATA),
             SMC_STAGE_MAX(GPSP_RV32_SMC_STAGE_RETAG_METADATA),
             SMC_STAGE_PCT(GPSP_RV32_SMC_STAGE_RETAG_METADATA),
             SMC_STAGE_CALLS(GPSP_RV32_SMC_STAGE_NATIVE_UNLINK),
             SMC_STAGE_CYCLES(GPSP_RV32_SMC_STAGE_NATIVE_UNLINK),
             SMC_STAGE_AVG(GPSP_RV32_SMC_STAGE_NATIVE_UNLINK),
             SMC_STAGE_MAX(GPSP_RV32_SMC_STAGE_NATIVE_UNLINK),
             SMC_STAGE_PCT(GPSP_RV32_SMC_STAGE_NATIVE_UNLINK),
             stage.sweep_calls, stage.sweep_cycles,
             stage.sweep_calls ? stage.sweep_cycles / stage.sweep_calls : 0,
             stage.sweep_max_cycles,
             stage.invalidation_cycles ?
                 (unsigned)(stage.sweep_cycles * 100u /
                     stage.invalidation_cycles) : 0,
             other_cycles, other_pct);
#undef SMC_STAGE_CYCLES
#undef SMC_STAGE_CALLS
#undef SMC_STAGE_AVG
#undef SMC_STAGE_MAX
#undef SMC_STAGE_PCT
#endif
#if !CONFIG_GPSP_RV32_CPU_PHASE_PROFILE
    for (unsigned i = 0; i < smc.event_count; i++) {
        const struct gpsp_rv32_smc_event *event = &smc.events[i];
        ESP_LOGI(PROFILE_TAG,
                 "GBA_SMC_EVT reason=%s write_pc=%08x raw_address=%08x address=%08x bytes=%u access_bytes=%u source=%s dirty_ranges=%u pages=%u overlap_units=%u patched_units=%u dropped_units=%u overflow_seq=%u overflow_range_first=%08x overflow_range_last=%08x invalidation_us=%u ram_cache_bytes=%u rom_cache_bytes=%u recompiled_blocks=%u recompile_us=%u first_recompiled_pc=%08x",
                 smc_reason_name(event->reason), (unsigned)event->write_pc,
                 (unsigned)event->raw_address,
                 (unsigned)event->address, (unsigned)event->bytes,
                 (unsigned)event->access_bytes,
                 smc_source_name(event->source),
                 (unsigned)event->dirty_count, (unsigned)event->dirty_pages,
                 (unsigned)event->overlap_units,
                 (unsigned)event->patched_units,
                 (unsigned)event->dropped_units,
                 (unsigned)event->dirty_overflow_count,
                 (unsigned)event->dirty_overflow_first,
                 (unsigned)event->dirty_overflow_last,
                 (unsigned)(event->invalidation_cycles / divisor),
                 (unsigned)event->ram_cache_bytes,
                 (unsigned)event->rom_cache_bytes,
                 (unsigned)event->recompiled_blocks,
                 (unsigned)(event->recompile_cycles / divisor),
                 (unsigned)event->first_recompiled_pc);
    }
#endif
#endif
    s_jit_blocks = jit_blocks;
    s_jit_cycles = jit_cycles;
    s_video_cycles = video_cycles;
    s_rom_loads = rom_loads;
    s_rom_reloads = rom_reloads;
    s_rom_remaps = rom_remaps;
    s_rom_cycles = rom_cycles;
    s_window_start_us = now_us;
    s_previous_frame_us = now_us;
}

void gpsp_profile_record_scheduler(bool skipped_video, bool late_frame)
{
#if CONFIG_GPSP_PROFILE
    portENTER_CRITICAL(&s_profile_mux);
    if (skipped_video) ++s_skipped_video;
    if (late_frame) ++s_late_frames;
    portEXIT_CRITICAL(&s_profile_mux);
#else
    (void)skipped_video; (void)late_frame;
#endif
}
#else
void gpsp_profile_record_scheduler(bool skipped_video, bool late_frame)
{
    (void)skipped_video;
    (void)late_frame;
}
#endif

void gpsp_profile_reset(int64_t now_us)
{
#if CONFIG_GPSP_PROFILE
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
    const uint32_t video_pending = gpsp_board_video_pending();
#endif
    portENTER_CRITICAL(&s_profile_mux);
    memset(&s_run, 0, sizeof(s_run));
    memset(&s_wait, 0, sizeof(s_wait));
    memset(&s_wall, 0, sizeof(s_wall));
    memset(&s_audio_cb, 0, sizeof(s_audio_cb));
    memset(&s_video_cb, 0, sizeof(s_video_cb));
    memset(&s_copy, 0, sizeof(s_copy));
    memset(&s_vsync, 0, sizeof(s_vsync));
    s_frame_count = s_display_count = 0;
    s_skipped_video = s_late_frames = 0;
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
    s_video_callbacks = s_video_accepted = s_video_rejected = 0;
    s_video_queued = s_worker_started = s_worker_ok = s_worker_err = 0;
    s_worker_inflight = s_queue_max = 0;
    s_video_pending_window_start = video_pending;
    memset(&s_worker_wait, 0, sizeof(s_worker_wait));
#endif
    s_core_frames_window = 0;
    s_audio_generated = s_audio_submitted = 0;
    memset(&s_video_enqueue, 0, sizeof(s_video_enqueue));
    memset(&s_video_queue_depth, 0, sizeof(s_video_queue_depth));
    memset(&s_video_worker, 0, sizeof(s_video_worker));
    memset(&s_ppa_submit, 0, sizeof(s_ppa_submit));
    memset(&s_ppa_wait, 0, sizeof(s_ppa_wait));
    memset(&s_lcd_submit, 0, sizeof(s_lcd_submit));
    s_replaced_frames = 0;
    s_window_start_us = now_us;
    s_previous_frame_us = now_us;
    portEXIT_CRITICAL(&s_profile_mux);
    core_stats_snapshot(&s_jit_blocks, &s_jit_cycles, &s_video_cycles,
            &s_rom_loads, &s_rom_reloads, &s_rom_remaps, &s_rom_cycles);
#if defined(GPSP_JIT_DIAGNOSTICS)
    gpsp_rv32_block_get_jit_diag_stats(&s_jit_diag_previous);
#endif
#if CONFIG_GPSP_RV32_SMC_STAGE_PROFILE
    struct gpsp_rv32_smc_stage_profile stage_discard;
    gpsp_rv32_block_take_smc_stage_profile(&stage_discard);
#endif
#else
    (void)now_us;
#endif
}

void gpsp_profile_record_frame(uint32_t run_us, uint32_t wait_us)
{
#if CONFIG_GPSP_PROFILE
    const int64_t now_us = esp_timer_get_time();
    bool should_report;
    portENTER_CRITICAL(&s_profile_mux);
    metric_add(&s_run, run_us);
    metric_add(&s_wait, wait_us);
    ++s_frame_count;
    ++s_total_frames;
    ++s_core_frames_window;
    if (s_previous_frame_us != 0 && now_us >= s_previous_frame_us)
        metric_add(&s_wall, (uint32_t)(now_us - s_previous_frame_us));
    s_previous_frame_us = now_us;
    should_report = s_frame_count >= PROFILE_WINDOW_FRAMES ||
            now_us - s_window_start_us >= PROFILE_WINDOW_US;
    portEXIT_CRITICAL(&s_profile_mux);
    if (should_report) {
#if CONFIG_GPSP_GBA_STALL_TRACE
        const int64_t report_start_us = esp_timer_get_time();
        report_window(now_us);
        gpsp_stall_trace_record(GPSP_STALL_DIAG_REPORT,
                report_start_us, esp_timer_get_time(), s_total_frames);
#else
        report_window(now_us);
#endif
    }
#else
    (void)run_us; (void)wait_us;
#endif
}

void gpsp_profile_add_frames(uint32_t frames)
{
#if CONFIG_GPSP_PROFILE
    portENTER_CRITICAL(&s_profile_mux);
    s_total_frames += frames;
    s_core_frames_window += frames;
    portEXIT_CRITICAL(&s_profile_mux);
#else
    (void)frames;
#endif
}
uint32_t gpsp_profile_frames(void) { return s_total_frames; }
void gpsp_profile_record_copy(uint32_t duration_us)
{
#if CONFIG_GPSP_PROFILE
    portENTER_CRITICAL(&s_profile_mux);
    metric_add(&s_copy, duration_us);
    portEXIT_CRITICAL(&s_profile_mux);
#else
    (void)duration_us;
#endif
}
void gpsp_profile_record_send(uint32_t duration_us) { (void)duration_us; }

void gpsp_profile_record_audio(uint32_t generated_frames,
                               uint32_t submitted_frames,
                               uint32_t callback_us)
{
#if CONFIG_GPSP_PROFILE
    portENTER_CRITICAL(&s_profile_mux);
    s_audio_generated += generated_frames;
    s_audio_submitted += submitted_frames;
    metric_add(&s_audio_cb, callback_us);
    portEXIT_CRITICAL(&s_profile_mux);
#else
    (void)generated_frames; (void)submitted_frames; (void)callback_us;
#endif
}

void gpsp_profile_record_video(uint32_t callback_us, bool accepted)
{
#if CONFIG_GPSP_PROFILE
    portENTER_CRITICAL(&s_profile_mux);
    metric_add(&s_video_cb, callback_us);
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
    ++s_video_callbacks;
    if (accepted) ++s_video_accepted;
    else ++s_video_rejected;
#else
    (void)accepted;
#endif
    portEXIT_CRITICAL(&s_profile_mux);
#else
    (void)callback_us; (void)accepted;
#endif
}

void gpsp_profile_record_video_queue(uint32_t callback_us, uint32_t depth,
                                     bool queued, bool replaced_old_frame)
{
#if CONFIG_GPSP_PROFILE
    portENTER_CRITICAL(&s_profile_mux);
    if (queued) {
        metric_add(&s_video_enqueue, callback_us);
        metric_add(&s_video_queue_depth, depth);
    }
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
    if (queued) {
        ++s_video_queued;
        if (depth > s_queue_max) s_queue_max = depth;
    }
#endif
    if (replaced_old_frame) {
        ++s_replaced_frames;
    }
    portEXIT_CRITICAL(&s_profile_mux);
#else
    (void)callback_us; (void)depth; (void)queued; (void)replaced_old_frame;
#endif
}

void gpsp_profile_record_display_worker(uint32_t worker_us, bool displayed)
{
#if CONFIG_GPSP_PROFILE
    portENTER_CRITICAL(&s_profile_mux);
    metric_add(&s_video_worker, worker_us);
    if (displayed) ++s_display_count;
#if CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
    if (s_worker_inflight) --s_worker_inflight;
    if (displayed) ++s_worker_ok;
    else ++s_worker_err;
#endif
    portEXIT_CRITICAL(&s_profile_mux);
#else
    (void)worker_us; (void)displayed;
#endif
}

void gpsp_profile_record_video_worker_wait(uint32_t wait_us)
{
#if CONFIG_GPSP_PROFILE && CONFIG_GPSP_GBA_VIDEO_DIAGNOSTICS
    portENTER_CRITICAL(&s_profile_mux);
    metric_add(&s_worker_wait, wait_us);
    ++s_worker_started;
    ++s_worker_inflight;
    portEXIT_CRITICAL(&s_profile_mux);
#else
    (void)wait_us;
#endif
}

void gpsp_profile_record_display_stages(uint32_t ppa_submit_us,
                                        uint32_t ppa_wait_us,
                                        uint32_t lcd_submit_us,
                                        uint32_t vsync_wait_us)
{
#if CONFIG_GPSP_PROFILE
    portENTER_CRITICAL(&s_profile_mux);
    metric_add(&s_ppa_submit, ppa_submit_us);
    metric_add(&s_ppa_wait, ppa_wait_us);
    metric_add(&s_lcd_submit, lcd_submit_us);
    metric_add(&s_vsync, vsync_wait_us);
    portEXIT_CRITICAL(&s_profile_mux);
#else
    (void)ppa_submit_us; (void)ppa_wait_us;
    (void)lcd_submit_us; (void)vsync_wait_us;
#endif
}

void gpsp_profile_take(int64_t now_us, struct gpsp_profile_window *window)
{
    (void)now_us;
    if (window) *window = (struct gpsp_profile_window){0};
}
