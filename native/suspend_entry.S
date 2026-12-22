/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ACPI S3 handoff. The bootstrap CPU enters with interrupts masked. */
.text
#ifdef __i386__
.globl _bare_s3_switch, _bare_s3_wake
_bare_s3_switch:
    movl 4(%esp), %eax
    movzwl 8(%esp), %edx
    movzwl 12(%esp), %ecx
    pushl %ebp
    pushl %ebx
    pushl %esi
    pushl %edi
    subl $128, %esp
    movl %esp, (%eax)
    sgdt 0(%esp)
    sidt 8(%esp)
    fnsave 16(%esp)
    movl %cr0, %eax
    movl %eax, 124(%esp)
    wbinvd
    movl %ecx, %eax
    outw %ax, %dx
    /* The firmware may decline sleep. Return through the saved context. */
    movl $0x01000000, %ecx
1:  pause
    decl %ecx
    jnz 1b
    xorl %eax, %eax
    jmp .Lrestore32
_bare_s3_wake:
    movl 4(%esp), %eax
    movl (%eax), %esp
    movl 124(%esp), %eax
    movl %eax, %cr0
    movl $1, %eax
.Lrestore32:
    lgdt 0(%esp)
    lidt 8(%esp)
    frstor 16(%esp)
    addl $128, %esp
    popl %edi
    popl %esi
    popl %ebx
    popl %ebp
    ret
#else
.globl bare_s3_switch, bare_s3_wake
bare_s3_switch:
    pushq %rbp
    pushq %rbx
    pushq %rsi
    pushq %rdi
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    subq $568, %rsp
    movq %rsp, (%rcx)
    sgdt 512(%rsp)
    sidt 528(%rsp)
    fxsave64 (%rsp)
    movq %cr0, %rax
    movq %rax, 544(%rsp)
    movq %cr4, %rax
    movq %rax, 552(%rsp)
    wbinvd
    movl %r8d, %eax
    outw %ax, %dx
    movl $0x01000000, %ecx
1:  pause
    decl %ecx
    jnz 1b
    xorl %eax, %eax
    jmp .Lrestore64
bare_s3_wake:
    movq (%rcx), %rsp
    movq 544(%rsp), %rax
    movq %rax, %cr0
    movq 552(%rsp), %rax
    movq %rax, %cr4
    xorl %eax, %eax
    movw %ax, %fs
    movw %ax, %gs
    movl $1, %eax
.Lrestore64:
    lgdt 512(%rsp)
    lidt 528(%rsp)
    fxrstor64 (%rsp)
    addq $568, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rdi
    popq %rsi
    popq %rbx
    popq %rbp
    ret
#endif


