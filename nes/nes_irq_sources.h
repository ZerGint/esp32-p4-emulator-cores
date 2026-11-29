#ifndef NES_IRQ_SOURCES_H
#define NES_IRQ_SOURCES_H

#include <stdint.h>

/* Preserve unrelated IRQ sources when one device acknowledges its IRQ. */
#define NES_IRQ_SOURCE_OTHER 0x01u
#define NES_IRQ_SOURCE_MMC3  0x02u

static inline uint8_t nes_irq_source_ack(uint8_t pending, uint8_t source)
{
    return (uint8_t) (pending & (uint8_t) ~source);
}

#endif
