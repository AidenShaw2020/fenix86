/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Write 8 MiB through virtual ATA and check the first batch past the old limit. */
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
    movw $0x8000,%di
    movw $4096,%cx
    movw $0x5aa5,%ax
    rep stosw
write:
    movw $16,packet+2
    movw $0x4300,%ax
    call disk
    jc failed
    addl $16,packet+8
    cmpw $16392,packet+8
    jb write
    movw $16,packet+2
    movw $0x4300,%ax
    call disk
    jc limited
    movl $0,0x8000
    movw $1,packet+2
    movw $0x4200,%ax
    call disk
    jc failed
    cmpl $0x5aa55aa5,0x8000
    jne failed
    movw $expanded,%si
    jmp verify_first
limited:
    movw $limit,%si
verify_first:
    pushw %si
    movw $8,packet+8
    movw $1,packet+2
    movl $0,0x8000
    movw $0x4200,%ax
    call disk
    jc failed
    cmpl $0x5aa55aa5,0x8000
    jne failed
    popw %si
    jmp report
failed:
    movw $failure,%si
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
2:  hlt
    jmp 2b
disk:
    movb drive,%dl
    movw $packet,%si
    int $0x13
    ret

.balign 4
packet: .byte 16,0
        .word 16,0x8000,0
        .quad 8
drive: .byte 0
expanded: .asciz "guest disk overlay capacity expanded OK\n"
limit: .asciz "guest disk overlay capacity default limit OK\n"
failure: .asciz "guest disk overlay capacity FAILED\n"
.org 510
.word 0xaa55
