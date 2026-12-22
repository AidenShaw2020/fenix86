/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Verify that unplug releases a held modifier before another keyboard binds. */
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
    sti
    movw $0x3fb,%dx
    movb $3,%al
    outb %al,%dx
    movw $ready,%si
    call report
    movw $10,%bp
next_keyboard:
    xorb %ah,%ah
    int $0x16
    cmpb $'b',%al
    jne failed
    movw $key,%si
    call report
    decw %bp
    jz done
held:
    movb $2,%ah
    int $0x16
    testb $3,%al
    jz held
    movw $pressed,%si
    call report
released:
    movb $2,%ah
    int $0x16
    testb $3,%al
    jnz released
    movw $release,%si
    call report
    jmp next_keyboard
done:
    movw $passed,%si
    jmp finish
failed:
    movw $fail,%si
finish:
    call report
1:  hlt
    jmp 1b
report:
    movw $0x3f8,%dx
2:  lodsb
    testb %al,%al
    jz 3f
    outb %al,%dx
    jmp 2b
3:  ret
ready: .asciz "guest USB hotplug fixture ready\n"
key: .asciz "guest USB hotplug key OK\n"
pressed: .asciz "guest USB hotplug shift held\n"
release: .asciz "guest USB hotplug shift released\n"
passed: .asciz "guest USB hotplug cycle OK\n"
fail: .asciz "guest USB hotplug failed\n"
.org 510
.word 0xaa55
