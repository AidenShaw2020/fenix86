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

    /* Map two nonadjacent RAM pages and a low alias of the VGA aperture. */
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
    movl $0x4003, 0x11008
    movl $0x6003, 0x1100c
    movl $0xa0003, 0x11028
    movl $0x1234abcd, 0x4004
    movw $0xbbaa, 0x4ffe
    movw $0xccdd, 0x6000

    movl $0x12000, %edi
    xorl %eax, %eax
    movl $30, %ecx
    rep stosl
    movw $page_fault, 0x12070
    movw $8, 0x12072
    movl $0x8e00, 0x12074
    lidt idtr

    movl $0x10000, %eax
    movl %eax, %cr3
    movl %cr0, %eax
    orl $0x80000000, %eax
    movl %eax, %cr0

    movl $0x2000, %esi
    movl $1, %ecx
    movl $16, %ebp
read_ram:
    movl (%esi,%ecx,4), %eax
    cmpl $0x1234abcd, %eax
    jne fail
    movl $0x11220000, %eax
    movw (%esi,%ecx,4), %ax
    cmpl $0x1122abcd, %eax
    jne fail
    decl %ebp
    jnz read_ram

    movl $0x2ffe, %esi
    movl (%esi), %eax
    cmpl $0xccddbbaa, %eax
    jne fail
    /* Warm the VGA mapping and read the device through a paged alias. */
    movl $0xa000, %esi
    movl $0x71593eca, (%esi)
    movl (%esi), %eax
    cmpl $0x71593eca, %eax
    jne fail
    movl $0x11220000, %eax
    movw 2(%esi), %ax
    cmpl $0x11227159, %eax
    jne fail

    /* Invalidate a previously readable mapping and check the fault path. */
    movl $0x2004, %esi
    movl $0, 0x11008
    invlpg (%esi)
    movl $0xdeadbeef, %edx
faulting:
    movl (%esi), %edx
    jmp fail
resumed:
    cmpl $0xdeadbeef, %edx
    jne fail
    movl $passed, %esi
    jmp report

page_fault:
    cmpl $0, (%esp)
    jne fail
    cmpl $faulting, 4(%esp)
    jne fail
    movl %cr2, %eax
    cmpl $0x2004, %eax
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

passed: .asciz "MOV test OK\n"
failed: .asciz "MOV test failed\n"
.org 510
.word 0xaa55
