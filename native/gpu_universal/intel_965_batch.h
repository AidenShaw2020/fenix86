/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_INTEL_965_BATCH_H
#define FENIX86_INTEL_965_BATCH_H
#include "../../pc/wgpu_triangle.h"
#include "intel_965_render.h"

/* Convert positive fixed point exactly without touching guest FPU state.
 * Inputs are at most 24 significant bits, or zero. */
static inline uint32_t i965_fixed(unsigned value, unsigned fraction)
{
    if (!value) return 0;
    unsigned msb = 31u - (unsigned)__builtin_clz(value);
    return ((127u + msb - fraction) << 23) | ((value << (23u-msb)) & 0x7fffffu);
}

enum { I965_VERTEX_BASE = 0x640, I965_PALETTE_BASE = 0xd00 };
_Static_assert(I965_VERTEX_BASE + WGPU_TEXTURE_BATCH_LARGE_MAX * 72 <= I965_PALETTE_BASE,
               "GM965 vertex buffer overlaps palette");
_Static_assert(I965_PALETTE_BASE + 16*16*2 <= 4096, "GM965 palette exceeds state page");

/* The affine rectangle SF computes reciprocals of edge components.
 * On a horizontal or vertical edge this can yield NaN even for constant
 * UVs. Send the plane (d/dx=0, d/dy=0, origin=vertex 0 UV) directly.
 * Gen4 EU, SIMD8. g3 is finite by construction. The URB write uses
 * the same message layout and EOT as the IGT setup program. */
static const uint32_t i965_flat_setup[][4] = {
    {0x00600040, 0x20e077bd, 0x00690060, 0x00694060}, /* add g7, g3, -g3 */
    {0x00600001, 0x202003be, 0x008d00e0, 0x00000000}, /* mov m1, g7 */
    {0x00600001, 0x204003be, 0x008d00e0, 0x00000000}, /* mov m2, g7 */
    {0x00600001, 0x206003be, 0x00690060, 0x00000000}, /* mov m3, g3 */
    {0x00600031, 0x20001fbc, 0x008d0000, 0x8640c800}, /* URB write */
};

/* Each vertex carries one pair of coefficients. The setup program sends
 * du/dx,dv/dx, du/dy,dv/dy and the origin to the existing pixel shader.
 * Keep the first vertex at the upper left: Gen4 may reorder the payload
 * when another vertex is higher. Only admit exact gradients. */
static const uint32_t i965_affine_setup[][4] = {
    {0x00600001, 0x202003be, 0x00690080, 0},
    {0x00600001, 0x204003be, 0x006900a0, 0},
    {0x00600001, 0x206003be, 0x00690060, 0},
    {0x00600031, 0x20001fbc, 0x008d0000, 0x8640c800},
};

/* X.Org xf86-video-intel 2.99.917, exa_wm_src_projective.g4b.
 * Interpolate (u*q,v*q,q), then divide both coordinates by q. */
/*
 * Copyright © 2006 Intel Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 *
 * Authors:
 *    Wang Zhenyu <zhenyu.z.wang@intel.com>
 *    Keith Packard <keithp@keithp.com>
 */
static const uint32_t i965_projective[][4] = {
   { 0x00802041, 0x23c077bd, 0x008d0100, 0x00000080 },
   { 0x00802041, 0x238077bd, 0x008d0140, 0x00000084 },
   { 0x00802040, 0x23c077bd, 0x008d03c0, 0x008d0380 },
   { 0x00802040, 0x23c077bd, 0x008d03c0, 0x0000008c },
   { 0x00600031, 0x21801fbd, 0x008d03c0, 0x01110001 },
   { 0x00600031, 0x21a01fbd, 0x008d03e0, 0x01110001 },
   { 0x00802041, 0x23c077bd, 0x008d0100, 0x00000060 },
   { 0x00802041, 0x238077bd, 0x008d0140, 0x00000064 },
   { 0x00802040, 0x23c077bd, 0x008d03c0, 0x008d0380 },
   { 0x00802040, 0x23c077bd, 0x008d03c0, 0x0000006c },
   { 0x00802041, 0x204077be, 0x008d03c0, 0x008d0180 },
   { 0x00802041, 0x23c077bd, 0x008d0100, 0x00000070 },
   { 0x00802041, 0x238077bd, 0x008d0140, 0x00000074 },
   { 0x00802040, 0x23c077bd, 0x008d03c0, 0x008d0380 },
   { 0x00802040, 0x23c077bd, 0x008d03c0, 0x0000007c },
   { 0x00802041, 0x208077be, 0x008d03c0, 0x008d0180 },
};
_Static_assert(1024 + sizeof(gen4_ps_kernel_nomask_affine) - 64 +
               sizeof(i965_projective) <= I965_VERTEX_BASE, "GM965 shader overlaps vertices");

