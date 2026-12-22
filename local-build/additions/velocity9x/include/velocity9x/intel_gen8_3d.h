/*
 * Gen8 3D state for the wyseDOS render channel, Phase G2 of
 * docs\plans\wyse-wgpu-gen8.md.
 *
 * One draw is one self-contained batch, as on Haswell: the command sequence
 * is the one wyseDOS's WGPUTEST drew pixel-exact on the Wyse 3040's
 * Cherryview GPU (an IGT rendercopy_gen8 derivative; its batch is kept as
 * work\wgpu\ref\refbatch.txt in the wyseDOS tree), with the fields Direct3D
 * needs changed. Every field position is Mesa genxml gen80.xml's.
 *
 * What differs from that reference:
 *  - SIMD8 pixel dispatch with the setup data from GRF 4: the kernels are
 *    the Haswell generators' (velocity9x\intel_gen8_eu.h translates them),
 *    which are SIMD8 kernels reading perspective pixel barycentrics in
 *    GRF 2-3;
 *  - Direct3D's 32-byte TL vertex (40 with a second coordinate pair) as
 *    the Haswell engine fetches it: sx sy sz rhw as the position, with w
 *    carrying rhw; diffuse and specular B8G8R8A8_UNORM; tu tv for both
 *    texture attributes;
 *  - four attributes through the SBE, the colours constant-interpolated for
 *    flat shading;
 *  - BLEND_STATE's alpha test and blend, mirrored in 3DSTATE_PS_BLEND as
 *    Gen8 requires, and the pixel shader marked as killing pixels under an
 *    alpha test;
 *  - a depth buffer (always Y-tiled on Gen8) with its test in
 *    3DSTATE_WM_DEPTH_STENCIL, or a NULL depth surface;
 *  - cull mode, and a drawing rectangle that may be a scissor.
 *
 * C89 and no enum, as the rest of the tree.
 */
#ifndef VELOCITY9X_INTEL_GEN8_3D_H
#define VELOCITY9X_INTEL_GEN8_3D_H

#include "velocity9x/intel_hsw_3d.h"

/* SURFACE_FORMAT numbers (Gen8 shares Gen7's). */
#define V9X_GEN8_FMT_R32G32B32A32_FLOAT ((v9x_u16)0x000u)
#define V9X_GEN8_FMT_R32G32_FLOAT       ((v9x_u16)0x085u)
#define V9X_GEN8_FMT_B8G8R8A8_UNORM     ((v9x_u16)0x0c0u)
#define V9X_GEN8_FMT_B8G8R8X8_UNORM     ((v9x_u16)0x0e9u)
#define V9X_GEN8_FMT_B5G6R5_UNORM       ((v9x_u16)0x100u)
#define V9X_GEN8_FMT_B5G5R5A1_UNORM     ((v9x_u16)0x102u)
#define V9X_GEN8_FMT_B4G4R4A4_UNORM     ((v9x_u16)0x104u)
#define V9X_GEN8_FMT_B5G5R5X1_UNORM     ((v9x_u16)0x11au)

/* 3DSTATE_DEPTH_BUFFER Surface Format. */
#define V9X_GEN8_DEPTH_D32_FLOAT        ((v9x_u8)1u)
#define V9X_GEN8_DEPTH_D24_UNORM_X8     ((v9x_u8)3u)
#define V9X_GEN8_DEPTH_D16_UNORM        ((v9x_u8)5u)

/* 3D_Compare_Function (also the alpha test's). */
#define V9X_GEN8_CMP_ALWAYS   ((v9x_u8)0u)
#define V9X_GEN8_CMP_NEVER    ((v9x_u8)1u)
#define V9X_GEN8_CMP_LESS     ((v9x_u8)2u)
#define V9X_GEN8_CMP_EQUAL    ((v9x_u8)3u)
#define V9X_GEN8_CMP_LEQUAL   ((v9x_u8)4u)
#define V9X_GEN8_CMP_GREATER  ((v9x_u8)5u)
#define V9X_GEN8_CMP_NOTEQUAL ((v9x_u8)6u)
#define V9X_GEN8_CMP_GEQUAL   ((v9x_u8)7u)

