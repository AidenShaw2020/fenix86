/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Firmware data uses its separate licence in native/firmware. */
.section .rdata,"dr"
#ifdef __i386__
# define C_SYMBOL(name) _##name
#else
# define C_SYMBOL(name) name
#endif

.globl C_SYMBOL(bare_rtl8153b_2)
C_SYMBOL(bare_rtl8153b_2):
.incbin "native/firmware/rtl8153b-2.fw"
.globl C_SYMBOL(bare_rtl8153b_2_end)
C_SYMBOL(bare_rtl8153b_2_end):

.globl C_SYMBOL(bare_rtl8153a_2)
C_SYMBOL(bare_rtl8153a_2):
.incbin "native/firmware/rtl8153a-2.fw"
.globl C_SYMBOL(bare_rtl8153a_2_end)
C_SYMBOL(bare_rtl8153a_2_end):

.globl C_SYMBOL(bare_rtl8153a_3)
C_SYMBOL(bare_rtl8153a_3):
.incbin "native/firmware/rtl8153a-3.fw"
.globl C_SYMBOL(bare_rtl8153a_3_end)
C_SYMBOL(bare_rtl8153a_3_end):

.globl C_SYMBOL(bare_rtl8153a_4)
C_SYMBOL(bare_rtl8153a_4):
.incbin "native/firmware/rtl8153a-4.fw"
.globl C_SYMBOL(bare_rtl8153a_4_end)
C_SYMBOL(bare_rtl8153a_4_end):