static inline bool i965_perspective(const WgpuTextureVertex *t)
{
    return t[0].q != t[1].q || t[0].q != t[2].q;
}

/* Signed 16.16 numerator / positive determinant to nearest-even binary32.
 * For a 4096-pixel viewport, |n| < 2^46, d <= 2^24.
 * D16 slopes additionally use d < 2^40 and |n| <= 2^45. The scaled
 * dividend is strictly below 2^24*d, so it fits in 64 bits.
 * No host FPU changes while rendering a guest command. */
static inline uint32_t i965_ratio(int64_t n, uint64_t d)
{
    if (!n) return 0;
    uint64_t a = n < 0 ? (uint64_t)-n : (uint64_t)n, b = d;
    int e = (63 - __builtin_clzll(a)) - (63 - __builtin_clzll(d));
    if (e >= 0 ? a < (b << e) : (a << -e) < b) --e;
    if (e <= 23) a <<= 23-e;
    else b <<= e-23;
    uint32_t m = (uint32_t)(a/b);
    uint64_t r = 2*(a - b*m);
    m += r > b || (r == b && (m & 1));
    return (n < 0 ? 0x80000000u : 0) | (((unsigned)(110+e) << 23) + m);
}

typedef struct {
    unsigned first;
    int64_t du_dx, dv_dx, du_dy, dv_dy, dq_dx, dq_dy;
    uint64_t divisor;
    bool aligned;
    bool flipped;
} I965Plane;

/* Invert the two edge vectors once per triangle. All positions are
 * within 4096 and UVs are unsigned 16.16 in [0,1]. A common
 * subpixel origin cancels in the edge vectors. Keep it in the emitted
 * vertex positions so D3D pixel centers are not rounded away.
 * Retain exact half-pixel steps for affine batches. */
static inline bool i965_plane(const WgpuTextureTriangleCommand *packet, I965Plane *out)
{
    const WgpuTriangleVertex *p = packet->triangle.vertices;
    const WgpuTextureVertex *t = packet->texture.vertices;
    unsigned first = 0;
    bool aligned = true;
    bool repeat = (packet->texture.flags & WGPU_TEXTURE_REPEAT) != 0;
    unsigned uv_max = repeat ? WGPU_TEXTURE_REPEAT_MAX : 65536u;
    for (unsigned j = 0; j < 3; ++j) {
        if (((p[j].x ^ p[0].x) | (p[j].y ^ p[0].y)) & 15u)
            aligned = false;
        if (p[j].x > 65536 || p[j].y > 65536 ||
            t[j].u > uv_max || t[j].v > uv_max ||
            !t[j].q || t[j].q > 65535) return false;
        if (p[j].y < p[first].y || (p[j].y == p[first].y && p[j].x < p[first].x))
            first = j;
    }
    bool project = i965_perspective(t);
    bool blend_alpha = !project &&
        ((packet->texture.flags & WGPU_TEXTURE_BLEND_ALPHA) ||
         ((packet->texture.flags & WGPU_TEXTURE_MODULATE) &&
          (packet->triangle.flags & (WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA | WGPU_TRIANGLE_BLEND_ADDITIVE))));
    if (!aligned && !project && !blend_alpha) return false;
    if (repeat && !project && !blend_alpha) return false;
    unsigned a = (first+1)%3, b = (first+2)%3;
    int64_t ax = (int64_t)p[a].x - (int64_t)p[first].x;
    int64_t ay = (int64_t)p[a].y - (int64_t)p[first].y;
    int64_t bx = (int64_t)p[b].x - (int64_t)p[first].x;
    int64_t by = (int64_t)p[b].y - (int64_t)p[first].y;
    if (aligned) {
        ax /= 16; ay /= 16; bx /= 16; by /= 16;
    }
    int64_t det = ax*by - ay*bx;
    bool flipped = false;
    if (det < 0) {
        flipped = true;
        unsigned ta = a; a = b; b = ta;
        int64_t tx = ax; ax = bx; bx = tx;
        int64_t ty = ay; ay = by; by = ty;
        det = -det;
    }
    if (det <= 0 || (uint64_t)det > (UINT64_C(1) << 32)) return false;
    int64_t h[3][3];
    for (unsigned j = 0; j < 3; ++j) {
        uint64_t q = project ? t[j].q : 1u;
        h[j][0] = (int64_t)((uint64_t)t[j].u * q);
        h[j][1] = (int64_t)((uint64_t)t[j].v * q);
        h[j][2] = (int64_t)(q << 16);
    }
    int64_t dx[3], dy[3];
    /* Velocity9x clamps 1.0 to 65535/65536. For power-of-two spans
     * those gradients are exact in binary32 even when not in 16.16.
     * Keep the original denominator for point-sampled, axis-aligned UVs. */
    bool exact_uv = aligned && !project && !(packet->texture.flags & WGPU_TEXTURE_FILTER_LINEAR) &&
                    !(det & (det-1)) && det >= 4 &&
                    ((ax == 0 || ay == 0) + (bx == 0 || by == 0) +
                     (ax == bx || ay == by) == 2);
    uint64_t divisor = project ? (uint64_t)det : 1u;
    int64_t num_scale = aligned ? 1 : 16;
    for (unsigned j = 0; j < 3; ++j) {
        int64_t da = h[a][j] - h[first][j], db = h[b][j] - h[first][j];
        int64_t x = (da*by - db*ay) * num_scale;
        int64_t y = (ax*db - bx*da) * num_scale;
        if (exact_uv && !((x && y) || x < -65536LL*det || x > 65536LL*det ||
                          y < -65536LL*det || y > 65536LL*det)) {
            if (((x | y) & (det-1)) != 0) divisor = (uint64_t)det;
        } else exact_uv = false;
        dx[j] = x;
        dy[j] = y;
    }
    if (blend_alpha) {
        int64_t max_slope = (repeat ? 33LL : 1LL) * 65536LL * det;
        for(unsigned j=0;j<2;j++)
            if(dx[j]<-max_slope || dx[j]>max_slope ||
               dy[j]<-max_slope || dy[j]>max_slope) return false;
        divisor=(uint64_t)det;
    } else if (!project && !(exact_uv && divisor != 1)) {
        divisor = 1;
        for (unsigned j = 0; j < 3; ++j) {
            int64_t x = dx[j], y = dy[j];
            const int limit = 65536;
            if (x < -2147483647 || x > 2147483647 || y < -2147483647 || y > 2147483647 ||
                (int)x % det || (int)y % det) return false;
            dx[j] = (int)x / det;
            dy[j] = (int)y / det;
            if (((dx[j] | dy[j]) & 1) || dx[j] < -limit || dx[j] > limit ||
                dy[j] < -limit || dy[j] > limit) return false;
        }
    }
    *out = (I965Plane){first, dx[0], dx[1], dy[0], dy[1], dx[2], dy[2], divisor, aligned, flipped};
    return true;
}