/* 3D_Color_Buffer_Blend_Factor and _Function (Gen7's numbers). */
#define V9X_GEN8_BLEND_ONE           ((v9x_u8)0x01u)
#define V9X_GEN8_BLEND_SRC_COLOR     ((v9x_u8)0x02u)
#define V9X_GEN8_BLEND_SRC_ALPHA     ((v9x_u8)0x03u)
#define V9X_GEN8_BLEND_DST_ALPHA     ((v9x_u8)0x04u)
#define V9X_GEN8_BLEND_DST_COLOR     ((v9x_u8)0x05u)
#define V9X_GEN8_BLEND_SRC_ALPHA_SAT ((v9x_u8)0x06u)
#define V9X_GEN8_BLEND_ZERO          ((v9x_u8)0x11u)
#define V9X_GEN8_BLEND_INV_SRC_COLOR ((v9x_u8)0x12u)
#define V9X_GEN8_BLEND_INV_SRC_ALPHA ((v9x_u8)0x13u)
#define V9X_GEN8_BLEND_INV_DST_ALPHA ((v9x_u8)0x14u)
#define V9X_GEN8_BLEND_INV_DST_COLOR ((v9x_u8)0x15u)
#define V9X_GEN8_BLEND_FUNC_ADD      ((v9x_u8)0u)

/* 3DSTATE_RASTER Cull Mode with its front winding. */
#define V9X_GEN8_CULL_NONE ((v9x_u8)0u)
#define V9X_GEN8_CULL_CW   ((v9x_u8)1u)   /* clockwise triangles culled */
#define V9X_GEN8_CULL_CCW  ((v9x_u8)2u)

/* SAMPLER_STATE filters and Texture Coordinate Mode. */
#define V9X_GEN8_FILTER_NEAREST ((v9x_u8)0u)
#define V9X_GEN8_FILTER_LINEAR  ((v9x_u8)1u)
#define V9X_GEN8_MIP_NONE       ((v9x_u8)0u)
#define V9X_GEN8_MIP_NEAREST    ((v9x_u8)1u)
#define V9X_GEN8_MIP_LINEAR     ((v9x_u8)3u)
#define V9X_GEN8_TC_WRAP        ((v9x_u8)0u)
#define V9X_GEN8_TC_MIRROR      ((v9x_u8)1u)
#define V9X_GEN8_TC_CLAMP       ((v9x_u8)2u)
#define V9X_GEN8_TC_CLAMP_BORDER ((v9x_u8)4u)

/* Bytes of one Direct3D TL vertex, and with tu1 tv1 after it. */
#define V9X_GEN8_TL_VERTEX_BYTES  ((v9x_u16)32u)
#define V9X_GEN8_TL2_VERTEX_BYTES ((v9x_u16)40u)

/* The GRF the setup data starts at, and the attributes: diffuse,
 * specular, texture coordinates 0 and 1 - what the Haswell kernels read. */
#define V9X_GEN8_PS_SETUP_GRF   ((v9x_u8)4u)
#define V9X_GEN8_PS_ATTRIBUTES  ((v9x_u8)4u)

struct v9x_gen8_blend {
    v9x_u8 enable;
    v9x_u8 src;            /* V9X_GEN8_BLEND_*, colour and alpha alike */
    v9x_u8 dst;
    v9x_u8 alpha_test;
    v9x_u8 alpha_func;     /* V9X_GEN8_CMP_* */
    v9x_u8 write_disable;  /* bit 0 blue, 1 green, 2 red, 3 alpha */
};

