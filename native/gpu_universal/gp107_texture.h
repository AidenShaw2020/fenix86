/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX_GP107_TEXTURE_H
#define FENIX_GP107_TEXTURE_H
#include "gp107_shader.h"

/* C197, normalized BGRA8, one GOB high. Upload with C0B5 to a
 * kind FE mapping. Both pools use entry zero. */
static bool gp107_texture_layout(uint32_t *tic, uint32_t *tsc, uint32_t va,
                                unsigned width, unsigned height, size_t capacity, unsigned bpp)
{
    if ((bpp != 2 && bpp != 4) || !tic || !tsc || tic == tsc || !va || (va & 4095) ||
        !width || !height || width > 16384 || height > 16384)
        return false;
    uint32_t span = ((bpp*width + 63u) & ~63u) * ((height + 7u) & ~7u);
    if (span > capacity || va > UINT32_MAX - (span-1))
        return false;
    for (unsigned i=0; i<8; ++i)
        tic[i] = tsc[i] = 0;
    tic[0] = 8 | (2<<7) | (2<<10) | (2<<13) | (2<<16) |
             (4<<19) | (3<<22) | (2<<25) | (5<<28);
    tic[1] = va;
    tic[2] = 3u << 21;
    tic[4] = (width-1) | (1u<<23) | (7u<<29);
    tic[5] = (height-1) | (1u<<31);
    tsc[0] = 2 | (2<<3) | (2<<6);
    tsc[1] = 0x51;
    return true;
}

static inline bool gp107_texture_state(uint32_t *tic, uint32_t *tsc, uint32_t va,
                                       unsigned width, unsigned height, size_t capacity)
{
    return gp107_texture_layout(tic,tsc,va,width,height,capacity,4);
}

/* Vertex attribute 1 supplies linear U,V. R6 holds the zero texture
 * handle, R4:R5 hold coordinates. Wait for both interpolators before
 * TEX.B.LZ and for its four results before exporting R0:R3. */
static bool gp107_texture_programs(uint32_t *page, size_t words)
{
    if (!gp107_color_programs(page, words))
        return false;
    uint32_t *ps = page + GP107_FP/4;
    ps[6] = 15;
    const uint64_t stall = 0x7efull, wr0 = 0x70full;
    gp107_bundle(ps+20, stall | (wr0<<21) | ((wr0+32)<<42),
                 0x010000000007f006ull, gp107_linear(0)|4, gp107_linear(1)|4);
    gp107_bundle(ps+28, ((wr0+64)|0x1800) | ((stall|0x2000)<<21) | (stall<<42),
                 0xdeb8000000070000ull | (1ull<<37) | (15ull<<31) |
                 (1ull<<29) | (6ull<<20) | (4ull<<8),
                 0xe30000000007000full, 0x50b0000000070f00ull);
    return true;
}
#endif
