#ifndef GAME_MENU_CONFIRM_H
#define GAME_MENU_CONFIRM_H

/* A modal YES / NO question over the in-game menu, the same in every emulator.
 *
 * Include it after waveshare_game_hw.h and game_touch_ui.h (GT_* colours). The caller passes a
 * function that returns the pressed buttons as GM_* bits (pad, on-screen pad and the MENU touch
 * all count; each emulator maps its own input layer). NO is selected first, so a stray press never
 * confirms: A / START takes the highlighted answer, B / MENU answers NO, LEFT / RIGHT / UP / DOWN
 * move the highlight, and the two buttons can be tapped directly. The menu font has only A-Z, 0-9,
 * space and %, so the texts must stick to those. */

#include <stdbool.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define GM_UP    0x01u
#define GM_DOWN  0x02u
#define GM_LEFT  0x04u
#define GM_RIGHT 0x08u
#define GM_OK    0x10u
#define GM_BACK  0x20u

typedef uint32_t (*game_menu_confirm_input_fn)(void);

/* Game OS starts an overlay through a wrapper that waits for a busy framebuffer. */
#ifndef GM_OVERLAY_BEGIN
#define GM_OVERLAY_BEGIN() waveshare_game_hw_menu_overlay_begin()
#endif

#define GM_BOX_X 200u
#define GM_BOX_Y 150u
#define GM_BOX_W 400u
#define GM_BOX_H 190u
#define GM_BTN_Y 262u
#define GM_BTN_W 140u
#define GM_BTN_H 44u
#define GM_NO_X  240u
#define GM_YES_X 420u

static inline void game_menu_confirm_button(uint32_t x, const char *label, bool selected)
{
    waveshare_game_hw_menu_round_rect(x, GM_BTN_Y, GM_BTN_W, GM_BTN_H, 10,
                                      selected ? GT_ACCENT : GT_BORDER);
    waveshare_game_hw_menu_round_rect(x + 2u, GM_BTN_Y + 2u, GM_BTN_W - 4u, GM_BTN_H - 4u, 8,
                                      selected ? GT_PLATE : GT_PANEL);
    const uint32_t width = waveshare_game_hw_menu_text_width(label, 18);
    waveshare_game_hw_menu_text(x + (GM_BTN_W - width) / 2u, GM_BTN_Y + 12u, label,
                                selected ? GT_ACCENT : GT_TEXT, 18);
}

static inline void game_menu_confirm_centered(uint32_t y, const char *text, uint32_t color,
                                              uint8_t size)
{
    const uint32_t width = waveshare_game_hw_menu_text_width(text, size);
    waveshare_game_hw_menu_text(400u - width / 2u, y, text, color, size);
}

static inline bool game_menu_confirm(const char *question, const char *consequence,
                                     game_menu_confirm_input_fn read_input)
{
    bool yes = false;   /* NO is the default answer */
    uint32_t previous = read_input != NULL ? read_input() : 0u;
    /* Arrays: the Game OS variant of the call may report up to five touches, the OTA ones one. */
    uint16_t tx[5] = {0}, ty[5] = {0};
    uint8_t tcount = 0;
    bool touch_was_down = waveshare_game_hw_touch_read(tx, ty, &tcount) == ESP_OK && tcount != 0;

    for (;;) {
        if (GM_OVERLAY_BEGIN() != ESP_OK) return false;
        waveshare_game_hw_menu_round_rect(GM_BOX_X, GM_BOX_Y, GM_BOX_W, GM_BOX_H, 18, GT_BORDER);
        waveshare_game_hw_menu_round_rect(GM_BOX_X + 4u, GM_BOX_Y + 4u, GM_BOX_W - 8u,
                                          GM_BOX_H - 8u, 15, GT_PANEL);
        game_menu_confirm_centered(GM_BOX_Y + 30u, question, GT_TEXT, 18);
        game_menu_confirm_centered(GM_BOX_Y + 66u, consequence, GT_MUTED, 16);
        game_menu_confirm_button(GM_NO_X, "NO", !yes);
        game_menu_confirm_button(GM_YES_X, "YES", yes);
        if (waveshare_game_hw_menu_overlay_present() != ESP_OK) return false;
        vTaskDelay(pdMS_TO_TICKS(60));

        const uint32_t buttons = read_input != NULL ? read_input() : 0u;
        const uint32_t rising = buttons & ~previous;
        previous = buttons;
        if (rising & (GM_LEFT | GM_UP)) yes = false;
        if (rising & (GM_RIGHT | GM_DOWN)) yes = true;
        if (rising & GM_BACK) return false;
        if (rising & GM_OK) return yes;

        tcount = 0;
        const bool touch_ok = waveshare_game_hw_touch_read(tx, ty, &tcount) == ESP_OK;
        const bool touch_down = touch_ok && tcount != 0;
        if (touch_down && !touch_was_down && ty[0] >= GM_BTN_Y && ty[0] < GM_BTN_Y + GM_BTN_H) {
            if (tx[0] >= GM_NO_X && tx[0] < GM_NO_X + GM_BTN_W) return false;
            if (tx[0] >= GM_YES_X && tx[0] < GM_YES_X + GM_BTN_W) return true;
        }
        touch_was_down = touch_down;
    }
}

#endif
