/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_VOODOO2_VIRGL_H
#define FENIX86_VOODOO2_VIRGL_H

#include "wgpu_triangle.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 3dfx Voodoo2 / Glide triangle state subset eligible for VirGL/WGPU offload.
 * Any unsupported Glide feature (fog, chroma-key, stipple, TMU1 multitexture,
 * complex combine modes) returns false so the 86Box CPU scanline rasterizer
 * handles the triangle with exact fidelity. */
enum {
    VOODOO2_FB_MAX_BYTES      = 4u * 1024u * 1024u, /* 4 MiB color/depth FB */
    VOODOO2_FBZMODE_DEPTH_EN  = 1u << 4,
    VOODOO2_FBZMODE_DEPTH_WR  = 1u << 10,
    VOODOO2_FBZMODE_CHROMA    = 1u << 1,
    VOODOO2_FBZMODE_STIPPLE   = 1u << 2,
    VOODOO2_FBZMODE_DITHER    = 1u << 8,
    VOODOO2_FOGMODE_ENABLE    = 1u << 0,
    VOODOO2_ALPHAMODE_TEST    = 1u << 0,
    VOODOO2_ALPHAMODE_BLEND   = 1u << 4,
};

typedef struct {
    int32_t  x12_4;   /* 12.4 signed fixed-point screen X */
    int32_t  y12_4;   /* 12.4 signed fixed-point screen Y */
    uint16_t z16;     /* 16-bit depth value */
    uint32_t argb;    /* 0xAARRGGBB vertex color */
    uint32_t u16_16;  /* 16.16 normalized U */
    uint32_t v16_16;  /* 16.16 normalized V */
    uint32_t q16;     /* reciprocal W in [1, 65535] */
} Voodoo2Vertex;

typedef struct {
    uint32_t fb_color_offset;
    uint32_t fb_depth_offset;
    uint32_t row_pitch_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t fbzmode;
    uint32_t fogmode;
    uint32_t alphamode;
    uint8_t  depth_cmp;    /* 1..8 matching WGPU_DEPTH_* */
    uint8_t  alpha_cmp;    /* 1..8 matching WGPU_DEPTH_* */
    uint8_t  alpha_ref;
    bool     gouraud;
    bool     additive_blend;
    bool     multiply_blend;
    bool     has_tmu0;
    bool     has_tmu1;     /* multitexture -> fallback to CPU */
    uint32_t tex_offset;
    uint32_t tex_width;
    uint32_t tex_height;
    uint32_t tex_pitch;
    uint32_t tex_flags;    /* WGPU_TEXTURE_* flags */
    Voodoo2Vertex v[3];
} Voodoo2TriPacket;

/* Translate a Voodoo2/Glide triangle into WgpuTriangleCommand (+ optional WgpuTriangleTexture).
 * Returns true if eligible for VirGL/WGPU 3D offload; false to fall back to CPU rasterizer. */
bool bare_voodoo2_to_wgpu_triangle(const Voodoo2TriPacket *pkt,
                                   WgpuTriangleCommand *out_tri,
                                   WgpuTriangleTexture *out_tex,
                                   bool *out_use_tex);

#endif
