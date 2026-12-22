/* SPDX-License-Identifier: GPL-3.0-or-later */
/* IA-32 cdecl. Keep the shared 8-byte register slots used by the PC model.
 * The guest is restricted to legacy modes. ESP and EIP belong to the VMCS. */
.text
.intel_syntax noprefix
.globl _vmx_run
_vmx_run:
    push ebx
    push ebp
    push esi
    push edi
    mov ecx, [esp + 20]
    push ecx
    mov eax, 0x6c14
    vmwrite eax, esp
    jbe .Lfail
    lea ebx, [.Lexit]
    mov eax, 0x6c16
    vmwrite eax, ebx
    jbe .Lfail
    cmp dword ptr [esp + 28], 0
    mov eax, [ecx]
    mov edx, [ecx + 16]
    mov ebx, [ecx + 24]
    mov ebp, [ecx + 40]
    mov esi, [ecx + 48]
    mov edi, [ecx + 56]
    mov ecx, [ecx + 8]
    jne .Lresume
    vmlaunch
    jmp .Lfail
.Lresume:
    vmresume
.Lfail:
    mov eax, 1
    jmp .Lreturn
.Lexit:
    push ecx
    mov ecx, [esp + 4]
    mov [ecx], eax
    pop eax
    mov [ecx + 8], eax
    mov [ecx + 16], edx
    mov [ecx + 24], ebx
    mov [ecx + 40], ebp
    mov [ecx + 48], esi
    mov [ecx + 56], edi
    xor eax, eax
.Lreturn:
    pop ecx
    pop edi
    pop esi
    pop ebp
    pop ebx
    ret

/* Field-width encoding 01 is the only one with a separate high half. */
.globl _vmx_vmread
_vmx_vmread:
    mov ecx, [esp + 4]
    xor edx, edx
    vmread eax, ecx
    and ecx, 0x6001
    cmp ecx, 0x2000
    jne 1f
    mov ecx, [esp + 4]
    inc ecx
    vmread edx, ecx
1:  ret

.globl _vmx_vmwrite
_vmx_vmwrite:
    mov ecx, [esp + 4]
    mov edx, [esp + 12]
    vmwrite ecx, edx
    jbe .Lstatus
    and ecx, 0x6001
    cmp ecx, 0x2000
    jne 1f
    mov ecx, [esp + 4]
    inc ecx
    mov edx, [esp + 16]
    vmwrite ecx, edx
    jmp .Lstatus
1:  xor eax, eax
    ret
.globl _vmx_vmxon
_vmx_vmxon:
    mov ecx, [esp + 4]
    vmxon [ecx]
    jmp .Lstatus
.globl _vmx_vmclear
_vmx_vmclear:
    mov ecx, [esp + 4]
    vmclear [ecx]
    jmp .Lstatus
.globl _vmx_vmptrld
_vmx_vmptrld:
    mov ecx, [esp + 4]
    vmptrld [ecx]
    jmp .Lstatus
.globl _vmx_invept
_vmx_invept:
    mov ecx, [esp + 4]
    mov edx, [esp + 12]
    invept ecx, [edx]
    jmp .Lstatus
.globl _vmx_vmxoff
_vmx_vmxoff:
    vmxoff
.Lstatus:
    setbe al
    movzx eax, al
    ret

.globl _bare_svm_timer_irq
_bare_svm_timer_irq:
    mov byte ptr [_bare_svm_timer_fired], 1
    iretd
.globl _bare_svm_spurious_irq
_bare_svm_spurious_irq:
    iretd

/* Save the host stack pointer beyond the aligned FXSAVE buffer. VMEXIT
 * restores ESP, while EAX (guest) lives in the VMCB. */
.globl _bare_svm_enter
_bare_svm_enter:
    push ebx
    push ebp
    push esi
    push edi
    mov edx, esp
    and esp, -16
    sub esp, 528
    mov [esp + 512], edx
    clgi
    mov eax, [edx + 32]
    vmsave
    mov eax, [edx + 20]
    vmload
    fxsave [esp]
    cmp byte ptr [edx + 28], 0
    mov edx, [edx + 24]
    fxrstor [edx + 112]
    je 1f
    sti
1:  mov ecx, [edx]
    mov ebx, [edx + 16]
    mov ebp, [edx + 24]
    mov esi, [edx + 32]
    mov edi, [edx + 40]
    mov edx, [edx + 8]
    vmrun
    cli
    vmsave
    mov eax, [esp + 512]
    mov eax, [eax + 32]
    vmload
    mov eax, [esp + 512]
    mov eax, [eax + 24]
    fxsave [eax + 112]
    fxrstor [esp]
    mov esp, [esp + 512]
    mov [eax], ecx
    mov [eax + 8], edx
    mov [eax + 16], ebx
    mov [eax + 24], ebp
    mov [eax + 32], esi
    mov [eax + 40], edi
    pop edi
    pop esi
    pop ebp
    pop ebx
    stgi
    ret
