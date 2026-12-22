/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Query and set VBE 1024x768 RGB565, then test both ends of its PCI framebuffer. */
.code16
.text
.globl _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw $0x7b00, %sp
    cld
    movw $0x3fb, %dx
    movb $3, %al
    outb %al, %dx
    sti
    movw $0x4f01, %ax
    movw $0x0117, %cx
    movw $0x8000, %di
    int $0x10
    movb $'1', phase
    cmpw $0x004f, %ax
    jne fail16
    movb $'2', phase
    movw 0x8000, %ax
    andw $0x0081, %ax
    cmpw $0x0081, %ax
    jne fail16
    movb $'3', phase
    cmpw $1024, 0x8012
    jne fail16
    cmpw $768, 0x8014
    jne fail16
    cmpb $16, 0x8019
    jne fail16
    movb $'4', phase
    cmpl $0x100000, 0x8028
    jb fail16
    movw $0x4f02, %ax
    movw $0x4117, %bx
    int $0x10
    movb $'5', phase
    cmpw $0x004f, %ax
    jne fail16
    cli
    inb $0x92, %al
    andb $0xfe, %al
    orb $2, %al
    outb %al, $0x92
    lgdt gdt_pointer
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmp $8, $mode32
fail16:
    movw $0x3f8, %dx
    movb phase, %al
    outb %al, %dx
    movw $failure, %si
1:  lodsb
    testb %al, %al
    jz 2f
    outb %al, %dx
    jmp 1b
2:  hlt
    jmp 2b

.balign 8
gdt: .quad 0, 0x00cf9a000000ffff, 0x00cf92000000ffff
gdt_pointer: .word 23
    .long gdt

.code32
mode32:
    movw $16, %ax
    movw %ax, %ds
    movl 0x8028, %edi
    movl $0x001f001f, (%edi)
    movl $0xf800f800, 0x120000(%edi)
    movl $failure, %esi
    cmpl $0x001f001f, (%edi)
    jne report
    cmpl $0xf800f800, 0x120000(%edi)
    jne report
    movl $success, %esi
report:
    movw $0x3f8, %dx
3:  lodsb
    testb %al, %al
    jz 4f
    outb %al, %dx
    jmp 3b
4:  hlt
    jmp 4b
failure: .asciz "guest VBE 1024x768 RGB565 failed\n"
success: .asciz "guest VBE 1024x768 RGB565 linear framebuffer OK\n"
phase: .byte 0
.org 510
.word 0xaa55
