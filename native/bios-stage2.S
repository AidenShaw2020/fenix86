/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "bios.h"

.set CONTROL, 0x6000
.set MODE, 0x6200
.set BOUNCE_SEG, 0x1000
.set BOUNCE_SECTORS, 64
.set MANIFEST_LBA, 1 + BIOS_STAGE2_SECTORS
.set MAX_PAYLOAD, 0x4060018

.code16
.text
.globl _start
_start:
    cld
    movb %dl, boot_drive
    cmpl $BIOS_SLOT_MAGIC, %eax
    jne 1f
    cmpl $0xceacc7bd, %ecx
    jne 1f
    cmpl $MANIFEST_LBA, %ebx
    jbe media_error
    movl %ebx, manifest_lba
    movb $1, relocated
1:  xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    call disk_init
    jc media_error
    cmpb $0, relocated
    jne 2f
    cmpb $0, disk_4k
    je 2f
    movl $(1 + BIOS_STAGE2_SECTORS / 8), manifest_lba
2:

    /* Enable A20 using the BIOS and the fast gate. */
    movw $0x2401, %ax
    int $0x15
    inb $0x92, %al
    andb $0xfe, %al
    orb $2, %al
    outb %al, $0x92
    call e820
    jc memory_error

    call read_manifest
    jc media_error
    pushfl
    popl %ecx
    movl %ecx, %eax
    xorl $0x200000, %eax
    pushl %eax
    popfl
    pushfl
    popl %eax
    pushl %ecx
    popfl
    xorl %ecx, %eax
    testl $0x200000, %eax
    jz cpu_error
    movl $1, %eax
    cpuid
    andl $0x101, %edx /* x87 and CMPXCHG8B */
    cmpl $0x101, %edx
    jne cpu_error
    movl BIOS_INFO + BI_BITS, %eax
    cmpl $32, %eax
    jne fixed_64
    cmpl $0, BIOS_INFO + BI_ALTERNATE_LBA
    je image_check
    call check_long_mode
    jc image_check
    movl BIOS_INFO + BI_ALTERNATE_LBA, %eax
    cmpl manifest_lba, %eax
    jbe media_error
    cmpb $0, relocated
    jne 1f
    cmpl $0x30000, %eax
    jae media_error
1:  movl %eax, manifest_lba
    call read_manifest
    jc media_error
    cmpl $64, BIOS_INFO + BI_BITS
    jne media_error
    jmp image_check
fixed_64:
    cmpl $64, %eax
    jne media_error
    call check_long_mode
    jc cpu_error
    jmp image_check

check_long_mode:
    movl $0x80000000, %eax
    cpuid
    cmpl $0x80000001, %eax
    jb 1f
    movl $0x80000001, %eax
    cpuid
    testl $(1 << 29), %edx
    jz 1f
    clc
    ret
1:  stc
    ret

image_check:
    movl BIOS_INFO + BI_IMAGE_SIZE, %eax
    testl %eax, %eax
    jz media_error
    testl $4095, %eax
    jnz media_error
    cmpl $BIOS_RUNTIME_MAX, %eax
    ja media_error
    addl $BIOS_IMAGE, %eax
    movl %eax, BIOS_INFO + BI_PAYLOAD_BASE
    movl BIOS_INFO + BI_ENTRY, %edx
    cmpl $BIOS_IMAGE, %edx
    jb media_error
    cmpl %eax, %edx
    jae media_error
    movl BIOS_INFO + BI_PAYLOAD_SIZE, %edx
    cmpl $MAX_PAYLOAD, %edx
    ja media_error
    addl %edx, %eax
    addl $4095, %eax
    andl $-4096, %eax
    movl %eax, BIOS_INFO + BI_HEAP_BASE
    movl BIOS_INFO + BI_HEAP_SIZE, %edx
    cmpl $BIOS_HEAP_MIN, %edx
    jb media_error
    cmpl $BIOS_HEAP_MAX, %edx
    ja media_error
    testl $4095, %edx
    jnz media_error
    addl %edx, %eax
    movl %eax, high_end
    movzwl entries, %eax
    movl %eax, BIOS_INFO + BI_E820_COUNT
    movw $BIOS_E820, %si
    movw entries, %cx
check_ram:
    cmpl $1, 16(%si)
    jne next_range
    cmpl $0, 4(%si)
    jne next_range
    cmpl $BIOS_IMAGE, (%si)
    ja next_range
    movl (%si), %eax
    addl 8(%si), %eax
    movl 12(%si), %edx
    adcl $0, %edx
    jnz ram_ok
    cmpl high_end, %eax
    jae ram_ok
next_range:
    addw $24, %si
    loop check_ram
    jmp memory_error
