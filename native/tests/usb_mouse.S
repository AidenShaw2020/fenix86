/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Read a directly attached USB mouse through the guest PS/2 controller. */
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
    movb $0xd4,%al
    outb %al,$0x64
    movb $0xf4,%al
    outb %al,$0x60
    call mouse_byte
    cmpb $0xfa,%al
    jne fail
    movw $ready,%si
    call serial
    call mouse_byte
    cmpb $8,%al
    jne fail
    call mouse_byte
    cmpb $10,%al
    jne fail
    call mouse_byte
    cmpb $5,%al
    jne fail
    movw $passed,%si
#ifdef MOUSE_HOTPLUG
    call serial
    movw $2,%bp
hotplug_cycle:
    call mouse_byte
    cmpb $9,%al
    jne fail
    call mouse_byte
    testb %al,%al
    jne fail
    call mouse_byte
    testb %al,%al
    jne fail
    movw $held,%si
    call serial
    call mouse_byte
    cmpb $8,%al
    jne fail
    call mouse_byte
    testb %al,%al
    jne fail
    call mouse_byte
    testb %al,%al
    jne fail
    movw $released,%si
    call serial
    decw %bp
    jz hotplug_complete
    jmp hotplug_cycle
hotplug_complete:
    movw $complete,%si
#endif
#ifdef BOTH_INPUT
    call serial
    sti
    xorb %ah,%ah
    int $0x16
    cmpb $'b',%al
    jne fail
    movw $both,%si
#endif
    jmp report
fail:
    movw $failed,%si
report:
    call serial
1:  hlt
    jmp 1b
mouse_byte:
    inb $0x64,%al
    testb $1,%al
    jz mouse_byte
    movb %al,%ah
    inb $0x60,%al
    testb $0x20,%ah
    jz mouse_byte
    ret
serial:
    movw $0x3f8,%dx
2:  lodsb
    testb %al,%al
    jz 3f
    outb %al,%dx
    jmp 2b
3:  ret
ready: .asciz "guest USB mouse fixture ready\n"
passed: .asciz "guest USB mouse movement OK\n"
failed: .asciz "guest USB mouse movement failed\n"
#ifdef MOUSE_HOTPLUG
held: .asciz "guest USB mouse button held\n"
released: .asciz "guest USB mouse button released\n"
complete: .asciz "guest USB mouse hotplug OK\n"
#endif
#ifdef BOTH_INPUT
both: .asciz "guest USB mouse and keyboard OK\n"
#endif
.org 510
.word 0xaa55
