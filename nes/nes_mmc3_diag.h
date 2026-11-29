#ifndef NES_MMC3_DIAG_H
#define NES_MMC3_DIAG_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool active;
    uint8_t command;
    uint8_t bank_regs[8];
    uint8_t irq_latch;
    int32_t irq_counter;
    uint32_t irq_fires;
    uint32_t register_writes;
    bool irq_enabled;
    bool reload_pending;
} nes_mmc3_diag_state_t;

void nes_mmc3_diag_snapshot(nes_mmc3_diag_state_t *state);
void nes_mmc3_set_active(bool active);
bool nes_mmc3_is_active(void);
void nes_mmc3_ppu_bus_event(uint16_t address, uint64_t ppu_dot);

#endif
