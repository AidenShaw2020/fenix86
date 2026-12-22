/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WGPU_TRIANGLE_H
#define WGPU_TRIANGLE_H

#include <stdint.h>

/* Optional, synchronous private aperture. A dword write of the descriptor
 * offset to SYNC_SUBMIT selects fence offset zero and executes the same
 * validated portable submission as SUBMIT. Before returning, descriptor
 * word 0 is replaced by RESULT_TAG | submit_result. The four descriptor
 * words belong to the device during the call. No raw or deferred submits. */
#define WGPU_FEATURE_SYNC_SUBMIT 4194304u
#define WGPU_REG_SYNC_SUBMIT 0x44u
#define WGPU_SYNC_RESULT_TAG 0x42530000u
#define WGPU_FEATURE_TRIANGLE 4u
#define WGPU_FEATURE_DEPTH_CONTROL 8u
#define WGPU_FEATURE_GOURAUD 16u
#define WGPU_FEATURE_TEXTURE 32u
#define WGPU_FEATURE_TEXTURE_ALPHA 64u
#define WGPU_FEATURE_TEXTURE_PACKED16 128u
#define WGPU_FEATURE_TEXTURE_REPEAT 256u
#define WGPU_FEATURE_FRAGMENT_BLEND 512u
#define WGPU_FEATURE_ADDITIVE_BLEND 1024u
#define WGPU_FEATURE_ALPHA_TEST 2048u
#define WGPU_FEATURE_TEXTURE_ADDRESS_UV 4096u
#define WGPU_FEATURE_TEXTURE_MIRROR 8192u
#define WGPU_FEATURE_TEXTURE_BATCH 16384u
#define WGPU_FEATURE_TEXTURE_BATCH_LARGE 32768u
#define WGPU_FEATURE_RESIDENT_COLOR 65536u
#define WGPU_FEATURE_RESIDENT_FLAT 131072u
#define WGPU_FLAG_RESIDENT_BEGIN 32u
/* Optional BEGIN variant. Until END the driver keeps all sampled texture
 * spans immutable. A disjoint fill starts a fresh set. The device may
 * reuse private snapshots within that set. No GPU mapping is implied. */
#define WGPU_FEATURE_STABLE_SAMPLERS 33554432u
/* Private RGB565 color and tiled Z16 may share a validated draw window. */
#define WGPU_FEATURE_RESIDENT_Z16 67108864u
/* Negotiated resident texture batches only. Bits 15:0 retain the
 * nonzero q. Bits 23:16 carry each vertex's visibility. Bits 31:24
 * carry constant fog R, G, B in vertices 0, 1, 2 respectively. */
#define WGPU_FEATURE_RESIDENT_FOG 134217728u
#define WGPU_TEXTURE_FOG 2048u
/* Flat batches use the same upper words, with zero q and all other
 * texture fields zero. No sampler or guest texture address is used. */
#define WGPU_FEATURE_RESIDENT_FLAT_FOG 268435456u
#define WGPU_FLAG_BEGIN_STABLE_SAMPLERS 32768u
#define WGPU_FLAG_RESIDENT_DRAW 64u
#define WGPU_FLAG_RESIDENT_END 128u
#define WGPU_FLAG_RESIDENT_FLAT 256u
#define WGPU_FEATURE_RESIDENT_PRESENT 262144u
#define WGPU_FEATURE_RESIDENT_FILL 524288u
/* The same FILL packet can also update a disjoint surface synchronously.
 * It does not publish the resident pixels or advance their fence. */
#define WGPU_FEATURE_RESIDENT_DISJOINT_FILL 1048576u
/* FILL accepts an RGB565 WgpuRectCommand without publishing RAM or a fence. */
#define WGPU_FLAG_RESIDENT_FILL 2048u
/* SWITCH takes a disjoint color window. It retains the previous window and
 * acknowledges selection without publishing pixels or a completion fence.
 * A second switch may only select that previous window. END synchronizes
 * both windows before publishing its completion fence. */
#define WGPU_FEATURE_RESIDENT_SWITCH 2097152u
#define WGPU_FLAG_RESIDENT_SWITCH 4096u
/* PRESENT snapshots the active surface to the display. RAM and its
 * completion fence remain unchanged until END. No batch data is accepted. */
#define WGPU_FLAG_RESIDENT_PRESENT 512u
/* RELEASE requests the standard CPU display after END, accepts no batch,
 * and publishes its own completion fence. PRESENT implies RELEASE. */
#define WGPU_FLAG_RESIDENT_RELEASE 1024u

