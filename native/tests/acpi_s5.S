/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Request virtual PM1 S5 from inside the guest, without a host button. */
.code16
.text
.globl _start
_start:
    cli
    movb $0xf1, %al
    outb %al, $0xb2
    movw $0x604, %dx
    movw $0x2001, %ax
    outw %ax, %dx
1:  hlt
    jmp 1b
.org 510
.word 0xaa55
