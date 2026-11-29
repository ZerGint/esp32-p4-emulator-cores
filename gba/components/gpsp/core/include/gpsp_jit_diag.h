/* Optional low-overhead RV32 JIT diagnostics for profiled GBA builds. */
#ifndef GPSP_JIT_DIAG_H
#define GPSP_JIT_DIAG_H

#include <stdint.h>

struct gpsp_rv32_cache_stats
{
  uint32_t rom_used_bytes, ram_used_bytes;
  uint32_t rom_capacity_bytes, ram_capacity_bytes;
  uint32_t rom_flushes, ram_flushes;
  uint64_t rom_discarded_bytes, ram_discarded_bytes;
  uint32_t chunk_retries;
  uint64_t chunk_tail_bytes;
};

#if defined(GPSP_BENCHMARK) || defined(GPSP_JIT_DIAGNOSTICS)
void gpsp_rv32_block_get_cache_stats(struct gpsp_rv32_cache_stats *stats);
#endif

#if defined(GPSP_JIT_DIAGNOSTICS)
struct gpsp_rv32_jit_diag_stats
{
  uint32_t arm_attempts, arm_successes;
  uint32_t thumb_attempts, thumb_successes;
  uint32_t rom_attempts, rom_successes;
  uint32_t ram_attempts, ram_successes;
  uint32_t lookup_hits, lookup_misses;
  uint32_t rom_capacity_flushes, ram_capacity_flushes;
  uint32_t rom_smc_flushes, ram_smc_partial, ram_smc_full;
  uint32_t rom_used_bytes, ram_used_bytes;
  uint32_t rom_capacity_bytes, ram_capacity_bytes;
  uint32_t rom_flushes, ram_flushes;
  uint32_t chunk_retries_rom, chunk_retries_ram;
};

#define GPSP_RV32_SMC_RING 64
struct gpsp_rv32_smc_event
{
  uint32_t write_pc, raw_address, address, bytes, access_bytes, source;
  uint32_t dirty_count, dirty_pages, overlap_units;
  uint32_t dropped_units, patched_units, reason;
  uint32_t dirty_overflow_count, dirty_overflow_first, dirty_overflow_last;
  uint32_t invalidation_cycles, ram_cache_bytes, rom_cache_bytes;
  uint32_t recompiled_blocks, recompile_cycles, first_recompiled_pc;
};

struct gpsp_rv32_smc_diag_stats
{
  uint32_t write_events, dirty_ranges, dirty_pages, overlap_units;
  uint32_t patched_units, dropped_units, repeated_write_pcs;
  uint32_t dirty_overflows;
  uint32_t invalidation_cycles, ram_cache_bytes, rom_cache_bytes;
  uint32_t recompiled_blocks, recompile_cycles;
  uint32_t full_flushes, event_count, event_dropped;
  uint32_t dirty_ranges_max, bitmap_mark_count, bitmap_dirty_units;
  uint32_t bitmap_recovery_count, bitmap_recovery_cycles;
  uint32_t partial_invalidation_count, full_ram_flush_count;
  struct gpsp_rv32_smc_event events[GPSP_RV32_SMC_RING];
};

void gpsp_rv32_block_get_jit_diag_stats(
    struct gpsp_rv32_jit_diag_stats *stats);
void gpsp_rv32_block_get_smc_diag_stats(
    struct gpsp_rv32_smc_diag_stats *stats);
#endif

#endif

/* Deferred JIT table maintenance between guest frames. */
void gpsp_jit_upkeep(void);
