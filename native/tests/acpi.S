/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Verify that guest SeaBIOS installed its ACPI root and that fixed I/O works. */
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

    movw $0xe000,%bx
find_rsdp:
    movw %bx,%es
    cmpl $0x20445352,%es:0
    jne next
    cmpl $0x20525450,%es:4
    je verify_rsdp
next:
    incw %bx
    jnz find_rsdp
    jmp fail
verify_rsdp:
    xorw %di,%di
    xorb %al,%al
    movw $20,%cx
1:  addb %es:(%di),%al
    incw %di
    loop 1b
    testb %al,%al
    jne fail
    cmpl $0,%es:16
    je fail

    movw $0x608,%dx
    inl %dx,%eax
    movl %eax,%ebx
    movw $1000,%cx
2:  inl %dx,%eax
    cmpl %ebx,%eax
    jne enable_sci
    loop 2b
    jmp fail
enable_sci:
    movw $0xb2,%dx
    movb $0xf1,%al
    outb %al,%dx
    movw $0x604,%dx
    inw %dx,%ax
    testw $1,%ax
    jz fail
    movw $passed,%si
    jmp report
fail:
    movw $failed,%si
report:
    movw $0x3fb,%dx
    movb $3,%al
    outb %al,%dx
    movw $0x3f8,%dx
3:  lodsb
    testb %al,%al
    jz 4f
    outb %al,%dx
    jmp 3b
4:  hlt
    jmp 4b
passed: .asciz "guest ACPI tables and PM I/O OK\n"
failed: .asciz "guest ACPI fixture failed\n"
.org 510
.word 0xaa55