/* Flat color is a constant texture lookup at the center of one texel
 * per triangle. The same SF and pixel programs service both formats.
 * All coordinates refer to the caller's validated private render target.
 * Never use a guest offset as a GGTT address. */
/* Velocity9x supplies RGB888 at every vertex even for solid fills.
 * Equal vertex colors need no interpolation. Quantize once, like the
 * software rasterizer, before writing the 16-bit palette. */
static inline uint32_t i965_palette_color(const WgpuTriangleCommand *c)
{
    uint32_t rgb = c->color;
    if ((c->flags & WGPU_TRIANGLE_GOURAUD) && c->pixel_bytes == 2)
        return ((rgb >> 8) & 0xf800u) | ((rgb >> 5) & 0x07e0u) | ((rgb >> 3) & 31u);
    return rgb;
}

typedef struct {
    unsigned first;
    uint32_t origin, dx, dy;
} I965DepthPlane;

static inline uint32_t i965_ratio_wide(int64_t n, uint64_t d)
{
    while (d >= (UINT64_C(1) << 39)) {
        n /= 2;
        d >>= 1;
    }
    return i965_ratio(n, d);
}

/* D16 interpolates screen-space Z, independently of texture Q. Origin
 * and edge order must match the setup shader and the UV plane. */
static inline bool i965_depth_plane(const WgpuTriangleVertex *p, I965DepthPlane *z)
{
    unsigned first = 0;
    for (unsigned j = 0; j < 3; ++j) {
        if (p[j].z > 65535u || p[j].x > 65536u || p[j].y > 65536u) return false;
        if (p[j].y < p[first].y || (p[j].y == p[first].y && p[j].x < p[first].x))
            first = j;
    }
    *z = (I965DepthPlane){first, i965_ratio((int64_t)p[first].z << 16, 65535), 0, 0};
    if (p[0].z == p[1].z && p[0].z == p[2].z) return true;
    const WgpuTriangleVertex *o = p+first, *a = p+(first+1)%3, *b = p+(first+2)%3;
    int64_t ax = (int64_t)a->x-(int64_t)o->x, ay = (int64_t)a->y-(int64_t)o->y;
    int64_t bx = (int64_t)b->x-(int64_t)o->x, by = (int64_t)b->y-(int64_t)o->y;
    bool aligned = !((ax | ay | bx | by) & 15);
    int64_t scale = 65536;
    if (aligned) {
        ax /= 16; ay /= 16; bx /= 16; by /= 16;
    } else {
        scale *= 16;
    }
    int64_t det = ax*by-ay*bx;
    if (det < 0) {
        const WgpuTriangleVertex *tv = a; a = b; b = tv;
        int64_t tx = ax; ax = bx; bx = tx;
        int64_t ty = ay; ay = by; by = ty;
        det = -det;
    }
    if (det <= 0 || (uint64_t)det > (UINT64_C(1) << 32)) return false;
    int64_t da = (int64_t)a->z-(int64_t)o->z, db = (int64_t)b->z-(int64_t)o->z;
    uint64_t denominator = (uint64_t)det * 65535u;
    z->dx = i965_ratio_wide((da*by-db*ay)*scale, denominator);
    z->dy = i965_ratio_wide((db*ax-da*bx)*scale, denominator);
    return true;
}

