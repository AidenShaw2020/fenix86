/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise live 16-bit segment reloads with RAM, aliases and split pages. */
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
    movb $2, %al
    outb %al, $0x92
    lgdt gdtr
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmp $8, $protected_start

.balign 8, 0
gdt:
    .quad 0, 0x009a000000ffff, 0x0092000000ffff
data_desc:
    .quad 0x0092050000ffff
gdtr:
    .word gdtr - gdt - 1
    .long gdt
split:
    .word 31
    .long 0x1fe4
selector:
    .word 24

protected_start:
    movw $16, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw $selector+4, %bp
    movw $0x410, %si
    movw -4(%bp), %es
    movw $0x1234, %es:(%si)
    movb $6, data_desc+4
    movw -4(%bp), %es
    movw $0x5678, %es:(%si)
    movb $5, data_desc+4
    movw -4(%bp), %es
    cmpw $0x1234, %es:(%si)
    jne fail

    /* Identity map the first 4 MiB except for two adjacent pages and
     * an alias of the GDT. Page tables are in conventional RAM. */
    movw $16, %ax
    movw %ax, %es
    movw $0x4000, %di
    xorl %eax, %eax
    movw $1024, %cx
    rep stosl
    movl $0x5003, 0x4000
    movl $3, %eax
    movw $1024, %cx
1:  stosl
    addl $0x1000, %eax
    loop 1b
    movl $0x9003, 0x5004
    movl $0xb003, 0x5008
    movl $0x7003, 0x500c
    movl $0x4000, %eax
    movl %eax, %cr3
    movl %cr0, %eax
    orl $0x80000000, %eax
    movl %eax, %cr0

    movw $12, %cx
2:  movw -4(%bp), %es
    movw %es:(%si), %ax
    cmpw $0x1234, %ax
    jne fail
    loop 2b
    movb $6, data_desc+4-0x4000
    movw -4(%bp), %es
    cmpw $0x5678, %es:(%si)
    jne fail

    /* Read the selector across a page boundary before reusing the two
     * physical pages for the descriptor itself. */
    movb $24, 0x1fff
    movb $0, 0x2000
    movw $0x1ff7, %bp
    movw 8(%bp), %es
    cmpw $0x5678, %es:(%si)
    jne fail
    movw $selector+4, %bp

    /* Selector 24 now straddles the two noncontiguous physical pages. */
    movl $0x0000ffff, 0x1ffc
    movl $0x00009205, 0x2000
    lgdt split
    movw -4(%bp), %es
    cmpw $0x1234, %es:(%si)
    jne fail
    movw $passed, %si
    jmp report
fail:
    movw $failed, %si
report:
    movw $0x3f8, %dx
3:  lodsb
    testb %al, %al
    jz 4f
    outb %al, %dx
    jmp 3b
4:  hlt
    jmp 4b
passed: .asciz "Segment test OK\n"
failed: .asciz "Segment test failed\n"
.org 510
.word 0xaa55
