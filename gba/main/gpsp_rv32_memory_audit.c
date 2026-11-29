#include "gpsp_rv32_memory_audit.h"

#if defined(GPSP_RV32_MEMORY_AUDIT) && GPSP_RV32_MEMORY_AUDIT

#include <inttypes.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "gpsp_jit_diag.h"

static const char *TAG = "gpsp_mem_audit";

void gpsp_rv32_memory_audit_log(const char *stage)
{
    const uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const uint32_t dma = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
    const uint32_t executable = MALLOC_CAP_INTERNAL | MALLOC_CAP_EXEC;
    const uint32_t psram = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    struct gpsp_rv32_cache_stats jit = {0};
    gpsp_rv32_block_get_cache_stats(&jit);
    ESP_LOGI(TAG,
            "MEM stage=%s t_us=%" PRId64
            " int_free=%u int_largest=%u int_min=%u"
            " dma_free=%u dma_largest=%u dma_min=%u"
            " exec_free=%u exec_largest=%u exec_min=%u"
            " psram_free=%u psram_largest=%u"
            " jit_rom_used=%u jit_rom_cap=%u jit_ram_used=%u jit_ram_cap=%u",
            stage ? stage : "?", esp_timer_get_time(),
            (unsigned)heap_caps_get_free_size(internal),
            (unsigned)heap_caps_get_largest_free_block(internal),
            (unsigned)heap_caps_get_minimum_free_size(internal),
            (unsigned)heap_caps_get_free_size(dma),
            (unsigned)heap_caps_get_largest_free_block(dma),
            (unsigned)heap_caps_get_minimum_free_size(dma),
            (unsigned)heap_caps_get_free_size(executable),
            (unsigned)heap_caps_get_largest_free_block(executable),
            (unsigned)heap_caps_get_minimum_free_size(executable),
            (unsigned)heap_caps_get_free_size(psram),
            (unsigned)heap_caps_get_largest_free_block(psram),
            jit.rom_used_bytes, jit.rom_capacity_bytes,
            jit.ram_used_bytes, jit.ram_capacity_bytes);
}

#endif