/* BEGIN pins a top-down RGB565 window until END. The guest excludes
 * direct reads, writes and scanout of that window while it is pinned.
 * DRAW takes the usual textured records and acknowledges acceptance via
 * SUBMIT/SUBMITTED. When negotiated, FLAT accepts one untextured
 * WgpuTriangleCommand under the same rules. Only END publishes their
 * pixels and completion fence.
 * END requires zero batch offset and length. On failure it releases the
 * window without committing any pixels. Other submissions must wait. */
typedef struct {
    uint32_t color_offset, color_pitch, x, y, width, height;
} WgpuColorWindow;
/* A contiguous array of WgpuTextureTriangleCommand records in draw order.
 * Bytes select the count. One fence covers the fully validated array.
 * BATCH allows eight records. BATCH_LARGE raises that limit to 24. */
#define WGPU_FLAG_TEXTURE_BATCH 16u
/* Same bounded array of packets, with every texture field set to zero.
 * Each triangle may still use independent vertex colors and alpha. */
#define WGPU_FEATURE_FLAT_BATCH 8388608u
#define WGPU_FLAG_FLAT_BATCH 8192u
/* Same zero-texture list under BEGIN/END. Only END publishes its pixels. */
#define WGPU_FEATURE_RESIDENT_FLAT_BATCH 16777216u
#define WGPU_FLAG_RESIDENT_FLAT_BATCH 16384u
#define WGPU_TEXTURE_BATCH_MAX 8u
#define WGPU_TEXTURE_BATCH_LARGE_MAX 24u
#define WGPU_FLAG_TRIANGLE 4u
#define WGPU_FLAG_TEXTURE_TRIANGLE 8u
#define WGPU_TEXTURE_ONE 65536u
#define WGPU_TEXTURE_FILTER_LINEAR 1u
#define WGPU_TEXTURE_MODULATE 2u
#define WGPU_TEXTURE_BLEND_ALPHA 4u
#define WGPU_TEXTURE_ARGB1555 8u
#define WGPU_TEXTURE_ARGB4444 16u
#define WGPU_TEXTURE_REPEAT 32u
#define WGPU_TEXTURE_SAMPLE_ALPHA 64u
#define WGPU_TEXTURE_REPEAT_U 128u
#define WGPU_TEXTURE_REPEAT_V 256u
#define WGPU_TEXTURE_MIXED_AXES (WGPU_TEXTURE_REPEAT_U | WGPU_TEXTURE_REPEAT_V)
#define WGPU_TEXTURE_MIRROR_U 512u
#define WGPU_TEXTURE_MIRROR_V 1024u
#define WGPU_TEXTURE_MIRROR_AXES (WGPU_TEXTURE_MIRROR_U | WGPU_TEXTURE_MIRROR_V)
#define WGPU_TEXTURE_CLAMP_BIAS (32u * WGPU_TEXTURE_ONE)
#define WGPU_TEXTURE_REPEAT_MAX (33u * WGPU_TEXTURE_ONE - 1u)
#define WGPU_TRIANGLE_MAX_DIMENSION 2048u
#define WGPU_TRIANGLE_SUBPIXEL 16u
#define WGPU_TRIANGLE_DEPTH_TEST 1u
#define WGPU_TRIANGLE_DEPTH_READ_ONLY 2u
#define WGPU_TRIANGLE_COMPARE_SHIFT 2u
#define WGPU_TRIANGLE_COMPARE_MASK (15u << WGPU_TRIANGLE_COMPARE_SHIFT)
#define WGPU_TRIANGLE_GOURAUD 64u
#define WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA 128u
#define WGPU_TRIANGLE_BLEND_MULTIPLY 256u
#define WGPU_TRIANGLE_BLEND_ADDITIVE 512u
#define WGPU_TRIANGLE_ALPHA_TEST 1024u
#define WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT 11u
#define WGPU_TRIANGLE_ALPHA_COMPARE_MASK (15u << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT)
#define WGPU_TRIANGLE_ALPHA_REF_SHIFT 16u
#define WGPU_TRIANGLE_ALPHA_REF_MASK (255u << WGPU_TRIANGLE_ALPHA_REF_SHIFT)
#define WGPU_TRIANGLE_ALPHA_TEST_FLAGS (WGPU_TRIANGLE_ALPHA_TEST | \
    WGPU_TRIANGLE_ALPHA_COMPARE_MASK | WGPU_TRIANGLE_ALPHA_REF_MASK)
enum {
    WGPU_DEPTH_NEVER = 1, WGPU_DEPTH_LESS, WGPU_DEPTH_EQUAL, WGPU_DEPTH_LEQUAL,
    WGPU_DEPTH_GREATER, WGPU_DEPTH_NOT_EQUAL, WGPU_DEPTH_GEQUAL, WGPU_DEPTH_ALWAYS
};

