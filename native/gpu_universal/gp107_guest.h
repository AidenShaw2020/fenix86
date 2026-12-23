/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX_GP107_GUEST_H
#define FENIX_GP107_GUEST_H

#include "gp107_draw.h"
#include "gp107_vertex.h"

/* Convert only raster state and vertex values. The caller supplies the
 * independently validated private mappings, shaders and completion fence.
 * No guest-provided address may enter the native command stream. */
static bool gp107_prepare_triangle(struct gp107_draw *draw, uint32_t *dst, size_t words,
                                   const WgpuTriangleCommand *cmd,
                                   const WgpuTriangleTexture *tex)
{
    if (!draw || !cmd || cmd->width != draw->width || cmd->height != draw->height ||
        cmd->pixel_bytes != draw->color_bytes ||
        (cmd->flags & ~(WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_DEPTH_READ_ONLY |
                        WGPU_TRIANGLE_COMPARE_MASK | WGPU_TRIANGLE_GOURAUD |
                        WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA | WGPU_TRIANGLE_ALPHA_TEST_FLAGS)))
        return false;
    const bool depth = (cmd->flags & WGPU_TRIANGLE_DEPTH_TEST) != 0;
    const unsigned cmp = (cmd->flags & WGPU_TRIANGLE_COMPARE_MASK) >> WGPU_TRIANGLE_COMPARE_SHIFT;
    const bool readonly = (cmd->flags & WGPU_TRIANGLE_DEPTH_READ_ONLY) != 0;
    if (cmp > WGPU_DEPTH_ALWAYS || (!depth && (readonly || cmp)))
        return false;
    const bool diffuse = (cmd->flags & WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA) != 0;
    const bool test = (cmd->flags & WGPU_TRIANGLE_ALPHA_TEST) != 0;
    const unsigned acmp = (cmd->flags & WGPU_TRIANGLE_ALPHA_COMPARE_MASK) >> WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT;
    if ((test && (!acmp || acmp>8)) || (!test && acmp) ||
        (cmd->flags & WGPU_TRIANGLE_ALPHA_REF_MASK))
        return false;
    /* Opaque vertex alpha is the identity for the texture-only shader. */
    if ((diffuse || (test && (cmd->flags & WGPU_TRIANGLE_GOURAUD))) &&
        ((cmd->color & cmd->color1 & cmd->color2) >> 24) != 255)
        return false;
    if (!gp107_vertices(dst, words, cmd, tex))
        return false;
    draw->alpha_func = acmp;
    draw->alpha_ref_f32 = 0;
    draw->blend_alpha = diffuse || (tex && (tex->flags & WGPU_TEXTURE_BLEND_ALPHA));
    draw->depth_func = depth ? (cmp ? cmp : WGPU_DEPTH_LESS) : 0;
    draw->depth_write = depth && !readonly;
    draw->count = 3;
    return true;
}
#endif
