#pragma once

#include <stddef.h>
#include <stdint.h>

typedef enum {
    INES_REGION_UNKNOWN = 0,
    INES_REGION_NTSC = 1,
    INES_REGION_PAL = 2,
    INES_REGION_MULTI = 3,
    INES_REGION_DENDY = 4,
} ines_region_t;

typedef struct {
    uint32_t trainer_offset;
    uint32_t prg_offset;
    uint32_t prg_size;
    uint32_t chr_offset;
    uint32_t chr_size;
    uint8_t mapper;
    uint8_t prg_banks;
    uint8_t chr_banks;
    uint8_t flags6;
    ines_region_t region;
} ines_rom_info_t;

/* Validate supported mapper 0/1/2/3/4/227, sizes, and exact file length. */
int ines_parse_supported(const uint8_t *rom, size_t rom_size,
                         ines_rom_info_t *out_info);
