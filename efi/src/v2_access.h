/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_V2_ACCESS_H
#define FENIX86_V2_ACCESS_H
#include <stdint.h>
#include <stdbool.h>

typedef struct {
    unsigned width, length, reg;
    enum { V2_LOAD, V2_STORE, V2_IMM, V2_FST, V2_FSTP } kind;
    uint32_t value;
} V2Access;

/* One memory operand, 32-bit address size. The CPU supplies the actual
 * guest physical address. Decode only the operand and instruction length. */
static bool v2_decode_access(const uint8_t *p, unsigned bytes, V2Access *out)
{
    V2Access a = {.width = 4};
    unsigned i = 0;
    while (i < bytes && i < 3) {
        uint8_t b = p[i];
        if (b == 0x66) a.width = 2;
        else if (b != 0x26 && b != 0x2e && b != 0x36 && b != 0x3e && b != 0x64 && b != 0x65) break;
        ++i;
    }
    if (i >= bytes) return false;
    const unsigned op = p[i++];
    if (op == 0xa1 || op == 0xa3) {
        a.kind = op == 0xa1 ? V2_LOAD : V2_STORE;
        i += 4;
    } else {
        if (i >= bytes) return false;
        const unsigned m = p[i++], mod = m >> 6, rm = m & 7;
        a.reg = (m >> 3) & 7;
        if (mod == 3) return false;
        if (op == 0x89) a.kind = V2_STORE;
        else if (op == 0x8b) a.kind = V2_LOAD;
        else if (op == 0xc7 && !a.reg) a.kind = V2_IMM;
        else if (op == 0xd9 && a.width == 4 && (a.reg == 2 || a.reg == 3))
            a.kind = a.reg == 2 ? V2_FST : V2_FSTP;
        else return false;
        unsigned base = rm;
        if (rm == 4) {
            if (i >= bytes) return false;
            base = p[i++] & 7;
        }
        if (mod == 1) ++i;
        if (mod == 2 || (!mod && base == 5)) i += 4;
        if (a.kind == V2_IMM) {
            if (i + a.width > bytes) return false;
            for (unsigned j = 0; j < a.width; ++j)
                a.value |= (uint32_t)p[i++] << (8 * j);
        }
    }
    if (i > bytes || i > 15) return false;
    a.length = i;
    *out = a;
    return true;
}
#endif
