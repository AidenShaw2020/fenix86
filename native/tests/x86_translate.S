/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Same guest image for the interpreter and translator runs. */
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
    movw $16, %bp
    movw $0x894, %di
    jmp real_block

.balign 32, 0x90
real_block:
    nop
real_value:
    movw $0x7fff, %ax
    movw $1, %bx
    addw %bx, %ax
    pushfw
    popw %dx
    andw $0x8d5, %dx
    cmpw %di, %dx
    jne failed16
    decw %bp
    jnz real_block
    cmpw $0x55, %di
    je protected_setup
    /* Change the immediate in a block that has already run repeatedly. */
    movb $0xff, real_value + 2
    movw $0x55, %di
    movw $16, %bp
    jmp real_block

failed16:
    movw $bad_real, %si
    movw $0x3f8, %dx
1:  lodsb
    testb %al, %al
    jz 2f
    outb %al, %dx
    jmp 1b
2:  hlt
    jmp 2b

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
    movl $16, %ebp
    jmp protected_block

.balign 32, 0x90
protected_block:
    nop
    movl $0x80000000, %eax
    movl $1, %ebx
    subl %ebx, %eax
    pushfl
    popl %edx
    andl $0x8d5, %edx
    cmpl $0x814, %edx
    jne failed32
    cmpl $0x7fffffff, %eax
    jne failed32
    decl %ebp
    jnz protected_block
    movl $16, %ebp
    jmp logical_block

.balign 32, 0x90
logical_block:
    nop
    movl $0x80000000, %ebx
    orl $0x40, %ebx
    xorl %ecx, %ecx
    addl $-1, %ebx
    andl $0x80000001, %ebx
    testl %ebx, %ebx
    /* Opcode 87 is XCHG, so translation must stop before it. */
    xchgl %ebx, %ecx
    pushfl
    popl %edx
    andl $0x8c5, %edx
    cmpl $0x80, %edx
    jne failed32
    cmpl $0x80000001, %ecx
    jne failed32
    cmpl $0, %ebx
    jne failed32
    decl %ebp
    jnz logical_block
    movl $16, %ebp
    jmp inc_dec_block

.balign 32, 0x90
inc_dec_block:
    /* Set a lazy carry and consume it in the next candidate block. */
    cmpl $17, %ebp
    nop
    movl $0x80000000, %eax
    decl %eax
    incl %ebx
    pushfl
    popl %edx
    andl $1, %edx
    jz failed32
    cmpl $0x7fffffff, %eax
    jne failed32
    clc
    movl $0, %ecx
    incl %ecx
    decl %ecx
    jc failed32
    decl %ebp
    jnz inc_dec_block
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

passed: .asciz "guest x86 register blocks and self-modification OK\n"
bad_real:
bad_protected: .asciz "guest x86 register blocks failed\n"
.org 510
.word 0xaa55