typedef struct {
    uint32_t x, y, z;
} WgpuTriangleVertex;

/* Draw an RGB565/XRGB8888 triangle into a top-down VGA surface.
 * Coordinates have four fractional bits and use pixel-center sampling.
 * Both windings are accepted, with a top-left edge rule. Optional depth
 * uses interpolated unsigned Z16, strict less-than and a write on pass by
 * default. DEPTH_CONTROL adds explicit comparison and read-only depth.
 * GOURAUD interpolates RGB888 colors (color, color1, color2) before
 * quantizing to the destination format. Flat draws use packed color and
 * require color1/color2 to be zero. The two extra colors reuse reserved
 * words without changing the wire size or offsets of existing fields.
 * Negotiated BLEND_DIFFUSE_ALPHA uses the Gouraud high bytes as interpolated
 * alpha, multiplied by filtered texture alpha if both are enabled. It blends
 * the result over the destination. BLEND_MULTIPLY uses source RGB times
 * destination RGB and cannot be combined with either alpha blend mode.
 * ALPHA_TEST uses the Gouraud high bytes and optional filtered texture
 * alpha. It compares the result to an unsigned 8-bit reference using
 * the depth comparison codes. Rejected fragments leave color and Z intact.
 * Offsets describe separate color and depth surfaces in guest VGA RAM.
 * The completion fence is visible after all pixels and depth writes. */
typedef struct {
    uint32_t color_offset, color_pitch, depth_offset, depth_pitch;
    uint32_t width, height, pixel_bytes, color, flags, color1;
    WgpuTriangleVertex vertices[3];
    uint32_t color2;
} WgpuTriangleCommand;

/* Single-level texture in guest VGA RAM, with edge clamp and either nearest
 * or bilinear filtering. UV are normalized unsigned 16.16 in [0, 1].
 * q is proportional to reciprocal W and in [1, 65535]. Equal q at all
 * vertices gives affine interpolation. Negotiated REPEAT permits positive
 * UV up to REPEAT_MAX and wraps the sampling footprint on both axes.
 * ADDRESS_UV permits exactly one mixed-axis repeat flag. Its repeating axis
 * uses the same range as REPEAT. Its clamped axis uses signed 16.16 in
 * [-32, 32], with saturation applied after interpolation.
 * MIRROR permits a mirror flag for one or both axes. With either flag set,
 * a different axis may use the corresponding ADDRESS_UV repeat flag or be
 * clamped using the ADDRESS_UV signed coordinate range. A mirror axis
 * uses the REPEAT range and reverses alternate tiles
 * after interpolation. A sender may shift vertices by a common multiple
 * of two tiles to represent a negative coordinate on a mirror axis.
 * Packed 16-bit channels expand before filtering. The default 16-bit
 * format is RGB565; ARGB1555 and ARGB4444 select straight alpha formats.
 * XRGB8888 ignores its high byte. Samples either replace RGB or modulate
 * the triangle color. With negotiated BLEND_ALPHA, filtered straight
 * alpha from ARGB8888 or a packed alpha format blends over the destination.
 * SAMPLE_ALPHA supplies alpha to the alpha test without enabling blending.
 * RGB modulation does not affect alpha. With blending enabled, a passing
 * zero-alpha fragment preserves color and obeys the usual depth controls.
 * The texture must be disjoint from both outputs. */
typedef struct {
    uint32_t u, v, q;
} WgpuTextureVertex;

typedef struct {
    uint32_t offset, pitch, width, height, pixel_bytes, flags;
    WgpuTextureVertex vertices[3];
} WgpuTriangleTexture;

typedef struct {
    WgpuTriangleCommand triangle;
    WgpuTriangleTexture texture;
} WgpuTextureTriangleCommand;

/* Views sharing a pitch can occupy separate columns of the rectangular heap.
 * Sizes and pitches must already have passed the surface bounds checks. */
static inline int wgpu_triangle_surfaces_disjoint(
    uint32_t a, uint32_t ap, uint32_t aw, uint32_t ah,
    uint32_t b, uint32_t bp, uint32_t bw, uint32_t bh)
{
    const uint64_t ae = a + (uint64_t)(ah - 1) * ap + aw;
    const uint64_t be = b + (uint64_t)(bh - 1) * bp + bw;
    uint32_t ax, bx;
    if (ae <= b || be <= a) return 1;
    if (ap != bp) return 0;
    ax = a % ap;
    bx = b % bp;
    return aw <= ap - ax && bw <= bp - bx &&
           (ax + aw <= bx || bx + bw <= ax);
}

#endif
