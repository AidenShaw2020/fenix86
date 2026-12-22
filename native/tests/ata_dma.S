/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Boot with PIO, then drive virtual PCI IDE bus mastering directly. */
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
    movw $packet,%si
    movb $0x42,%ah
    int $0x13
    jc fail
    jmp stage_two

fail:
    movw $failed,%si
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
2:  cli
    hlt
    jmp 2b
.balign 4
packet: .byte 16,0
    .word 2,0x7e00,0
    .quad 1
failed: .asciz "guest IDE DMA failed\n"
passed: .asciz "guest IDE DMA read, write, errors and reset OK\n"
.org 510
.word 0xaa55

.set BM, 0xc000
.set PRD, 0x5000

stage_two:
    cli
    movl $0x80000000,%ebx
find:
    movl %ebx,%eax
    call select_pci
    inl %dx,%eax
    cmpl $0x70108086,%eax
    je found
    addl $0x100,%ebx
    cmpl $0x80010000,%ebx
    jb find
    jmp fail
found:
    movl %ebx,%eax
    orb $8,%al
    call select_pci
    inl %dx,%eax
    testl $0x8000,%eax
    jz fail
    movl %ebx,%eax
    orb $0x20,%al
    call select_pci
    movl $BM+1,%eax
    outl %eax,%dx
    movl %ebx,%eax
    orb $4,%al
    call select_pci
    movw $5,%ax
    outw %ax,%dx

    movw $0x1f6,%dx
    movb $0xe0,%al
    outb %al,%dx
    incw %dx
    movb $0xec,%al
    outb %al,%dx
    inb %dx,%al
    testb $8,%al
    jz fail
    movw $0x9000,%di
    movw $0x1f0,%dx
    movw $256,%cx
    rep insw
    testw $0x100,0x9062
    jz fail
    movw $0x1f1,%dx
    movb $3,%al
    outb %al,%dx
    incw %dx
    movb $0x22,%al
    outb %al,%dx
    movw $0x1f7,%dx
    movb $0xef,%al
    outb %al,%dx
    inb %dx,%al
    testb $1,%al
    jnz fail
    call init_pic
    call clear_bm
    sti

    movl $0x6000,PRD
    movl $256,PRD+4
    movl $0x6400,PRD+8
    movl $0x80000300,PRD+12
    movw $BM+4,%dx
    movl $PRD,%eax
    outl %eax,%dx
    movw $0x0802,%ax
    call lba28
    movb $0xc8,%al
    outb %al,%dx
    movw $BM,%dx
    movb $9,%al
    outb %al,%dx
    call wait_irq
    cmpb $1,irqs
    jne fail
    call verify_ok
    cmpl $0x36385242,0x6000
    jne fail
    cmpl $0x54494c50,0x6400
    jne fail
    cmpl $0x21415441,0x6500
    jne fail

    movl $0x6500,PRD
    movl $0x80000200,PRD+4
    movl $0x36544952,0x6500
    movw $0x0901,%ax
    call lba48
    movb $0x35,%al
    outb %al,%dx
    movw $BM,%dx
    movb $1,%al
    outb %al,%dx
    call wait_irq
    cmpb $2,irqs
    jne fail
    call verify_ok

    movl $0x6600,PRD
    movw $0x0901,%ax
    call lba48
    movw $BM,%dx
    movb $9,%al            /* Host starts before the ATA command. */
    outb %al,%dx
    movw $0x1f7,%dx
    movb $0x25,%al
    outb %al,%dx
    call wait_irq
    cmpb $3,irqs
    jne fail
    call verify_ok
    cmpl $0x36544952,0x6600
    jne fail

    movl $0x20000,PRD
    movl $0x80000000,PRD+4 /* A zero count represents 64 KiB. */
    movw $0x0880,%ax
    call lba28
    movb $0xc8,%al
    outb %al,%dx
    movw $BM,%dx
    movb $9,%al
    outb %al,%dx
    call wait_irq
    cmpb $4,irqs
    jne fail
    call verify_ok
    movw $0x2000,%ax
    movw %ax,%es
    cmpl $0x36385242,%es:0
    jne fail
    cmpl $0x36544952,%es:0x200
    jne fail
    cmpl $0x34364e45,%es:0xfe00
    jne fail
    movl $0x80000200,PRD+4

    movl $0x1ff00,PRD      /* Crossing a 64 KiB boundary must fail. */
    movw $0x0801,%ax
    call lba28
    movb $0xc8,%al
    outb %al,%dx
    movw $BM,%dx
    movb $9,%al
    outb %al,%dx
    call wait_irq
    cmpb $5,irqs
    jne fail
    cmpb $6,%al
    jne fail
    testb $1,ata_status
    jz fail
    call clear_bm

    movw $0x0801,%ax
    call lba28
    movb $0xc8,%al         /* Queue without START, then reset the drive. */
    outb %al,%dx
    movw $0x3f6,%dx
    movb $4,%al
    outb %al,%dx
    xorb %al,%al
    outb %al,%dx
    movw $BM,%dx
    movb $9,%al
    outb %al,%dx
    movw $BM+2,%dx
    inb %dx,%al
    andb $7,%al
    cmpb $1,%al
    jne fail
    cmpb $5,irqs
    jne fail
    call clear_bm
    movw $passed,%si
    jmp report

select_pci:
    movw $0xcf8,%dx
    outl %eax,%dx
    movw $0xcfc,%dx
    retw

lba48:
    pushw %ax
    movw $0x1f2,%dx
    xorb %al,%al
    outb %al,%dx
    incw %dx
    outb %al,%dx
    incw %dx
    outb %al,%dx
    incw %dx
    outb %al,%dx
    popw %ax
lba28:
    movw $0x1f2,%dx
    outb %al,%dx           /* Count in AL, low LBA in AH. */
    incw %dx
    movb %ah,%al
    outb %al,%dx
    incw %dx
    xorb %al,%al
    outb %al,%dx
    incw %dx
    outb %al,%dx
    addw $2,%dx
    retw

/* Poll for the completion event, then let the interpreter take IRQ14. */
wait_irq:
    movw $BM+2,%dx
    movl $200000,%ecx
3:  inb %dx,%al
    testb $4,%al
    jnz 4f
    decl %ecx
    jnz 3b
    jmp fail
4:  movw $2048,%cx
5:  loop 5b
    andb $7,%al
    retw
verify_ok:
    cmpb $4,%al
    jne fail
    testb $0x89,ata_status
    jnz fail
clear_bm:
    movw $BM,%dx
    xorb %al,%al
    outb %al,%dx
    addw $2,%dx
    movb $6,%al
    outb %al,%dx
    inb %dx,%al
    testb $7,%al
    jnz fail
    retw

init_pic:
    movw $irq14,0x1d8
    movw $0,0x1da
    movb $0x11,%al
    outb %al,$0x20
    outb %al,$0xa0
    movb $8,%al
    outb %al,$0x21
    movb $0x70,%al
    outb %al,$0xa1
    movb $4,%al
    outb %al,$0x21
    movb $2,%al
    outb %al,$0xa1
    movb $1,%al
    outb %al,$0x21
    outb %al,$0xa1
    movb $0xfb,%al
    outb %al,$0x21
    movb $0xbf,%al
    outb %al,$0xa1
    retw
irq14:
    pushw %ax
    pushw %dx
    movw $0x1f7,%dx
    inb %dx,%al
    movb %al,ata_status
    incb irqs
    movb $0x20,%al
    outb %al,$0xa0
    outb %al,$0x20
    popw %dx
    popw %ax
    iretw
irqs: .byte 0
ata_status: .byte 0
.org 1536
