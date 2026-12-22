/* SPDX-License-Identifier: GPL-3.0-or-later */
.code16
.text
.globl _start
.equ texture_offset, 0x408020
#ifndef WGPU_WORKSPACE_MIB
#define WGPU_WORKSPACE_MIB 1
#endif
.equ wgpu_workspace_bytes, WGPU_WORKSPACE_MIB * 1024 * 1024
_start:
    cli
    xorw %ax,%ax
    movw %ax,%ds
    movw %ax,%es
    movw %ax,%ss
    movw $0x7b00,%sp
    sti
    movw $0x7e00,%bx
    movw $0x0211,%ax
    movw $2,%cx
    xorb %dh,%dh
    int $0x13
    jc stop
    /* Read the remaining fixture sectors from the second floppy head. */
    movw $0xa000,%bx
    movw $0x020c,%ax
    movw $1,%cx
    movb $1,%dh
    int $0x13
    jc stop
    jmp fixture
stop:
    hlt
    jmp stop
.org 510
.word 0xaa55

fixture:
    cli
    xorw %ax,%ax
    movw %ax,%ds
    movw %ax,%es
    movw %ax,%ss
    movw $0x7b00,%sp
    cld
    /* VBE counts the WGPU profile's video RAM in 64 KiB blocks. */
    movw $0x4f00,%ax
    movw $0x6e00,%di
    int $0x10
    cmpw $0x004f,%ax
    jne fail16
    cmpw $128,0x6e12
    jne fail16
    movw $0x4f01,%ax
    movw $0x117,%cx
    movw $0x7000,%di
    int $0x10
    cmpw $0x004f,%ax
    jne fail16
    movw $0x4f02,%ax
    movw $0x4117,%bx
    int $0x10
    cmpw $0x004f,%ax
    jne fail16
    cli
    inb $0x92,%al
    andb $0xfe,%al
    orb $2,%al
    outb %al,$0x92
    lgdt gdtr
    movl %cr0,%eax
    orl $1,%eax
    movl %eax,%cr0
    ljmp $8,$mode32
fail16:
    movw $failed,%si
    movw $0x3f8,%dx
1:  lodsb
    testb %al,%al
    jz stop
    outb %al,%dx
    jmp 1b

.balign 8
gdt: .quad 0,0x00cf9a000000ffff,0x00cf92000000ffff
gdtr: .word 23
      .long gdt
.code32
.macro pci_read
    movw $0xcf8,%dx
    outl %eax,%dx
    addw $4,%dx
    inl %dx,%eax
.endm
.macro submit
    movl $0x40,0x24(%ebp)
.endm
mode32:
    movw $16,%ax
    movw %ax,%ds
    movw %ax,%es
    /* EBP-based PCI accesses default to SS. */
    movw %ax,%ss
    movl $0x7b00,%esp
    movl $0x80000000,%ebx
find:
    movl %ebx,%eax
    pci_read
    cmpl $0x22b08086,%eax
#if WGPU_WORKSPACE_MIB == 0
    je fail
#else
    je found
#endif
    addl $0x800,%ebx
    cmpl $0x80010000,%ebx
    jb find
#if WGPU_WORKSPACE_MIB == 0
    movl $disabled,%esi
    jmp report
#else
    jmp fail
