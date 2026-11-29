#include "ines_parser.h"

#include <stdbool.h>
#include <string.h>

#define INES_HEADER_SIZE 16u
#define INES_TRAINER_SIZE 512u
#define INES_PRG_BANK_SIZE 16384u
#define INES_CHR_BANK_SIZE 8192u

static ines_region_t parse_region(const uint8_t *rom, bool nes2)
{
    if (nes2) {
        if ((rom[12] & 0xfcu) != 0) return INES_REGION_UNKNOWN;
        switch (rom[12] & 0x03u) {
        case 0: return INES_REGION_NTSC;
        case 1: return INES_REGION_PAL;
        case 2: return INES_REGION_MULTI;
        case 3: return INES_REGION_DENDY;
        default: return INES_REGION_UNKNOWN;
        }
    }

    /* Legacy iNES defines byte 9 bit 0 as TV system. Treat dirty reserved
     * bits/bytes as ambiguous instead of presenting a guess as certainty. */
    if ((rom[9] & 0xfeu) != 0) return INES_REGION_UNKNOWN;
    for (size_t i = 10; i < INES_HEADER_SIZE; ++i) {
        if (rom[i] != 0) return INES_REGION_UNKNOWN;
    }
    return (rom[9] & 1u) != 0 ? INES_REGION_PAL : INES_REGION_NTSC;
}

int ines_parse_supported(const uint8_t *rom, size_t rom_size,
                         ines_rom_info_t *out_info)
{
    if (rom == NULL || out_info == NULL || rom_size < INES_HEADER_SIZE ||
        memcmp(rom, "NES\x1a", 4) != 0) {
        return -1;
    }

    const uint8_t prg_banks = rom[4];
    const uint8_t chr_banks = rom[5];
    const uint8_t flags6 = rom[6];
    const uint8_t flags7 = rom[7];
    const bool nes2 = (flags7 & 0x0cu) == 0x08u;
    const ines_region_t region = parse_region(rom, nes2);
    uint16_t mapper = (uint16_t)((flags6 >> 4) | (flags7 & 0xf0u));
    if (nes2) {
        /* Nofrendo's NROM loader understands the legacy bank fields. Accept
         * NES 2.0 only when mapper and ROM sizes fit the legacy fields. */
        mapper |= (uint16_t)(rom[8] & 0x0fu) << 8;
        if (rom[8] != 0 || rom[9] != 0) {
            return -2;
        }
    }
    if (mapper > UINT8_MAX ||
        (mapper != 0 && mapper != 1 && mapper != 2 && mapper != 3 &&
         mapper != 4 && mapper != 227) || prg_banks == 0) {
        return -3;
    }
    if (mapper == 0 && ((prg_banks != 1 && prg_banks != 2) || chr_banks > 1)) {
        return -3;
    }
    /* MMC3 test cartridges can expose one 16 KiB PRG image as two 8 KiB
     * banks on its PRG bus. */
    if (mapper == 1 && prg_banks < 2) return -3;
    /* UNROM switches 16 KiB PRG banks; CNROM switches 8 KiB CHR banks. */
    if (mapper == 2 && prg_banks < 2) return -3;
    if (mapper == 3 && chr_banks == 0) return -3;
    if (mapper == 227 && (prg_banks != 32 || chr_banks != 0)) return -3;

    size_t offset = INES_HEADER_SIZE;
    const uint32_t trainer_offset = (flags6 & 0x04u) ? (uint32_t)offset : 0;
    if (flags6 & 0x04u) {
        offset += INES_TRAINER_SIZE;
    }
    const uint32_t prg_offset = (uint32_t)offset;
    const size_t prg_size = (size_t)prg_banks * INES_PRG_BANK_SIZE;
    offset += prg_size;
    const uint32_t chr_offset = (uint32_t)offset;
    const size_t chr_size = (size_t)chr_banks * INES_CHR_BANK_SIZE;
    offset += chr_size;

    if (offset != rom_size || offset > UINT32_MAX) {
        return -4;
    }

    out_info->trainer_offset = trainer_offset;
    out_info->prg_offset = prg_offset;
    out_info->prg_size = (uint32_t)prg_size;
    out_info->chr_offset = chr_offset;
    out_info->chr_size = (uint32_t)chr_size;
    out_info->mapper = (uint8_t)mapper;
    out_info->prg_banks = prg_banks;
    out_info->chr_banks = chr_banks;
    out_info->flags6 = flags6;
    out_info->region = region;
    return 0;
}
