#include "xbox_ble_report.h"

#include <string.h>

#define XBOX_INPUT_REPORT_BYTES 16u
#define XBOX_REPORT_ID_PREFIX_BYTES 1u

static uint16_t read_le16(const uint8_t *data)
{
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

int xbox_ble_report_decode(const uint8_t *data, size_t length,
                           uint8_t report_id, xbox_ble_report_t *report)
{
    if (data == NULL || report == NULL) return -1;

    /* HOGP implementations differ on whether the Report ID is included in
     * the characteristic value. Accept either representation, but never
     * silently strip an unrelated first byte. */
    if (length == XBOX_INPUT_REPORT_BYTES + XBOX_REPORT_ID_PREFIX_BYTES &&
        report_id != 0 && data[0] == report_id) {
        ++data;
        --length;
    }
    /* Controllers of the older Xbox One S / Nano family send the same layout in 15 bytes: there is no
     * Share byte. Treat the missing byte as "not pressed". */
    uint8_t padded[XBOX_INPUT_REPORT_BYTES];
    if (length == XBOX_INPUT_REPORT_BYTES - 1u) {
        memcpy(padded, data, length);
        padded[XBOX_INPUT_REPORT_BYTES - 1u] = 0;
        data = padded;
        length = XBOX_INPUT_REPORT_BYTES;
    }
    if (length != XBOX_INPUT_REPORT_BYTES) return -2;

    memset(report, 0, sizeof(*report));
    report->left_x = read_le16(&data[0]);
    report->left_y = read_le16(&data[2]);
    report->right_x = read_le16(&data[4]);
    report->right_y = read_le16(&data[6]);
    report->left_trigger = read_le16(&data[8]);
    report->right_trigger = read_le16(&data[10]);

    const uint8_t dpad = data[12] & 0x0fu;
    const uint8_t main_buttons = data[13];
    const uint8_t center_buttons = data[14];
    const uint8_t share_buttons = data[15];

    if (main_buttons & 0x01u) report->buttons |= PAPP_BUTTON_A;
    if (main_buttons & 0x02u) report->buttons |= PAPP_BUTTON_B;
    if (main_buttons & 0x08u) report->buttons |= PAPP_BUTTON_X;
    if (main_buttons & 0x10u) report->buttons |= PAPP_BUTTON_Y;
    if (main_buttons & 0x40u) report->buttons |= PAPP_BUTTON_LB;
    if (main_buttons & 0x80u) report->buttons |= PAPP_BUTTON_RB;

    if (center_buttons & 0x04u) report->buttons |= PAPP_BUTTON_SELECT;
    if (center_buttons & 0x08u) report->buttons |= PAPP_BUTTON_START;
    if (center_buttons & 0x10u) report->buttons |= PAPP_BUTTON_GUIDE;
    if (center_buttons & 0x20u) report->buttons |= PAPP_BUTTON_L3;
    if (center_buttons & 0x40u) report->buttons |= PAPP_BUTTON_R3;
    if (share_buttons & 0x01u) report->buttons |= PAPP_BUTTON_SHARE;

    /* Xbox BLE HID descriptors encode the hat clockwise as 1=up through
     * 8=up-left; zero is centered (SDL's Xbox HID mapping uses this range). */
    if (dpad == 1u || dpad == 2u || dpad == 8u)
        report->buttons |= PAPP_BUTTON_UP;
    if (dpad == 2u || dpad == 3u || dpad == 4u)
        report->buttons |= PAPP_BUTTON_RIGHT;
    if (dpad == 4u || dpad == 5u || dpad == 6u)
        report->buttons |= PAPP_BUTTON_DOWN;
    if (dpad == 6u || dpad == 7u || dpad == 8u)
        report->buttons |= PAPP_BUTTON_LEFT;

    /* Use the left stick as a secondary digital D-pad for retro games. */
    if (report->left_x < 12000u) report->buttons |= PAPP_BUTTON_LEFT;
    if (report->left_x > 53500u) report->buttons |= PAPP_BUTTON_RIGHT;
    if (report->left_y < 12000u) report->buttons |= PAPP_BUTTON_UP;
    if (report->left_y > 53500u) report->buttons |= PAPP_BUTTON_DOWN;
    return 0;
}

uint32_t xbox_ble_report_apply_game_controls(uint32_t buttons, int turbo_on)
{
    if (buttons & PAPP_BUTTON_GUIDE) buttons |= PAPP_BUTTON_EXIT;
    if (turbo_on && (buttons & PAPP_BUTTON_X)) buttons |= PAPP_BUTTON_A;
    if (turbo_on && (buttons & PAPP_BUTTON_Y)) buttons |= PAPP_BUTTON_B;
    buttons &= ~(PAPP_BUTTON_X | PAPP_BUTTON_Y | PAPP_BUTTON_GUIDE);
    return buttons;
}

uint32_t xbox_ble_report_apply_nes_controls(uint32_t buttons, int turbo_on)
{
    uint32_t mapped = buttons & ~(PAPP_BUTTON_A | PAPP_BUTTON_B |
                                  PAPP_BUTTON_X | PAPP_BUTTON_Y |
                                  PAPP_BUTTON_GUIDE);
    if (buttons & PAPP_BUTTON_GUIDE) mapped |= PAPP_BUTTON_EXIT;
    if ((buttons & PAPP_BUTTON_A) ||
        (turbo_on && (buttons & PAPP_BUTTON_B)))
        mapped |= PAPP_BUTTON_A;
    if ((buttons & PAPP_BUTTON_X) ||
        (turbo_on && (buttons & PAPP_BUTTON_Y)))
        mapped |= PAPP_BUTTON_B;
    return mapped;
}

int xbox_ble_report_map_has_input_id(const uint8_t *data, size_t length,
                                     uint8_t wanted_id)
{
    if (data == NULL) return 0;
    uint8_t current_id = 0;
    for (size_t i = 0; i < length;) {
        const uint8_t prefix = data[i++];
        if (prefix == 0xfeu) {
            if (i + 2u > length) return 0;
            const size_t long_len = data[i];
            i += 2u;
            if (i + long_len > length) return 0;
            i += long_len;
            continue;
        }
        const uint8_t size_code = prefix & 0x03u;
        const size_t size = size_code == 3u ? 4u : size_code;
        if (i + size > length) return 0;
        uint32_t value = 0;
        for (size_t j = 0; j < size; ++j)
            value |= (uint32_t)data[i + j] << (8u * j);
        i += size;
        const uint8_t type = (prefix >> 2) & 0x03u;
        const uint8_t tag = (prefix >> 4) & 0x0fu;
        if (type == 1u && tag == 8u && size == 1u)
            current_id = (uint8_t)value;
        if (type == 0u && tag == 8u && (value & 1u) == 0u &&
            current_id == wanted_id)
            return 1;
    }
    return 0;
}
