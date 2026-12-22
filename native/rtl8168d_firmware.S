/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Firmware data has the separate notice in firmware/REALTEK-NOTICE. */
.section .rdata,"dr"
#ifdef __i386__
# define C_SYMBOL(name) _##name
#else
# define C_SYMBOL(name) name
#endif

.globl C_SYMBOL(bare_rtl8168d_1)
C_SYMBOL(bare_rtl8168d_1):
.incbin "native/firmware/rtl8168d-1.fw"
.globl C_SYMBOL(bare_rtl8168d_1_end)
C_SYMBOL(bare_rtl8168d_1_end):

.globl C_SYMBOL(bare_rtl8168d_2)
C_SYMBOL(bare_rtl8168d_2):
.incbin "native/firmware/rtl8168d-2.fw"
.globl C_SYMBOL(bare_rtl8168d_2_end)
C_SYMBOL(bare_rtl8168d_2_end):

.globl C_SYMBOL(bare_rtl8168e_1)
C_SYMBOL(bare_rtl8168e_1):
.incbin "native/firmware/rtl8168e-1.fw"
.globl C_SYMBOL(bare_rtl8168e_1_end)
C_SYMBOL(bare_rtl8168e_1_end):

.globl C_SYMBOL(bare_rtl8168e_2)
C_SYMBOL(bare_rtl8168e_2):
.incbin "native/firmware/rtl8168e-2.fw"
.globl C_SYMBOL(bare_rtl8168e_2_end)
C_SYMBOL(bare_rtl8168e_2_end):

.globl C_SYMBOL(bare_rtl8168e_3)
C_SYMBOL(bare_rtl8168e_3):
.incbin "native/firmware/rtl8168e-3.fw"
.globl C_SYMBOL(bare_rtl8168e_3_end)
C_SYMBOL(bare_rtl8168e_3_end):

.globl C_SYMBOL(bare_rtl8168f_1)
C_SYMBOL(bare_rtl8168f_1):
.incbin "native/firmware/rtl8168f-1.fw"
.globl C_SYMBOL(bare_rtl8168f_1_end)
C_SYMBOL(bare_rtl8168f_1_end):

.globl C_SYMBOL(bare_rtl8168f_2)
C_SYMBOL(bare_rtl8168f_2):
.incbin "native/firmware/rtl8168f-2.fw"
.globl C_SYMBOL(bare_rtl8168f_2_end)
C_SYMBOL(bare_rtl8168f_2_end):

.globl C_SYMBOL(bare_rtl8168g_2)
C_SYMBOL(bare_rtl8168g_2):
.incbin "native/firmware/rtl8168g-2.fw"
.globl C_SYMBOL(bare_rtl8168g_2_end)
C_SYMBOL(bare_rtl8168g_2_end):

.globl C_SYMBOL(bare_rtl8168g_3)
C_SYMBOL(bare_rtl8168g_3):
.incbin "native/firmware/rtl8168g-3.fw"
.globl C_SYMBOL(bare_rtl8168g_3_end)
C_SYMBOL(bare_rtl8168g_3_end):

.globl C_SYMBOL(bare_rtl8168h_2)
C_SYMBOL(bare_rtl8168h_2):
.incbin "native/firmware/rtl8168h-2.fw"
.globl C_SYMBOL(bare_rtl8168h_2_end)
C_SYMBOL(bare_rtl8168h_2_end):
