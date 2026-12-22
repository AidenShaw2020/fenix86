/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A raw port string must not be mistaken for a SeaBIOS APM request. */
.code16
.text
.globl _start
_start:
    cli
    movw $0x8900, %dx
    .irp ch,83,104,117,116,100,111,119,110
    movb $\ch, %al
    outb %al, %dx
    .endr
1:  hlt
    jmp 1b
.org 510
.word 0xaa55
