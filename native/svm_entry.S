/* SPDX-License-Identifier: GPL-3.0-or-later */
.text
.globl bare_svm_enter
/* x64 ABI: RCX = guest VMCB PA, RDX = guest regs, R8B = host IF,
 * R9 = host auxiliary save area PA. */
bare_svm_enter:
    pushq %rbx
    pushq %rbp
    pushq %rsi
    pushq %rdi
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    pushq %rdx
    pushq %r9

    clgi
    movq %r9, %rax
    vmsave
    movq %rcx, %rax
    vmload
    /* Leave a 16-byte aligned 512-byte host FXSAVE area. */
    subq $520, %rsp
    fxsave64 (%rsp)
    fxrstor64 112(%rdx)
    testb %r8b, %r8b
    jz .Lload_guest
    sti
.Lload_guest:
    movq   0(%rdx), %rcx
    movq  16(%rdx), %rbx
    movq  24(%rdx), %rbp
    movq  32(%rdx), %rsi
    movq  40(%rdx), %rdi
    movq  48(%rdx), %r8
    movq  56(%rdx), %r9
    movq  64(%rdx), %r10
    movq  72(%rdx), %r11
    movq  80(%rdx), %r12
    movq  88(%rdx), %r13
    movq  96(%rdx), %r14
    movq 104(%rdx), %r15
    movq   8(%rdx), %rdx
    /* The VMCB switches RAX and RSP. VMEXIT restores the host stack. */
    vmrun
    cli

    /* VMEXIT restored the host RAX that held the guest VMCB address. */
    vmsave
    movq 520(%rsp), %rax
    vmload
    movq 528(%rsp), %rax
    fxsave64 112(%rax)
    fxrstor64 (%rsp)
    addq $536, %rsp
    movq %rcx,   0(%rax)
    movq %rdx,   8(%rax)
    movq %rbx,  16(%rax)
    movq %rbp,  24(%rax)
    movq %rsi,  32(%rax)
    movq %rdi,  40(%rax)
    movq %r8,   48(%rax)
    movq %r9,   56(%rax)
    movq %r10,  64(%rax)
    movq %r11,  72(%rax)
    movq %r12,  80(%rax)
    movq %r13,  88(%rax)
    movq %r14,  96(%rax)
    movq %r15, 104(%rax)

    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rdi
    popq %rsi
    popq %rbp
    popq %rbx
    stgi
    retq

/* Position-independent code copied to a page of the fixed SVM probe. */
.section .rdata,"dr"
.globl bare_svm_sys_code
.globl bare_svm_sys_resume
.globl bare_svm_sys_blocked
.globl bare_svm_sys_end
bare_svm_sys_code:
    movq %fs:0, %r8
    movq %gs:0, %r9

    xorl %edx, %edx
    movl $0xc0000100, %ecx   /* FS.base */
    movl $0x7920, %eax
    wrmsr
    movl $0xc0000101, %ecx   /* GS.base */
    movl $0x7930, %eax
    wrmsr
    movl $0xc0000082, %ecx   /* LSTAR */
    movl $0x7860, %eax
    wrmsr
    movl $0x176, %ecx        /* SYSENTER_EIP */
    movl $0x7870, %eax
    wrmsr
    outb %al, $0xf4
bare_svm_sys_resume:
    movq %fs:0, %r8
    movq %gs:0, %r9
    swapgs
    movq %gs:0, %r11
    swapgs
    xorl %r14d, %r14d
    xorl %r15d, %r15d
    str %r14w
    sldt %r15w

    movl $0xc0000082, %ecx
    rdmsr
    shlq $32, %rdx
    orq %rax, %rdx
    movq %rdx, %r10
    movl $0x176, %ecx
    rdmsr
    shlq $32, %rdx
    orq %rax, %rdx
    movq %rdx, %r13

    movl $0x1b, %ecx        /* IA32_APIC_BASE must exit through the bitmap. */
bare_svm_sys_blocked:
    rdmsr
    hlt
bare_svm_sys_end:
