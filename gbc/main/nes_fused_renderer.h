#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* NES 256x240 -> portrait physical panel 480x800, rotated 270 degrees,
 * exact 2x nearest replication, centered vertically. Kept portable so the
 * coordinate/write logic can be checked by host-side contract tests. */
#define NES_FUSED_SRC_W 256u
#define NES_FUSED_SRC_H 240u
#define NES_FUSED_DST_W 480u
#define NES_FUSED_DST_H 800u
#define NES_FUSED_TOP 144u

static inline bool nes_fused_render_source_order(
    const uint8_t *src, uint32_t src_stride, const uint16_t *palette,
    uint16_t *dst, uint32_t dst_stride, uint32_t dst_width,
    uint32_t dst_height)
{
    if (src == 0 || palette == 0 || dst == 0 || src_stride < NES_FUSED_SRC_W ||
        dst_stride < NES_FUSED_DST_W || dst_width < NES_FUSED_DST_W ||
        dst_height < NES_FUSED_TOP + NES_FUSED_SRC_W * 2u) return false;

    for (uint32_t x = 0; x < NES_FUSED_SRC_W; ++x) {
        const uint32_t dy = NES_FUSED_TOP + 2u * x;
        uint16_t *row0 = dst + dy * dst_stride;
        uint16_t *row1 = row0 + dst_stride;
        for (uint32_t y = 0; y < NES_FUSED_SRC_H; ++y) {
            /* The legacy converter masks Nofrendo's packed index to the
             * 64-color NES palette. Keep the fused path pixel-identical. */
            const uint16_t color = palette[src[y * src_stride + x] & 0x3fu];
            const uint32_t dx = NES_FUSED_DST_W - 2u - 2u * y;
            row0[dx] = color;
            row0[dx + 1u] = color;
            row1[dx] = color;
            row1[dx + 1u] = color;
        }
    }
    return true;
}

/* Destination-row traversal gives sequential stores across each LCD row.
 * It is the production fused path; the source-order implementation above is
 * retained as a comparison/reference algorithm. */
static inline bool nes_fused_render_destination_order(
    const uint8_t *src, uint32_t src_stride, const uint16_t *palette,
    uint16_t *dst, uint32_t dst_stride, uint32_t dst_width,
    uint32_t dst_height)
{
    if (src == 0 || palette == 0 || dst == 0 || src_stride < NES_FUSED_SRC_W ||
        dst_stride < NES_FUSED_DST_W || dst_width < NES_FUSED_DST_W ||
        dst_height < NES_FUSED_TOP + NES_FUSED_SRC_W * 2u) return false;

    const uint32_t last_src_row_offset =
        (NES_FUSED_SRC_H - 1u) * src_stride;
    uint32_t packed_palette[64];
    for (uint32_t i = 0; i < 64u; ++i) {
        packed_palette[i] = (uint32_t)palette[i] * 0x00010001u;
    }
    for (uint32_t sx = 0; sx < NES_FUSED_SRC_W; ++sx) {
        const uint32_t dy = NES_FUSED_TOP + 2u * sx;
        uint16_t *row0 = dst + dy * dst_stride;
        uint16_t *row1 = row0 + dst_stride;
        uint32_t *row0_pairs = (uint32_t *)row0;
        const uint8_t *src_pixel = src + last_src_row_offset + sx;
        uint32_t *row1_pairs = (uint32_t *)row1;
        for (uint32_t pair = 0; pair < NES_FUSED_SRC_H; pair += 8u) {
            const uint32_t pair0 = packed_palette[*src_pixel & 0x3fu];
            row0_pairs[pair] = pair0;
            row1_pairs[pair] = pair0;
            src_pixel -= src_stride;

            const uint32_t pair1 = packed_palette[*src_pixel & 0x3fu];
            row0_pairs[pair + 1u] = pair1;
            row1_pairs[pair + 1u] = pair1;
            src_pixel -= src_stride;

            const uint32_t pair2 = packed_palette[*src_pixel & 0x3fu];
            row0_pairs[pair + 2u] = pair2;
            row1_pairs[pair + 2u] = pair2;
            src_pixel -= src_stride;

            const uint32_t pair3 = packed_palette[*src_pixel & 0x3fu];
            row0_pairs[pair + 3u] = pair3;
            row1_pairs[pair + 3u] = pair3;
            src_pixel -= src_stride;

            const uint32_t pair4 = packed_palette[*src_pixel & 0x3fu];
            row0_pairs[pair + 4u] = pair4;
            row1_pairs[pair + 4u] = pair4;
            src_pixel -= src_stride;

            const uint32_t pair5 = packed_palette[*src_pixel & 0x3fu];
            row0_pairs[pair + 5u] = pair5;
            row1_pairs[pair + 5u] = pair5;
            src_pixel -= src_stride;

            const uint32_t pair6 = packed_palette[*src_pixel & 0x3fu];
            row0_pairs[pair + 6u] = pair6;
            row1_pairs[pair + 6u] = pair6;
            src_pixel -= src_stride;

            const uint32_t pair7 = packed_palette[*src_pixel & 0x3fu];
            row0_pairs[pair + 7u] = pair7;
            row1_pairs[pair + 7u] = pair7;
            if (pair + 8u < NES_FUSED_SRC_H) {
                src_pixel -= src_stride;
            }
        }
    }
    return true;
}
