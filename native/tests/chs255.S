/* SPDX-License-Identifier: GPL-3.0-or-later */
.code16
.text
.globl _start
_start:
    cli
    xorw %ax,%ax
    movw %ax,%ss
    movw $0x7b00,%sp
    movw %ax,%ds
    sti
    movb %dl,drive
    movb $8,%ah
    int $0x13
    jc fail
    cmpb $254,%dh
    jne fail
    andb $63,%cl
    cmpb $63,%cl
    jne fail
    xorw %ax,%ax
    movw %ax,%es
    movw $0x700,%bx
    movw $0x0201,%ax
    movw $1,%cx
    movb $200,%dh
    movb drive,%dl
    int $0x13
    jc fail
    cmpl $0x31325343,%es:0x700
    jne fail
    movw $passed,%si
    jmp report
fail:
    movw $failed,%si
report:
    movw $0x3fb,%dx
    movb $3,%al
    outb %al,%dx
    movw $0x3f8,%dx
    cld
next:
    lodsb
    testb %al,%al
    jz end
    outb %al,%dx
    jmp next
end:
    cli
    hlt
    jmp end
drive: .byte 0
passed: .asciz "translated CHS 255 read OK\n"
failed: .asciz "translated CHS 255 read FAILED\n"
.org 446
.byte 0x80,1,1,0,7,254,0x7f,0xff
.long 63, 512 * 255 * 63 - 63
.org 510
.word 0xaa55
