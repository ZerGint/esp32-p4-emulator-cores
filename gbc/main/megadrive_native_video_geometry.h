#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t source_x, source_y, source_width, source_height;
    uint32_t logical_x, logical_y, logical_width, logical_height;
    uint32_t physical_x, physical_y, physical_width, physical_height;
} md_native_video_roi_t;

static inline bool md_native_video_geometry(uint32_t image_width,
                                             uint32_t image_height,
                                             uint32_t stride_pixels,
                                             uint32_t viewport_x,
                                             uint32_t viewport_y,
                                             uint32_t viewport_width,
                                             uint32_t viewport_height,
                                             md_native_video_roi_t *roi)
{
    const uint32_t lcd_width = 480u, lcd_height = 800u;
    const uint32_t logical_width = 800u, logical_height = 480u;
    if (roi == NULL || image_width == 0 || image_height == 0 ||
        stride_pixels < image_width || viewport_width == 0 ||
        viewport_height == 0 || viewport_x > image_width ||
        viewport_y > image_height ||
        viewport_width > image_width - viewport_x ||
        viewport_height > image_height - viewport_y ||
        viewport_width > logical_width / 2u ||
        viewport_height > logical_height / 2u) return false;

    const uint32_t output_width = viewport_width * 2u;
    const uint32_t output_height = viewport_height * 2u;
    const uint32_t logical_x = (logical_width - output_width) / 2u;
    const uint32_t logical_y = (logical_height - output_height) / 2u;
    const uint32_t physical_x = lcd_width - logical_y - output_height;
    const uint32_t physical_y = logical_x;
    if (physical_x > lcd_width || physical_y > lcd_height ||
        output_height > lcd_width - physical_x ||
        output_width > lcd_height - physical_y) return false;

    *roi = (md_native_video_roi_t){
        .source_x = viewport_x, .source_y = viewport_y,
        .source_width = viewport_width, .source_height = viewport_height,
        .logical_x = logical_x, .logical_y = logical_y,
        .logical_width = output_width, .logical_height = output_height,
        .physical_x = physical_x, .physical_y = physical_y,
        .physical_width = output_height, .physical_height = output_width,
    };
    return true;
}

static inline bool md_native_video_source_valid(
    uint32_t image_width, uint32_t image_height, uint32_t stride_pixels,
    size_t buffer_size_bytes, uint32_t viewport_x, uint32_t viewport_y,
    uint32_t viewport_width, uint32_t viewport_height)
{
    if (image_width == 0 || image_width > 320u || image_height == 0 ||
        image_height > 240u || stride_pixels < image_width ||
        stride_pixels > 4096u) return false;
    const uint64_t last_pixel =
        (uint64_t)(image_height - 1u) * stride_pixels + image_width;
    if (last_pixel > SIZE_MAX / sizeof(uint16_t) ||
        last_pixel * sizeof(uint16_t) > buffer_size_bytes) return false;
    md_native_video_roi_t roi;
    return md_native_video_geometry(image_width, image_height, stride_pixels,
                                    viewport_x, viewport_y, viewport_width,
                                    viewport_height, &roi);
}

static inline bool md_native_video_map_pixel(const md_native_video_roi_t *roi,
                                              uint32_t source_x,
                                              uint32_t source_y,
                                              uint32_t scale_x,
                                              uint32_t scale_y,
                                              uint32_t *physical_x,
                                              uint32_t *physical_y)
{
    if (roi == NULL || physical_x == NULL || physical_y == NULL ||
        source_x >= roi->source_width || source_y >= roi->source_height ||
        scale_x >= 2u || scale_y >= 2u) return false;
    const uint32_t lx = roi->logical_x + source_x * 2u + scale_x;
    const uint32_t ly = roi->logical_y + source_y * 2u + scale_y;
    if (lx >= 800u || ly >= 480u) return false;
    *physical_x = 479u - ly;
    *physical_y = lx;
    return *physical_x < 480u && *physical_y < 800u;
}
