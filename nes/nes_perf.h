#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    NES_PERF_CPU,
    NES_PERF_PPU,
    NES_PERF_CORE_FRAME,
    NES_PERF_RGB565,
    NES_PERF_FUSED_RENDER,
    NES_PERF_LEGACY_RENDER,
    NES_PERF_DISPLAY_CALLBACK,
    NES_PERF_APU,
    NES_PERF_AUDIO_SUBMIT,
    NES_PERF_INPUT,
    NES_PERF_PACE_WAIT,
    NES_PERF_FRAME_INTERVAL,
    NES_PERF_COUNT,
} nes_perf_metric_t;

int64_t nes_perf_now_us(void);
bool nes_perf_profile_core_frame(void);
bool nes_perf_should_draw_frame(void);
void nes_perf_record(nes_perf_metric_t metric, uint32_t elapsed_us);
void nes_perf_record_display_frame(void);
void nes_perf_add_audio_samples(uint32_t generated, uint32_t submitted);
void nes_perf_log_window(void);
void nes_perf_frame_begin(void);
void nes_perf_frame_core_end(void);
void nes_perf_frame_audio_begin(void);
void nes_perf_frame_audio_end(void);
void nes_perf_frame_video_begin(void);
void nes_perf_frame_video_end(void);
void nes_perf_frame_input_begin(void);
void nes_perf_frame_input_end(void);
void nes_perf_frame_pace_begin(void);
void nes_perf_frame_deadline(int64_t deadline_us);
void nes_perf_frame_sleep_begin(void);
void nes_perf_frame_sleep_end(int sleep_result);
void nes_perf_frame_end(void);