/* 16x16 lives in the state page. Larger squares use packed rows in
 * the private target allocation, rounded up to whole GGTT pages. */
static inline bool i965_texture_side(unsigned side)
{
    return side >= 8 && side <= 256 && !(side & (side - 1));
}

static inline bool i965_depth_cmp_hw(unsigned cmp, unsigned *hw_cmp)
{
    switch (cmp) {
    case WGPU_DEPTH_ALWAYS: *hw_cmp = 0u; return true; /* GEN4 COMPAREFUNCTION_ALWAYS */
    case WGPU_DEPTH_LESS:   *hw_cmp = 2u; return true; /* GEN4 COMPAREFUNCTION_LESS */
    case WGPU_DEPTH_LEQUAL: *hw_cmp = 4u; return true; /* GEN4 COMPAREFUNCTION_LEQUAL */
    default: return false;
    }
}

static inline bool i965_depth_read_only(uint32_t flags)
{
    return (flags & (WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_DEPTH_READ_ONLY)) ==
           (WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_DEPTH_READ_ONLY);
}

static inline bool i965_depth_noop(uint32_t flags)
{
    unsigned cmp = (flags & WGPU_TRIANGLE_COMPARE_MASK) >> WGPU_TRIANGLE_COMPARE_SHIFT;
    return i965_depth_read_only(flags) && cmp == WGPU_DEPTH_ALWAYS;
}

static inline bool i965_uses_depth(uint32_t flags)
{
    return (flags & WGPU_TRIANGLE_DEPTH_TEST) && !i965_depth_noop(flags);
}

static inline bool i965_writes_depth(uint32_t flags)
{
    return (flags & WGPU_TRIANGLE_DEPTH_TEST) && !(flags & WGPU_TRIANGLE_DEPTH_READ_ONLY);
}

/* For tint without depth writes, GREATER 0 is implicit in source-over.
 * With D16 DEPTH_TEST LESS/LEQUAL (and ALWAYS when writable), CC alpha-test
 * (GREATER 0) runs with program_uses_depth=1, early_depth_test=1, dgsr=4 and
 * MLEN=12 source depth in m10..m11 (g35vol4 5.10.6.9).
 * DEPTH_ALWAYS | DEPTH_READ_ONLY is a depth no-op and uses the plain path. */
enum { I965_TINT_BASE = 1728, I965_TINT_STRIDE = 10, I965_TINT_MAX = 13 };
_Static_assert(1024 + sizeof(gen4_ps_kernel_nomask_affine) + sizeof(i965_projective)
               - 4*16 + 8*16 <= I965_TINT_BASE, "Tint shader overlaps vertices");
_Static_assert(1024 + 43 * 16 <= I965_TINT_BASE, "Tint+depth shader overlaps vertices");
_Static_assert(I965_TINT_BASE + I965_TINT_MAX*3*I965_TINT_STRIDE*4 <= I965_PALETTE_BASE,
               "Tint vertices overlap texture");
static inline bool i965_flat_alpha(const WgpuTriangleCommand *c)
{
    const unsigned alpha_base = WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA |
        WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT);
    const unsigned add_base = WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_BLEND_ADDITIVE |
        WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT);
    unsigned tri = c->flags;
    unsigned tri_no_depth = tri;
    if (tri & WGPU_TRIANGLE_DEPTH_TEST) {
        if (!i965_depth_noop(tri))
            return false;
        tri_no_depth = tri & ~(WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_DEPTH_READ_ONLY |
                               WGPU_TRIANGLE_COMPARE_MASK);
    }
    return (tri_no_depth == alpha_base || tri_no_depth == add_base) &&
           c->color == c->color1 && c->color == c->color2;
}

