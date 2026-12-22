/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Read enough BIOS keystrokes to wrap the native xHCI interrupt ring. */
.code16
.text
.globl _start
_start:
    cli
    xorw %ax,%ax
    movw %ax,%ds
    movw %ax,%ss
    movw $0x7b00,%sp
    cld
    sti
    movw $0x3fb,%dx
    movb $3,%al
    outb %al,%dx
    movw $ready,%si
    call serial

    movw $20,%bx
read:
    xorw %ax,%ax
    int $0x16
    cmpb $'b',%al
    jne fail
    decw %bx
    jnz read
    xorw %ax,%ax
    int $0x16
    cmpb $'B',%al
    jne fail
    movw $3,%bx
repeat:
    xorw %ax,%ax
    int $0x16
    cmpb $'c',%al
    jne fail
    decw %bx
    jnz repeat

    movw $passed,%si
    jmp report
fail:
    movw $failed,%si
report:
    call serial
1:  hlt
    jmp 1b
serial:
    movw $0x3f8,%dx
2:  lodsb
    testb %al,%al
    jz 3f
    outb %al,%dx
    jmp 2b
3:  ret
ready: .asciz "guest USB keyboard fixture ready\n"
passed: .asciz "guest USB keyboard keys OK\n"
failed: .asciz "guest USB keyboard keys failed\n"
.org 510
.word 0xaa55
