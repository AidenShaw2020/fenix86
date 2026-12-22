/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise the bundled BIOS, including its legacy APM power-off route. */
.code16
.text
.globl _start
_start:
    movw $0x5301, %ax
    xorw %bx, %bx
    int $0x15
    movw $0x530e, %ax
    xorw %bx, %bx
    movw $0x0102, %cx
    int $0x15
    movw $0x5307, %ax
    movw $1, %bx
    movw $3, %cx
    int $0x15
    cli
1:  hlt
    jmp 1b
.org 510
.word 0xaa55
