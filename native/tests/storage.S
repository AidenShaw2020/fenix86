/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Boot from a guest hard disk, read from another block, then verify its RAM overlay. */
.code16
.text
.globl _start
_start:
    cli
    xorw %ax,%ax
    movw %ax,%ds
    movw %ax,%es
    movw %ax,%ss
    movw $0x7b00,%sp
    cld
    sti
    movb %dl,drive
    movb $0x42,%ah
    call disk
    jc fail
    cmpl $0x36385242,0x8000
    jne fail

    movl $0x4c445242,0x8000
    movb $0x43,%ah
    call disk
    jc fail
    movl $0,0x8000
    movb $0x42,%ah
    call disk
    jc fail
    cmpl $0x4c445242,0x8000
    jne fail
#ifdef PCI_GAMES
    incb drive
    movb $0x42,%ah
    call disk
    jc fail
    cmpl $0x454d4147,0x8000
    jne fail
    movl $0x594c564f,0x8000
    movb $0x43,%ah
    call disk
    jc fail
    movl $0,0x8000
    movb $0x42,%ah
    call disk
    jc fail
    cmpl $0x594c564f,0x8000
    jne fail
    decb drive
    movb $0x42,%ah
    call disk
    jc fail
    cmpl $0x4c445242,0x8000
    jne fail
    movl $10,packet+8
    movb $0x42,%ah
    call disk
    jc fail
    cmpl $0x41383642,0x8000
    jne fail
    incb drive
    movb $0x42,%ah
    call disk
    jc fail
    cmpl $0x42383642,0x8000
    jne fail
#endif
#ifdef ATA_CROSS_28
    movl $0x0fffffff,packet+8
    movw $2,packet+2
    movb $0x42,%ah
    call disk_request
    jc fail
    cmpl $0x36385242,0x8000
    jne fail
    cmpl $0x48474948,0x8200
    jne fail
#endif
    movw $passed,%si
    call report
    xorw %ax,%ax
    int $0x16
    cmpb $'b',%al
    jne idle
    movw $combined,%si
    call report
#ifdef EHCI_COMPANION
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
    xorw %ax,%ax
    int $0x16
    cmpb $'b',%al
    jne fail
    movl $0,0x8000
    movl $16,packet+8
    movb $0x42,%ah
    call disk
    jc fail
    cmpl $0x36384e43,0x8000
    jne fail
    movw $reconnected,%si
    call report
#endif
    jmp idle
fail:
    movw $failed,%si
    call report
idle:
    hlt
    jmp idle
report:
    movw $0x3fb,%dx
    movb $3,%al
    outb %al,%dx
    movw $0x3f8,%dx
1:  lodsb
    testb %al,%al
    jz 2f
    outb %al,%dx
    jmp 1b
2:  ret
disk:
    movw $1,packet+2
disk_request:
    movb drive,%dl
    movw $packet,%si
    xorb %al,%al
    int $0x13
    ret

.balign 4
packet: .byte 16,0
    .word 1,0x8000,0
#ifdef LARGE_DISK
    .quad 0xfffffff8
#else
    .quad 8
#endif
drive: .byte 0
passed: .asciz "guest disk read and overlay OK\n"
combined: .asciz "guest USB keyboard and disk OK\n"
failed: .asciz "guest disk read or overlay failed\n"
#ifdef EHCI_COMPANION
pressed: .asciz "guest companion Shift held\n"
release: .asciz "guest companion Shift released\n"
reconnected: .asciz "guest companion keyboard reconnected and disk read OK\n"
#endif
.org 510
.word 0xaa55
