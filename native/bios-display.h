/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_BIOS_DISPLAY_H
#define FENIX86_BIOS_DISPLAY_H
#include "install-display.h"
extern void bios_line(unsigned position, const char *s, unsigned count, unsigned color);

static void plane(unsigned mask)
{
    out(0x3c4, 2);
    out(0x3c5, mask);
}

static void rectangle(unsigned x, unsigned y, unsigned w, unsigned h, unsigned color)
{
    y = y ? y*7/8 - 70 : 0;
    h = h * 7 / 8;
    if (!y) h = 350;
    unsigned outer = x == 2 ? BACKGROUND : color == PANEL && h == 14 && !(y % 14) && x != 3 ? SLATE : PANEL;
    if (!w || y >= 350 || h > 350 - y)
        return;
    for (unsigned bit = 1; bit <= 8; bit <<= 1) {
        plane(bit);
        unsigned dest = y * 80 + x, rows = h;
        while (rows--) {
            unsigned offset = dest, n = w-2;
            unsigned d = x ? corner(rows, h) : 0;
            unsigned char ink = (color & bit) ? 255 : 0;
            unsigned char edge = (outer & bit) ? 255 : 0;
            unsigned char l = ink ^ ((ink ^ edge) & ~(255u >> d));
            unsigned char r = ink ^ ((ink ^ edge) & ~(255u << d));
            if (w == 1) { n = 0; r = (TRACK & bit) ? 255 : 0; }
            __asm__ volatile("pushw %%es; pushw $0xa000; popw %%es; "
                             "movb %b3, %%es:(%%di); incw %%di; rep stosb; "
                             "movb %b4, %%es:(%%di); popw %%es"
                             : "+&D"(offset), "+&c"(n) : "a"(ink), "b"(l), "d"(r) : "memory");
            dest += 80;
        }
    }
    plane(15);
}

static void caption(unsigned row, unsigned center, const char *text, unsigned color)
{
    unsigned len = 0;
    while (text[len] && len < 78)
        ++len;
    bios_line((row*7/8 - 70) * 80 + (center * 2 - len) / 2, text, len, color);
}

#endif
