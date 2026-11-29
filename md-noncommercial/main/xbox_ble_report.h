#pragma once

#include <stddef.h>
#include <stdint.h>

#include "papp_services.h"

/* Pure decoder for the documented Xbox Series X|S BLE input report payload.
 * HOGP Report Reference / characteristic discovery is performed by Game OS;
 * this routine only accepts the data bytes for an Input report. */
typedef struct {
    uint32_t buttons;
    uint16_t left_x;
    uint16_t left_y;
    uint16_t right_x;
    uint16_t right_y;
    uint16_t left_trigger;
    uint16_t right_trigger;
} xbox_ble_report_t;

int xbox_ble_report_decode(const uint8_t *data, size_t length,
                           uint8_t report_id, xbox_ble_report_t *report);

/* Generic PAPP controls: Guide opens the in-game menu; X/Y turbo is optional. */
uint32_t xbox_ble_report_apply_game_controls(uint32_t buttons, int turbo_on);

/* NES face layout: X=A, A=B, with Y/B as their turbo counterparts. */
uint32_t xbox_ble_report_apply_nes_controls(uint32_t buttons, int turbo_on);

int xbox_ble_report_map_has_input_id(const uint8_t *data, size_t length,
                                     uint8_t report_id);