#endif
found:
    leal 0x10(%ebx),%eax
    pci_read
    andl $~15,%eax
    jz fail
    movl %eax,%ebp
    leal 0x18(%ebx),%eax
    pci_read
    andl $~15,%eax
    jz fail
    movl %eax,%ebx
    cmpl $wgpu_workspace_bytes,0x10(%ebp)
    jne fail
    /* Complete the first fill with both its descriptor and fence near the BAR end. */
    movl $wgpu_workspace_bytes-8,0x20(%ebp)
    movl 0x3c(%ebp),%eax
    andl $62,%eax
    cmpl $62,%eax
    jne fail
    movl 0x7028,%edx
    movl $0x12341234,0x804(%edx)
    movl $command,%esi
    leal wgpu_workspace_bytes-128(%ebx),%edi
    movl $16,%ecx
    rep movsl
    movl $wgpu_workspace_bytes-128,0x40(%ebx)
    movl $64,0x44(%ebx)
    movl $1,0x48(%ebx)
    movl $2,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $1,0x2c(%ebp)
    jne fail
    cmpl $0x07e007e0,0x800(%edx)
    jne fail
    cmpl $0x12341234,0x804(%edx)
    jne fail
    cmpl $0x07e007e0,0x1000(%edx)
    jne fail
    cmpl $1,wgpu_workspace_bytes-8(%ebx)
    jne fail
    movl $command,%esi
    leal 0x100(%ebx),%edi
    movl $16,%ecx
    rep movsl
    movl $0x100,0x40(%ebx)
    movl $2,0x100(%ebx)
    movl $2,0x48(%ebx)
    movl $3,0x11c(%ebx)
    movl $2048,0x124(%ebx)
    movl $1,0x12c(%ebx)
    movl $0,0x130(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $2,0x2c(%ebp)
    jne fail
    cmpl $0x07e007e0,0x1800(%edx)
    jne fail
    movl $0xffffffff,0x11c(%ebx)
    movl $3,0x48(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $2,0x2c(%ebp)
    jne fail
    movl $1,0x100(%ebx)
    movl $4,0x104(%ebx)
    movl $5,0x11c(%ebx)
    movl $0,0x124(%ebx)
    movl $0,0x12c(%ebx)
    movl $0x00a1b2c3,0x130(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $3,0x2c(%ebp)
    jne fail
    cmpl $0x00a1b2c3,0x2804(%edx)
    jne fail
    cmpl $0x00a1b2c3,0x3000(%edx)
    jne fail
    movl $2,0x100(%ebx)
    movl $2048,0x124(%ebx)
    movl $5,0x12c(%ebx)
    movl $0,0x130(%ebx)
    movl $4,0x48(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $3,0x2c(%ebp)
    jne fail
    movl $7,0x11c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $4,0x2c(%ebp)
    jne fail
    cmpl $0x00a1b2c3,0x3804(%edx)
    jne fail
    cmpl $0x00a1b2c3,0x4000(%edx)
    jne fail
    leal 0xa000(%edx),%edi
    movl $32,%ecx
    movl $0xffffffff,%eax
    rep stosl
    movl $0x44444444,0x800c(%edx)
    movl $triangle,%esi
    leal 0x100(%ebx),%edi
    movl $20,%ecx
    rep movsl
    movl $80,0x44(%ebx)
    movl $5,0x48(%ebx)
    movl $4,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $5,0x2c(%ebp)
    jne fail
    cmpl $0x00332211,0x8000(%edx)
    jne fail
    cmpw $50,0xa000(%edx)
    jne fail
    cmpw $250,0xa004(%edx)
    jne fail
    cmpl $0x44444444,0x800c(%edx)
    jne fail
    cmpw $0xffff,0xa006(%edx)
    jne fail

    /* Farther fragments must preserve both the original color and depth. */
    movl $0x00552277,0x11c(%ebx)
    movl $5000,0x130(%ebx)
    movl $5000,0x13c(%ebx)
    movl $5000,0x148(%ebx)
    movl $6,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $6,0x2c(%ebp)
    jne fail
    cmpl $0x00332211,0x8000(%edx)
    jne fail
    cmpw $50,0xa000(%edx)
    jne fail

    /* The other winding owns the shared diagonal and reaches the far side. */
    movl $64,0x128(%ebx)
    movl $0,0x134(%ebx)
    movl $64,0x138(%ebx)
    movl $64,0x140(%ebx)
    movl $100,0x130(%ebx)
    movl $100,0x13c(%ebx)
    movl $100,0x148(%ebx)
    movl $7,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $0x00552277,0x800c(%edx)
    jne fail
    cmpw $100,0xa006(%edx)
    jne fail
    cmpl $0x00332211,0x8000(%edx)
    jne fail

    movl $0x8000,0x108(%ebx)
    movl $8,0x48(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $7,0x2c(%ebp)
    jne fail
    cmpl $3,0x40(%ebp)
    jne fail

    /* Always pass with depth writes disabled, then use equality on the
     * original depth. The original marker must survive both draws. */
    movl $0xa000,0x108(%ebx)
    movl $0x00445566,0x11c(%ebx)
    movl $35,0x120(%ebx)
    movl $500,0x130(%ebx)
    movl $500,0x13c(%ebx)
    movl $500,0x148(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $0x00445566,0x800c(%edx)
    jne fail
    cmpw $100,0xa006(%edx)
    jne fail
    movl $0x00665544,0x11c(%ebx)
    movl $13,0x120(%ebx)
    movl $100,0x130(%ebx)
    movl $100,0x13c(%ebx)
    movl $100,0x148(%ebx)
    movl $9,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $0x00665544,0x800c(%edx)
    jne fail
    cmpl $9,0x2c(%ebp)
    jne fail
    cmpl $5,0x40(%ebp)
    jne fail

    /* Reversed winding: swap the colors along with their vertices. */
    movl $0,0x108(%ebx)
    movl $0,0x10c(%ebx)
    movl $0x00ff0000,0x11c(%ebx)
    movl $64,0x120(%ebx)
    movl $0x000000ff,0x124(%ebx)
    movl $0,0x128(%ebx)
    movl $0,0x144(%ebx)
    movl $0x0000ff00,0x14c(%ebx)
    movl $10,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $0x00bf2020,0x8000(%edx)
    jne fail

    movl $2,0x118(%ebx)
    movl $11,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpw $0xb904,0x8000(%edx)
    jne fail
    movl $0x0100ff00,0x14c(%ebx)
    movl $12,0x48(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $11,0x2c(%ebp)
    jne fail
    cmpl $7,0x40(%ebp)
    jne fail
    /* A 2x2 RGB565 texture: red, green, blue, white. The larger q
     * at the right vertex makes the first pixel sample green. */
    movl $0x07e0f800,texture_offset(%edx)
    movl $0xffff001f,texture_offset+64(%edx)
    movl $64,0x104(%ebx)
    movl $140,0x44(%ebx)
    movl $8,0x4c(%ebx)
    movl $4,0x118(%ebx)
    movl $0,0x11c(%ebx)
    movl $0,0x120(%ebx)
    movl $0,0x124(%ebx)
    movl $0,0x14c(%ebx)
    movl $texture_offset,0x150(%ebx)
    movl $64,0x154(%ebx)
    movl $2,0x158(%ebx)
    movl $2,0x15c(%ebx)
    movl $2,0x160(%ebx)
    movl $0,0x164(%ebx)
    movl $0,0x168(%ebx)
    movl $0,0x16c(%ebx)
    movl $1,0x170(%ebx)
    movl $0,0x174(%ebx)
    movl $65536,0x178(%ebx)
    movl $1,0x17c(%ebx)
    movl $65536,0x180(%ebx)
    movl $0,0x184(%ebx)
    movl $10,0x188(%ebx)
    movl $12,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $0x0000ff00,0x8000(%edx)
    jne fail

    /* Bilinear center sample, modulated by the flat RGB888 color. */
    movl $1,0x188(%ebx)
    movl $0x00808040,0x11c(%ebx)
    movl $3,0x164(%ebx)
    movl $32768,0x168(%ebx)
    movl $32768,0x16c(%ebx)
    movl $32768,0x174(%ebx)
    movl $32768,0x178(%ebx)
    movl $32768,0x180(%ebx)
    movl $32768,0x184(%ebx)
    movl $13,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $0x00404020,0x8000(%edx)
    jne fail

    movl $14,0x48(%ebx)
    movl $0x8000,0x150(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    movl $texture_offset,0x150(%ebx)
    movl $0,0x188(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $13,0x2c(%ebp)
    jne fail
    cmpl $9,0x40(%ebp)
    jne fail
    cmpl $0x00404020,0x8000(%edx)
    jne fail

    /* A textured draw floors fractional Z16 before read-only equality. */
    movl $10,0x188(%ebx)
    movl $0xa000,0x108(%ebx)
    movl $16,0x10c(%ebx)
    movl $15,0x120(%ebx)
    movl $101,0x130(%ebx)
    movw $100,0xa000(%edx)
    movl $0,0x8000(%edx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $14,0x2c(%ebp)
    jne fail
    cmpl $0x00404020,0x8000(%edx)
    jne fail
    cmpw $100,0xa000(%edx)
    jne fail

    /* Opaque RGB565 is eligible for the experimental accelerator. A
     * machine without Cherryview must still produce the CPU result. */
    movl $80,0x44(%ebx)
    movl $15,0x48(%ebx)
    movl $4,0x4c(%ebx)
    movl $0,0x108(%ebx)
    movl $0,0x10c(%ebx)
    movl $2,0x118(%ebx)
    movl $0x07e0,0x11c(%ebx)
    movl $0,0x120(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpw $0x07e0,0x8000(%edx)
    jne fail
    cmpl $15,0x2c(%ebp)
    jne fail
    /* Negotiate ARGB coverage, then filter between transparent and
     * opaque red over blue at the center of the texture. */
    testl $64,0x3c(%ebp)
    jz fail
    movl $140,0x44(%ebx)
    movl $8,0x4c(%ebx)
    movl $4,0x118(%ebx)
    movl $4,0x160(%ebx)
    movl $5,0x164(%ebx)
    movl $0x00ff0000,texture_offset(%edx)
    movl $0x00ff0000,texture_offset+4(%edx)
    movl $0xffff0000,texture_offset+64(%edx)
    movl $0xffff0000,texture_offset+68(%edx)
    movl $0x000000ff,0x8000(%edx)
    movl $16,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $0x0080007f,0x8000(%edx)
    jne fail

    /* A fully transparent point sample preserves all destination bits. */
    movl $4,0x164(%ebx)
    movl $0x00ff0000,texture_offset+64(%edx)
    movl $0x00ff0000,texture_offset+68(%edx)
    movl $0xa5112233,0x8000(%edx)
    movl $17,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $0xa5112233,0x8000(%edx)
    jne fail

    /* Modulating color by white keeps the same half-alpha RGB565 blend. */
    movl $2,0x118(%ebx)
    movl $0xffff,0x11c(%ebx)
    movl $7,0x164(%ebx)
    movw $0x001f,0x8000(%edx)
    movl $0xffff0000,texture_offset+64(%edx)
    movl $0xffff0000,texture_offset+68(%edx)
    movl $18,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpw $0x800f,0x8000(%edx)
    jne fail

    /* An RGB565 texture cannot request an alpha channel. */
    movl $2,0x160(%ebx)
    movl $19,0x48(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $18,0x2c(%ebp)
    jne fail
    cmpl $14,0x40(%ebp)
    jne fail
    cmpw $0x800f,0x8000(%edx)
    jne fail
    /* Repeat across the bilinear seam at the 32nd tile. ARGB1555 has
     * opaque red in column zero and transparent green in column one. */
    movl 0x3c(%ebp),%eax
    andl $384,%eax
    cmpl $384,%eax
    jne fail
    movl $4,0x118(%ebx)
    movl $0x03e0fc00,texture_offset(%edx)
    movl $0x03e0fc00,texture_offset+64(%edx)
    movl $45,0x164(%ebx)
    movl $2097152,0x168(%ebx)
    movl $2097152,0x174(%ebx)
    movl $2097152,0x180(%ebx)
    movl $0x000000ff,0x8000(%edx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $19,0x2c(%ebp)
    jne fail
    cmpl $0x0040407f,0x8000(%edx)
    jne fail

    /* ARGB4444 point coverage. The red texel at 32.75 has alpha 8/15. */
    movl $0x8f000000,texture_offset(%edx)
    movl $0x8f000000,texture_offset+64(%edx)
    movl $1,0x188(%ebx)
    movl $52,0x164(%ebx)
    movl $2146304,0x168(%ebx)
    movl $2146304,0x174(%ebx)
    movl $2146304,0x180(%ebx)
    movl $0x000000ff,0x8000(%edx)
    movl $20,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $0x00880077,0x8000(%edx)
    jne fail

    movl $21,0x48(%ebx)
    movl $60,0x164(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    movl $52,0x164(%ebx)
    movl $2162688,0x168(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $20,0x2c(%ebp)
    jne fail
    cmpl $16,0x40(%ebp)
    jne fail
    cmpl $0x00880077,0x8000(%edx)
    jne fail
    /* At the first pixel the two opaque vertices contribute 1/8 each. */
    testl $512,0x3c(%ebp)
    jz fail
    movl $80,0x44(%ebx)
    movl $21,0x48(%ebx)
    movl $4,0x4c(%ebx)
    movl $0,0x128(%ebx)
    movl $0,0x12c(%ebx)
    movl $64,0x134(%ebx)
    movl $0,0x138(%ebx)
    movl $0,0x140(%ebx)
    movl $64,0x144(%ebx)
    movl $192,0x120(%ebx)
    movl $0x00ff0000,0x11c(%ebx)
    movl $0xffff0000,0x124(%ebx)
    movl $0xffff0000,0x14c(%ebx)
    movl $0x000000ff,0x8000(%edx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $0x004000bf,0x8000(%edx)
    jne fail

    /* Texture alpha 136 times diffuse alpha 128 gives weight 68. */
    movl $140,0x44(%ebx)
    movl $22,0x48(%ebx)
    movl $8,0x4c(%ebx)
    movl $2146304,0x168(%ebx)
    movl $0x80ff0000,0x11c(%ebx)
    movl $0x80ff0000,0x124(%ebx)
    movl $0x80ff0000,0x14c(%ebx)
    movl $0x000000ff,0x8000(%edx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $0x004400bb,0x8000(%edx)
    jne fail

    movl $80,0x44(%ebx)
    movl $23,0x48(%ebx)
    movl $4,0x4c(%ebx)
    movl $320,0x120(%ebx)
    movl $0x00804040,0x11c(%ebx)
    movl $0x00804040,0x124(%ebx)
    movl $0x00804040,0x14c(%ebx)
    movl $0x002080ff,0x8000(%edx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $0x00102040,0x8000(%edx)
    jne fail

    movl $24,0x48(%ebx)
    movl $448,0x120(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $23,0x2c(%ebp)
    jne fail
    cmpl $19,0x40(%ebp)
    jne fail
    cmpl $0x00102040,0x8000(%edx)
    jne fail

    /* Half-alpha red and green add to opaque destination, saturating red. */
    testl $1024,0x3c(%ebp)
    jz fail
    movl $25,0x48(%ebx)
    movl $576,0x120(%ebx)
    movl $0x80ff8000,0x11c(%ebx)
    movl $0x80ff8000,0x124(%ebx)
    movl $0x80ff8000,0x14c(%ebx)
    movl $0x00c010ff,0x8000(%edx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $0x00ff50ff,0x8000(%edx)
    jne fail

    /* Reject additive combined with a second blend operation. */
    movl $26,0x48(%ebx)
    movl $704,0x120(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $25,0x2c(%ebp)
    jne fail
    cmpl $20,0x40(%ebp)
    jne fail
    cmpl $0x00ff50ff,0x8000(%edx)
    jne fail
    /* Pin the coverage and fence for a draw large enough to split across cores. */
    leal 0x100000(%edx),%edi
    movl $262144,%ecx
    movl $0x00775533,%eax
    rep stosl
    leal 0x200000(%edx),%edi
    movl $131072,%ecx
    movl $0x11111111,%eax
    rep stosl
    movl $large_triangle,%esi
    leal 0x100(%ebx),%edi
    movl $20,%ecx
    rep movsl
    movl $80,0x44(%ebx)
    movl $4,0x4c(%ebx)
    movl $26,%esi
split_replay:
    movl %esi,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl %esi,0x2c(%ebp)
    jne fail
    incl %esi
    cmpl $33,%esi
    jb split_replay
    xorl %edi,%edi
    xorl %esi,%esi
split_rows:
    xorl %ecx,%ecx
    movl $511,%eax
    subl %esi,%eax
split_pixels:
    cmpl %eax,%ecx
    jae split_outside
    cmpl $0x006f7298,0x100000(%edx,%edi,4)
    jne fail
    cmpw $0x5a5a,0x200000(%edx,%edi,2)
    jne fail
    jmp split_next
split_outside:
    cmpl $0x00775533,0x100000(%edx,%edi,4)
    jne fail
    cmpw $0x1111,0x200000(%edx,%edi,2)
    jne fail
split_next:
    incl %edi
    incl %ecx
    cmpl $512,%ecx
    jb split_pixels
    incl %esi
    cmpl $512,%esi
    jb split_rows

    /* Color, Z16 and texture columns share one pitch, with untouched padding. */
    movl $side_by_side,%esi
    leal 0x100(%ebx),%edi
    movl $35,%ecx
    rep movsl
    movl $0x00fefdfc,0x500000(%edx)
    movw $0x7777,0x500020(%edx)
    movl $0x12345678,0x500010(%edx)
    movl $0xf800f800,0x500040(%edx)
    movl $0xf800f800,0x5000c0(%edx)
    movl $140,0x44(%ebx)
    movl $33,0x48(%ebx)
    movl $8,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne row_views_fail
    cmpl $33,0x2c(%ebp)
    jne fail
    cmpl $0x00ff0000,0x500000(%edx)
    jne fail
    cmpw $100,0x500020(%edx)
    jne fail

    /* A real overlap between any two views cannot change VRAM or the fence. */
    movl $34,0x48(%ebx)
    movl $0x50000e,0x108(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    movl $0x500020,0x108(%ebx)
    movl $0x50000c,0x150(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    movl $0x500026,0x150(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $33,0x2c(%ebp)
    jne fail
    cmpl $0x00ff0000,0x500000(%edx)
    jne fail
    cmpw $100,0x500020(%edx)
    jne fail
    cmpl $0x12345678,0x500010(%edx)
    jne fail
    cmpl $0xf800f800,0x500040(%edx)
    jne fail
    cmpl $0xf800f800,0x5000c0(%edx)
    jne fail
    /* A rejected fragment leaves color, depth and the completion fence coherent. */
    testl $0x800,0x3c(%ebp)
    jz alpha_test_fail
    movl $0x500040,0x150(%ebx)
    movl $0x000000ff,0x500000(%edx)
    movw $0x7777,0x500020(%edx)
    movl $0x7f2c61,0x120(%ebx) /* Alpha > 127, Gouraud and Z write. */
    movl $34,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne alpha_test_fail
    cmpl $34,0x2c(%ebp)
    jne alpha_test_fail
    cmpl $0x000000ff,0x500000(%edx)
    jne alpha_test_fail
    cmpw $0x7777,0x500020(%edx)
    jne alpha_test_fail

    movl $35,0x48(%ebx)
    movl $0x80000000,0x11c(%ebx)
    movl $0x80000000,0x124(%ebx)
    movl $0x80000000,0x14c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne alpha_test_fail
    cmpl $35,0x2c(%ebp)
    jne alpha_test_fail
    cmpl $0x00ff0000,0x500000(%edx)
    jne alpha_test_fail
    cmpw $100,0x500020(%edx)
    jne alpha_test_fail

    /* Comparison zero is reserved when the alpha test is enabled. */
    movl $36,0x48(%ebx)
    movl $0x7f0461,0x120(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne alpha_test_fail
    cmpl $35,0x2c(%ebp)
    jne alpha_test_fail
    cmpl $0x00ff0000,0x500000(%edx)
    jne alpha_test_fail
    cmpw $100,0x500020(%edx)
    jne alpha_test_fail
    /* Sample ARGB1555 alpha before publishing color or depth. */
    movl $0x7c007c00,0x500040(%edx)
    movl $0x7c007c00,0x5000c0(%edx)
    movl $0xff000000,0x11c(%ebx)
    movl $0xff000000,0x124(%ebx)
    movl $0xff000000,0x14c(%ebx)
    movl $72,0x164(%ebx)
    movl $0x7f2c61,0x120(%ebx)
    movl $0x000000ff,0x500000(%edx)
    movw $0x7777,0x500020(%edx)
    movl $36,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne alpha_test_fail
    cmpl $0x000000ff,0x500000(%edx)
    jne alpha_test_fail
    cmpw $0x7777,0x500020(%edx)
    jne alpha_test_fail
    movl $0xfc00fc00,0x500040(%edx)
    movl $0xfc00fc00,0x5000c0(%edx)
    movl $37,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne alpha_test_fail
    cmpl $37,0x2c(%ebp)
    jne alpha_test_fail
    cmpl $0x00ff0000,0x500000(%edx)
    jne alpha_test_fail
    cmpw $100,0x500020(%edx)
    jne alpha_test_fail

    /* Exact pitched color tiles including two windings, a shared edge,
     * fractional vertices and untouched pixels outside each draw. */
    leal 0x9000(%edx),%edi
    movl $0x88776655,%eax
    movl $80,%ecx
    rep stosl
    leal 0x9400(%edx),%edi
    movl $0x84218421,%eax
    movl $48,%ecx
    rep stosl
    .macro flat_triangle offset, fence
        movl $(virgl_triangles + \offset),%esi
        leal 0x100(%ebx),%edi
        movl $20,%ecx
        rep movsl
        movl $80,0x44(%ebx)
        movl $\fence,0x48(%ebx)
        movl $4,0x4c(%ebx)
        submit
        cmpl $0,0x24(%ebp)
        jne fail
        cmpl $\fence,0x2c(%ebp)
        jne fail
    .endm
    flat_triangle 0,38
    flat_triangle 80,39
    flat_triangle 160,40
    pushl %ebx
    pushl %ebp
    xorl %ecx,%ecx
    leal 0x9000(%edx),%edi
    leal 0x9400(%edx),%ebp
virgl_row:
    xorl %eax,%eax
virgl_pixel:
    leal (%eax,%ecx),%esi
    cmpl $10,%eax
    jae virgl_skip32
    movl $0x88776655,%ebx
    testl %eax,%eax
    jz virgl_check32
    testl %ecx,%ecx
    jz virgl_check32
    cmpl $5,%eax
    jae virgl_check32
    cmpl $5,%ecx
    jae virgl_check32
    movl $0xcd6a4321,%ebx
    cmpl $5,%esi
    jae virgl_check32
    movl $0xab136bd5,%ebx
virgl_check32:
    cmpl %ebx,(%edi,%eax,4)
    jne fail
virgl_skip32:
    movw $0x8421,%bx
    testl %eax,%eax
    jz virgl_check16
    testl %ecx,%ecx
    jz virgl_check16
    cmpl $5,%esi
    jae virgl_check16
    movw $0xa37e,%bx
virgl_check16:
    cmpw %bx,(%ebp,%eax,2)
    jne fail
    incl %eax
    cmpl $12,%eax
    jb virgl_pixel
    addl $40,%edi
    addl $24,%ebp
    incl %ecx
    cmpl $8,%ecx
    jb virgl_row
    popl %ebp
    popl %ebx
    /* The pitched texture changes between draws. Verify every destination
     * pixel and the row padding before accepting the final fence. */
    movl $0x11156bae,0x9b00(%edx)
    movl $0x225d3c91,0x9b04(%edx)
    movl $0x33173069,0x9b10(%edx)
    movl $0x44934aac,0x9b14(%edx)
    movl $0x07e0f800,0x9b40(%edx)
    movl $0xffff001f,0x9b50(%edx)
    leal 0x9600(%edx),%edi
    movl $216,%ecx
    movl $0xd6c5b4a3,%eax
    rep stosl
    leal 0x9c00(%edx),%edi
    movl $54,%ecx
    movl $0x0019ffff,%eax
    rep stosl
    .macro texture_trial offset, fence
        movl $(virgl_textures + \offset),%esi
        leal 0x100(%ebx),%edi
        movl $35,%ecx
        rep movsl
        movl $140,0x44(%ebx)
        movl $\fence,0x48(%ebx)
        movl $8,0x4c(%ebx)
        submit
        cmpl $0,0x24(%ebp)
        jne fail
        cmpl $\fence,0x2c(%ebp)
        jne fail
    .endm
    texture_trial 0,41
    texture_trial 140,42
    /* Reuse the texture. An equal depth must preserve the previous color. */
    movl $0xffffff,0x11c(%ebx)
    movl $43,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $43,0x2c(%ebp)
    jne fail
    pushl %ebx
    pushl %ebp
    leal 0x9600(%edx),%edi
    leal 0x9780(%edx),%ebp
    xorl %ecx,%ecx
virgl_texture_row:
    xorl %eax,%eax
virgl_texture_pixel:
    leal (%eax,%ecx),%esi
    movl $0xd6c5b4a3,%ebx
    testl %eax,%eax
    jz virgl_uncovered
    testl %ecx,%ecx
    jz virgl_uncovered
    cmpl $9,%esi
    jae virgl_uncovered
    xorl %ebx,%ebx
    cmpl $5,%eax
    setae %bl
    cmpl $5,%ecx
    jb virgl_tex_color
    addl $2,%ebx
virgl_tex_color:
    movl virgl_expected_tex(,%ebx,4),%esi
    cmpl %esi,(%edi,%eax,4)
    jne fail
    testl $1,%eax
    jnz virgl_rejected
    /* The reversed draw uses different large q at each vertex. */
    pushl %edx
    leal -1(%eax,%eax),%edx
    imull $60000,%edx
    leal -1(%ecx,%ecx),%esi
    imull $40000,%esi
    leal (%eax,%ecx),%ebx
    imull $-60000,%ebx
    leal 540000(%ebx,%edx),%ebx
    addl %esi,%ebx
    addl %edx,%edx
    cmpl %ebx,%edx
    setae %dl
    movzbl %dl,%edx
    addl %esi,%esi
    cmpl %ebx,%esi
    jb virgl_perspective_color
    addl $2,%edx
virgl_perspective_color:
    movl virgl_expected_modulated(,%edx,4),%ebx
    popl %edx
    jmp virgl_check_texture2
virgl_rejected:
    movl $0xd6c5b4a3,%ebx
    jmp virgl_check_texture2
virgl_uncovered:
    cmpl %ebx,(%edi,%eax,4)
    jne fail
virgl_check_texture2:
    cmpl %ebx,(%ebp,%eax,4)
    jne fail
    incl %eax
    cmpl $12,%eax
    jb virgl_texture_pixel
    addl $48,%edi
    addl $48,%ebp
    incl %ecx
    cmpl $9,%ecx
    jb virgl_texture_row
    cmpw $50,0x9c1c(%edx)
    jne fail
    cmpw $25,0x9c1a(%edx)
    jne fail
    cmpw $0xffff,0x9c2c(%edx)
    jne fail
    popl %ebp
    popl %ebx
    /* Both records sample the same white texel. The first accepted depth
     * wins at overlap, but the second still draws outside the first. */
    testl $0x4000,0x3c(%ebp)
    jz fail
    leal 0xa100(%edx),%edi
    movl $64,%ecx
    movl $0x00ff00,%eax
    rep stosl
    leal 0xa500(%edx),%edi
    movl $32,%ecx
    movl $0xffffffff,%eax
    rep stosl
    leal 0x300(%ebx),%edi
    movl $batch_texture,%esi
    movl $35,%ecx
    rep movsl
    movl $batch_texture,%esi
    movl $35,%ecx
    rep movsl
    movl $0x800000ff,0x3a8(%ebx)
    movl $0x800000ff,0x3b0(%ebx)
    movl $0x800000ff,0x3d8(%ebx)
    addl $32,0x3b4(%ebx)
    addl $32,0x3c0(%ebx)
    addl $32,0x3cc(%ebx)
    movl $0,0x414(%ebx)
    movl $0x300,0x40(%ebx)
    movl $280,0x44(%ebx)
    movl $44,0x48(%ebx)
    movl $16,0x4c(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $43,0x2c(%ebp)
    jne fail
    cmpl $0x00ff00,0xa100(%edx)
    jne fail
    cmpw $0xffff,0xa500(%edx)
    jne fail
    movl $1,0x414(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $44,0x2c(%ebp)
    jne fail
    cmpl $0x807f00,0xa100(%edx)
    jne fail
    cmpl $0x807f00,0xa108(%edx)
    jne fail
    cmpl $0x007f80,0xa10c(%edx)
    jne fail
    cmpw $50,0xa506(%edx)
    jne fail
    cmpl $0x007f80,0xa128(%edx)
    jne fail
    cmpl $0x00ff00,0xa11c(%edx)
    jne fail
    /* Fill the extended descriptor to its negotiated limit. Reject length
     * 25 and an invalid final record before any earlier color/depth write. */
    testl $0x8000,0x3c(%ebp)
    jz fail
    leal 0x500(%ebx),%edi
    movl $24,%eax
1:  movl $batch_texture,%esi
    movl $35,%ecx
    rep movsl
    cmpl $1,%eax
    je 2f
    /* Stack 23 full-height tiles before the small final one. */
    movl $0x14000,-140(%edi)
    movl $0x18000,-132(%edi)
    movl $64,-120(%edi)
    movl $1024,-72(%edi)
2:  decl %eax
    jne 1b
    /* Separate the last draw's surface so its pixel witnesses execution
     * beyond the original eight-record boundary. */
    movl $0xa900,0x1194(%ebx)
    movl $0xaa00,0x119c(%ebx)
    movl $0x00ff00,0xa900(%edx)
    movw $0xffff,0xaa00(%edx)
    movl $0x00ff00,0x14000(%edx)
    movw $0xffff,0x18000(%edx)
    movl $0x500,0x40(%ebx)
    movl $3500,0x44(%ebx)
    movl $45,0x48(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    movl $3360,0x44(%ebx)
    movl $0,0x121c(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $44,0x2c(%ebp)
    jne fail
    cmpl $0x00ff00,0x14000(%edx)
    jne fail
    cmpw $0xffff,0x18000(%edx)
    jne fail
    movl $1,0x121c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $45,0x2c(%ebp)
    jne fail
    cmpl $0x807f00,0x14000(%edx)
    jne fail
    cmpl $0x807f00,0xa900(%edx)
    jne fail
    cmpw $50,0xaa00(%edx)
    jne fail
    /* Sample the last texel of a full 256x256 upload. Change that texel
     * only, then draw again to verify the new data is ordered before sampling. */
    leal 0x500(%ebx),%edi
    movl $batch_texture,%esi
    movl $35,%ecx
    rep movsl
    movl $0x200000,0x550(%ebx)
    movl $512,0x554(%ebx)
    movl $256,0x558(%ebx)
    movl $256,0x55c(%ebx)
    movl $140,0x44(%ebx)
    movl $46,0x48(%ebx)
    movl $8,0x4c(%ebx)
    movw $0xffff,0x21fffe(%edx)
    movl $0x00ff00,0xa100(%edx)
    movw $0xffff,0xa500(%edx)
    submit
    cmpl $46,0x2c(%ebp)
    jne fail
    cmpl $0x807f00,0xa100(%edx)
    jne fail
    movw $0x001f,0x21fffe(%edx)
    movl $0x00ff00,0xa100(%edx)
    movw $0xffff,0xa500(%edx)
    movl $47,0x48(%ebx)
    submit
    cmpl $47,0x2c(%ebp)
    jne fail
    cmpl $0x007f00,0xa100(%edx)
    jne fail
    /* Opaque draws share one destination. The second triangle starts at
     * (1,1), replaces the overlapping pixel and leaves uncovered gaps. */
    leal 0xa100(%edx),%edi
    movl $64,%ecx
    movl $0x5a14ac98,%eax
    rep stosl
    leal 0x500(%ebx),%edi
    movl $batch_texture,%esi
    movl $35,%ecx
    rep movsl
    movl $batch_texture,%esi
    movl $35,%ecx
    rep movsl
    movl $0,0x508(%ebx)
    movl $0,0x50c(%ebx)
    movl $0,0x594(%ebx)
    movl $0,0x598(%ebx)
    movl $0x112233,0x51c(%ebx)
    movl $0,0x520(%ebx)
    movl $0,0x524(%ebx)
    movl $0,0x54c(%ebx)
    movl $0x874325,0x5a8(%ebx)
    movl $0,0x5ac(%ebx)
    movl $0,0x5b0(%ebx)
    movl $0,0x5d8(%ebx)
    leal 0x5b4(%ebx),%edi
    movl $3,%ecx
1:  addl $16,(%edi)
    addl $16,4(%edi)
    addl $12,%edi
    loop 1b
    movl $280,0x44(%ebx)
    movl $48,0x48(%ebx)
    movl $16,0x4c(%ebx)
    submit
    cmpl $48,0x2c(%ebp)
    jne fail
    cmpl $0x112233,0xa100(%edx)
    jne fail
    cmpl $0x874325,0xa124(%edx)
    jne fail
    cmpl $0x874325,0xa12c(%edx)
    jne fail
    cmpl $0x5a14ac98,0xa170(%edx)
    jne fail
    /* RGB565 uses the same framebuffer pitch with its own packed colors.
     * Opaque black must still replace both prior color and the sentinel. */
    leal 0xa100(%edx),%edi
    movl $64,%ecx
    movl $0x13571357,%eax
    rep stosl
    movl $2,0x518(%ebx)
    movl $2,0x5a4(%ebx)
    movl $0xf81f,0x51c(%ebx)
    movl $0,0x5a8(%ebx)
    movl $49,0x48(%ebx)
    submit
    cmpl $49,0x2c(%ebp)
    jne fail
    cmpw $0xf81f,0xa100(%edx)
    jne fail
    cmpw $0,0xa122(%edx)
    jne fail
    cmpw $0,0xa126(%edx)
    jne fail
    cmpw $0x1357,0xa168(%edx)
    jne fail
    cmpw $0x1357,0xa110(%edx)
    jne fail
    /* Both RGB565 draws sample packed alpha. The first is ALWAYS. The
     * second tests equality with the diffuse-modulated sampled alpha. */
    movl $0x80408040,0x51c(%ebx)
    movl $0x80408040,0x524(%ebx)
    movl $0x80408040,0x54c(%ebx)
    movl $0x4440,0x520(%ebx)
    movl $0x80000000,0x5a8(%ebx)
    movl $0x80000000,0x5b0(%ebx)
    movl $0x80000000,0x5d8(%ebx)
    movl $0x801c40,0x5ac(%ebx)
    movl $0x4a,0x564(%ebx)
    movl $0x4a,0x5f0(%ebx)
    movl $50,0x48(%ebx)
    submit
    cmpl $50,0x2c(%ebp)
    jne fail
    cmpw $0x4408,0xa100(%edx)
    jne fail
    cmpw $0,0xa122(%edx)
    jne fail
    movw $0x7fff,0x9b52(%edx)
    movw $0x1357,0xa126(%edx)
    movl $51,0x48(%ebx)
    submit
    cmpl $51,0x2c(%ebp)
    jne fail
    cmpw $0x4408,0xa122(%edx)
    jne fail
    cmpw $0x1357,0xa126(%edx)
    jne fail
    /* Reuse the two alpha-tested triangles but enable texture and diffuse
     * source-over blending. The overlap depends on both quantized draws. */
    movw $0xffff,0x9b52(%edx)
    movl $0x0e,0x564(%ebx)
    movl $0x0e,0x5f0(%ebx)
    orl $0x80,0x520(%ebx)
    orl $0x80,0x5ac(%ebx)
    movw $0x001f,0xa100(%edx)
    movw $0x07e0,0xa122(%edx)
    movw $0x1357,0xa126(%edx)
    movl $52,0x48(%ebx)
    submit
    cmpl $52,0x2c(%ebp)
    jne fail
    cmpw $0x2213,0xa100(%edx)
    jne fail
    cmpw $0x12e2,0xa122(%edx)
    jne fail
    cmpw $0x09ab,0xa126(%edx)
    jne fail
    cmpw $0x1357,0xa168(%edx)
    jne fail
    /* Bilinear samples at the clamped transparent texel. Alpha zero
     * and a rejected second draw must both preserve destination color. */
    movw $0x7fff,0x9b52(%edx)
    orl $1,0x564(%ebx)
    orl $1,0x5f0(%ebx)
    movl $53,0x48(%ebx)
    submit
    cmpl $53,0x2c(%ebp)
    jne fail
    cmpw $0x2213,0xa100(%edx)
    jne fail
    cmpw $0x12e2,0xa122(%edx)
    jne fail
    cmpw $0x09ab,0xa126(%edx)
    jne fail
    /* Begin a 5x5 window and accept two distinct draw descriptors.
     * Their results and fences become visible at END. */
    leal 0x800(%ebx),%edi
    movl $resident_window,%esi
    movl $6,%ecx
    rep movsl
    movl $0x800,0x40(%ebx)
    movl $24,0x44(%ebx)
    movl $54,0x48(%ebx)
    movl $32,0x4c(%ebx)
    submit
    /* The CPU backend does not advertise resident color. It must reject
     * BEGIN with NO_ENGINE without publishing a fence or changing pixels.
     * An advertised backend can also decline this particular window. */
    testl $0x10000,0x3c(%ebp)
    jnz resident_advertised
    cmpl $2,0x24(%ebp)
    jne fail
    jmp resident_unavailable
resident_advertised:
    cmpl $2,0x24(%ebp)
    je resident_unavailable
    cmpl $0,0x24(%ebp)
    jne fail
    cmpw $0x2213,0xa100(%edx)
    jne fail
    movw $0xffff,0x9b52(%edx)
    movl $0x500,0x40(%ebx)
    movl $280,0x44(%ebx)
    movl $55,0x48(%ebx)
    movl $64,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $55,0x28(%ebp)
    jne fail
    cmpl $54,0x2c(%ebp)
    jne fail
    cmpw $0x2213,0xa100(%edx)
    jne fail

    movl $56,0x48(%ebx)
    movl $16,0x4c(%ebx)
    submit
    cmpl $3,0x24(%ebp)
    jne fail
    movl $64,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $56,0x28(%ebp)
    jne fail
    cmpl $54,0x2c(%ebp)
    jne fail
    cmpw $0x12e2,0xa122(%edx)
    jne fail

    xorl %eax,%eax
    movl %eax,0x40(%ebx)
    movl %eax,0x44(%ebx)
    movl $57,0x48(%ebx)
    movl $128,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $57,0x2c(%ebp)
    jne fail
    cmpw $0x3b8a,0xa100(%edx)
    jne fail
    cmpw $0x1162,0xa122(%edx)
    jne fail
    cmpw $0x0062,0xa126(%edx)
    jne fail
    cmpw $0x1357,0xa168(%edx)
    jne fail
    jmp resident_complete
resident_unavailable:
    cmpl $53,0x2c(%ebp)
    jne fail
    cmpw $0x2213,0xa100(%edx)
    jne fail
    jmp resident_frame_done
resident_complete:
    /* One 640x480 window on a padded surface. The second descriptor
     * draws the near corner again and expands the affected region to
     * include the opposite corner before the only readback. */
    movw $0x001f,0x300fca(%edx)
    movw $0x07e0,0x39d7c2(%edx)
    movw $0x6996,0x3014d4(%edx)
    movw $0xac53,0x34ee80(%edx)
    leal 0x800(%ebx),%edi
    movl $resident_frame,%esi
    movl $6,%ecx
    rep movsl
    movl $0x800,0x40(%ebx)
    movl $24,0x44(%ebx)
    movl $58,0x48(%ebx)
    movl $32,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail

    movl $0x300000,0x500(%ebx)
    movl $1344,0x504(%ebx)
    movl $650,0x510(%ebx)
    movl $490,0x514(%ebx)
    leal 0x528(%ebx),%edi
    movl $3,%ecx
1:  addl $80,(%edi)
    addl $48,4(%edi)
    addl $12,%edi
    loop 1b
    leal 0x500(%ebx),%esi
    leal 0x58c(%ebx),%edi
    movl $35,%ecx
    rep movsl
    leal 0x5b4(%ebx),%edi
    movl $3,%ecx
1:  addl $10176,(%edi)
    addl $7616,4(%edi)
    addl $12,%edi
    loop 1b

    movl $0x500,0x40(%ebx)
    movl $140,0x44(%ebx)
    movl $59,0x48(%ebx)
    movl $64,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    movl $280,0x44(%ebx)
    movl $60,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $58,0x2c(%ebp)
    jne fail
    cmpw $0x001f,0x300fca(%edx)
    jne fail
    cmpw $0x07e0,0x39d7c2(%edx)
    jne fail

    xorl %eax,%eax
    movl %eax,0x40(%ebx)
    movl %eax,0x44(%ebx)
    movl $61,0x48(%ebx)
    movl $128,0x4c(%ebx)
    submit
    cmpl $61,0x2c(%ebp)
    jne fail
    cmpw $0x330d,0x300fca(%edx)
    jne fail
    cmpw $0x25e4,0x39d7c2(%edx)
    jne fail
    cmpw $0x6996,0x3014d4(%edx)
    jne fail
    cmpw $0xac53,0x34ee80(%edx)
    jne fail

    /* Five overlapping draws. A wide middle record separates two narrow
     * pairs. Match the complete surface against ordered single draws. */
    leal 0xa00(%ebx),%edi
    .rept 5
    leal 0x500(%ebx),%esi
    movl $35,%ecx
    rep movsl
    .endr
    leal 0xb18(%ebx),%edi
    movl $(90*16),0x34(%edi)
    movl $(45*16),0x44(%edi)
    leal 0xa00(%ebx),%edi
    movl $prefix_colors,%esi
    movl $5,%ecx
1:  lodsl
    movl %eax,0x1c(%edi)
    movl %eax,0x24(%edi)
    movl %eax,0x4c(%edi)
    addl $140,%edi
    loop 1b

    call prefix_seed
    movl $62,%esi
    movl $0xa00,%edi
1:  pushl %esi
    pushl %edi
    leal (%ebx,%edi),%esi
    leal 0x1000(%ebx),%edi
    movl $35,%ecx
    rep movsl
    popl %edi
    popl %esi
    movl $0x1000,0x40(%ebx)
    movl $140,0x44(%ebx)
    movl %esi,0x48(%ebx)
    movl $8,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl %esi,0x2c(%ebp)
    jne fail
    incl %esi
    addl $140,%edi
    cmpl $67,%esi
    jne 1b
    cmpw $0x1357,0x300fca(%edx)
    je fail
    leal 0x300fca(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $480,%eax
1:  movl $640,%ecx
    rep movsw
    addl $64,%esi
    decl %eax
    jne 1b

    call prefix_seed
    movl $0xa00,0x40(%ebx)
    movl $700,0x44(%ebx)
    movl $67,0x48(%ebx)
    movl $16,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $67,0x2c(%ebp)
    jne fail
    leal 0x300fca(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $480,%eax
1:  movl $640,%ecx
    repe cmpsw
    jne fail
    addl $64,%esi
    decl %eax
    jne 1b
    movl $prefix_ok,%esi
    call prefix_report

    /* A full texture upload in successive descriptors forces an intermediate
     * flush. Every descriptor snapshots a different value in the last row. */
    leal texture_offset(%edx),%edi
    movl $0x07e007e0,%eax
    movl $32768,%ecx
    rep stosl
    leal 0x500(%ebx),%esi
    leal 0x1000(%ebx),%edi
    movl $35,%ecx
    rep movsl
    movl $texture_offset,0x1050(%ebx)
    movl $512,0x1054(%ebx)
    movl $256,0x1058(%ebx)
    movl $256,0x105c(%ebx)
    .set tex_last, texture_offset + 131070
    .set sample_last, 65536
    .irp uv, 0x1068, 0x1074, 0x1080
    movl $sample_last,\uv(%ebx)
    movl $sample_last,\uv+4(%ebx)
    .endr
    call prefix_seed
    movl $68,%esi
    movl $8,%edi
    call coalesce_draw_sequence
    cmpw $0x1357,0x300fca(%edx)
    je fail
    pushl %esi
    movl $coalesce_baseline,%esi
    call prefix_report
    popl %esi
    leal 0x300fca(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $480,%eax
1:  movl $640,%ecx
    rep movsw
    addl $64,%esi
    decl %eax
    jne 1b

    call prefix_seed
    movl $0x800,0x40(%ebx)
    movl $24,0x44(%ebx)
    movl $72,0x48(%ebx)
    movl $32,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    movl $73,%esi
    movl $64,%edi
    call coalesce_draw_sequence
    cmpl $72,0x2c(%ebp)
    jne fail
    cmpw $0x1357,0x300fca(%edx)
    jne fail
    movl $0,0x40(%ebx)
    movl $0,0x44(%ebx)
    movl $77,0x48(%ebx)
    movl $128,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $77,0x2c(%ebp)
    jne fail
    movl $coalesce_end,%esi
    call prefix_report
    leal 0x300fca(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $480,%eax
1:  movl $640,%ecx
    repe cmpsw
    jne fail
    addl $64,%esi
    decl %eax
    jne 1b
    movl $coalesce_ok,%esi
    call prefix_report

    /* Exercise resident slot reuse, in-place source changes and eviction.
     * Each layer is blended over the result of the preceding layer. */
    leal 0x1000(%ebx),%esi
    leal 0x1a00(%ebx),%edi
    movl $35,%ecx
    rep movsl
    movl $8,0x1a54(%ebx)
    movl $2,0x1a58(%ebx)
    movl $2,0x1a5c(%ebx)
    call prefix_seed
    movl $401,%esi
    movl $8,%edi
    call cache_sequence
    cmpw $0x1357,0x300fca(%edx)
    je fail
    leal 0x300fca(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $480,%eax
1:  movl $640,%ecx
    rep movsw
    addl $64,%esi
    decl %eax
    jne 1b

    call prefix_seed
    movl $0x800,0x40(%ebx)
    movl $24,0x44(%ebx)
    movl $421,0x48(%ebx)
    movl $32,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    movl $422,%esi
    movl $64,%edi
    call cache_sequence
    cmpl $421,0x2c(%ebp)
    jne fail
    cmpw $0x1357,0x300fca(%edx)
    jne fail
    movl $0,0x40(%ebx)
    movl $0,0x44(%ebx)
    movl $440,0x48(%ebx)
    movl $128,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $440,0x2c(%ebp)
    jne fail
    leal 0x300fca(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $480,%eax
1:  movl $640,%ecx
    repe cmpsw
    jne fail
    addl $64,%esi
    decl %eax
    jne 1b
    movl $texture_cache_ok,%esi
    call prefix_report

    /* Compare a resident batch containing an invisible collinear primitive
     * against both visible draws in submission order. */
    leal 0x1000(%ebx),%esi
    leal 0x108c(%ebx),%edi
    movl $35,%ecx
    rep movsl
    leal 0x1000(%ebx),%esi
    movl $35,%ecx
    rep movsl
    movl $(5*16),0x10b4(%ebx)
    movl $(3*16),0x10b8(%ebx)
    movl $(6*16),0x10c0(%ebx)
    movl $(4*16),0x10c4(%ebx)
    movl $(7*16),0x10cc(%ebx)
    movl $(5*16),0x10d0(%ebx)
    leal 0x108c(%ebx),%esi
    leal 0x1200(%ebx),%edi
    movl $35,%ecx
    rep movsl
    call prefix_seed
    movl $0x1000,0x40(%ebx)
    movl $140,0x44(%ebx)
    movl $78,0x48(%ebx)
    movl $8,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    movl $79,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    leal 0x300fca(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $480,%eax
1:  movl $640,%ecx
    rep movsw
    addl $64,%esi
    decl %eax
    jne 1b

    call prefix_seed
    movl $0x800,0x40(%ebx)
    movl $24,0x44(%ebx)
    movl $80,0x48(%ebx)
    movl $32,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    movl $0x1200,0x40(%ebx)
    movl $140,0x44(%ebx)
    movl $81,0x48(%ebx)
    movl $64,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    movl $0x1000,0x40(%ebx)
    movl $420,0x44(%ebx)
    movl $82,0x48(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $80,0x2c(%ebp)
    jne fail
    cmpw $0x1357,0x300fca(%edx)
    jne fail
    movl $0,0x40(%ebx)
    movl $0,0x44(%ebx)
    movl $83,0x48(%ebx)
    movl $128,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $83,0x2c(%ebp)
    jne fail
    leal 0x300fca(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $480,%eax
1:  movl $640,%ecx
    repe cmpsw
    jne fail
    addl $64,%esi
    decl %eax
    jne 1b
    movl $noop_ok,%esi
    call prefix_report


    /* Compare point and bilinear source-over over the entire 640x480 window.
     * Each 200x90 primitive exceeds the legacy rectangular target. */
    movl $(20*16+3),0x528(%ebx)
    movl $(10*16+5),0x52c(%ebx)
    movl $(220*16+3),0x534(%ebx)
    movl $(10*16+5),0x538(%ebx)
    movl $(20*16+3),0x540(%ebx)
    movl $(100*16+5),0x544(%ebx)
    movl $0,0x568(%ebx)
    movl $0,0x56c(%ebx)
    movl $65536,0x574(%ebx)
    movl $0,0x578(%ebx)
    movl $0,0x580(%ebx)
    movl $65536,0x584(%ebx)
    movw $0xfc00,0x9b40(%edx)
    movw $0x83e0,0x9b42(%edx)
    movw $0x801f,0x9b50(%edx)
    movw $0x7fff,0x9b52(%edx)
    andl $~1,0x564(%ebx)
    movl $84,wide_fence
    call wide_compare
    orl $1,0x564(%ebx)
    call wide_compare
    movl $wide_ok,%esi
    call wide_report

    /* A flat RGB565 draw between two textured layers must remain resident.
     * Compare against the same operations synchronized individually. */
    testl $0x20000,0x3c(%ebp)
    jz fail
    leal 0x500(%ebx),%esi
    leal 0x1300(%ebx),%edi
    movl $20,%ecx
    rep movsl
    movl $0x73a57937,0x131c(%ebx)
    movl $192,0x1320(%ebx)
    movl $0x281ecd52,0x1324(%ebx)
    movl $0xe7c810d5,0x134c(%ebx)
    call wide_seed
    movl $0x500,0x40(%ebx)
    movl $140,0x44(%ebx)
    movl $92,0x48(%ebx)
    movl $8,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    movl $0x1300,0x40(%ebx)
    movl $80,0x44(%ebx)
    movl $93,0x48(%ebx)
    movl $4,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    movl $0x500,0x40(%ebx)
    movl $140,0x44(%ebx)
    movl $94,0x48(%ebx)
    movl $8,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpw $0x2112,(0x300000+10*1344+20*2)(%edx)
    je fail
    leal 0x300fca(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $480,%eax
1:  movl $640,%ecx
    rep movsw
    addl $64,%esi
    decl %eax
    jne 1b

    call wide_seed
    movl $0x800,0x40(%ebx)
    movl $24,0x44(%ebx)
    movl $95,0x48(%ebx)
    movl $32,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    movl $0x500,0x40(%ebx)
    movl $140,0x44(%ebx)
    movl $96,0x48(%ebx)
    movl $64,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    movl $0x1300,0x40(%ebx)
    movl $80,0x44(%ebx)
    movl $97,0x48(%ebx)
    movl $256,0x4c(%ebx)
    xorl $640,0x1320(%ebx)
    submit
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $96,0x28(%ebp)
    jne fail
    xorl $640,0x1320(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    movl $0x500,0x40(%ebx)
    movl $140,0x44(%ebx)
    movl $98,0x48(%ebx)
    movl $64,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $95,0x2c(%ebp)
    jne fail
    cmpw $0x2112,(0x300000+10*1344+20*2)(%edx)
    jne fail
    movl $0,0x40(%ebx)
    movl $0,0x44(%ebx)
    movl $99,0x48(%ebx)
    movl $128,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl $99,0x2c(%ebp)
    jne fail
    leal 0x300fca(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $480,%eax
1:  movl $640,%ecx
    repe cmpsw
    jne fail
    addl $64,%esi
    decl %eax
    jne 1b
    movl $flat_resident_ok,%esi
    call prefix_report

    /* Both point and bilinear use an exact CPU reference for a 610Ă—454
     * triangle whose unscaled area exceeds the affine shader's accumulator. */
    movl $(15*16),0x528(%ebx)
    movl $(6*16),0x52c(%ebx)
    movl $(625*16),0x534(%ebx)
    movl $(6*16),0x538(%ebx)
    movl $(15*16),0x540(%ebx)
    movl $(460*16),0x544(%ebx)
    movl $201,wide_fence
    andl $~1,0x564(%ebx)
    call wide_compare
    orl $1,0x564(%ebx)
    call wide_compare
    movl $scaled_affine_ok,%esi
    call prefix_report

    leal 0x500(%ebx),%edi
    movl $wide_sync_packet,%esi
    movl $35,%ecx
    rep movsl
    movl $0x07e0f800,0x9b40(%edx)
    movl $0xffef001f,0x9b50(%edx)
    call wide_sync_compare
    movl $1,0x564(%ebx)
    call wide_sync_compare
    movl $80,wide_sync_bytes
    movl $4,wide_sync_op
    call wide_sync_compare
    movl $wide_sync_ok,%esi
    call prefix_report

resident_frame_done:
    testl $0x400000,0x3c(%ebp)
    jz sync_done
    /* One synchronous doorbell, tagged result and fence at offset zero. */
    movl $command,%esi
    leal 0x100(%ebx),%edi
    movl $16,%ecx
    rep movsl
    movl $0,0x800(%edx)
    movl $0x100,0x40(%ebx)
    movl $64,0x44(%ebx)
    movl $251,0x48(%ebx)
    movl $2,0x4c(%ebx)
    movl $0x40,0x44(%ebp)
    cmpl $0x42530000,0x40(%ebx)
    jne fail
    cmpl $251,0(%ebx)
    jne fail
    cmpl $251,0x2c(%ebp)
    jne fail
    cmpl $0x07e007e0,0x800(%edx)
    jne fail
    /* A rejected packet cannot advance completion or touch the target. */
    movl $0x100,0x40(%ebx)
    movl $63,0x44(%ebx)
    movl $252,0x48(%ebx)
    movl $0,0x800(%edx)
    movl $0x40,0x44(%ebp)
    cmpl $0x42530001,0x40(%ebx)
    jne fail
    movl $0,0x44(%ebp)
    cmpl $1,0x24(%ebp)
    jne fail
    cmpl $251,0(%ebx)
    jne fail
    cmpl $251,0x2c(%ebp)
    jne fail
    cmpl $0,0x800(%edx)
    jne fail
    /* Two untextured triangles. A malformed second packet must reject
     * the entire list before the first triangle reaches the surface. */
    testl $0x800000,0x3c(%ebp)
    jz flat_done
    leal 0x100(%ebx),%edi
    xorl %eax,%eax
    movl $70,%ecx
    rep stosl
    leal 0x100(%ebx),%edi
    movl $triangle,%esi
    movl $20,%ecx
    rep movsl
    movl $0,0x108(%ebx)
    movl $0,0x10c(%ebx)
    movl $0,0x120(%ebx)
    movl $0,0x130(%ebx)
    movl $0,0x13c(%ebx)
    movl $0,0x148(%ebx)
    leal 0x100(%ebx),%esi
    leal 0x18c(%ebx),%edi
    movl $20,%ecx
    rep movsl
    movl $0x123456,0x1a8(%ebx)
    movl $1,0x1dc(%ebx)
    movl $0,0x8000(%edx)
    movl $0x100,0x40(%ebx)
    movl $280,0x44(%ebx)
    movl $8192,0x4c(%ebx)
    movl $0x40,0x44(%ebp)
    cmpl $0x42530001,0x40(%ebx)
    jne fail
    cmpl $0,0x8000(%edx)
    jne fail
    cmpl $251,(%ebx)
    jne fail
    movl $0,0x1dc(%ebx)
    movl $0x100,0x40(%ebx)
    movl $0x40,0x44(%ebp)
    cmpl $0x42530000,0x40(%ebx)
    jne fail
    cmpl $252,(%ebx)
    jne fail
    cmpl $0x123456,0x8000(%edx)
    jne fail
    movl $flat_ok,%esi
    call prefix_report
flat_done:
    movl $sync_ok,%esi
    call prefix_report
sync_done:
    movl $passed,%esi
    jmp report
alpha_test_fail:
    movl $alpha_test_failed,%esi
    jmp report
row_views_fail:
    movl $row_views_failed,%esi
    jmp report
fail:
    movl $failed,%esi
report:
    movw $0x3f8,%dx
1:  lodsb
    testb %al,%al
    jz 2f
    outb %al,%dx
    jmp 1b
2:  hlt
    jmp 2b
command:
    .long 1,2,2,2, 0,2048,0,1, 0,0,0,0, 0x07e0,0,0,0
triangle:
    .long 0x8000,32,0xa000,16,8,8,4,0x00332211,1,0
    .long 0,0,0,64,0,400,0,64,0,0
large_triangle:
    .long 0x100000,2048,0x200000,1024,512,512,4,0x006f7298,33,0
    .long 0,0,0x5a5a,8192,0,0x5a5a,0,8192,0x5a5a,0
side_by_side:
    .long 0x500000,128,0x500020,128,4,4,4,0,33,0
    .long 0,0,100,64,0,100,0,64,100,0
    .long 0x500040,128,2,2,2,0
    .long 0,0,1,0,0,3,0,0,7
virgl_triangles:
    .long 0x9000,40,0,0,8,8,4,0xab136bd5,0,0
    .long 16,16,0,80,16,0,16,80,0,0
    .long 0x9000,40,0,0,8,8,4,0xcd6a4321,0,0
    .long 80,16,0,16,80,0,80,80,0,0
    .long 0x9400,24,0,0,8,8,2,0xa37e,0,0
    .long 24,24,0,72,24,0,24,72,0,0
virgl_textures:
    .long 0x9600,48,0,0,10,9,4,0,0,0
    .long 16,16,0,144,16,0,16,144,0,0
    .long 0x9b00,16,2,2,4,0
    .long 0,0,1,65535,0,1,0,65535,1
    .long 0x9780,48,0x9c00,24,10,9,4,0x9b6ad1,1,0
    .long 16,16,50,16,144,50,144,16,50,0
    .long 0x9b40,16,2,2,2,2
    .long 0,0,30000,0,65536,40000,65536,0,60000
virgl_expected_tex: .long 0x156bae,0x5d3c91,0x173069,0x934aac
batch_texture:
    .long 0xa100,32,0xa500,16,8,8,4,0x80ff0000,193,0x80ff0000
    .long 0,0,50,64,0,50,0,64,50,0x80ff0000
    .long 0x9b40,16,2,2,2,2
    .long 65536,65536,1,65536,65536,1,65536,65536,1
resident_window: .long 0xa100,32,0,0,5,5
resident_frame: .long 0x300000,1344,5,3,640,480
virgl_expected_modulated: .long 0x9b0000,0x006a00,0x0000d1,0x9b6ad1
alpha_test_failed: .asciz "guest F86GCU alpha test FAILED\n"
row_views_failed: .asciz "guest F86GCU disjoint columns refused\n"
flat_ok: .asciz "guest F86GCU untextured batch OK\n"
sync_ok: .asciz "guest synchronous F86GCU completion OK\n"
passed: .asciz "guest F86GCU rectangles and triangles OK\n"
failed: .asciz "guest F86GCU rectangles and triangles FAILED\n"
#if WGPU_WORKSPACE_MIB == 0
disabled: .asciz "guest F86GCU disabled, 8 MiB VGA OK\n"
#endif

prefix_seed:
    leal 0x300fca(%edx),%edi
    movl $0x13571357,%eax
    movl $480,%esi
1:  movl $320,%ecx
    rep stosl
    addl $64,%edi
    decl %esi
    jne 1b
    ret
prefix_report:
    pushl %edx
    movw $0x3f8,%dx
1:  lodsb
    testb %al,%al
    jz 2f
    outb %al,%dx
    jmp 1b
2:  popl %edx
    ret
prefix_colors: .long 0x80ff0000,0x8000ff00,0x80ffffff,0x800000ff,0x80a040f0
prefix_ok: .asciz "guest mixed fallback batch matches ordered singles\n"

coalesce_draw_sequence:
    movl $coalesce_texels,%ecx
1:  movw (%ecx),%ax
    movw %ax,tex_last(%edx)
    movl $0x1000,0x40(%ebx)
    movl $140,0x44(%ebx)
    movl %esi,0x48(%ebx)
    movl %edi,0x4c(%ebx)
    pushl %ecx
    submit
    popl %ecx
    cmpl $0,0x24(%ebp)
    jne fail
    incl %esi
    addl $2,%ecx
    cmpl $coalesce_texels+8,%ecx
    jne 1b
    ret

cache_sequence:
    xorl %ecx,%ecx
1:  pushl %ecx
    movzbl texture_cache_order(%ecx),%eax
    shll $5,%eax
    addl $(texture_offset+0x20000),%eax
    movl %eax,0x1a50(%ebx)
    movl texture_cache_colors(,%ecx,4),%ecx
    movl %ecx,(%edx,%eax)
    movl %ecx,8(%edx,%eax)
    movl $0x1a00,0x40(%ebx)
    movl $140,0x44(%ebx)
    movl %esi,0x48(%ebx)
    movl %edi,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    popl %ecx
    incl %esi
    incl %ecx
    cmpl $12,%ecx
    jb 1b
    ret
texture_cache_order: .byte 0,1,0,2,3,4,5,6,7,8,1,0
texture_cache_colors:
    .long 0xfc00fc00,0x83e083e0,0xfc00fc00,0x801f801f,0x9ff89ff8,0x9a529a52
    .long 0xffe0ffe0,0xfe10fe10,0x981f981f,0xfabcfabc,0x83e083e0,0x801f801f
texture_cache_ok: .asciz "guest ordered resident texture cache matches CPU\n"

coalesce_texels: .word 0xf800,0x07e0,0x001f,0xffff
coalesce_baseline: .asciz "guest resident regression baseline completed\n"
coalesce_end: .asciz "guest resident regression END completed\n"
coalesce_ok: .asciz "guest resident queue flush matches ordered texture changes\n"


noop_ok: .asciz "guest resident zero-area descriptors preserve pixels and completion\n"

wide_compare:
    call wide_seed
    movl $0x500,0x40(%ebx)
    movl $140,0x44(%ebx)
    movl wide_fence,%eax
    movl %eax,0x48(%ebx)
    movl $8,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl %eax,0x2c(%ebp)
    jne fail
    incl wide_fence
    cmpw $0x2112,(0x300000+10*1344+20*2)(%edx)
    je fail
    leal 0x300fca(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $480,%eax
1:  movl $640,%ecx
    rep movsw
    addl $64,%esi
    decl %eax
    jne 1b

    call wide_seed
    movl $0x800,0x40(%ebx)
    movl $24,0x44(%ebx)
    movl wide_fence,%eax
    movl %eax,0x48(%ebx)
    movl $32,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    incl wide_fence
    movl $0x500,0x40(%ebx)
    movl $140,0x44(%ebx)
    movl wide_fence,%eax
    movl %eax,0x48(%ebx)
    movl $64,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    incl wide_fence
    cmpw $0x2112,(0x300000+10*1344+20*2)(%edx)
    jne fail
    movl $0,0x40(%ebx)
    movl $0,0x44(%ebx)
    movl wide_fence,%eax
    movl %eax,0x48(%ebx)
    movl $128,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl %eax,0x2c(%ebp)
    jne fail
    incl wide_fence
    leal 0x300fca(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $480,%eax
1:  movl $640,%ecx
    repe cmpsw
    jne fail
    addl $64,%esi
    decl %eax
    jne 1b
    ret
wide_seed:
    leal 0x300fca(%edx),%edi
    movl $0x21122112,%eax
    movl $480,%esi
1:  movl $320,%ecx
    rep stosl
    addl $64,%edi
    decl %esi
    jne 1b
    ret
wide_report:
    pushl %edx
    movw $0x3f8,%dx
1:  lodsb
    testb %al,%al
    jz 2f
    outb %al,%dx
    jmp 1b
2:  popl %edx
    ret
wide_fence: .long 0
wide_ok: .asciz "guest wide resident point and bilinear exact\n"

flat_resident_ok: .asciz "guest resident flat and textured draws preserve order and completion\n"
wide_sync_compare:
    /* Each half of the pair uses the same asymmetric triangle, texture and
     * padded XRGB8888 framebuffer. Constant Gouraud selects the CPU path. */
    call wide_sync_seed
    movl $0,0x520(%ebx)
    movl $0,0x524(%ebx)
    movl $0,0x54c(%ebx)
    call wide_sync_submit
    cmpl $0x00b1c2d3,(0x300000+12*544+8*4)(%edx)
    je fail
    leal 0x300000(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $(136*128),%ecx
    rep movsl
    call wide_sync_seed
    movl $64,0x520(%ebx)
    movl $0x0013ba75,0x524(%ebx)
    movl $0x0013ba75,0x54c(%ebx)
    call wide_sync_submit
    leal 0x300000(%edx),%esi
    leal 0x480000(%edx),%edi
    movl $(136*128),%ecx
    repe cmpsl
    jne fail
    ret

wide_sync_seed:
    leal 0x300000(%edx),%edi
    movl $0x00b1c2d3,%eax
    movl $(136*128),%ecx
    rep stosl
    ret

wide_sync_submit:
    movl $0x500,0x40(%ebx)
    movl wide_sync_bytes,%eax
    movl %eax,0x44(%ebx)
    movl wide_sync_fence,%eax
    movl %eax,0x48(%ebx)
    movl wide_sync_op,%ecx
    movl %ecx,0x4c(%ebx)
    submit
    cmpl $0,0x24(%ebp)
    jne fail
    cmpl %eax,0x2c(%ebp)
    jne fail
    incl wide_sync_fence
    ret

wide_sync_packet:
    .long 0x300000,544,0,0,128,128,4,0x0013ba75,0,0
    .long (7*16+3),(11*16+5),0,(117*16+3),(13*16+5),0,(15*16+3),(102*16+5),0,0
    .long 0x9b40,16,2,2,2,0
    .long 0,0,1,65536,0,1,0,65536,1
wide_sync_fence: .long 100
wide_sync_bytes: .long 140
wide_sync_op: .long 8
wide_sync_ok: .asciz "guest wide synchronous point bilinear and flat match CPU\n"

scaled_affine_ok: .asciz "guest full-size scaled affine textures match CPU\n"
.org 15360
