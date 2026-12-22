/* SPDX-License-Identifier: GPL-3.0-or-later */
ENTRY(_start)
SECTIONS {
    . = 0x8000;
    .text : { *(.text.entry) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.*) }
    .bss : { *(.bss .bss.*) *(COMMON) }
    ASSERT(. <= (DEFINED(bios_stage_limit) ? bios_stage_limit : 0xa000), "BIOS installer exceeded its stage 2 allocation")
    /DISCARD/ : { *(.eh_frame*) *(.comment) *(.note*) }
}
