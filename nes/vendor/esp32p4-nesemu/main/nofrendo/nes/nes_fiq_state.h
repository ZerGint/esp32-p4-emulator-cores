#pragma once

#include <stdbool.h>
#include <stdint.h>

/* The legacy FIQ shim stands in for the APU frame-counter IRQ. Nofrendo's
 * reset path selects five-step mode to keep this IRQ inactive until software
 * explicitly writes $4017. */
#define NES_FIQ_RESET_CONTROL 0x80u

static inline void nes_fiq_reset_state(uint8_t *control, bool *occurred,
                                       int *cycles, int period)
{
    if (control != NULL) *control = NES_FIQ_RESET_CONTROL;
    if (occurred != NULL) *occurred = false;
    if (cycles != NULL) *cycles = period;
}

static inline bool nes_fiq_irq_enabled(uint8_t control)
{
    return (control & 0xC0u) == 0;
}