ram_ok:
    movl manifest_lba, %eax
    incl %eax
    movl %eax, disk_lba
    movl $BIOS_IMAGE, destination
    movl BIOS_INFO + BI_IMAGE_SIZE, %eax
    addl BIOS_INFO + BI_PAYLOAD_SIZE, %eax
    cmpb $0, disk_4k
    jne 1f
    addl $511, %eax
    shrl $9, %eax
    jmp 2f
1:  addl $4095, %eax
    shrl $12, %eax
2:  movl %eax, sectors_left
load_disk:
    movl sectors_left, %ecx
    testl %ecx, %ecx
    jz loaded
    movw $BOUNCE_SECTORS, %ax
    cmpb $0, disk_4k
    je 1f
    shrw $3, %ax
1:  movzwl %ax, %edx
    cmpl %edx, %ecx
    jbe read_chunk
    movw %ax, %cx
read_chunk:
    movw %cx, chunk
    call read_bounce
    jc media_error
    call copy_high
    movzwl chunk, %eax
    subl %eax, sectors_left
    addl %eax, disk_lba
    jmp load_disk

loaded:
    call vbe
    call ddc
    cli
    /* Some firmware temporarily installs an AP trampoline on this page
       at S3 wake. A late AP must park if it reaches the restored scratch
       contents after firmware has removed its trampoline. */
    pushw %es
    movw $BOUNCE_SEG, %ax
    movw %ax, %es
    xorw %di, %di
    movw $0xf4f4, %ax
    movw $(BOUNCE_SECTORS * 256), %cx
    cld
    rep stosw
    movl $0xfdebf4fa, %es:0  /* cli; hlt; jmp to hlt */
    popw %es
    lgdt bios_gdtr
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmpl $8, $protected

/* Collect and preserve the BIOS memory descriptors before overwriting the stack. */
e820:
    xorl %ebx, %ebx
    movw $BIOS_E820, %di
1:
    movl $1, %es:20(%di)
    movl $0xe820, %eax
    movl $0x534d4150, %edx
    movl $24, %ecx
    int $0x15
    jc 3f
    cmpl $0x534d4150, %eax
    jne 4f
    cmpw $20, %cx
    jb 4f
    cmpw $24, %cx
    jb 2f
    testl $1, %es:20(%di)
    jz 5f
2:
    movl %es:8(%di), %eax
    orl %es:12(%di), %eax
    jz 5f
    incw entries
    addw $24, %di
5:
    testl %ebx, %ebx
    jz 3f
    cmpw $BIOS_MAX_E820, entries
    jb 1b
    jmp 4f
3:
    cmpw $0, entries
    je 4f
    clc
    ret
4:
    stc
    ret

read_manifest:
    movl manifest_lba, %eax
    movl %eax, disk_lba
    movw $1, %cx
    call read_bounce
    jc 1f
    movw $BOUNCE_SEG, %ax
    movw %ax, %ds
    xorw %si, %si
    movw $BIOS_INFO, %di
    movw $256, %cx
    rep movsw
    xorw %ax, %ax
    movw %ax, %ds
    cmpl $BIOS_MAGIC, BIOS_INFO
    jne 1f
    clc
    ret
1:  stc
    ret

read_bounce:
    pushw %es
    movw $BOUNCE_SEG, %ax
    movw %ax, %es
    xorw %bx, %bx
    call disk_read
    popw %es
    ret

#include "bios-disk.inc"

/* Give FS a flat 4 GiB cache for the copy, then restore ordinary real mode. */
copy_high:
    cli
    lgdt bios_gdtr
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmp $32, $unreal_protected
unreal_protected:
    movw $16, %ax
    movw %ax, %fs
    movl %cr0, %eax
    andl $-2, %eax
    movl %eax, %cr0
    ljmp $0, $unreal_real
unreal_real:
    movl destination, %edi
    movw $BOUNCE_SEG, %ax
    movw %ax, %ds
    xorw %si, %si
    movw %cs:chunk, %cx
    cmpb $0, %cs:disk_4k
    jne 2f
    shlw $7, %cx
    jmp 1f
2:  shlw $10, %cx
1:
    lodsl
    movl %eax, %fs:(%edi)
    addl $4, %edi
    loop 1b
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %fs
    movl %edi, destination
    sti
    ret

