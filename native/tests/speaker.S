/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Play a 1 kHz PC-speaker tone from a disposable guest floppy. */
.code16
.text
.globl _start
_start:
    mov $0xb6, %al
    out %al, $0x43
    mov $0xa9, %al
    out %al, $0x42
    mov $0x04, %al
    out %al, $0x42
    in $0x61, %al
    or $3, %al
    out %al, $0x61
    sti
1:  hlt
    jmp 1b
.org 510
.word 0xaa55
