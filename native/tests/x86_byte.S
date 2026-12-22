/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Check high and low byte registers without changing their neighbors. */
.macro byte_ops
    nop
    movb $0x7f, %ah
    movb $1, %bh
    addb %bh, %ah
    xorb %al, %bh
    andb $0x83, %ah
    testb %ah, %ah
    xchgb %ah, %bl
.endm
.macro expect_regs bad
    cmpl $0x1122dd44, %eax
    jne \bad
    cmpl $0xaabb4580, %ebx
    jne \bad
.endm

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
    movw $12, %bp
real_loop:
    movl $0x11223344, %eax
    movl $0xaabbccdd, %ebx
    jmp real_block
.balign 32, 0x90
real_block:
    byte_ops
    pushfw
    popw %dx
    andw $0x8c5, %dx
    cmpw $0x80, %dx
    jne bad16
    expect_regs bad16
    decw %bp
    jnz real_loop
    lgdt gdtr
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmpl $8, $protected_start

bad16:
    movw $failed, %si
    movw $0x3f8, %dx
1:  lodsb
    testb %al, %al
    jz 2f
    outb %al, %dx
    jmp 1b
2:  hlt
    jmp 2b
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
    movl $12, %ebp
protected_loop:
    movl $0x11223344, %eax
    movl $0xaabbccdd, %ebx
    jmp protected_block
.balign 32, 0x90
protected_block:
    byte_ops
    pushfl
    popl %edx
    andl $0x8c5, %edx
    cmpl $0x80, %edx
    jne bad32
    expect_regs bad32
    decl %ebp
    jnz protected_loop
    movl $passed, %esi
    jmp report
bad32:
    movl $failed, %esi
report:
    movw $0x3f8, %dx
3:  lodsb
    testb %al, %al
    jz 4f
    outb %al, %dx
    jmp 3b
4:  hlt
    jmp 4b
passed: .asciz "guest x86 byte registers and flags OK\n"
failed: .asciz "guest x86 byte registers and flags failed\n"
.org 510
.word 0xaa55
