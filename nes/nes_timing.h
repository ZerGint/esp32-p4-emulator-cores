#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ines_parser.h"

/* Rational video and audio cadence derived from Nofrendo's region-specific
 * scanline timing and master-clock constants. The core exposes whole-number
 * refresh rates for APU lookup-table setup, but the platform scheduler and
 * PCM frame counts retain the fractional remainder. */
typedef struct {
    uint64_t frame_period_us_numerator;
    uint32_t frame_period_us_denominator;
    uint64_t samples_per_frame_numerator;
    uint32_t samples_per_frame_denominator;
    uint32_t nominal_refresh_hz;
} nes_timing_t;

static inline bool nes_timing_init(ines_region_t region, uint32_t sample_rate,
                                   nes_timing_t *timing)
{
    if (timing == NULL || sample_rate == 0) return false;
    if (region == INES_REGION_PAL) {
        /* PAL CPU: 26.601712 MHz / 16; line: 1705 / 16 CPU cycles. */
        timing->frame_period_us_numerator =
            (uint64_t)312u * 1705u * 1000000u;
        timing->frame_period_us_denominator = 26601712u;
        timing->samples_per_frame_numerator =
            (uint64_t)sample_rate * 312u * 1705u;
        timing->samples_per_frame_denominator = 26601712u;
        timing->nominal_refresh_hz = 50u;
        return true;
    }
    if (region == INES_REGION_NTSC) {
        /* NTSC CPU: 236.25 MHz / 11 / 12; line: 1364 / 12 cycles. */
        const uint32_t scanline_cycle_denominator = 11u * 262u * 1364u;
        timing->frame_period_us_numerator =
            (uint64_t)scanline_cycle_denominator * 1000000u;
        timing->frame_period_us_denominator = 236250000u;
        timing->samples_per_frame_numerator =
            (uint64_t)sample_rate * scanline_cycle_denominator;
        timing->samples_per_frame_denominator = 236250000u;
        timing->nominal_refresh_hz = 60u;
        return true;
    }
    return false;
}

static inline uint32_t nes_timing_next_frame_period_us(
    const nes_timing_t *timing, uint64_t *remainder)
{
    if (timing == NULL || remainder == NULL ||
        timing->frame_period_us_denominator == 0) return 0;
    const uint64_t accumulated = timing->frame_period_us_numerator + *remainder;
    const uint32_t period_us =
        (uint32_t)(accumulated / timing->frame_period_us_denominator);
    *remainder = accumulated % timing->frame_period_us_denominator;
    return period_us;
}

static inline uint32_t nes_timing_next_audio_sample_count(
    const nes_timing_t *timing, uint64_t *remainder)
{
    if (timing == NULL || remainder == NULL ||
        timing->samples_per_frame_denominator == 0) return 0;
    const uint64_t accumulated = timing->samples_per_frame_numerator + *remainder;
    const uint32_t count =
        (uint32_t)(accumulated / timing->samples_per_frame_denominator);
    *remainder = accumulated % timing->samples_per_frame_denominator;
    return count;
}
