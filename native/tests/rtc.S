/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise the RTC divider, Status C and IRQ8 at the PIC request latch. */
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

    movw $1,%bp
    movw $0x020b,%ax      /* B: periodic interrupt disabled */
    call write_rtc
    movw $0x2b0a,%ax      /* A: 32 Hz */
    call write_rtc
    call read_status
    /* Initialize the slave PIC to discard any pending firmware IRQ8. */
    movb $0x11,%al
    outb %al,$0xa0
    movb $0x70,%al
    outb %al,$0xa1
    movb $0x02,%al
    outb %al,$0xa1
    movb $0x01,%al
    outb %al,$0xa1
    movb $0xfe,%al
    outb %al,$0xa1

    call wait_periods
    call read_status
    cmpb $0x40,%al         /* PF latches even with PIE clear. */
    jne fail
    inb $0xa0,%al
    testb $1,%al
    jnz fail

    call wait_periods
    movw $2,%bp
    call sample_irq
    jz fail
    call acknowledge_irq  /* Consume the PIC request without touching the RTC. */
    call wait_periods
    inb $0xa0,%al
    testb $1,%al
    jnz fail              /* More divider edges cannot rearm the asserted line. */

    movw $3,%bp
    call read_status
    cmpb $0xc0,%al
    jne fail
    call wait_periods
    call sample_irq
    jz fail               /* Reading C rearmed the periodic IRQ. */

    movw $4,%bp
    movw $0x200a,%ax      /* A: no periodic divider tap selected */
    call write_rtc
    call read_status
    cmpb $0xc0,%al
    jne fail
    call acknowledge_irq
    call wait_periods
    call read_status
    testb %al,%al
    jne fail
    inb $0xa0,%al
    testb $1,%al
    jnz fail
    movw $passed,%si
    jmp report
fail:
    movw %bp,%ax
    addb $'0',%al
    movb %al,stage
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
2:  hlt
    jmp 2b
acknowledge_irq:
    movb $0x0c,%al
    outb %al,$0xa0
    inb $0xa0,%al
    retw
write_rtc:
    outb %al,$0x70
    movb %ah,%al
    outb %al,$0x71
    retw
read_status:
    movb $0x0c,%al
    outb %al,$0x70
    inb $0x71,%al
    retw
sample_irq:
    movw $0x420b,%ax
    call write_rtc
    inb $0xa0,%al
    testb $1,%al
    retw
wait_periods:
    movw $0x3cc,%dx
    inl %dx,%eax
    movl %eax,%ebx
3:  inl %dx,%eax
    subl %ebx,%eax
    cmpl $125,%eax
    jb 3b
    retw

passed: .asciz "guest RTC periodic IRQ OK\n"
failed: .ascii "guest RTC fixture failed at check "
stage: .asciz "?\n"
.org 510
.word 0xaa55