static inline bool i965_alpha_pair(const WgpuTextureTriangleCommand *a)
{
    const unsigned alpha_base = WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA |
        WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT);
    const unsigned add_base = WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_BLEND_ADDITIVE |
        WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT);
    const unsigned base = WGPU_TEXTURE_MODULATE | WGPU_TEXTURE_BLEND_ALPHA;
    unsigned tri = a->triangle.flags;
    unsigned tri_no_depth = tri;
    if (tri & WGPU_TRIANGLE_DEPTH_TEST) {
        unsigned cmp = (tri & WGPU_TRIANGLE_COMPARE_MASK) >> WGPU_TRIANGLE_COMPARE_SHIFT;
        unsigned hw_cmp;
        if (i965_depth_cmp_hw(cmp, &hw_cmp))
            tri_no_depth = tri & ~(WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_DEPTH_READ_ONLY |
                                   WGPU_TRIANGLE_COMPARE_MASK);
    }
    unsigned op = a->texture.flags & ~(WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_REPEAT);
    return (tri_no_depth == alpha_base || tri_no_depth == add_base) &&
           (op == WGPU_TEXTURE_MODULATE ||
            op == (base | WGPU_TEXTURE_ARGB4444) || op == (base | WGPU_TEXTURE_ARGB1555));
}

static inline bool i965_batch_valid(const WgpuTextureTriangleCommand *list, unsigned count,
                                   unsigned width, unsigned height, unsigned pitch, unsigned bpp, bool textured)
{
    if (!list || !count || count > WGPU_TEXTURE_BATCH_LARGE_MAX ||
        (bpp != 2 && bpp != 4) || !width || !height || width > 4096 || height > 4096 ||
        pitch < width*bpp || pitch > 32764 || (pitch & 3)) return false;
    for (unsigned i = 0; i < count; ++i) {
        const WgpuTriangleCommand *c = &list[i].triangle;
        uint32_t flags = c->flags;
        const WgpuTriangleCommand *first = &list[0].triangle;
        if ((first->flags ^ flags) & (WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_DEPTH_READ_ONLY |
                                      WGPU_TRIANGLE_COMPARE_MASK | WGPU_TRIANGLE_BLEND_ADDITIVE))
            return false;
        if (flags & WGPU_TRIANGLE_DEPTH_TEST) {
            I965DepthPlane z;
            unsigned cmp = (flags & WGPU_TRIANGLE_COMPARE_MASK) >> WGPU_TRIANGLE_COMPARE_SHIFT;
            unsigned hw_cmp;
            if (width < 32 || (width & 31u) ||
                c->depth_offset != first->depth_offset ||
                c->depth_pitch != first->depth_pitch || c->depth_pitch < width*2 ||
                c->depth_pitch > 32764 || (c->depth_pitch & 1u) ||
                !i965_depth_plane(c->vertices, &z) ||
                !i965_depth_cmp_hw(cmp, &hw_cmp))
                return false;
            flags &= ~(WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_DEPTH_READ_ONLY |
                       WGPU_TRIANGLE_COMPARE_MASK);
        }
        bool alpha = textured && i965_alpha_pair(&list[i]);
        if (alpha != (textured && i965_alpha_pair(list)))
            return false;
        if (alpha && count > I965_TINT_MAX)
            return false;
        bool flat_alpha = !textured && i965_flat_alpha(c);
        if (flat_alpha != (!textured && i965_flat_alpha(first)))
            return false;
        if (alpha || flat_alpha)
            flags = WGPU_TRIANGLE_GOURAUD;
        if (flags == WGPU_TRIANGLE_GOURAUD && (bpp == 2 || textured)) {
            /* Opaque decal ignores diffuse color. Tint has its own shader.
             */
            if (!textured && (c->color != c->color1 || c->color != c->color2))
                return false;
        } else if (flags || c->color1 || c->color2 || (bpp == 2 && c->color > 65535))
            return false;
        if (c->pixel_bytes != bpp ||
            c->width != width || c->height != height || c->color_pitch != pitch ||
            c->color_offset != list[0].triangle.color_offset)
            return false;
        const WgpuTriangleTexture *t = &list[i].texture;
        if (textured) {
            I965Plane plane;
            if (t->pixel_bytes != 2 || (!alpha && (t->flags & ~WGPU_TEXTURE_FILTER_LINEAR)) ||
                t->flags != list->texture.flags || !i965_texture_side(t->width) ||
                !i965_texture_side(t->height) ||
                t->width != list->texture.width || t->height != list->texture.height ||
                t->offset != list->texture.offset || t->pitch != list->texture.pitch ||
                t->pitch < 2*t->width || t->pitch > 32764 || !i965_plane(&list[i], &plane))
                return false;
        } else if (t->offset || t->pitch || t->width || t->height || t->pixel_bytes || t->flags)
            return false;
        for (unsigned j = 0; j < 3; ++j) {
            if (c->vertices[j].x > width*16 || c->vertices[j].y > height*16 ||
                (!textured && (t->vertices[j].u || t->vertices[j].v || t->vertices[j].q)))
                return false;
        }
    }
    return true;
}

