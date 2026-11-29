#pragma once

#include "papp_services.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

typedef struct {
    volatile int exit_requested;
    volatile TaskHandle_t sleep_task;
    esp_timer_handle_t sleep_timer;
    volatile uint32_t active_papp_tasks;
    uintptr_t active_papp_start;
    size_t active_papp_size;
    uint64_t sleep_calls;
    uint64_t sleep_requested_us;
    uint64_t sleep_requested_max_us;
    uint64_t sleep_entry_remaining_us;
    uint64_t sleep_entry_remaining_max_us;
    uint64_t sleep_expired_calls;
    uint64_t sleep_vtaskdelay1_calls;
    uint64_t sleep_timer_wait_calls;
    uint64_t sleep_elapsed_us;
    uint64_t sleep_elapsed_max_us;
    uint64_t sleep_wake_late_calls;
    uint64_t sleep_wake_late_us;
    uint64_t sleep_wake_late_max_us;
} papp_services_context_t;

/* Installs only real generic services. Hardware callbacks remain NULL until
 * the corresponding board driver is initialized and owned by Game OS. */
void papp_services_init(papp_services_v2_t *services,
                        papp_services_context_t *context);
void papp_services_sleep_stats_reset(papp_services_context_t *context);
void papp_services_sleep_stats_log(const papp_services_context_t *context);

