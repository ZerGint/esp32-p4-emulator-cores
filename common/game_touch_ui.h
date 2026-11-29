#ifndef GAME_TOUCH_UI_H
#define GAME_TOUCH_UI_H

/* Shared by Game OS (PAPP emulators) and the OTA emulators (SNES, Mega Drive, GBA, GBC):
 *  - the colour theme of the user (NVS "p4_ui" / "ui_theme", same table and order as the
 *    XiaoZhi firmware ui_theme.h and game_os/main/ui_theme.c: keep the three identical);
 *  - the geometry of the touch controls (logical 800x480 coordinates). */

#include <stdint.h>

#include "nvs.h"

typedef struct {
    uint32_t bg, bar, card, surface, surface2;
    uint32_t accent, accent_dim, accent_deep, track;
    uint32_t text, muted, dim, on_accent;
} gt_palette_t;

static const gt_palette_t k_gt_themes[] = {
    /* Blue night */
    {0x071421, 0x10263B, 0x1B2B43, 0x163149, 0x20384B, 0x35C5F4, 0x1E4D6B, 0x1678AA, 0x2A4A66,
     0xF2F7FF, 0x9DB2C7, 0x60758A, 0x0B1726},
    /* Sunset */
    {0x1A0F12, 0x2B1A1E, 0x3A2429, 0x2F1D22, 0x45292E, 0xFF8A4C, 0x7A3E22, 0xD9622B, 0x5A3A36,
     0xFFF3EC, 0xC9A9A0, 0x8A6B66, 0x1A0F12},
    /* Emerald */
    {0x06150F, 0x0E2A20, 0x173A2D, 0x102B21, 0x1F4A3A, 0x36D9A0, 0x1F6B52, 0x1FA377, 0x2E5A4A,
     0xEEFBF5, 0x9FC4B5, 0x5F8576, 0x06150F},
    /* Graphite */
    {0x0E0F12, 0x1A1C21, 0x25282F, 0x1E2025, 0x30343C, 0x7CE0A3, 0x2F6B4B, 0x4DB57A, 0x3A3F48,
     0xF1F3F5, 0xA3A9B3, 0x6B717B, 0x0E0F12},
};
#define GT_THEME_COUNT ((int)(sizeof(k_gt_themes) / sizeof(k_gt_themes[0])))

/* The theme is read once (the first call after NVS is ready) and stays until the next boot. */
static inline const gt_palette_t *gt_theme(void)
{
    static const gt_palette_t *active;
    if (active != NULL) return active;
    int32_t index = 0;
    nvs_handle_t handle;
    const esp_err_t err = nvs_open("p4_ui", NVS_READONLY, &handle);
    if (err == ESP_OK) {
        if (nvs_get_i32(handle, "ui_theme", &index) != ESP_OK) index = 0;
        nvs_close(handle);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        return &k_gt_themes[0];  /* NVS not ready yet: try again next time */
    }
    if (index < 0 || index >= GT_THEME_COUNT) index = 0;
    active = &k_gt_themes[index];
    return active;
}

/* "Volume / brightness stick control": the right stick changes the volume (up / down) and the
 * brightness (left / right) while a game runs. Stored by Game OS Settings > System in NVS
 * "p4_ui" / "stick_vb" (1 = on, the default). */
static inline int gt_stick_nvs_load(void)
{
    int32_t value = 1;
    nvs_handle_t handle;
    if (nvs_open("p4_ui", NVS_READONLY, &handle) == ESP_OK) {
        if (nvs_get_i32(handle, "stick_vb", &value) != ESP_OK) value = 1;
        nvs_close(handle);
    }
    return value != 0;
}

/* What the menus and the touch controls were hard-coded to (Blue night), by role. */
#define GT_BORDER (gt_theme()->accent_deep)  /* rims, panel borders */
#define GT_PANEL (gt_theme()->surface)       /* panel / button fill */
#define GT_PLATE (gt_theme()->bar)           /* selected row plate */
#define GT_ACCENT (gt_theme()->accent)       /* selected item, focus */
#define GT_TEXT (gt_theme()->text)
#define GT_MUTED (gt_theme()->muted)

/* ---------------------------------------------------------------- touch layout (800x480) */
/* D-pad, twice the former size: 168 x 168 px, arms 56 px wide, centre (112, 336). */
#define GT_DPAD_CX 112
#define GT_DPAD_CY 336
#define GT_DPAD_HALF 84
#define GT_DPAD_ARM 56
/* Face buttons: 1.5x the former radius (24 -> 36); the touch zone is a little wider. */
#define GT_FACE_R 36
#define GT_FACE_HIT_R 40
/* Four-button diamond (SNES, NES with turbo): centre and distance to the buttons. */
#define GT_DIAMOND_CX 688
#define GT_DIAMOND_CY 352
#define GT_DIAMOND_OFF 72
/* Two-button pair (GBA, GBC, NES): A above B at the right edge of the screen. */
#define GT_COL_X 756
#define GT_PAIR_A_X GT_COL_X
#define GT_PAIR_A_Y 312
#define GT_PAIR_B_X GT_COL_X
#define GT_PAIR_B_Y 392
/* Mega Drive A / B / C: a column at the right edge. */
#define GT_MD_A_X GT_COL_X
#define GT_MD_B_X GT_COL_X
#define GT_MD_C_X GT_COL_X
#define GT_MD_A_Y 270
#define GT_MD_B_Y 352
#define GT_MD_C_Y 434
/* L / R shoulder tiles (SNES, GBA). */
#define GT_SHOULDER_L_X 604
#define GT_SHOULDER_R_X 704
#define GT_SHOULDER_Y 180
#define GT_SHOULDER_W 92
#define GT_SHOULDER_H 42


static inline int gt_in_circle(int x, int y, int cx, int cy, int r)
{
    return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r;
}

#endif