static inline bool i965_batch_vertices(const WgpuTextureTriangleCommand *list, unsigned count,
                                      unsigned width, unsigned height, unsigned pitch, unsigned bpp,
                                      const uint32_t *tile, uint32_t state, volatile uint32_t *s, volatile uint32_t *ring)
{
    if (!s || !ring || !state || (state & 4095u) || state >= (256u << 20) ||
        !i965_batch_valid(list, count, width, height, pitch, bpp, tile != NULL)) return false;
    bool project = false;
    if (tile) for (unsigned i = 0; i < count; ++i)
        project |= i965_perspective(list[i].texture.vertices);
    bool depth = i965_uses_depth(list->triangle.flags);
    bool tint = tile && i965_alpha_pair(list);
    unsigned start = tint ? I965_TINT_BASE : I965_VERTEX_BASE;
    unsigned stride = tint ? I965_TINT_STRIDE : 4 + (unsigned)project + (unsigned)depth;
    bool flat_alpha = !tile && i965_flat_alpha(&list->triangle);
    unsigned pbytes = flat_alpha ? 4u : bpp;
    for (unsigned i = 0; i < count; ++i) {
        const WgpuTriangleCommand *c = &list[i].triangle;
        I965DepthPlane z = {0};
        if (depth && !i965_depth_plane(c->vertices, &z)) return false;
        if (tile) {
            I965Plane plane;
            if (!i965_plane(list+i, &plane)) return false;
            volatile uint32_t *v = s + start/4 + i*3*stride;
            unsigned order[3] = {
                plane.first,
                plane.flipped ? (plane.first + 2u) % 3u : (plane.first + 1u) % 3u,
                plane.flipped ? (plane.first + 1u) % 3u : (plane.first + 2u) % 3u
            };
            for (unsigned j = 0; j < 3; ++j) {
                unsigned k = order[j];
                v[stride*j] = i965_fixed(c->vertices[k].x, 4);
                v[stride*j+1] = i965_fixed(c->vertices[k].y, 4);
            }
            const WgpuTextureVertex *t = list[i].texture.vertices;
            const WgpuTextureVertex *origin = t + plane.first;
            unsigned q = i965_perspective(t) ? origin->q : 1;
            v[2] = i965_ratio((int64_t)((uint64_t)origin->u * q), 1);
            v[3] = i965_ratio((int64_t)((uint64_t)origin->v * q), 1);
            v[stride+2] = i965_ratio(plane.du_dx, plane.divisor);
            v[stride+3] = i965_ratio(plane.dv_dx, plane.divisor);
            v[2*stride+2] = i965_ratio(plane.du_dy, plane.divisor);
            v[2*stride+3] = i965_ratio(plane.dv_dy, plane.divisor);
            if (depth) {
                /* The third affine channel holds Z at the origin and
                 * its two derivatives, instead of perspective Q. */
                v[4] = z.origin;
                v[stride+4] = z.dx;
                v[2*stride+4] = z.dy;
            }
            if (tint) {
                unsigned colors[3] = {c->color, c->color1, c->color2};
                unsigned o = order[0], a = order[1], b = order[2];
                const WgpuTriangleVertex *p = c->vertices;
                int64_t ax = (int64_t)p[a].x - (int64_t)p[o].x;
                int64_t ay = (int64_t)p[a].y - (int64_t)p[o].y;
                int64_t bx = (int64_t)p[b].x - (int64_t)p[o].x;
                int64_t by = (int64_t)p[b].y - (int64_t)p[o].y;
                int64_t scale = 65536;
                if (plane.aligned) {
                    ax /= 16; ay /= 16; bx /= 16; by /= 16;
                } else {
                    scale *= 16;
                }
                uint64_t div = (uint64_t)(ax * by - ay * bx) * 255u;
                for (unsigned j = 0; j < 3; j++) {
                    if (!depth) v[stride * j + 4] = 0;
                    v[stride * j + 5] = 0;
                }
                for (unsigned ch = 0; ch < 4; ch++) {
                    unsigned sh = ((2 - ch) & 3) * 8;
                    int orig = (colors[o] >> sh) & 255;
                    int64_t da = (int)((colors[a] >> sh) & 255) - orig,
                            db = (int)((colors[b] >> sh) & 255) - orig;
                    v[6 + ch] = i965_ratio(orig * 65536, 255);
                    v[stride + 6 + ch] = i965_ratio((da * by - db * ay) * scale, div);
                    v[2 * stride + 6 + ch] = i965_ratio((ax * db - bx * da) * scale, div);
                }
            }
            if (project) {
                unsigned channel = tint ? (depth ? 5 : 4) : stride - 1;
                v[channel] = i965_fixed(q, 0);
                v[stride+channel] = i965_ratio(plane.dq_dx, plane.divisor);
                v[2*stride+channel] = i965_ratio(plane.dq_dy, plane.divisor);
            }
            continue;
        }
        unsigned a = I965_PALETTE_BASE/4 + i*pbytes/4;
        uint32_t color = flat_alpha ? c->color : i965_palette_color(c);
        if (pbytes == 4 || !(i & 1)) s[a] = color;
        else s[a] = i965_palette_color(&list[i-1].triangle) | (color << 16);
        for (unsigned j = 0; j < 3; ++j) {
            volatile uint32_t *v = s + I965_VERTEX_BASE/4 + (i*3+j)*stride;
            unsigned k = (z.first+j)%3;
            v[0] = i965_fixed(c->vertices[k].x, 4);
            v[1] = i965_fixed(c->vertices[k].y, 4);
            v[2] = depth && j ? 0 : i965_fixed(2*(i%16)+1, 5);
            v[3] = depth && j ? 0 : i965_fixed(2*(i/16)+1, 5);
            if (depth) v[4] = j == 0 ? z.origin : j == 1 ? z.dx : z.dy;
        }
    }
    /* Override the qualification layout before publishing the ring tail. */
    if (tile) {
        if (list->texture.flags & (WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_REPEAT)) {
            struct gen4_sampler_state sampler = {0};
            sampler.ss0.lod_preclamp = GEN4_LOD_PRECLAMP_OGL;
            sampler.ss0.border_color_mode = GEN4_BORDER_COLOR_MODE_LEGACY;
            if (list->texture.flags & WGPU_TEXTURE_FILTER_LINEAR)
                sampler.ss0.min_filter = sampler.ss0.mag_filter = GEN4_MAPFILTER_LINEAR;
            unsigned wrap = (list->texture.flags & WGPU_TEXTURE_REPEAT)
                ? GEN4_TEXCOORDMODE_WRAP : GEN4_TEXCOORDMODE_CLAMP;
            sampler.ss1.s_wrap_mode = sampler.ss1.t_wrap_mode =
                sampler.ss1.r_wrap_mode = wrap;
            i965_state_write(s + 384/4, &sampler, sizeof(sampler));
        }
        if (list->texture.width <= 16 && list->texture.height <= 16)
            i965_state_write(s + I965_PALETTE_BASE/4, tile,
                             list->texture.width * list->texture.height * 2u);
        i965_state_write(s + 768/4, i965_affine_setup, sizeof(i965_affine_setup));
    } else if (depth) {
        i965_state_write(s + 768/4, i965_affine_setup, sizeof(i965_affine_setup));
    } else {
        i965_state_write(s + 768/4, i965_flat_setup, sizeof(i965_flat_setup));
    }
    s[576/4+1] = state + I965_PALETTE_BASE;
    s[512/4+2] = ((height-1u) << 19) | ((width-1u) << 6);
    s[512/4+3] = (pitch-1u) << 3;
    ring[17] = ((height-1u) << 16) | (width-1u);
    ring[26] = GEN4_VE0_VALID | (SURFACEFORMAT_R32G32_FLOAT << 16);
    ring[28] = GEN4_VE0_VALID | (SURFACEFORMAT_R32G32_FLOAT << 16) | 8;
    if (project) {
        /* Retain the affine pixel-center prologue and sampler/store epilogue. */
        volatile uint32_t *body = s + 1024/4 + 16;
        i965_state_write(body, i965_projective, sizeof(i965_projective));
        if (depth) {
            /* Z occupies g4.0..3 for the depth unit. Read the Q slopes
             * and origin from g4.4..7 instead (16-byte displacement). */
            body[3] = i965_projective[0][3] + 16;
            body[7] = i965_projective[1][3] + 16;
            body[15] = i965_projective[3][3] + 16;
        }
        i965_state_write(body + sizeof(i965_projective)/4, gen4_ps_kernel_nomask_affine + 8,
                         sizeof(gen4_ps_kernel_nomask_affine) - 128);
    }
    if (depth && project) {
        ring[28] = GEN4_VE0_VALID | (SURFACEFORMAT_R32G32B32A32_FLOAT << 16) | 8;
        ring[29] = 0x11110008;
    } else if (depth || project) {
        ring[28] = GEN4_VE0_VALID | (SURFACEFORMAT_R32G32B32_FLOAT << 16) | 8;
        ring[29] = 0x11120008;
    }
    if (tint) {
        /* Consume two alignment slots for the RGBA vertex element.
         * WM reads UVQ in g3:g4 and RGBA coefficients in g5:g6.
         * Insert four LINE/MAC pairs before the sampler result moves,
         * then multiply each half of SIMD16 by g20:g27. */
        for (int i = 36; i >= 30; i--)
            ring[i + 2] = ring[i];
        ring[25] = GEN4_3DSTATE_VERTEX_ELEMENTS | 5;
        ring[28] = GEN4_VE0_VALID | (SURFACEFORMAT_R32G32B32A32_FLOAT << 16) | 8;
        ring[29] = 0x11110008;
        ring[30] = GEN4_VE0_VALID | (SURFACEFORMAT_R32G32B32A32_FLOAT << 16) | 24;
        ring[31] = 0x1111000c;
        s[192 / 4 + 3] = (s[192 / 4 + 3] & ~(127u << 11)) | (4u << 11);
        unsigned first = 11 + (project ? sizeof(i965_projective) / 16 - 4 : 0);
        volatile uint32_t *op = s + 1024 / 4 + 4 * first;
        for (int i = 39; i >= 0; i--)
            op[i + 32] = op[i];
        for (unsigned i = 0; i < 4; i++) {
            unsigned reg = 0x280 + i * 64;
            op[i * 8] = 0x00802059;
            op[i * 8 + 1] = 0x200077bc;
            op[i * 8 + 2] = 0xa0 + 16 * i;
            op[i * 8 + 3] = 0x008d0100;
            op[i * 8 + 4] = 0x00802048;
            op[i * 8 + 5] = 0x200077bd + (reg << 16);
            op[i * 8 + 6] = 0xa4 + 16 * i;
            op[i * 8 + 7] = 0x008d0140;
            for (unsigned k = 0; k < 2; k++) {
                volatile uint32_t *ins = op + 32 + 4 * (2 * i + k);
                ins[0] = (ins[0] & ~127u) | 0x41;
                ins[1] |= 0x7400;
                ins[3] = 0x008d0000 + reg + 32 * k;
            }
        }
    }
    ring[46] = stride*4;
    ring[47] = state + start;
    ring[48] = 3*count-1;
    /* Each primitive is independent, but all share one resident state
     * page and one final HWS sequence. */
    const uint32_t seq = ring[60];
    for (unsigned first = 0; first < count; ++first) {
        unsigned at = 50 + 8*first;
        ring[at] = GEN4_3DPRIMITIVE | (_3DPRIM_TRILIST << 10) | 4;
        ring[at+1] = 3;
        ring[at+2] = 3*first;
        ring[at+3] = 1;
        ring[at+4] = ring[at+5] = 0;
        ring[at+6] = 4u << 23; /* MI_FLUSH (bit 0 MBZ on Gen4/965) */
        ring[at+7] = 0;
    }
    unsigned fence = 50 + count*8;
    ring[fence] = (0x21u << 23) | 1;
    ring[fence+1] = 128;
    ring[fence+2] = seq;
    ring[fence+3] = 0;
    return true;
}

