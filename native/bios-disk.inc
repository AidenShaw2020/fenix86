/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Real-mode disk helpers shared by both boot stages. */

disk_init:
    movb boot_drive, %dl
    movw $0x55aa, %bx
    movb $0x41, %ah
    int $0x13
#ifdef BIOS_SLOT_BOOT
    jc disk_bad
    cmpw $0xaa55, %bx
    jne disk_bad
    testw $1, %cx
    jz disk_bad
#else
    jc disk_geometry
    cmpw $0xaa55, %bx
    jne disk_geometry
    testw $1, %cx
    jz disk_geometry
#endif
    movb $1, disk_extension
    /* Query INT 13h AH=48h bytes_per_sector using scratch at 0x0500 (free low RAM). */
    movw $0x0500, %si
    movw $30, (%si)
    movb $0x48, %ah
    movb boot_drive, %dl
    int $0x13
    jc 1f
    cmpw $4096, 24(%si)
    jne 1f
    movb $1, disk_4k
1:  clc
    ret

#ifndef BIOS_SLOT_BOOT
disk_geometry:
    pushw %es
    movb boot_drive, %dl
    movb $8, %ah
    int $0x13
    popw %es
    jc disk_bad
    andw $0x3f, %cx
    jz disk_bad
    movw %cx, disk_spt
    movzbw %dh, %ax
    incw %ax
    movw %ax, disk_heads
    clc
    ret
#endif

/* Read CX consecutive sectors from disk_lba to ES:BX. Maximum 64 sectors. */
disk_read:
    pushal
    cmpb $0, disk_extension
#ifdef BIOS_SLOT_BOOT
    je disk_read_error
#else
    je disk_read_chs
#endif
    movw %cx, dap_count
    movw %bx, dap_offset
    movw %es, dap_segment
    movl disk_lba, %eax
    movl %eax, dap_lba
    pushw %cx
    movw $dap, %si
    movb boot_drive, %dl
    movb $0x42, %ah
    int $0x13
    popw %cx
    jc disk_done
    cmpw dap_count, %cx
    je disk_done
    jmp disk_read_error

#ifndef BIOS_SLOT_BOOT
disk_read_chs:
    movw %cx, chs_count
    movl disk_lba, %eax
    movl %eax, chs_lba
chs_sector:
    movl chs_lba, %eax
    xorl %edx, %edx
    movzwl disk_spt, %ecx
    divl %ecx
    incw %dx
    movw %dx, %si
    xorl %edx, %edx
    movzwl disk_heads, %ecx
    divl %ecx
    cmpl $1023, %eax
    ja disk_read_error
    movw %si, %cx
    movb %al, %ch
    shrl $2, %eax
    andb $0xc0, %al
    orb %al, %cl
    movb %dl, %dh
    movb boot_drive, %dl
    movw $0x0201, %ax
    int $0x13
    jc disk_done
    addw $512, %bx
    incl chs_lba
    decw chs_count
    jnz chs_sector
    clc
    jmp disk_done
#endif

disk_read_error:
    stc
disk_done:
    popal
    ret

disk_bad:
    stc
    ret

.balign 4
dap:
    .byte 16, 0
dap_count: .word 0
dap_offset: .word 0
dap_segment: .word 0
dap_lba: .quad 0
disk_lba: .long 0
chs_lba: .long 0
chs_count: .word 0
disk_spt: .word 0
disk_heads: .word 0
disk_extension: .byte 0
disk_4k: .byte 0
boot_drive: .byte 0
