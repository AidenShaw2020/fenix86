/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "bios.h"

#ifndef BIOS_LOAD_SECTORS
#define BIOS_LOAD_SECTORS BIOS_STAGE2_SECTORS
#endif

.code16
.text
.globl _start
_start:
    ljmp $0, $start
start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw $0x7c00, %sp
    cld
    sti
    movb %dl, boot_drive
    call disk_init
    jc disk_error
#ifdef BIOS_SLOT_BOOT
    cmpb $0, disk_extension
    je disk_error
    movl slot_stage2, %eax
    testl %eax, %eax
    jz disk_error
    movl %eax, disk_lba
#else
    movl $1, disk_lba
#endif
    movw $0x8000, %bx
    movw $BIOS_LOAD_SECTORS, %cx
    cmpb $0, disk_4k
    je 1f
    shrw $3, %cx
1:  call disk_read
    jc disk_error
    movb boot_drive, %dl
#ifdef BIOS_SLOT_BOOT
    movl $BIOS_SLOT_MAGIC, %eax
    movl slot_manifest, %ebx
    movl $0xceacc7bd, %ecx
#endif
    ljmp $0, $0x8000

disk_error:
    movw $disk_error_text, %si
print_error:
    lodsb
    testb %al, %al
    jz stop
    movw $7, %bx
    movb $0x0e, %ah
    int $0x10
    jmp print_error
stop:
    cli
1:  hlt
    jmp 1b

#include "bios-disk.inc"
disk_error_text: .asciz "Fenix86 could not read stage 2."
#ifdef BIOS_SLOT_BOOT
.org BIOS_SLOT_OFFSET
    .long BIOS_SLOT_MAGIC
slot_stage2: .long 0
slot_manifest: .long 0
slot_end: .long 0
#endif
.org 510
.word 0xaa55
