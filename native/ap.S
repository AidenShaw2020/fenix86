/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifdef __i386__
#define SYMBOL(name) _##name
#define PROTECTED_SELECTOR 8
#else
#define SYMBOL(name) name
#define PROTECTED_SELECTOR 24
#endif

.section .rdata,"dr"
.p2align 4
.globl SYMBOL(bare_ap_begin), SYMBOL(bare_ap_end), SYMBOL(bare_ap_offsets)
SYMBOL(bare_ap_begin):
.code16
    cli
    cld
    /* S3 firmware may use a nonzero IP for the same physical entry.
     * Establish the page-relative CS before accessing any embedded data.
     * Use CS overrides until the protected-mode data descriptors are live. */
    .byte 0xea
    .word .LapCanonical - SYMBOL(bare_ap_begin)
.LapSegment: .word 0
.LapCanonical:
    movw %cs, %ax
    movzwl %ax, %ebx
    shll $4, %ebx
    lgdtl %cs:(.LapGdtr - SYMBOL(bare_ap_begin))
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmpl *%cs:(.LapFar32 - SYMBOL(bare_ap_begin))

.code32
.Lap32:
    movw $16, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs
    movl %cr0, %eax
    andl $-13, %eax
    orl $0x22, %eax
    movl %eax, %cr0
    fninit
#ifdef __i386__
    movl (.LapStack - SYMBOL(bare_ap_begin))(%ebx), %esp
    andl $-16, %esp
    subl $12, %esp
    pushl (.LapSlot - SYMBOL(bare_ap_begin))(%ebx)
    call *(.LapEntry - SYMBOL(bare_ap_begin))(%ebx)
#else
    movl $0x620, %eax
    movl %eax, %cr4
    movl (.LapRoot - SYMBOL(bare_ap_begin))(%ebx), %eax
    movl %eax, %cr3
    movl $0xc0000080, %ecx
    rdmsr
    orl $0x100, %eax
    wrmsr
    movl %cr0, %eax
    orl $0x80000000, %eax
    movl %eax, %cr0
    ljmpl *(.LapFar64 - SYMBOL(bare_ap_begin))(%ebx)

.code64
.Lap64:
    movq (.LapStack - SYMBOL(bare_ap_begin))(%rbx), %rsp
    andq $-16, %rsp
    movq (.LapSlot - SYMBOL(bare_ap_begin))(%rbx), %rcx
    subq $32, %rsp
    call *(.LapEntry - SYMBOL(bare_ap_begin))(%rbx)
#endif

.p2align 3
.LapGdt:
    .quad 0
#ifdef __i386__
    .quad 0x00cf9a000000ffff
#else
    .quad 0x00209a0000000000
#endif
    .quad 0x00cf92000000ffff
    .quad 0x00cf9a000000ffff
.LapGdtEnd:
.LapGdtr:
    .word .LapGdtEnd - .LapGdt - 1
.LapGdtBase:
    .long 0
.LapFar32:
    .long 0
    .word PROTECTED_SELECTOR
.LapFar64:
    .long 0
    .word 8
.p2align 3
.LapRoot: .long 0
.p2align 3
.LapStack: .quad 0
.LapEntry: .quad 0
.LapSlot: .quad 0
SYMBOL(bare_ap_end):

.p2align 2
SYMBOL(bare_ap_offsets):
    .long .LapGdtBase - SYMBOL(bare_ap_begin)
    .long .LapGdt - SYMBOL(bare_ap_begin)
    .long .LapFar32 - SYMBOL(bare_ap_begin)
    .long .Lap32 - SYMBOL(bare_ap_begin)
    .long .LapFar64 - SYMBOL(bare_ap_begin)
#ifdef __i386__
    .long 0
#else
    .long .Lap64 - SYMBOL(bare_ap_begin)
#endif
    .long .LapRoot - SYMBOL(bare_ap_begin)
    .long .LapStack - SYMBOL(bare_ap_begin)
    .long .LapEntry - SYMBOL(bare_ap_begin)
    .long .LapSlot - SYMBOL(bare_ap_begin)
    .long .LapSegment - SYMBOL(bare_ap_begin)
