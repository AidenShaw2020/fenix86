/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Booted inside the emulated PC. A QMP power-button pulse reaches the
 * outer firmware first. Check that the guest sees it, then acknowledge
 * the W1C bit before the second pulse. */
.code16
.text
.globl _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ss
    movw $0x7b00, %sp
    movw %ax, %ds
    cld
    movw $0x600, %dx
    movw $0x100, %ax
    outw %ax, %dx
    /* Take ownership as an ACPI-aware OS would. */
    movb $0xf1, %al
    outb %al, $0xb2
    movw $ready, %si
    call print
    call button
    movw $first, %si
    call print
    call button
    /* Release ownership. Further pulses must need host confirmation. */
    movb $0xf0, %al
    outb %al, $0xb2
    movw $passed, %si
    call print
stop:
    hlt
    jmp stop
button:
    movw $0x600, %dx
1:  inw %dx, %ax
    testw $0x100, %ax
    jz 1b
    movw $0x100, %ax
    outw %ax, %dx
    inw %dx, %ax
    testw $0x100, %ax
    jnz stop
    ret
print:
    movw $0x3f8, %dx
2:  lodsb
    testb %al, %al
    jz 3f
    outb %al, %dx
    jmp 2b
3:  ret
ready: .asciz "guest waiting for host SCI\n"
first: .asciz "guest cleared first power event\n"
passed: .asciz "guest host SCI delivery OK\n"
.org 510
.word 0xaa55
