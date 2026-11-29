#ifndef GAME_TOUCH_HIT_H
#define GAME_TOUCH_HIT_H

/* Touch zones of the controls; include after the header that defines PAPP_BUTTON_*. */
#include "game_touch_ui.h"

/* D-pad touch zone: a circle around the centre, eight directions (a diagonal presses two
 * buttons), a small dead zone in the middle. x, y: logical coordinates. */
static inline uint32_t gt_dpad_hit(int x, int y)
{
    const int dx = x - GT_DPAD_CX, dy = y - GT_DPAD_CY;
    const int r = GT_DPAD_HALF + 20;
    if (dx * dx + dy * dy > r * r || dx * dx + dy * dy < 20 * 20) return 0;
    const int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
    uint32_t buttons = 0;
    /* A direction is active while the touch is within 67.5 degrees of it. */
    if (dx > 0 && ay * 1000 < ax * 2414) buttons |= PAPP_BUTTON_RIGHT;
    if (dx < 0 && ay * 1000 < ax * 2414) buttons |= PAPP_BUTTON_LEFT;
    if (dy > 0 && ax * 1000 < ay * 2414) buttons |= PAPP_BUTTON_DOWN;
    if (dy < 0 && ax * 1000 < ay * 2414) buttons |= PAPP_BUTTON_UP;
    return buttons;
}

/* Right stick -> steps of the volume (up +, down -) and of the brightness (right +, left -).
 * The stick must be pushed beyond ~43% of its travel; one step of 5 at once, then (after 400 ms)
 * one per 150 ms while held. `rx`, `ry`: the 16-bit axes of the report (centre 32768, up = small y). Returns 1 on a step. */
static inline int gt_stick_steps(uint16_t rx, uint16_t ry, int64_t now_us, int64_t *next_us,
                                 int *volume_step, int *brightness_step)
{
    *volume_step = 0;
    *brightness_step = 0;
    const int dx = (int)rx - 32768, dy = (int)ry - 32768;
    const int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
    if ((ax > ay ? ax : ay) < 14000) {
        *next_us = 0;
        return 0;
    }
    if (now_us < *next_us) return 0;
    /* A flick gives exactly one step; only a held stick repeats, after a pause of 400 ms. */
    *next_us = now_us + (*next_us == 0 ? 400000 : 150000);
    if (ay > ax) *volume_step = dy < 0 ? 5 : -5;
    else *brightness_step = dx > 0 ? 5 : -5;
    return 1;
}

#endif
