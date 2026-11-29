#include "md3_pprof.h"

#include <string.h>

#include "sdkconfig.h"
#include "platform/linux/pprof.h"

#define PPROF_HISTOGRAM_US 100u
#define PPROF_HISTOGRAM_BINS 512u
#define PPROF_COUNTER_STAGE_COUNT MD3_PPROF_PPA

static struct pp_counters s_counters;
static int s_refcounts[pp_total_points];
struct pp_counters *pp_counters = &s_counters;
int *refcounts = s_refcounts;

static const uint8_t s_point_for_stage[PPROF_COUNTER_STAGE_COUNT] = {
    [MD3_PPROF_FRAME] = pp_frame,
    [MD3_PPROF_M68K] = pp_m68k,
    [MD3_PPROF_Z80] = pp_z80,
    [MD3_PPROF_DRAW] = pp_draw,
    [MD3_PPROF_SOUND] = pp_sound,
    [MD3_PPROF_YM2612] = pp_ym2612,
    [MD3_PPROF_PSG] = pp_psg,
    [MD3_PPROF_DAC] = pp_dac,
    [MD3_PPROF_MIXER] = pp_mixer,
};

static uint64_t s_previous[pp_total_points];
static uint64_t s_sum_us[MD3_PPROF_STAGE_COUNT];
static uint32_t s_max_us[MD3_PPROF_STAGE_COUNT];
static uint32_t s_histogram[MD3_PPROF_STAGE_COUNT][PPROF_HISTOGRAM_BINS];
static uint32_t s_external_pending_us[MD3_PPROF_STAGE_COUNT];
static uint32_t s_frame_samples;

static void record_sample(unsigned stage, uint32_t elapsed_us)
{
    s_sum_us[stage] += elapsed_us;
    if (elapsed_us > s_max_us[stage]) s_max_us[stage] = elapsed_us;
    uint32_t bucket = (elapsed_us + PPROF_HISTOGRAM_US - 1u) /
                      PPROF_HISTOGRAM_US;
    if (bucket >= PPROF_HISTOGRAM_BINS) bucket = PPROF_HISTOGRAM_BINS - 1u;
    ++s_histogram[stage][bucket];
}

void pprof_init(void)
{
    memset(&s_counters, 0, sizeof(s_counters));
    memset(s_refcounts, 0, sizeof(s_refcounts));
    memset(s_previous, 0, sizeof(s_previous));
}

void pprof_finish(void)
{
}

void md3_pprof_init(void)
{
    memset(s_sum_us, 0, sizeof(s_sum_us));
    memset(s_max_us, 0, sizeof(s_max_us));
    memset(s_histogram, 0, sizeof(s_histogram));
    memset(s_external_pending_us, 0, sizeof(s_external_pending_us));
    s_frame_samples = 0;
    pprof_init();
}

void md3_pprof_frame_complete(void)
{
    const uint32_t cycles_per_us = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    for (unsigned stage = 0; stage < PPROF_COUNTER_STAGE_COUNT; ++stage) {
        const uint8_t point = s_point_for_stage[stage];
        const uint64_t total = (uint64_t)pp_counters->counter[point];
        const uint64_t delta_cycles = total - s_previous[point];
        s_previous[point] = total;

        const uint32_t elapsed_us = cycles_per_us != 0u
            ? (uint32_t)((delta_cycles + cycles_per_us / 2u) / cycles_per_us)
            : 0u;
        record_sample(stage, elapsed_us);
    }
    for (unsigned stage = PPROF_COUNTER_STAGE_COUNT;
         stage < MD3_PPROF_STAGE_COUNT; ++stage) {
        record_sample(stage, s_external_pending_us[stage]);
        s_external_pending_us[stage] = 0u;
    }
    ++s_frame_samples;
}

void md3_pprof_add_external_us(md3_pprof_stage_t stage, uint32_t elapsed_us)
{
    if (stage < PPROF_COUNTER_STAGE_COUNT || stage >= MD3_PPROF_STAGE_COUNT)
        return;
    const uint32_t total = s_external_pending_us[stage] + elapsed_us;
    s_external_pending_us[stage] = total < s_external_pending_us[stage]
        ? UINT32_MAX : total;
}

void md3_pprof_take(md3_pprof_window_t *window)
{
    if (window == NULL) return;
    window->frames = s_frame_samples;
    for (unsigned stage = 0; stage < MD3_PPROF_STAGE_COUNT; ++stage) {
        md3_pprof_stage_stats_t *stats = &window->stage[stage];
        stats->avg_us = s_frame_samples != 0u
            ? (uint32_t)(s_sum_us[stage] / s_frame_samples) : 0u;
        stats->max_us = s_max_us[stage];
        stats->p95_us = 0u;
        if (s_frame_samples != 0u) {
            const uint32_t p95_target = (s_frame_samples * 95u + 99u) / 100u;
            uint32_t seen = 0u;
            for (uint32_t bucket = 0; bucket < PPROF_HISTOGRAM_BINS; ++bucket) {
                seen += s_histogram[stage][bucket];
                if (seen >= p95_target) {
                    stats->p95_us = bucket * PPROF_HISTOGRAM_US;
                    break;
                }
            }
        }
    }
    memset(s_sum_us, 0, sizeof(s_sum_us));
    memset(s_max_us, 0, sizeof(s_max_us));
    memset(s_histogram, 0, sizeof(s_histogram));
    memset(s_external_pending_us, 0, sizeof(s_external_pending_us));
    s_frame_samples = 0;
}
