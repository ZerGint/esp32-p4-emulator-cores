#pragma once

#include <stdint.h>

#include "papp_services.h"

static inline uint8_t nes_papp_buttons_to_pad(uint32_t buttons)
{
    uint8_t pad = 0;
    if (buttons & PAPP_BUTTON_A) pad |= 0x01u;
    if (buttons & PAPP_BUTTON_B) pad |= 0x02u;
    if (buttons & PAPP_BUTTON_SELECT) pad |= 0x04u;
    if (buttons & PAPP_BUTTON_START) pad |= 0x08u;
    if (buttons & PAPP_BUTTON_UP) pad |= 0x10u;
    if (buttons & PAPP_BUTTON_DOWN) pad |= 0x20u;
    if (buttons & PAPP_BUTTON_LEFT) pad |= 0x40u;
    if (buttons & PAPP_BUTTON_RIGHT) pad |= 0x80u;
    return pad;
}

static inline uint16_t nes_papp_rgb565(uint8_t red, uint8_t green,
                                       uint8_t blue)
{
    return (uint16_t)(((red & 0xf8u) << 8) | ((green & 0xfcu) << 3) |
                      ((blue & 0xf8u) >> 3));
}
