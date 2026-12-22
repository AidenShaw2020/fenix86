/* SPDX-License-Identifier: GPL-3.0-or-later */
.code16
.text
.globl _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %ss
    movw $0x7b00, %sp
    movb $0x13, %al
    int $0x10
    cld
    movb $2, %al
    outb %al, $0x92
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
idtr:
    .word 15 * 8 - 1
    .long 0x12000

.code32
protected_start:
    movw $16, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movl $0x7b00, %esp
    movl $0x10000, %edi
    xorl %eax, %eax
    movl $1024, %ecx
    rep stosl
    movl $0x11003, 0x10000
    movl $3, %eax
    movl $1024, %ecx
1:  stosl
    addl $0x1000, %eax
    loop 1b
    movl $0xa0003, 0x11028
    movl $0x9001, 0x11024
    movl $0x7fffffff, 0x4000
    movl $0x12340000, 0x4004
    movl $63, 0x9000
    movw $page_fault, 0x12070
    movw $8, 0x12072
    movl $0x8e00, 0x12074
    lidt idtr
    movl $0x10000, %eax
    movl %eax, %cr3
    movl %cr0, %eax
    orl $0x80010000, %eax
    movl %eax, %cr0

    /* Overflow, preserved carry and a dirty bit on the first write. */
    movl $0x4000, %esi
    stc
    incl (%esi)
    jnc fail
    jno fail
    jns fail
    cmpl $0x80000000, (%esi)
    jne fail
    testb $0x40, 0x11010
    jz fail
    clc
    decw 4(%esi)
    jc fail
    jns fail
    cmpl $0x1234ffff, 4(%esi)
    jne fail

    /* This low virtual address is MMIO. The VGA byte must be changed. */
    movl $0xa000, %esi
    movl $0x11223344, (%esi)
    incw (%esi)
    cmpl $0x11223345, (%esi)
    jne fail

    /* Write into the current instruction-fetch line through an INC. */
    jmp code_line
.balign 32, 0x90
code_line:
    incw modified + 1
modified:
    movl $0x11223344, %eax
    cmpl $0x11223345, %eax
    jne fail

    /* Carry into the next page exercises the split read and write. */
    movl $0x0012ffff, 0x4ffe
    incl 0x4ffe
    cmpl $0x00130000, 0x4ffe
    jne fail

    /* A supervisor write to a read-only page faults with CR0.WP set. */
    movl $0x9000, %esi
    cmpl $63, (%esi)
    jne fail
    stc
faulting:
    decl (%esi)
    jmp fail
resumed:
    jnc fail
    cmpl $63, (%esi)
    jne fail
    movl $passed, %esi
    jmp report

page_fault:
    cmpl $3, (%esp)
    jne fail
    cmpl $faulting, 4(%esp)
    jne fail
    movl %cr2, %eax
    cmpl %esi, %eax
    jne fail
    movl $resumed, 4(%esp)
    addl $4, %esp
    iret

fail:
    movl $failed, %esi
report:
    movw $0x3f8, %dx
2:  lodsb
    testb %al, %al
    jz 3f
    outb %al, %dx
    jmp 2b
3:  hlt
    jmp 3b
passed: .asciz "RMW test OK\n"
failed: .asciz "RMW test bad\n"
.org 510
.word 0xaa55
