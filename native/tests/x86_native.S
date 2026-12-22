/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise automatically selected register blocks and changed immediates. */
.code16
.text
.globl _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %ss
    movw $0x7b00, %sp
    cld
protected_setup:
    lgdt gdtr
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmpl $8, $protected_start

.balign 8, 0
gdt:
    .quad 0, 0x00cf9a000000ffff, 0x00cf92000000ffff
gdtr:
    .word gdtr - gdt - 1
    .long gdt

.code32
protected_start:
    movw $16, %ax
    movw %ax, %ds
    movw %ax, %ss
    movl $0x7b00, %esp
    movl $20, %ebp
    movl $64, %ebx
    movl $3, %edi
    movl $-54, %esi
    jmp repeat
.balign 32, 0x90
repeat:
    movl %ebx, %eax
    shrl $2, %eax
    xorl %edi, %eax
    negl %eax
factor:
    imull $3, %eax, %edx
    addl %edi, %edx
    jc failed32
    cmpl %esi, %edx
    jne failed32
    /* XCHG must not be mistaken for TEST after a shift. */
    movl %edi, %eax
    shrl %eax
    xchgl %ecx, %edx
    jnc failed32
    decl %ebp
    jnz repeat
    cmpl $-73, %esi
    je success
    movb $4, factor+2
    movl $-73, %esi
    movl $20, %ebp
    jmp repeat
success:
    movl $passed, %esi
    jmp report
failed32:
    movl $bad_protected, %esi
report:
    movw $0x3f8, %dx
3:  lodsb
    testb %al, %al
    jz 4f
    outb %al, %dx
    jmp 3b
4:  hlt
    jmp 4b

passed: .asciz "guest native ALU OK\n"
bad_real:
bad_protected: .asciz "guest native ALU failed\n"
.org 510
.word 0xaa55
