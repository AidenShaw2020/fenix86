/* SPDX-License-Identifier: GPL-3.0-or-later */
.code16
.text
.globl _start
_start:
    cli
    xorw %ax,%ax
    movw %ax,%ds
    movw %ax,%ss
    movw $0x7b00,%sp
    cld
    movw $0x3fb,%dx
    movb $3,%al
    outb %al,%dx
    movb $0xa8,%al
    outb %al,$0x64
    movb $0xf4,%al
    call mouse_command
    movw $legacy_ready,%si
    call serial
    movw $legacy_move,%si
    movw $3,%cx
    call expect_packet

    movb $0xf5,%al
    call mouse_command
    movw $wheel_commands,%si
    movw $7,%cx
1:  lodsb
    call mouse_command
    loop 1b
    call mouse_byte
    cmpb $3,%al
    jne fail
    movb $0xf4,%al
    call mouse_command
    movw $ready,%si
    call serial
    movw $wheel_up,%si
    movw $4,%cx
    call expect_packet
    movw $up_ok,%si
    call serial
    movw $wheel_down,%si
    movw $4,%cx
    call expect_packet
    movw $passed,%si
    jmp report
fail:
    movw $failed,%si
report:
    call serial
2:  hlt
    jmp 2b

mouse_command:
    movb %al,%bl
    movb $0xd4,%al
    outb %al,$0x64
    movb %bl,%al
    outb %al,$0x60
    call mouse_byte
    cmpb $0xfa,%al
    jne fail
    ret

expect_packet:
    call mouse_byte
    cmpb (%si),%al
    jne fail
    incw %si
    loop expect_packet
    ret

mouse_byte:
    inb $0x64,%al
    movb %al,%ah
    andb $0x21,%al
    cmpb $0x21,%al
    jne mouse_byte
    inb $0x60,%al
    ret

serial:
    movw $0x3f8,%dx
3:  lodsb
    testb %al,%al
    jz 4f
    outb %al,%dx
    jmp 3b
4:  ret

wheel_commands: .byte 0xf3, 200, 0xf3, 100, 0xf3, 80, 0xf2
legacy_move: .byte 8, 10, 5
wheel_up: .byte 8, 0, 0, 0xff
wheel_down: .byte 8, 0, 0, 1
legacy_ready: .asciz "guest legacy PS/2 mouse ready\n"
ready: .asciz "guest PS/2 wheel ready\n"
up_ok: .asciz "guest PS/2 wheel up OK\n"
passed: .asciz "guest PS/2 wheel OK\n"
failed: .asciz "guest PS/2 wheel failed\n"
.org 510
.word 0xaa55
