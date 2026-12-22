/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "voodoo2_virgl.h"

static uint16_t pack_rgb565(uint32_t argb)
{
    const uint32_t r = (argb >> 19) & 0x1fu;
    const uint32_t g = (argb >> 10) & 0x3fu;
    const uint32_t b = (argb >> 3) & 0x1fu;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static void zero_mem(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = 0u;
}

bool bare_voodoo2_to_wgpu_triangle(const Voodoo2TriPacket *pkt,
                                   WgpuTriangleCommand *out_tri,
                                   WgpuTriangleTexture *out_tex,
                                   bool *out_use_tex)
{
    if (!pkt || !out_tri || !out_use_tex)
        return false;
    *out_use_tex = false;

    /* Fail closed to CPU rasterizer on unsupported Voodoo2 features. */
    if (pkt->has_tmu1 ||
        (pkt->fogmode & VOODOO2_FOGMODE_ENABLE) ||
        (pkt->fbzmode & (VOODOO2_FBZMODE_CHROMA | VOODOO2_FBZMODE_STIPPLE)))
        return false;

    if (!pkt->width || !pkt->height ||
        pkt->width > WGPU_TRIANGLE_MAX_DIMENSION ||
        pkt->height > WGPU_TRIANGLE_MAX_DIMENSION ||
        pkt->row_pitch_bytes < pkt->width * 2u)
        return false;

    const uint64_t fb_bytes = (uint64_t)pkt->row_pitch_bytes * (uint64_t)pkt->height;
    if (pkt->fb_color_offset + fb_bytes > VOODOO2_FB_MAX_BYTES)
        return false;

    const bool depth_en = (pkt->fbzmode & VOODOO2_FBZMODE_DEPTH_EN) != 0u;
    const bool depth_wr = (pkt->fbzmode & VOODOO2_FBZMODE_DEPTH_WR) != 0u;
    if (depth_en) {
        if (pkt->depth_cmp < WGPU_DEPTH_NEVER || pkt->depth_cmp > WGPU_DEPTH_ALWAYS)
            return false;
        if (pkt->fb_depth_offset + fb_bytes > VOODOO2_FB_MAX_BYTES)
            return false;
        /* Color and depth buffers must be disjoint. */
        const uint64_t c0 = pkt->fb_color_offset, c1 = c0 + fb_bytes;
        const uint64_t d0 = pkt->fb_depth_offset, d1 = d0 + fb_bytes;
        if (c0 < d1 && d0 < c1)
            return false;
    }

    for (unsigned i = 0; i < 3u; ++i) {
        if (pkt->v[i].x12_4 < 0 || pkt->v[i].y12_4 < 0)
            return false;
        if ((uint32_t)pkt->v[i].x12_4 > pkt->width * WGPU_TRIANGLE_SUBPIXEL ||
            (uint32_t)pkt->v[i].y12_4 > pkt->height * WGPU_TRIANGLE_SUBPIXEL)
            return false;
    }

    zero_mem(out_tri, sizeof(*out_tri));
    out_tri->color_offset = pkt->fb_color_offset;
    out_tri->color_pitch = pkt->row_pitch_bytes;
    out_tri->width = pkt->width;
    out_tri->height = pkt->height;
    out_tri->pixel_bytes = 2u; /* Voodoo2 color buffer is always RGB565 */

    uint32_t flags = 0u;
    if (depth_en) {
        out_tri->depth_offset = pkt->fb_depth_offset;
        out_tri->depth_pitch = pkt->row_pitch_bytes;
        flags |= WGPU_TRIANGLE_DEPTH_TEST | ((uint32_t)pkt->depth_cmp << WGPU_TRIANGLE_COMPARE_SHIFT);
        if (!depth_wr)
            flags |= WGPU_TRIANGLE_DEPTH_READ_ONLY;
    }

    const bool need_gouraud_alpha = (pkt->alphamode & (VOODOO2_ALPHAMODE_TEST | VOODOO2_ALPHAMODE_BLEND)) != 0u;
    if (pkt->gouraud || need_gouraud_alpha) {
        flags |= WGPU_TRIANGLE_GOURAUD;
        out_tri->color = pkt->v[0].argb;
        out_tri->color1 = pkt->gouraud ? pkt->v[1].argb : pkt->v[0].argb;
        out_tri->color2 = pkt->gouraud ? pkt->v[2].argb : pkt->v[0].argb;
    } else {
        out_tri->color = (uint32_t)pack_rgb565(pkt->v[0].argb);
        out_tri->color1 = 0u;
        out_tri->color2 = 0u;
    }

    if (pkt->alphamode & VOODOO2_ALPHAMODE_BLEND) {
        if (pkt->multiply_blend)
            flags |= WGPU_TRIANGLE_BLEND_MULTIPLY;
        else if (pkt->additive_blend)
            flags |= WGPU_TRIANGLE_BLEND_ADDITIVE;
        else if (pkt->has_tmu0 && (pkt->tex_flags & WGPU_TEXTURE_BLEND_ALPHA))
            ; /* Texture alpha blend is carried in out_tex->flags */
        else
            flags |= WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA;
    }

    if (pkt->alphamode & VOODOO2_ALPHAMODE_TEST) {
        if (pkt->alpha_cmp < WGPU_DEPTH_NEVER || pkt->alpha_cmp > WGPU_DEPTH_ALWAYS)
            return false;
        flags |= WGPU_TRIANGLE_ALPHA_TEST |
                 ((uint32_t)pkt->alpha_cmp << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) |
                 ((uint32_t)pkt->alpha_ref << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
    }

    out_tri->flags = flags;
    for (unsigned i = 0; i < 3u; ++i) {
        out_tri->vertices[i].x = (uint32_t)pkt->v[i].x12_4;
        out_tri->vertices[i].y = (uint32_t)pkt->v[i].y12_4;
        out_tri->vertices[i].z = pkt->v[i].z16;
    }

    if (pkt->has_tmu0) {
        if (!out_tex || !pkt->tex_width || !pkt->tex_height || pkt->tex_pitch < pkt->tex_width * 2u)
            return false;
        zero_mem(out_tex, sizeof(*out_tex));
        out_tex->offset = pkt->tex_offset;
        out_tex->pitch = pkt->tex_pitch;
        out_tex->width = pkt->tex_width;
        out_tex->height = pkt->tex_height;
        out_tex->pixel_bytes = 2u;
        out_tex->flags = pkt->tex_flags;
        for (unsigned i = 0; i < 3u; ++i) {
            if (pkt->v[i].q16 == 0u || pkt->v[i].q16 > 65535u)
                return false;
            out_tex->vertices[i].u = pkt->v[i].u16_16;
            out_tex->vertices[i].v = pkt->v[i].v16_16;
            out_tex->vertices[i].q = pkt->v[i].q16;
        }
        *out_use_tex = true;
    }
    return true;
}
