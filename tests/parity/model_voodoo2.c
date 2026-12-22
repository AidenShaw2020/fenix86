/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "voodoo2_virgl.h"

__declspec(dllimport) __declspec(noreturn) void __stdcall ExitProcess(unsigned);
#define CHECK(cond, code) do { if (!(cond)) ExitProcess(code); } while (0)

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst; const uint8_t *s = src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

void start(void)
{
    WgpuTriangleCommand tri;
    WgpuTriangleTexture tex;
    bool use_tex = false;

    /* 1. Flat RGB565 triangle with Z16 depth test (LESS, write enabled). */
    Voodoo2TriPacket p = {
        .fb_color_offset = 0u,
        .fb_depth_offset = 0x100000u,
        .row_pitch_bytes = 640u * 2u,
        .width = 640u, .height = 480u,
        .fbzmode = VOODOO2_FBZMODE_DEPTH_EN | VOODOO2_FBZMODE_DEPTH_WR,
        .depth_func = WGPU_DEPTH_LESS,
        .v = {
            {100 * 16, 100 * 16, 0x4000u, 0xff00ff00u, 0, 0, 1},
            {200 * 16, 100 * 16, 0x4000u, 0xff00ff00u, 0, 0, 1},
            {150 * 16, 200 * 16, 0x4000u, 0xff00ff00u, 0, 0, 1},
        },
    };
    CHECK(bare_voodoo2_to_wgpu_triangle(&p, &tri, &tex, &use_tex) && !use_tex, 1);
    CHECK(tri.pixel_bytes == 2u && tri.color == 0x07e0u && tri.color1 == 0u && tri.color2 == 0u, 2);
    CHECK((tri.flags & WGPU_TRIANGLE_DEPTH_TEST) != 0u &&
          !(tri.flags & WGPU_TRIANGLE_DEPTH_READ_ONLY) &&
          ((tri.flags & WGPU_TRIANGLE_COMPARE_MASK) >> WGPU_TRIANGLE_COMPARE_SHIFT) == WGPU_DEPTH_LESS, 3);
    CHECK(tri.vertices[0].x == 1600u && tri.vertices[2].y == 3200u && tri.vertices[1].z == 0x4000u, 4);

    /* 2. Gouraud + TMU0 textured + alpha test + diffuse alpha blend + read-only Z16. */
    Voodoo2TriPacket p2 = p;
    p2.fbzmode = VOODOO2_FBZMODE_DEPTH_EN; /* read-only depth */
    p2.depth_func = WGPU_DEPTH_LEQUAL;
    p2.gouraud = true;
    p2.alphamode = VOODOO2_ALPHAMODE_TEST | VOODOO2_ALPHAMODE_BLEND;
    p2.alpha_func = WGPU_DEPTH_GREATER;
    p2.alpha_ref = 0x80u;
    p2.has_tmu0 = true;
    p2.tex_offset = 0x200000u;
    p2.tex_width = 64u; p2.tex_height = 64u; p2.tex_pitch = 128u;
    p2.tex_flags = WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_MODULATE | WGPU_TEXTURE_ARGB1555;
    p2.v[0].argb = 0x80ff0000u; p2.v[0].u16_16 = 0u;     p2.v[0].v16_16 = 0u;     p2.v[0].q16 = 1000u;
    p2.v[1].argb = 0x8000ff00u; p2.v[1].u16_16 = 65536u; p2.v[1].v16_16 = 0u;     p2.v[1].q16 = 1000u;
    p2.v[2].argb = 0x800000ffu; p2.v[2].u16_16 = 32768u; p2.v[2].v16_16 = 65536u; p2.v[2].q16 = 1000u;
    CHECK(bare_voodoo2_to_wgpu_triangle(&p2, &tri, &tex, &use_tex) && use_tex, 5);
    CHECK((tri.flags & WGPU_TRIANGLE_GOURAUD) && (tri.flags & WGPU_TRIANGLE_DEPTH_READ_ONLY) &&
          (tri.flags & WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA) && (tri.flags & WGPU_TRIANGLE_ALPHA_TEST), 6);
    CHECK(((tri.flags & WGPU_TRIANGLE_ALPHA_REF_MASK) >> WGPU_TRIANGLE_ALPHA_REF_SHIFT) == 0x80u, 7);
    CHECK(tex.offset == 0x200000u && tex.width == 64u && tex.vertices[2].v == 65536u && tex.vertices[0].q == 1000u, 8);

    /* 3. P191/P195: Flat-color (!gouraud) + diffuse alpha blend MUST promote to GOURAUD + DIFFUSE_ALPHA! */
    Voodoo2TriPacket p_flat_blend = p;
    p_flat_blend.gouraud = false;
    p_flat_blend.alphamode = VOODOO2_ALPHAMODE_BLEND;
    p_flat_blend.v[0].argb = 0x8000ff00u;
    CHECK(bare_voodoo2_to_wgpu_triangle(&p_flat_blend, &tri, &tex, &use_tex) && !use_tex, 15);
    CHECK((tri.flags & WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA) != 0u &&
          (tri.flags & WGPU_TRIANGLE_GOURAUD) != 0u &&
          tri.color == 0x8000ff00u && tri.color1 == 0x8000ff00u && tri.color2 == 0x8000ff00u, 16);

    /* 4. Unsupported Voodoo2 features MUST fail closed to CPU fallback! */
    Voodoo2TriPacket bad = p;
    bad.fogmode = VOODOO2_FOGMODE_ENABLE;
    CHECK(!bare_voodoo2_to_wgpu_triangle(&bad, &tri, &tex, &use_tex), 9);

    bad = p; bad.fbzmode |= VOODOO2_FBZMODE_CHROMA;
    CHECK(!bare_voodoo2_to_wgpu_triangle(&bad, &tri, &tex, &use_tex), 10);

    bad = p; bad.fbzmode |= VOODOO2_FBZMODE_STIPPLE;
    CHECK(!bare_voodoo2_to_wgpu_triangle(&bad, &tri, &tex, &use_tex), 11);

    bad = p; bad.has_tmu1 = true;
    CHECK(!bare_voodoo2_to_wgpu_triangle(&bad, &tri, &tex, &use_tex), 12);

    /* Overlapping color and depth buffers rejected. */
    bad = p; bad.fb_depth_offset = 0x1000u;
    CHECK(!bare_voodoo2_to_wgpu_triangle(&bad, &tri, &tex, &use_tex), 13);

    /* Out-of-bounds vertex rejected. */
    bad = p; bad.v[0].x12_4 = -16;
    CHECK(!bare_voodoo2_to_wgpu_triangle(&bad, &tri, &tex, &use_tex), 14);

    ExitProcess(0);
}
