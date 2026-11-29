#include "gpsp_stall_trace.h"

#if CONFIG_GPSP_GBA_STALL_TRACE

#include <inttypes.h>
#include <stddef.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define STALL_TRACE_CAPACITY 512u
#define STALL_TRACE_TASK_NAME 16u

typedef struct {
    volatile uint32_t sequence;
    int64_t timestamp_us;
    uint32_t frame;
    uint32_t duration_us;
    uintptr_t task;
    uint8_t core;
    uint8_t phase;
    char task_name[STALL_TRACE_TASK_NAME];
} stall_trace_event_t;

static stall_trace_event_t s_events[STALL_TRACE_CAPACITY];
static volatile uint32_t s_write_sequence;
static const char *TAG = "gba_stall";

static uint32_t phase_threshold_us(enum gpsp_stall_trace_phase phase)
{
    switch (phase) {
    case GPSP_STALL_FRAME_WALL:
        return CONFIG_GPSP_GBA_STALL_TRACE_FRAME_US;
    case GPSP_STALL_GUEST_EXEC:
        return CONFIG_GPSP_GBA_STALL_TRACE_EXEC_US;
    case GPSP_STALL_FRAME_WAIT:
    case GPSP_STALL_AUDIO_WAIT:
        return CONFIG_GPSP_GBA_STALL_TRACE_WAIT_US;
    case GPSP_STALL_DISPLAY_WORKER:
        return CONFIG_GPSP_GBA_STALL_TRACE_DISPLAY_US;
    default:
        return CONFIG_GPSP_GBA_STALL_TRACE_MAINT_US;
    }
}

static const char *phase_name(uint8_t phase)
{
    switch (phase) {
    case GPSP_STALL_FRAME_WALL: return "frame_wall";
    case GPSP_STALL_GUEST_EXEC: return "guest_exec";
    case GPSP_STALL_FRAME_WAIT: return "frame_wait";
    case GPSP_STALL_DIAG_REPORT: return "diag_report";
    case GPSP_STALL_MEMORY_AUDIT: return "memory_audit";
    case GPSP_STALL_SAVE_POLL: return "save_poll";
    case GPSP_STALL_JIT_UPKEEP: return "jit_upkeep";
    case GPSP_STALL_AUDIO_WAIT: return "audio_wait";
    case GPSP_STALL_DISPLAY_WORKER: return "display_worker";
    default: return "unknown";
    }
}

void gpsp_stall_trace_record(enum gpsp_stall_trace_phase phase,
        int64_t start_us, int64_t end_us, uint32_t frame)
{
    if (end_us < start_us)
        return;
    const uint64_t duration = (uint64_t)(end_us - start_us);
    if (duration < phase_threshold_us(phase))
        return;

    const uint32_t sequence = __atomic_fetch_add(&s_write_sequence, 1u,
            __ATOMIC_RELAXED);
    stall_trace_event_t *event = &s_events[sequence % STALL_TRACE_CAPACITY];
    event->timestamp_us = end_us;
    event->frame = frame;
    event->duration_us = duration > UINT32_MAX ? UINT32_MAX :
            (uint32_t)duration;
    event->task = (uintptr_t)xTaskGetCurrentTaskHandle();
    event->core = (uint8_t)xPortGetCoreID();
    event->phase = (uint8_t)phase;

    const char *name = pcTaskGetName(NULL);
    size_t i = 0;
    if (name) {
        for (; i + 1 < sizeof(event->task_name) && name[i]; ++i)
            event->task_name[i] = name[i];
    }
    event->task_name[i] = '\0';
    __atomic_store_n(&event->sequence, sequence + 1u, __ATOMIC_RELEASE);
}

void gpsp_stall_trace_dump(void)
{
    const uint32_t end = __atomic_load_n(&s_write_sequence, __ATOMIC_ACQUIRE);
    const uint32_t first = end > STALL_TRACE_CAPACITY ?
            end - STALL_TRACE_CAPACITY : 0u;
    uint32_t emitted = 0;

    ESP_LOGW(TAG, "STALL_TRACE_BEGIN records=%u overwritten=%u",
            end - first, first);
    for (uint32_t sequence = first; sequence < end; ++sequence) {
        stall_trace_event_t *src = &s_events[sequence % STALL_TRACE_CAPACITY];
        if (__atomic_load_n(&src->sequence, __ATOMIC_ACQUIRE) !=
                sequence + 1u)
            continue;

        stall_trace_event_t event;
        memcpy(&event, src, sizeof(event));
        if (event.sequence != sequence + 1u)
            continue;
        ESP_LOGW(TAG,
                "STALL_TRACE ts_us=%" PRId64 " frame=%u phase=%s"
                " duration_us=%u task=%s core=%u handle=%p",
                event.timestamp_us, event.frame, phase_name(event.phase),
                event.duration_us, event.task_name, (unsigned)event.core,
                (void *)event.task);
        ++emitted;
    }
    ESP_LOGW(TAG, "STALL_TRACE_END emitted=%u", emitted);
}

#endif
