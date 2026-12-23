/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_RENDER_H
#define FENIX86_RENDER_H

#include <stdbool.h>
#include "boot.h"
#include "smp.h"
#include "wgpu_triangle.h"

struct I965Window;
struct PC;
bool bare_render_gm965_attach(struct I965Window *window, void *lfb);
void bare_render_gm965_flush(void);
unsigned bare_render_cpu_draws(void);
BareRenderPool *bare_render_row_pool(void);
bool bare_gm965_attach_pc(const BareBoot *boot, struct PC *pc);

static inline uint32_t bare_render_rgb565(uint16_t pixel)
{
    const uint32_t r = pixel >> 11, g = (pixel >> 5) & 63u, b = pixel & 31u;
    return ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
}

static inline uint32_t bare_render_texel(const uint8_t *row, const WgpuTriangleTexture *texture, unsigned x)
{
    if (texture->pixel_bytes == 4)
        return ((const uint32_t *)row)[x];
    const uint32_t pixel = ((const uint16_t *)row)[x];
    if (texture->flags & WGPU_TEXTURE_ARGB1555) {
        const uint32_t r = (pixel >> 10) & 31u, g = (pixel >> 5) & 31u, b = pixel & 31u;
        const uint32_t a = (pixel & 0x8000u) ? 255u : 0;
        return (a << 24) | ((r << 3 | r >> 2) << 16) |
               ((g << 3 | g >> 2) << 8) | (b << 3 | b >> 2);
    }
    if (texture->flags & WGPU_TEXTURE_ARGB4444) {
        return ((((pixel >> 12) & 15u) * 17u) << 24) |
               ((((pixel >> 8) & 15u) * 17u) << 16) |
               ((((pixel >> 4) & 15u) * 17u) << 8) | ((pixel & 15u) * 17u);
    }
    return bare_render_rgb565((uint16_t)pixel);
}

/* Composite GPU shading with the portable coverage, depth and blend rules.
 * The private BGRA image starts at the triangle's bounding-box origin.
 * For sampled_texture the pixels are RGBA samples within reference coverage.
 * Otherwise a zero alpha byte marks a pixel not written by the GPU. */
void bare_render_commit_shaded(uint8_t *lfb, const WgpuTriangleCommand *cmd,
                                  const WgpuTriangleTexture *texture,
                                  const uint8_t *shaded, unsigned shaded_pitch, bool sampled_texture);

void bare_render_enable_helper(bool enabled);
bool bare_render_helper(void);

#endif