/* Read up to two monitor blocks through the host's VBE/DDC service. */
ddc:
    xorw %ax, %ax
    movw %ax, %es
    movl $0, BIOS_INFO + BI_EDID_BYTES
    cmpl $0, BIOS_INFO + BI_FB_BASE
    je ddc_done
    movw $1, %bx
    xorw %cx, %cx
    xorw %dx, %dx
    movw $BIOS_INFO + BI_EDID, %di
    movw $0x4f15, %ax
    int $0x10
    cmpw $0x004f, %ax
    jne ddc_done
    movl $128, BIOS_INFO + BI_EDID_BYTES
    cmpb $0, BIOS_INFO + BI_EDID + 126
    je ddc_done
    xorw %cx, %cx
    movw %cx, %es
    movw $1, %bx
    movw $1, %dx
    movw $BIOS_INFO + BI_EDID + 128, %di
    movw $0x4f15, %ax
    int $0x10
    cmpw $0x004f, %ax
    jne ddc_done
    movl $256, BIOS_INFO + BI_EDID_BYTES
ddc_done:
    ret

/* Capture linear 32-bit or 565 direct color, preferring 1024x768. */
vbe:
    movw $0, %ax
    movw %ax, %es
    movl $0, BIOS_INFO + BI_FB_BASE
    movl $0, BIOS_INFO + BI_FB_SIZE
    movl $0x32454256, CONTROL
    movw $CONTROL, %di
    movw $0x4f00, %ax
    int $0x10
    cmpw $0x004f, %ax
    jne vbe_done
    movw CONTROL + 14, %ax
    movw %ax, mode_offset
    movw CONTROL + 16, %ax
    movw %ax, mode_segment
    movw $256, mode_limit
vbe_next:
    decw mode_limit
    jz vbe_set
    movw mode_segment, %ax
    movw %ax, %fs
    movw mode_offset, %si
    movw %fs:(%si), %cx
    cmpw $0xffff, %cx
    je vbe_set
    addw $2, mode_offset
    movw %cx, mode_candidate
    movw $MODE, %di
    movw $0x4f01, %ax
    int $0x10
    cmpw $0x004f, %ax
    jne vbe_next
    movw MODE, %ax
    andw $0x91, %ax
    cmpw $0x91, %ax
    jne vbe_next
    cmpb $32, MODE + 25
    je 1f
    cmpb $16, MODE + 25
    jne vbe_next
1:
    cmpb $6, MODE + 27
    jne vbe_next
    cmpl $0, MODE + 40
    je vbe_next
    cmpw $640, MODE + 18
    jb vbe_next
    cmpw $400, MODE + 20
    jb vbe_next
    cmpw $1920, MODE + 18
    ja vbe_next
    cmpw $1200, MODE + 20
    ja vbe_next

    movw $MODE + 31, %si
    movzwl MODE + 16, %edx
    cmpw $0x0300, CONTROL + 4
    jb vbe_masks
    cmpw $0, MODE + 50
    je vbe_masks
    movw $MODE + 54, %si
    movzwl MODE + 50, %edx
vbe_masks:
    cmpb $16, MODE + 25
    je vbe_565
    cmpb $8, 0(%si)
    jne vbe_next
    cmpw $0x0808, 2(%si)
    jne vbe_next
    cmpb $8, 4(%si)
    jne vbe_next
    movl $2, %ebx
    cmpb $16, 1(%si)
    jne vbe_rgb
    cmpb $0, 5(%si)
    jne vbe_next
    jmp vbe_size
vbe_rgb:
    cmpb $0, 1(%si)
    jne vbe_next
    cmpb $16, 5(%si)
    jne vbe_next
    movl $1, %ebx
    jmp vbe_size
vbe_565:
    cmpw $0x0506, 2(%si)
    jne vbe_next
    cmpb $0, 6(%si)
    jne vbe_next
    movl $4, %ebx
    cmpw $0x0b05, 0(%si)
    jne 1f
    cmpw $0x0005, 4(%si)
    jne vbe_next
    jmp vbe_size
1:
    cmpw $0x0005, 0(%si)
    jne vbe_next
    cmpw $0x0b05, 4(%si)
    jne vbe_next
    movl $5, %ebx
vbe_size:
    movzwl MODE + 18, %eax
    leal (,%eax,2), %ecx
    xorl %edi, %edi
    cmpb $32, MODE + 25
    jne 1f
    shll $1, %ecx
    incl %edi
1:
    cmpl %ecx, %edx
    jb vbe_next
    movzwl MODE + 20, %ecx
    cmpl $1024, %eax
    jne 2f
    cmpl $768, %ecx
    jne 2f
    addl $2, %edi
2:
    cmpw $-1, mode_selected
    je vbe_save
    cmpl mode_rank, %edi
    jbe vbe_next
