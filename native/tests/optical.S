/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Run from a guest floppy and read sector 16 of its secondary-master CD. */
.code16
.text
.globl _start
_start:
    cli
    xor %ax, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    mov $0x7b00, %sp
    cld
    mov $0x173, %dx
    xor %al, %al
    out %al, %dx
    mov $0x176, %dx
    mov $0xa0, %al
    out %al, %dx
    in %dx, %al
    in %dx, %al
    mov $0x171, %dx
    xor %al, %al
    out %al, %dx
    mov $0x174, %dx
    out %al, %dx
    inc %dx
    mov $8, %al
    out %al, %dx
    mov $0x177, %dx
    mov $0xa0, %al
    out %al, %dx
    call drq
    jc fail
    mov $0x170, %dx
    mov $packet, %si
    mov $6, %cx
    rep outsw
    call drq
    jc fail
    mov $0x170, %dx
    mov $0x8000, %di
    mov $1024, %cx
    rep insw
    mov $0x8001, %si
    mov $marker, %di
    mov $5, %cx
    repe cmpsb
    jne fail
    mov $passed, %si
    jmp print
fail:
    mov $failed, %si
print:
    mov $0x3fb, %dx
    mov $3, %al
    out %al, %dx
    mov $0x3f8, %dx
1:  lodsb
    test %al, %al
    jz stop
    out %al, %dx
    jmp 1b
stop:
    hlt
    jmp stop
drq:
    mov $0x177, %dx
    xor %cx, %cx
1:  in %dx, %al
    test $0x80, %al
    jnz 2f
    test $1, %al
    jnz 3f
    test $8, %al
    jnz 4f
2:  loop 1b
3:  stc
    ret
4:  clc
    ret
packet: .byte 0x28,0,0,0,0,16,0,0,1,0,0,0
marker: .ascii "CD001"
passed: .asciz "guest CD read OK\n"
failed: .asciz "guest CD read failed\n"
.org 510
.word 0xaa55