/* Twenty-four triangles form twelve adjacent pairs. The shared diagonal
 * runs through pixel centers. Quarter-pixel offsets exercise conversion
 * without changing which samples lie on that diagonal. */
static inline bool i965_flat_pattern(uint32_t state, uint32_t seq, unsigned bpp,
                                      volatile uint32_t *s, volatile uint32_t *ring)
{
    WgpuTextureTriangleCommand list[24] = {0};
    for (unsigned i = 0; i < 24; ++i) {
        WgpuTriangleCommand *c = &list[i].triangle;
        c->width = c->height = 32;
        c->color_pitch = 32*bpp;
        c->pixel_bytes = bpp;
        c->color = i965_texel(i, seq) & (bpp == 4 ? UINT32_MAX : 65535u);
        unsigned x = (4 + (i/2%4)*6)*16 + 4, y = (7 + (i/8)*6)*16 + 4;
        unsigned e = 6*16;
        c->vertices[i&1 ? 2 : 0] = (WgpuTriangleVertex){x+e, y+e, 0};
        c->vertices[1] = (WgpuTriangleVertex){i&1 ? x+e : x, i&1 ? y : y+e, 0};
        c->vertices[i&1 ? 0 : 2] = (WgpuTriangleVertex){x, y, 0};
    }
    return i965_batch_vertices(list, 24, 32, 32, bpp*32, bpp, NULL, state, s, ring);
}
#endif
