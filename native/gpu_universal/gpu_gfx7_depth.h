/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_GFX7_DEPTH_H
#define FENIX86_GFX7_DEPTH_H
#include <stdint.h>

#define GFX7_DEPTH_STAGE_PAGE 33280u

/* ARRAY_1D_TILED_THIN1: raster order of 8x8 tiles, interleaved
 * low X/Y bits within each depth microtile. Pitch is in bytes. */
static inline uint32_t gfx7_z16_offset(uint32_t x, uint32_t y, uint32_t pitch)
{
    const unsigned pixel = (x & 1u) | ((y & 1u) << 1) |
        ((x & 2u) << 1) | ((y & 2u) << 2) |
        ((x & 4u) << 2) | ((y & 4u) << 3);
    return (y & ~7u) * pitch + (x >> 3) * 128u + 2u * pixel;
}
#endif
