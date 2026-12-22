/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Discover a Voodoo2 through PCI, draw a triangle and read its RGB565 pixels. */
.code16
.text
.globl _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %ss
    movw $0x7b00, %sp
    cld
    inb $0x92, %al
    andb $0xfe, %al
    orb $2, %al
    outb %al, $0x92
    lgdt gdt_pointer
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmp $8, $mode32

.balign 8
gdt: .quad 0, 0x00cf9a000000ffff, 0x00cf92000000ffff
gdt_pointer: .word 23
    .long gdt

.code32
.macro write register, value
    movl $\value, \register(%edi)
.endm
.macro control register, value
    movl $\value, (\register - 0x100)(%esi)
.endm
mode32:
    movw $16, %ax
    movw %ax, %ds
    movl $0x80000000, %ebx
find:
    movw $0xcf8, %dx
    movl %ebx, %eax
    outl %eax, %dx
    addw $4, %dx
    inl %dx, %eax
    cmpl $0x0002121a, %eax
    je found
    addl $0x800, %ebx
    cmpl $0x80010000, %ebx
    jb find
    jmp fail
found:
    movw $0xcf8, %dx
    leal 0x10(%ebx), %eax
    outl %eax, %dx
    addw $4, %dx
    inl %dx, %eax
    andl $0xff000000, %eax
    jz fail
    movl %eax, %edi
    movw $0xcf8, %dx
    leal 4(%ebx), %eax
    outl %eax, %dx
    addw $4, %dx
    inw %dx, %ax
    orw $2, %ax
    outw %ax, %dx
    movw $0xcf8, %dx
    leal 0x40(%ebx), %eax
    outl %eax, %dx
    addw $4, %dx
    movb $1, %al
    outb %al, %dx

    write 0x214, (10 << 4)             /* 640 pixels per line */
    write 0x218, (150 << 11)           /* 150 4 KiB pages per buffer */
    write 0x20c, (639 | (480 << 16))
    write 0x210, 0x1c12               /* Reset the rasterizer */
    write 0x210, 0x1c11               /* Enable monitor output */
    leal 0x100(%edi), %esi
    control 0x118, 640
    control 0x11c, 480
    control 0x114, 0x40                 /* Read from the back buffer */
    control 0x148, 0xff0000             /* Red clear color */
    control 0x130, 0xffff               /* Clear depth */
    control 0x110, 0x4600               /* Back buffer, RGB and depth writes */
    xorl %ecx, %ecx
    movl %ecx, (0x124 - 0x100)(%esi)
    control 0x104, 0x4100               /* Use interpolated triangle color */
    control 0x110, 0x4630               /* Enable less-than depth test */
    write 0x008, (8 * 16)
    write 0x00c, (8 * 16)
    write 0x010, (56 * 16)
    write 0x014, (8 * 16)
    write 0x018, (8 * 16)
    write 0x01c, (56 * 16)
    write 0x024, (255 << 12)          /* Green triangle */
    write 0x02c, (0x1234 << 12)
    movl $256, %ebp
draw:
    movl %ecx, (0x080 - 0x100)(%esi)
    decl %ebp
    jnz draw
    control 0x140, 0x80000000
    control 0x110, 0x4204              /* Rotate the mask across 1128 covered pixels */
    movl %ecx, (0x080 - 0x100)(%esi)
    cmpl $0x80, (0x140 - 0x100)(%esi)
    jne fail
    cmpw $0x07e0, (0x400000 + 16 * 2048 + 16 * 2)(%edi)
    jne fail
    cmpw $0xf800, (0x400000 + 60 * 2048 + 60 * 2)(%edi)
    jne fail
    movl %ecx, (0x114 - 0x100)(%esi)            /* Read the front buffer after swap */
    movl %ecx, (0x128 - 0x100)(%esi)
    cmpw $0x07e0, (0x400000 + 16 * 2048 + 16 * 2)(%edi)
    jne fail
    movl $passed, %esi
    jmp report
fail:
    movl $failed, %esi
report:
    movw $0x3fb, %dx
    movb $3, %al
    outb %al, %dx
    movw $0x3f8, %dx
1:  lodsb
    testb %al, %al
    jz 2f
    outb %al, %dx
    jmp 1b
2:  hlt
    jmp 2b
passed: .asciz "Voodoo2 draw OK\n"
failed: .asciz "Voodoo2 draw failed\n"
.org 510
.word 0xaa55
