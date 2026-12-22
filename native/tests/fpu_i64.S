/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Verify exact x87 transfers of signed 64-bit integers above binary64 precision. */
.code16
.text
.globl _start
_start:
    cli
    xorw %ax,%ax
    movw %ax,%ds
    movw %ax,%es
    movw %ax,%ss
    movw $0x7b00,%sp
    cld
    fninit
    fldcw cw

    fildq large
    fildq largest
    fxch %st(1)
    fistpq result
    movw $large,%si
    call compare
    fistpq result
    movw $largest,%si
    call compare

    fildq smallest
    fld %st(0)
    fstp %st(1)
    fistpq result
    movw $smallest,%si
    call compare

    fildq negative
    fstpt extended
    fldt extended
    fistpq result
    movw $negative,%si
    call compare

    /* Overwriting a stack slot must not keep the previous integer. */
    fildq negative
    fld1
    fstp %st(1)
    fistpq result
    movw $one,%si
    call compare

    /* Legacy state images store ST(0) first, even when TOP is nonzero. */
    fildq large
    fildq negative
    fld %st(0)
    fstpt extended
    fnsave state
    movw $extended,%si
    movw $(state+14),%di
    movw $10,%cx
    repe cmpsb
    jne fail

    frstor state
    .byte 0x66
    fnsave state
    movw $extended,%si
    movw $(state+28),%di
    movw $10,%cx
    repe cmpsb
    jne fail

    .byte 0x66
    frstor state
    fistpq result
    movw $negative,%si
    call compare
    fistpq result
    movw $large,%si
    call compare

    movw $passed,%si
    jmp report
compare:
    movl result,%eax
    cmpl (%si),%eax
    jne fail
    movl result+4,%eax
    cmpl 4(%si),%eax
    jne fail
    ret
fail:
    movw $failed,%si
report:
    movw $0x3fb,%dx
    movb $3,%al
    outb %al,%dx
    movw $0x3f8,%dx
1:  lodsb
    testb %al,%al
    jz 2f
    outb %al,%dx
    jmp 1b
2:  hlt
    jmp 2b
cw: .word 0x027f
large: .quad 0x5061728301abcdef
largest: .quad 0x7fffffffffffffff
smallest: .quad 0x8000000000000000
negative: .quad 0x9123450123456789
one: .quad 1
result: .quad 0
extended: .space 10
state: .space 108
passed: .asciz "guest x87 signed integer transfers OK\n"
failed: .asciz "guest x87 signed integer transfers FAILED\n"
.org 510
.word 0xaa55
