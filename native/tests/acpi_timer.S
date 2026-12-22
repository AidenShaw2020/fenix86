/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Boot in the guest. Keep only IRQ9 unmasked. Two consecutive timer
 * events must wake HLT without any intervening PM register reads. */
.code16
.text
.globl _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ss
    movw $0x7b00, %sp
    movw %ax, %ds
    cld
    movw $irq, 0xa4
    movw %ax, 0xa6
    movb $0x11, %al
    outb %al, $0x20
    outb %al, $0xa0
    movb $0x20, %al
    outb %al, $0x21
    movb $0x28, %al
    outb %al, $0xa1
    movb $4, %al
    outb %al, $0x21
    movb $2, %al
    outb %al, $0xa1
    movb $1, %al
    outb %al, $0x21
    outb %al, $0xa1
    movb $0xfd, %al
    outb %al, $0xa1
    movb $0xfb, %al
    outb %al, $0x21
    movb $0xf1, %al
    outb %al, $0xb2
    movw $0x600, %dx
    movw $1, %ax
    outw %ax, %dx
    movw $0x602, %dx
    outw %ax, %dx
    movw $ready, %si
    call print
    xorw %bx, %bx
    sti
    hlt
    cli
    cmpw $1, %bx
    jne stop
    movw $first, %si
    call print
    sti
    hlt
    cli
    cmpw $2, %bx
    jne stop
    movw $passed, %si
    call print
stop:
    hlt
    jmp stop
irq:
    movw $0x600, %dx
    inw %dx, %ax
    testw $1, %ax
    jz stop
    movw $1, %ax
    outw %ax, %dx
    inw %dx, %ax
    testw $1, %ax
    jnz stop
    incw %bx
    movb $0x20, %al
    outb %al, $0xa0
    outb %al, $0x20
    iret
print:
    movw $0x3f8, %dx
1:  lodsb
    testb %al, %al
    jz 2f
    outb %al, %dx
    jmp 1b
2:  ret
ready: .asciz "guest waiting for PM timer\n"
first: .asciz "guest acknowledged first timer IRQ\n"
passed: .asciz "guest PM timer wake OK\n"
.org 510
.word 0xaa55
