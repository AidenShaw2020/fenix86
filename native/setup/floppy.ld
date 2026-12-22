/* SPDX-License-Identifier: GPL-3.0-or-later */
ENTRY(_start)
SECTIONS {
    . = 0x7c00;
    .text : { *(.text.entry) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.*) }
    .bss : { *(.bss .bss.*) *(COMMON) }
    ASSERT(. <= 0xe800, "diagnostics exceed three floppy tracks")
    /DISCARD/ : { *(.eh_frame*) *(.comment) *(.note*) }
}
