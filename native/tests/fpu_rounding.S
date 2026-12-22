/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Verify the four guest x87 rounding modes through the freestanding runtime. */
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
    fninit

    /* Keep A20 enabled while testing ordinary and split-page m32 loads. */
    inb $0x92,%al
    orb $2,%al
    andb $0xfe,%al
    outb %al,$0x92
    movl $0x3fc00000,0x9004       /* 1.5 */
    movl $0xc0200000,0x8ffe       /* -2.5 spans two pages */
    flds 0x9004
    fmuls 0x8ffe
    fstps result
    cmpl $0xc0700000,result       /* -3.75 */
    jne fail
    flds 0x8ffe
    fadds 0x9004
    fstps result
    cmpl $0xbf800000,result       /* -1.0 */
    jne fail

    movw $cases,%si
    movw $(cases_end-cases)/18,%cx
sample:
    fldcw (%si)
    fldl 2(%si)
    frndint
    fstpl result
    movl result,%eax
    cmpl 10(%si),%eax
    jne fail
    movl result+4,%eax
    cmpl 14(%si),%eax
    jne fail
    addw $18,%si
    loop sample
    movw $passed,%si
    jmp report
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

/* Default exception masks and 53-bit precision. */
.macro sample_case mode, source, expected
    .word 0x027f | (\mode << 10)
    .double \source
    .double \expected
.endm
cases:
    sample_case 0, 1.5, 2.0
    sample_case 0, 2.5, 2.0
    sample_case 0, -1.5, -2.0
    sample_case 0, -0.5, -0.0
    sample_case 0, 4503599627370495.5, 4503599627370496.0
    sample_case 1, -0.125, -1.0
    sample_case 1, 2.75, 2.0
    sample_case 2, 0.125, 1.0
    sample_case 2, -0.125, -0.0
    sample_case 2, -2.75, -2.0
    sample_case 3, -0.75, -0.0
    sample_case 3, 3.75, 3.0
    sample_case 3, 9007199254740992.0, 9007199254740992.0
cases_end:
result: .quad 0
passed: .asciz "guest x87 integral rounding OK\n"
failed: .asciz "guest x87 integral rounding FAILED\n"
.org 510
.word 0xaa55
