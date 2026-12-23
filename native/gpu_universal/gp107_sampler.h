/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX_GP107_SAMPLER_H
#define FENIX_GP107_SAMPLER_H
#include "gp107_texture.h"
#include "wgpu_triangle.h"

/* Texture headers use little-endian channel order. Component selectors
 * implement constant zero/one diffuse masks exactly, including bilinear
 * sampling. Other modulation requires the interpolating fragment shader. */
static inline bool gp107_sampler(uint32_t *tic, uint32_t *tsc, uint32_t va, size_t capacity,
                                 const WgpuTriangleCommand *cmd, const WgpuTriangleTexture *tex)
{
    if (!cmd || !tex || (tex->pixel_bytes != 2 && tex->pixel_bytes != 4))
        return false;
    const unsigned f = tex->flags;
    const unsigned packed = f & (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444);
    if ((f & ~(WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_MODULATE |
               WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA |
               WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444 | WGPU_TEXTURE_REPEAT)) ||
        (packed && (tex->pixel_bytes != 2 || packed == (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444))))
        return false;
    const bool alpha = (f & (WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA)) != 0;
    if (alpha && tex->pixel_bytes == 2 && !packed)
        return false;
    unsigned mask = 0xffffffu;
    if (f & WGPU_TEXTURE_MODULATE) {
        if (!(cmd->flags & WGPU_TRIANGLE_GOURAUD) ||
            cmd->color != cmd->color1 || cmd->color != cmd->color2)
            return false;
        mask = cmd->color & 0xffffffu;
        for (unsigned shift=0; shift<24; shift+=8) {
            unsigned c = (mask>>shift)&255;
            if (c && c!=255) return false;
        }
    }
    const unsigned fmt = tex->pixel_bytes==4 ? 8 : packed==WGPU_TEXTURE_ARGB1555 ? 0x14 :
                         packed==WGPU_TEXTURE_ARGB4444 ? 0x12 : 0x15;
    if (!gp107_texture_layout(tic,tsc,va,tex->width,tex->height,capacity,tex->pixel_bytes))
        return false;
    tic[0] = fmt | (2u<<7) | (2u<<10) | (2u<<13) | (2u<<16) |
             ((mask & 0xff0000u ? 4u : 0u)<<19) | ((mask & 0xff00u ? 3u : 0u)<<22) |
             ((mask & 255u ? 2u : 0u)<<25) | ((alpha ? 5u : 7u)<<28);
    if (f & WGPU_TEXTURE_REPEAT) tsc[0] = 2u<<6;
    if (f & WGPU_TEXTURE_FILTER_LINEAR) tsc[1] = 0x62;
    return true;
}
#endif
