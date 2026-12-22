/* SPDX-License-Identifier: GPL-3.0-or-later */
.section .rdata,"dr"
#ifdef __i386__
.globl _bare_logo_pixels
_bare_logo_pixels:
#else
.globl bare_logo_pixels
bare_logo_pixels:
#endif
.incbin "native/assets/fenix86-splash.rgb"
