/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise RX/TX ring reuse against the isolated QEMU gateway. */
.code16
.text
.globl _start
.macro outreg register, value
    mov $\register, %dx
    mov $\value, %al
    out %al, %dx
.endm
_start:
    cli
    xor %ax,%ax
    mov %ax,%ds
    mov %ax,%es
    mov %ax,%ss
    mov $0x7b00,%sp
    cld
    outreg 0x300, 0x21
    outreg 0x30e, 0x49
    outreg 0x301, 0x46
    outreg 0x302, 0x80
    outreg 0x303, 0x46
    outreg 0x30c, 0x04
    outreg 0x300, 0x61
    outreg 0x307, 0x47
    outreg 0x300, 0x22
    mov $0x47, %bh
next_burst:
    mov $72,%bp
send_arp:
    call send_frame
    mov $0x307, %dx
    mov $0x800000, %ecx
1:  in %dx,%al
#ifdef ETHERNET_LINK_CYCLE
    test $8,%al
    jnz fail
#endif
    test $1,%al
    jnz received
    decl %ecx
    jnz 1b
    jmp fail
received:
    outreg 0x308, 4
    mov $0x309, %dx
    mov %bh, %al
    out %al, %dx
    outreg 0x30a, 42
    outreg 0x30b, 0
    outreg 0x300, 0x0a
    mov $0x310,%dx
    mov $0x8000,%di
    mov $21,%cx
    rep insw
    cmpw $0x0608, 0x800c
    jne fail
    cmpw $0x0200, 0x8014
    jne fail
    cmpl $0x0202000a, 0x801c
    jne fail
#ifdef ETHERNET_LINK_CYCLE
    mov frame+31,%al
    cmp %al,0x8029
    jne fail
#endif
    mov $0x303, %dx
    mov %bh, %al
    out %al, %dx
    inc %bh
    cmp $0x80, %bh
    jne 2f
    mov $0x46, %bh
2:  dec %bp
    jnz send_arp
#ifdef ETHERNET_LINK_CYCLE
    cmpb $17,frame+31
    je pass
    mov $waiting_down,%si
    call line
    call key
    incb frame+31
    call send_frame
    mov $0x307,%dx
    in %dx,%al
    and $0x0b,%al
    cmp $2,%al
    jne fail
    mov $0x304,%dx
    in %dx,%al
    and $0x31,%al
    cmp $0x11,%al
    jne fail
    mov $waiting_up,%si
    call line
    call key
    incb frame+31
    jmp next_burst
#else
    jmp pass
#endif

send_frame:
    outreg 0x307, 0xff
    outreg 0x308, 0
    outreg 0x309, 0x40
    outreg 0x30a, 60
    outreg 0x30b, 0
    outreg 0x300, 0x12
    mov $frame, %si
    mov $30, %cx
    mov $0x310, %dx
    rep outsw
    outreg 0x304, 0x40
    outreg 0x305, 60
    outreg 0x306, 0
    outreg 0x300, 0x26
    ret

#ifdef ETHERNET_LINK_CYCLE
key:
    push %bx
    sti
    xor %ax,%ax
    int $0x16
    cli
    pop %bx
    ret
#endif

pass:
    mov $passed,%si
    jmp finish
fail:
    mov $failed,%si
finish:
    call line
3:  hlt
    jmp 3b
line:
    outreg 0x3fb, 3
    mov $0x3f8,%dx
4:  lodsb
    test %al,%al
    jz 5f
    out %al,%dx
    jmp 4b
5:  ret

frame:
    .byte 255,255,255,255,255,255,0x52,0x54,0,0x12,0x34,0x56,0x08,0x06
    .byte 0,1,0x08,0,6,4,0,1,0x52,0x54,0,0x12,0x34,0x56,10,0,2,15
    .byte 0,0,0,0,0,0,10,0,2,2
    .space 18
#ifdef ETHERNET_LINK_CYCLE
waiting_down: .asciz "ARP before OK\n"
waiting_up: .asciz "PTX CRS down OK\n"
passed: .asciz "ARP recovered OK\n"
failed: .asciz "Ethernet failed\n"
#else
passed: .asciz "guest ARP reply OK\n"
failed: .asciz "guest ARP reply failed\n"
#endif
.org 510
.word 0xaa55
