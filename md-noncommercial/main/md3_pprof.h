#pragma once

#include <stdint.h>

typedef enum {
    MD3_PPROF_FRAME,
    MD3_PPROF_M68K,
    MD3_PPROF_Z80,
    MD3_PPROF_DRAW,
    MD3_PPROF_SOUND,
    MD3_PPROF_YM2612,
    MD3_PPROF_PSG,
    MD3_PPROF_DAC,
    MD3_PPROF_MIXER,
    MD3_PPROF_PPA,
    MD3_PPROF_DISPLAY_WAIT,
    MD3_PPROF_DISPLAY_SUBMIT,
    MD3_PPROF_STAGE_COUNT,
} md3_pprof_stage_t;

typedef struct {
    uint32_t avg_us;
    uint32_t max_us;
    uint32_t p95_us;
} md3_pprof_stage_stats_t;

typedef struct {
    uint32_t frames;
    md3_pprof_stage_stats_t stage[MD3_PPROF_STAGE_COUNT];
} md3_pprof_window_t;

void md3_pprof_init(void);
void md3_pprof_frame_complete(void);
void md3_pprof_add_external_us(md3_pprof_stage_t stage, uint32_t elapsed_us);
void md3_pprof_take(md3_pprof_window_t *window);
