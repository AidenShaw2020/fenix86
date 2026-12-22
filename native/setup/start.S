/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Booted inside the Fenix86 guest. Load three tracks below the 64 KiB DMA boundary. */
.code16
.section .text.entry,"ax"
.globl _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ss
    movl $0x7c00, %esp
    movw %ax, %ds
    movw %ax, %es
    sti
    movw $0x7e00, %bx
    movw $0x0211, %ax
    movw $2, %cx
    xorw %dx, %dx
    int $0x13
    jc bad
    movw $0xa000, %bx
    movw $0x0212, %ax
    movw $1, %cx
    movw $0x100, %dx
    int $0x13
    jc bad
    movw $0xc400, %bx
    movw $0x0212, %ax
    movw $0x0101, %cx
    xorw %dx, %dx
    int $0x13
    jc bad
    movw $0x13, %ax
    int $0x10
    cli
    cld
    inb $0x92, %al
    orb $2, %al
    andb $0xfe, %al
    outb %al, $0x92
    lgdt gdt_ptr
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmp $8, $enter32
bad:
    movw $0x0e45, %ax
    int $0x10
    cli
    hlt
    jmp bad
.balign 8
gdt: .quad 0, 0x00cf9a000000ffff, 0x00cf92000000ffff
gdt_ptr: .word 23
    .long gdt
.balign 8
idt: .zero 64
    .word timer, 8, 0x8e00, 0
idt_ptr: .word 71
    .long idt
.code32
timer:
    pushl %eax
    incl ticks
    movb $0x20, %al
    outb %al, $0x20
    popl %eax
    iretl
enter32:
    movw $16, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movl $0x7000, %esp
    lidt idt_ptr
    /* Keep only the guest timer interrupt. Poll the input controller. */
    movb $0xfe, %al
    outb %al, $0x21
    movb $0xff, %al
    outb %al, $0xa1
    movb $0x36, %al
    outb %al, $0x43
    xorb %al, %al
    outb %al, $0x40
    outb %al, $0x40
    sti
    call diagnostic_main
.org 499
    .byte 0, 0  /* Host supplies Debug mode and Ethernet attachment. */
.org 510
.word 0xaa55
