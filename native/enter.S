/* SPDX-License-Identifier: GPL-3.0-or-later */
.text
#ifdef __i386__
.globl _bare_enter
_bare_enter:
    cli
    cld
    movl 4(%esp), %ecx
    movl 12(%esp), %esp
    andl $-16, %esp
    subl $8, %esp
    movw $(.LgdtEnd - .Lgdt - 1), (%esp)
    movl $.Lgdt, 2(%esp)
    lgdt (%esp)
    addl $8, %esp
    ljmp $8, $.Lsegments
.Lsegments:
    movw $16, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs
    movl %cr0, %eax
    andl $0x7ffffff3, %eax
    movl %eax, %cr0
    fninit
    subl $12, %esp
    pushl %ecx
    call _bare_runtime

.globl _bare_sci_spurious
_bare_sci_spurious:
    movb $2, _bare_sci_pending
    iretl

.globl _bare_sci_irq
_bare_sci_irq:
    movb $1, _bare_sci_pending
    iretl

.globl _bare_fault
_bare_fault:
#else
.globl bare_enter
bare_enter:
    cli
    cld
    movq %r8, %rsp
    andq $-16, %rsp
    subq $16, %rsp
    leaq .Lgdt(%rip), %rax
    movw $(.LgdtEnd - .Lgdt - 1), (%rsp)
    movq %rax, 2(%rsp)
    lgdt (%rsp)
    addq $16, %rsp
    pushq $8
    leaq .Lsegments(%rip), %rax
    pushq %rax
    lretq
.Lsegments:
    movw $16, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    xorw %ax, %ax
    movw %ax, %fs
    movw %ax, %gs
    movq %cr4, %rax
    andq $-129, %rax
    movq %rax, %cr4
    movq %rdx, %cr3
    subq $32, %rsp
    call bare_runtime

.globl bare_sci_spurious
bare_sci_spurious:
    movb $2, bare_sci_pending(%rip)
    iretq

.globl bare_sci_irq
bare_sci_irq:
    movb $1, bare_sci_pending(%rip)
    iretq

.globl bare_svm_timer_irq
bare_svm_timer_irq:
    movb $1, bare_svm_timer_fired(%rip)
    iretq

.globl bare_svm_spurious_irq
bare_svm_spurious_irq:
    iretq

.globl bare_fault
bare_fault:
#endif
    cli
    /* Direct POST/serial byte also works when the C runtime stack is damaged. */
    movw $0x3f8, %dx
    movb $'!', %al
    outb %al, %dx
.Lhalt:
    hlt
    jmp .Lhalt

.section .rdata,"dr"
.p2align 3
.Lgdt:
    .quad 0
#ifdef __i386__
    .quad 0x00cf9a000000ffff
#else
    .quad 0x00209a0000000000
#endif
    .quad 0x00cf92000000ffff
.LgdtEnd:
