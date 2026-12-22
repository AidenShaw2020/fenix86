/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Play a 1 kHz square wave through SB16 DMA channel 1 and acknowledge IRQ 5. */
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

    movw $0x8000,%di
    movw $512,%cx
1:  movl $0xe0e0e0e0,%eax
    stosl
    movl $0x20202020,%eax
    stosl
    loop 1b

    movb $5,%al
    outb %al,$0x0a
    outb %al,$0x0c
    xorb %al,%al
    outb %al,$0x02
    movb $0x80,%al
    outb %al,$0x02
    movb $0xff,%al
    outb %al,$0x03
    movb $0x0f,%al
    outb %al,$0x03
    xorb %al,%al
    outb %al,$0x83
    movb $0x59,%al               /* Single mode, auto-init, memory to device, channel 1. */
    outb %al,$0x0b
    movb $1,%al
    outb %al,$0x0a

    movw $0x226,%dx
    outb %al,%dx
    movw $32,%cx
2:  inb $0x80,%al
    loop 2b
    xorb %al,%al
    outb %al,%dx
    movw $0x22e,%dx
3:  inb %dx,%al
    testb $0x80,%al
    jz 3b
    movw $0x22a,%dx
    inb %dx,%al
    cmpb $0xaa,%al
    jne failed
    movw $irq5,0x34
    movw $0,0x36
    inb $0x21,%al
    andb $0xdf,%al
    outb %al,$0x21

    movb $0xd1,%al
    call dsp
    movb $0x41,%al
    call dsp
    movb $0x1f,%al
    call dsp
    movb $0x40,%al               /* 8000 Hz */
    call dsp
    movb $0xc6,%al               /* 8-bit auto-init PCM, output */
    call dsp
    xorb %al,%al                 /* Unsigned mono */
    call dsp
    movb $0xff,%al
    call dsp
    movb $0x0f,%al               /* 4096 samples per DMA block */
    call dsp
    sti
4:  hlt
#ifdef SILENT_SB16
    cmpb $3,irq_count
    jb 4b
#else
    cmpb $0,irq_count
    je 4b
#endif
    movw $pass_text,%si
    jmp report
failed:
    movw $fail_text,%si
report:
    movw $0x3fb,%dx
    movb $3,%al
    outb %al,%dx
    movw $0x3f8,%dx
5:  lodsb
    testb %al,%al
    jz 6f
    outb %al,%dx
    jmp 5b
6:  hlt
    jmp 6b
dsp:
    movw $0x22c,%dx
    movb %al,%ah
7:  inb %dx,%al
    testb $0x80,%al
    jnz 7b
    movb %ah,%al
    outb %al,%dx
    ret
irq5:
    pushw %ax
    pushw %dx
    movw $0x22e,%dx
    inb %dx,%al
#ifdef SILENT_SB16
    incb irq_count
#else
    movb $1,irq_count
#endif
    movb $0x20,%al
    outb %al,$0x20
    popw %dx
    popw %ax
    iret
irq_count: .byte 0
#ifdef SILENT_SB16
pass_text: .asciz "guest SB16 silent DMA completed three blocks\n"
#else
pass_text: .asciz "guest SB16 DMA IRQ OK\n"
#endif
fail_text: .asciz "guest SB16 DSP reset failed\n"
.org 510
.word 0xaa55