vbe_save:
    movl %edi, mode_rank
    movl %eax, BIOS_INFO + BI_FB_WIDTH
    movl %ecx, BIOS_INFO + BI_FB_HEIGHT
    movl %edx, BIOS_INFO + BI_FB_STRIDE
    movl %ebx, BIOS_INFO + BI_FB_FORMAT
    imull %ecx, %edx
    movl %edx, BIOS_INFO + BI_FB_SIZE
    movl MODE + 40, %edx
    movl %edx, BIOS_INFO + BI_FB_BASE
    movw mode_candidate, %dx
    movw %dx, mode_selected
    cmpl $3, %edi
    jne vbe_next
vbe_set:
    movw mode_selected, %bx
    cmpw $-1, %bx
    je vbe_done
    orw $0x4000, %bx
    movw $0x4f02, %ax
    int $0x10
    cmpw $0x004f, %ax
    je vbe_done
    movl $0, BIOS_INFO + BI_FB_BASE
    movl $0, BIOS_INFO + BI_FB_SIZE
vbe_done:
    xorw %ax, %ax
    movw %ax, %fs
    cmpl $0, BIOS_INFO + BI_FB_BASE
    jne 1f
    movw $3, %ax
    int $0x10
    movl $0xb8000, BIOS_INFO + BI_FB_BASE
    movl $4000, BIOS_INFO + BI_FB_SIZE
    movl $80, BIOS_INFO + BI_FB_WIDTH
    movl $25, BIOS_INFO + BI_FB_HEIGHT
    movl $160, BIOS_INFO + BI_FB_STRIDE
    movl $3, BIOS_INFO + BI_FB_FORMAT
1:
    ret

cpu_error:
    movw $cpu_message, %si
    jmp report_error
memory_error:
    movw $memory_message, %si
    jmp report_error
media_error:
    movw $media_message, %si
report_error:
    lodsb
    testb %al, %al
    jz 1f
    movw $7, %bx
    movb $0x0e, %ah
    int $0x10
    jmp report_error
1:  cli
2:  hlt
    jmp 2b

.code32
protected:
    movw $16, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs
    movl $0x7c00, %esp
    movl %cr0, %eax
    andl $-13, %eax
    orl $0x22, %eax
    movl %eax, %cr0
    fninit
    cmpl $64, BIOS_INFO + BI_BITS
    je long_mode
    subl $12, %esp
    pushl $BIOS_INFO
    call *BIOS_INFO + BI_ENTRY

long_mode:
    movl $BIOS_PAGE_ROOT, %edi
    movl $(6 * 1024), %ecx
    xorl %eax, %eax
    rep stosl
    movl $(BIOS_PAGE_ROOT + 0x1000 + 3), BIOS_PAGE_ROOT
    xorl %ecx, %ecx
1:
    movl %ecx, %eax
    shll $12, %eax
    addl $(BIOS_PAGE_ROOT + 0x2000 + 3), %eax
    movl %eax, BIOS_PAGE_ROOT + 0x1000(,%ecx,8)
    incl %ecx
    cmpl $4, %ecx
    jb 1b
    xorl %ecx, %ecx
2:
    movl %ecx, %eax
    shll $21, %eax
    orl $0x83, %eax
    cmpl $0xc0000000, %eax
    jb 3f
    orl $0x18, %eax
3:
    movl %eax, BIOS_PAGE_ROOT + 0x2000(,%ecx,8)
    incl %ecx
    cmpl $2048, %ecx
    jb 2b
    movl %cr4, %eax
    orl $0x620, %eax
    movl %eax, %cr4
    movl $BIOS_PAGE_ROOT, %eax
    movl %eax, %cr3
    movl $0xc0000080, %ecx
    rdmsr
    orl $0x100, %eax
    wrmsr
    movl %cr0, %eax
    orl $0x80000000, %eax
    movl %eax, %cr0
    ljmpl $24, $entry64

.code64
entry64:
    movl $BIOS_INFO, %ecx
    movl BI_ENTRY(%rcx), %eax
    subq $32, %rsp
    call *%rax

.balign 8
bios_gdt:
    .quad 0
    .quad 0x00cf9a000000ffff
    .quad 0x00cf92000000ffff
    .quad 0x00209a0000000000
    .quad 0x00009a000000ffff
bios_gdt_end:
bios_gdtr:
    .word bios_gdt_end - bios_gdt - 1
    .long bios_gdt

.balign 4
destination: .long 0
manifest_lba: .long MANIFEST_LBA
relocated: .byte 0
sectors_left: .long 0
high_end: .long 0
entries: .word 0
chunk: .word 0
mode_offset: .word 0
mode_segment: .word 0
mode_limit: .word 0
mode_candidate: .word 0
mode_selected: .word -1
mode_rank: .long 0
cpu_message: .asciz "The CPU cannot run this Fenix86 image."
memory_message: .asciz "Fenix86 could not reserve the required memory."
media_message: .asciz "Fenix86 detected an invalid boot image or disk read error."
