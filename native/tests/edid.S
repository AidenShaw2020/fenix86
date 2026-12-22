/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Read the guest monitor through VBE/DDC and verify its EDID checksums. */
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
    movw $0x3fb,%dx
    movb $3,%al
    outb %al,%dx
    xorw %dx,%dx
    movw $0x8000,%di
    call read
    jne missing
    cmpl $0xffffff00,0x8000
    jne missing
    cmpl $0x00ffffff,0x8004
    jne missing
    movw $0x8000,%si
    call checksum
    jne fail
    cmpb $1,0x807e
    ja fail
    jb product
    movw $1,%dx
    movw $0x8080,%di
    call read
    jne fail
    movw $0x8080,%si
    call checksum
    jne fail
    cmpb $0,0x8080
    je fail
product:
    movw $product_id,%si
    call serial
    movw 0x800a,%bx
    movw $4,%cx
    movw $0x3f8,%dx
1:  rolw $4,%bx
    movb %bl,%al
    andb $15,%al
    addb $'0',%al
    cmpb $'9',%al
    jbe 2f
    addb $7,%al
2:  outb %al,%dx
    loop 1b
    movb $10,%al
    outb %al,%dx
    movw $success,%si
    jmp report
missing:
    movw $unavailable,%si
    jmp report
fail:
    movw $failed,%si
report:
    call serial
3:  hlt
    jmp 3b
read:
    movw $0x4f15,%ax
    movw $1,%bx
    xorw %cx,%cx
    int $0x10
    cmpw $0x004f,%ax
    ret
checksum:
    movw $128,%cx
    xorb %al,%al
4:  addb (%si),%al
    incw %si
    loop 4b
    testb %al,%al
    ret
serial:
    movw $0x3f8,%dx
5:  lodsb
    testb %al,%al
    jz 6f
    outb %al,%dx
    jmp 5b
6:  ret
product_id: .asciz "guest EDID product "
success: .asciz "guest EDID checksum OK\n"
unavailable: .asciz "guest EDID unavailable\n"
failed: .asciz "guest EDID checksum failed\n"
.org 510
.word 0xaa55