struct v9x_gen8_draw {
    /* Surface and dynamic state share one base (a graphics address, 4 KB
     * aligned, state_bytes a multiple of 4 KB); kernels are offsets from
     * kernel_base, 64-byte aligned. */
    v9x_u32 state_base;
    v9x_u32 state_bytes;
    v9x_u32 kernel_base;
    v9x_u32 kernel_bytes;
    v9x_u32 kernel;
    /* Offsets from state_base: the binding table (32-byte aligned, entry
     * 0 the target), the sampler states (32), BLEND_STATE (64), CC (64),
     * CC_VIEWPORT (32), SF_CLIP_VIEWPORT (64). */
    v9x_u32 binding_table;
    v9x_u8 binding_entries;
    v9x_u8 samplers;
    v9x_u32 sampler;
    v9x_u32 blend;
    v9x_u32 cc;
    v9x_u32 cc_viewport;
    v9x_u32 sf_clip_viewport;
    /* The vertices: a graphics address, a TRILIST of vertex_count. */
    v9x_u32 vertices;
    v9x_u32 vertex_count;
    v9x_u8 uv1;
    v9x_u8 flat;
    v9x_u8 cull;
    /* The target's extent, and the inclusive drawing rectangle. */
    v9x_u16 width;
    v9x_u16 height;
    v9x_u16 x0;
    v9x_u16 y0;
    v9x_u16 x1;
    v9x_u16 y1;
    /* The same blend as the BLEND_STATE at `blend`, for 3DSTATE_PS_BLEND. */
    struct v9x_gen8_blend fragment;
    /* A depth buffer: graphics address (4 KB aligned), pitch (a whole
     * number of 128-byte Y tiles), V9X_GEN8_DEPTH_*, test and write. 0
     * for none. */
    v9x_u32 depth;
    v9x_u32 depth_pitch;
    v9x_u8 depth_format;
    v9x_u8 depth_test;
    v9x_u8 depth_write;
    v9x_u8 depth_func;
    /* Native sampler key, table entry 0. Values are expanded RGB8;
     * alpha spans 0..255 so source alpha never affects RGB key matching. */
    v9x_u8 color_key;
    v9x_u32 color_key_low;
    v9x_u32 color_key_high;
};

/* RENDER_SURFACE_STATE, linear: a render target (render 1) or a texture
 * with `levels` mip levels. 16 dwords. */
v9x_status v9x_intel_gen8_surface_2d(v9x_u32 out[16], v9x_u16 format,
                                     v9x_u16 width, v9x_u16 height,
                                     v9x_u32 pitch, v9x_u32 address,
                                     v9x_u8 levels, v9x_u8 render);

/* SAMPLER_STATE: filters, the three coordinate modes alike, maximum LOD
 * (levels - 1), and the border colour's offset from the dynamic state base
 * (64-byte aligned; zero for none). 4 dwords. */
v9x_status v9x_intel_gen8_sampler(v9x_u32 out[4], v9x_u8 min_filter,
                                  v9x_u8 mag_filter, v9x_u8 mip_filter,
                                  v9x_u8 coordinate_mode, v9x_u8 levels,
                                  v9x_u32 border);

/* Expand one packed RGB key into the hardware's inclusive ARGB8 range. */
v9x_status v9x_intel_gen8_color_key(v9x_u32 out[2], v9x_u16 format,
                                    v9x_u32 key);

/* One complete 32-row band of traditional Y tiles, Z16. Buffers must
 * differ and cover pitch * 32 bytes; pitch is a multiple of 128. */
v9x_status v9x_intel_gen8_depth_band(v9x_u16 *out, const v9x_u16 *in,
                                     v9x_u32 pitch, int to_linear);

/* BLEND_STATE with its one render target entry. 3 dwords. */
v9x_status v9x_intel_gen8_blend(v9x_u32 out[3],
                                const struct v9x_gen8_blend *blend);

/* COLOR_CALC_STATE: the alpha reference as UNORM8. 6 dwords. */
v9x_status v9x_intel_gen8_cc(v9x_u32 out[6], v9x_u8 alpha_ref);

/* CC_VIEWPORT (2 dwords, the reference's depth range) and an identity
 * SF_CLIP_VIEWPORT (16 dwords), as the reference has them. */
void v9x_intel_gen8_viewports(v9x_u32 cc[2], v9x_u32 sf_clip[16]);

/* A 2D mip tree for Gen8's HALIGN_4 / VALIGN_4 (gen8_3d.c says why it is
 * not Haswell's): the pitch, the rows, each level's byte offset. */
v9x_status v9x_intel_gen8_miptree(v9x_u16 width, v9x_u16 height,
                                  v9x_u8 levels, v9x_u8 bytes_per_texel,
                                  struct v9x_hsw_miptree *tree);

/* The whole draw, ending in MI_BATCH_BUFFER_END (padded to a qword). */
v9x_status v9x_intel_gen8_draw(struct v9x_hsw_batch *batch,
                               const struct v9x_gen8_draw *draw);

#endif
