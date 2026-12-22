/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Real-mode forward strings, page splits, protected ROM and overlap. */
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
    movw $0x2f80, %di
    movw $512, %cx
1:  movw %cx, %ax
    stosw
    loop 1b
    movw $0x2f80, %si
    movw $0x5fc0, %di
    movw $0x6a16, 0x5fbe
    movw $0xbef0, 0x63c0
    movw $256, %cx
    rep movsl
    cmpw $0x3380, %si
    jne fail
    cmpw $0x63c0, %di
    jne fail
    testw %cx, %cx
    jne fail
    cmpw $0x6a16, 0x5fbe
    jne fail
    cmpw $0xbef0, 0x63c0
    jne fail
    movw $0x5fc0, %si
    movw $512, %cx
2:  lodsw
    cmpw %cx, %ax
    jne fail
    loop 2b

    /* Propagating LZ-style copy must see bytes written earlier in the REP. */
    movw $0xa55a, 0x4000
    movw $0x4000, %si
    movw $0x4002, %di
    movw $512, %cx
    rep movsw
    cmpw $0xa55a, 0x4400
    jne fail
    std
    movw $0x4400, %si
    movw $0x43fe, %di
    movw $0x1234, (%si)
    movw $512, %cx
    rep movsw
    cld
    cmpw $0x1234, 0x4000
    jne fail

    /* A real mode write to the legacy BIOS ROM must be ignored. */
    movw $0xf000, %ax
    movw %ax, %es
    movb %es:0x100, %bl
    movb %bl, %al
    notb %al
    movb %al, 0x4000
    movw $0x4000, %si
    movw $0x100, %di
    movw $64, %cx
    rep movsb
    cmpb %es:0x100, %bl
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
passed: .asciz "REP strings OK\n"
failed: .asciz "REP strings failed\n"
.org 510
.word 0xaa55
