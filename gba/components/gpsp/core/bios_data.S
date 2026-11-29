
.globl _open_gba_bios_rom
.globl open_gba_bios_rom

.data
_open_gba_bios_rom:
open_gba_bios_rom:
#if GPSP_DIVARM_ZERO_COMPAT
  .incbin "bios/open_gba_bios_divarm_zero_compat.bin"
#else
  .incbin "bios/open_gba_bios.bin"
#endif

#if defined(__linux__) && defined(__ELF__)
  .section .note.GNU-stack,"",%progbits
#endif
