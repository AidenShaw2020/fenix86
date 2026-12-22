/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise the firmware queries used by the NT5 HAL on a virtual P6. */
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
    movl $1,%eax
    cpuid
    andl $0x0f00,%eax
    cmpl $0x0600,%eax
    jne fail
    movl $0x8b,%ecx
    xorl %eax,%eax
    xorl %edx,%edx
    wrmsr
    movl $1,%eax
    cpuid
    movl $0x8b,%ecx
    rdmsr
    orl %edx,%eax
    jnz fail
    movl $0x17,%ecx
    rdmsr
    orl %edx,%eax
    jnz fail
    movl $0x1b,%ecx
    rdmsr
    testl %edx,%edx
    jnz fail
    cmpl $0xfee00100,%eax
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
1:  lodsb
    testb %al,%al
    jz 2f
    outb %al,%dx
    jmp 1b
2:  hlt
    jmp 2b
passed: .asciz "guest NT5 CPU firmware queries OK\n"
failed: .asciz "guest NT5 CPU firmware queries failed\n"
.org 510
.word 0xaa55
