OUTPUT_FORMAT("elf32-littleriscv")
OUTPUT_ARCH(riscv)
ENTRY(app_entry)

SECTIONS
{
    . = 0x4A000000;
    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
    }
    .rodata : { *(.rodata .rodata.*) *(.srodata .srodata.*) }
    _text_end = .;
    . = ALIGN(16);
    _data_start = .;
    .data : { *(.data .data.*) *(.sdata .sdata.*) }
    _data_end = .;
    . = ALIGN(16);
    _bss_start = .;
    .bss (NOLOAD) : { *(.bss .bss.*) *(.sbss .sbss.*) *(COMMON) }
    _bss_end = .;
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.riscv.attributes) *(.debug*) }
}
