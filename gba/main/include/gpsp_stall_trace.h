#pragma once

#include <stdint.h>

enum gpsp_stall_trace_phase {
    GPSP_STALL_FRAME_WALL = 1,
    GPSP_STALL_GUEST_EXEC,
    GPSP_STALL_FRAME_WAIT,
    GPSP_STALL_DIAG_REPORT,
    GPSP_STALL_MEMORY_AUDIT,
    GPSP_STALL_SAVE_POLL,
    GPSP_STALL_JIT_UPKEEP,
    GPSP_STALL_AUDIO_WAIT,
    GPSP_STALL_DISPLAY_WORKER,
};

#if CONFIG_GPSP_GBA_STALL_TRACE
void gpsp_stall_trace_record(enum gpsp_stall_trace_phase phase,
        int64_t start_us, int64_t end_us, uint32_t frame);
void gpsp_stall_trace_dump(void);
#else
static inline void gpsp_stall_trace_record(enum gpsp_stall_trace_phase phase,
        int64_t start_us, int64_t end_us, uint32_t frame)
{
    (void)phase;
    (void)start_us;
    (void)end_us;
    (void)frame;
}
static inline void gpsp_stall_trace_dump(void) {}
#endif
