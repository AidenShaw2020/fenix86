/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Spec-verified 3D state-object & descriptor command-buffer encoder for ALL 35 GPU architectures:
 *  - Intel Gen 4.5-5   (gen5.xml):   SBA 8 DW, 0x7801 BT 6 DW -> 6-DW RENDER_SURFACE_STATE, 3DPRIMITIVE 6 DW, PIPE_CONTROL 4 DW
 *  - Intel Gen 6       (gen6.xml):   SBA 10 DW, 0x7801 BT 4 DW, 0x7802 SMP 4 DW, 0x7905 DEPTH 7 DW, 3DPRIMITIVE 6 DW, PIPE_CONTROL 4 DW
 *  - Intel Gen 7-7.5   (gen75.xml):  SBA 10 DW, 0x782A BT_PS 2 DW -> 8-DW RENDER_SURFACE_STATE, 0x7805 DEPTH 7 DW, 3DPRIMITIVE 7 DW, PIPE_CONTROL 5 DW
 *  - Intel Gen 8-11    (gen8..11):   SBA 16 DW, 0x782A BT_PS 2 DW -> 16-DW RENDER_SURFACE_STATE, 0x7805 DEPTH 8 DW, 3DPRIMITIVE 7 DW, PIPE_CONTROL 6 DW
 *  - Intel Xe-LP..Xe3  (gen12/125):  SBA 22 DW, 0x782A BT_PS 2 DW -> 16-DW RENDER_SURFACE_STATE, 0x784E 4 DW, 3DPRIMITIVE 7 DW, PIPE_CONTROL 6 DW
 *  - AMD TeraScale..RDNA4 (amdgpu):  SET_CONTEXT_REG (CB_COLOR0/DB_Z/DB_DEPTH_CONTROL), SET_SH_REG (PS PGM + SQ_IMG_RSRC 8 DW + SQ_IMG_SAMP 4 DW + SQ_BUF_RSRC VBO 4 DW), 3-DW DRAW_INDEX_AUTO (ZERO inline vertices), EVENT_WRITE_EOP / RELEASE_MEM
 *  - NVIDIA Tesla..Blackwell (cl5097..clc997): SET_OBJECT, SET_COLOR_TARGET, SET_ZT, SET_TEX_HEADER_POOL (8-DW TIC), SET_TEX_SAMPLER_POOL (8-DW TSC), SET_PROGRAM_REGION, SET_VERTEX_ARRAY_START (VBO), SET_BEGIN + DRAW_VERTEX_ARRAY + SET_END (ZERO inline vertices), SEMAPHORE */
#include "gpu_3d.h"
#include "gpu_gfx7_fence.h"
#include "gpu_gfx7_depth.h"
#include "wgpu_triangle.h"
#include "gp107_vertex.h"

uint32_t bare_gpu_nv_3d_class(BareGpuArch arch)
{
    switch (arch) {
    case BARE_GPU_NV_TESLA:     return 0x5097u;
    case BARE_GPU_NV_FERMI:     return 0x9097u;
    case BARE_GPU_NV_KEPLER:    return 0xa097u;
    case BARE_GPU_NV_MAXWELL:   return 0xb097u;
    case BARE_GPU_NV_PASCAL:    return 0xc097u;
    case BARE_GPU_NV_VOLTA:     return 0xc397u;
    case BARE_GPU_NV_TURING:    return 0xc597u;
    case BARE_GPU_NV_AMPERE:    return 0xc697u;
    case BARE_GPU_NV_ADA:       return 0xc797u;
    case BARE_GPU_NV_BLACKWELL: return 0xc997u;
    default: return 0u;
    }
}

enum {
    /* Shared 4 KiB GPU-mapped State/Descriptor Buffer layout (state_cpu / state_gpu) */
    STATE_BT_OR_RSRC_OFF = 0x000u, /* Intel Binding Table | AMD SQ_IMG_RSRC (8 DW) | NV TIC (8 DW) */
    STATE_SS_RT_OFF      = 0x040u, /* Intel RT RENDER_SURFACE_STATE | AMD SQ_IMG_SAMP (4 DW) | NV TSC (8 DW) */
    STATE_SS_TEX_OFF     = 0x080u, /* Intel TEX RENDER_SURFACE_STATE | AMD SQ_BUF_RSRC VBO (4 DW) */
    STATE_SAMPLER_OFF    = 0x0C0u, /* Intel SAMPLER_STATE (4 DW) */
    STATE_BLEND_OFF      = 0x100u, /* Intel BLEND_STATE (4 DW) */
    STATE_VIEWPORT_OFF   = 0x140u, /* Intel SF_CLIP_VIEWPORT (16 DW = 64 bytes) */
    STATE_CC_VP_OFF      = 0x1A0u, /* Gen9 CC_VIEWPORT, 32-byte aligned */
    STATE_CC_OFF         = 0x180u, /* Intel COLOR_CALC_STATE (6 DW = 24 bytes: float32 AlphaRef in DW1) */
    STATE_DS_OFF         = 0x1C0u, /* Intel Gen6-7.5 DEPTH_STENCIL_STATE (3 DW, 64B-aligned per gen60/gen70.xml) */
    STATE_VB_OFF         = 0x200u, /* Mapped Vertex Buffer (3 vertices x 10 IEEE-754 floats = 120 bytes) */
    STATE_GEN45_VS_OFF   = 0x280u, /* Intel Gen4.5-5 VS_STATE (7 DW, 32B-aligned) */
    STATE_GEN45_CLIP_OFF = 0x2C0u, /* Intel Gen4.5-5 CLIP_STATE (11 DW, 32B-aligned) */
    STATE_GEN45_SF_OFF   = 0x300u, /* Intel Gen4.5-5 SF_STATE (8 DW, 32B-aligned) */
    STATE_GEN45_WM_OFF   = 0x340u, /* Intel Gen4.5-5 WM_STATE (8 DW, 32B-aligned) */
    SHADER_VS_BYTE_OFF   = 0x800u, /* Dedicated Vertex Shader at +2048 B inside hw_shader_page (PS at +0) */
    VERTEX_STRIDE_BYTES  = 40u,

    /* Intel PRM SURFACEFORMAT_* enums */
    INTEL_FMT_R32G32B32A32_FLOAT = 0x000u,
    INTEL_FMT_R32G32B32_FLOAT    = 0x040u,
    INTEL_FMT_R32G32_FLOAT       = 0x085u,
    INTEL_FMT_B8G8R8X8_UNORM     = 0x0E9u,
    INTEL_FMT_B8G8R8A8_UNORM = 0x0C0u,
    INTEL_FMT_B5G6R5_UNORM   = 0x100u,
    INTEL_FMT_B5G5R5A1_UNORM = 0x102u,
    INTEL_FMT_B4G4R4A4_UNORM = 0x104u,
};

static bool tri_op_valid(const BareGpuTriOp *op)
{
    if (!op || !op->state_cpu || !op->state_gpu || !op->shader_gpu)
        return false;
    if (!op->width || !op->height || op->width > 4096u || op->height > 4096u)
        return false;
    if (op->bpp != 2u && op->bpp != 4u)
        return false;
    if (op->color_pitch < op->width * op->bpp)
        return false;
    if (op->flags & BARE_GPU_3D_DEPTH_TEST) {
        if (!op->depth_gpu || op->depth_pitch < op->width * 2u || op->depth_func < 1u || op->depth_func > 8u)
            return false;
    }
    if (op->flags & BARE_GPU_3D_TEXTURE) {
        if (!op->tex_gpu || !op->tex_width || !op->tex_height ||
            op->tex_width > 2048u || op->tex_height > 2048u)
            return false;
        if ((op->tex_bpp != 2u && op->tex_bpp != 4u) || op->tex_pitch < op->tex_width * op->tex_bpp)
            return false;
        for (unsigned i = 0; i < 3u; ++i) {
            if (!(op->v[i].q & 65535u) || (!(op->tex_flags & WGPU_TEXTURE_FOG) && op->v[i].q > 65535u))
                return false;
        }
    }
    return true;
}

/* Software-only IEEE-754 binary32 encoder for (num / den) without x87/SSE instructions
 * (safe on IA-32 -mno-sse -mno-sse2 and x64 -mno-red-zone bare-metal firmware). */
static uint32_t u32_ratio_to_f32_bits(uint32_t num, uint32_t den)
{
    if (num == 0u || den == 0u) return 0u;
    uint64_t scaled = ((uint64_t)num << 24) / (uint64_t)den;
    if (scaled == 0ull) return 0u;
    int msb = 63 - __builtin_clzll(scaled);
    uint32_t mant = 0u;
    if (msb > 23) {
        const unsigned sh = (unsigned)(msb - 23);
        const uint64_t half = 1ull << (sh - 1u);
        uint64_t rounded = (scaled + half) >> sh;
        if (rounded >= (1ull << 24)) { rounded >>= 1; msb++; }
        mant = (uint32_t)(rounded & 0x7FFFFFull);
    } else {
        mant = (uint32_t)((scaled << (unsigned)(23 - msb)) & 0x7FFFFFu);
    }
    int exp = 127 + msb - 24;
    if (exp <= 0) return 0u;
    if (exp >= 255) return 0x7F800000u;
    return ((uint32_t)exp << 23) | mant;
}

/* 64-bit software-only IEEE-754 binary32 ratio encoder for (num / den) without x87/SSE. */
static uint32_t u64_ratio_to_f32_bits(uint64_t num, uint64_t den)
{
    if (num == 0ull || den == 0ull) return 0u;
    int exp = 127;
    while (num < den) {
        if (num <= (UINT64_MAX >> 1)) num <<= 1;
        else den >>= 1;
        exp--;
        if (exp <= 0) return 0u;
    }
    while ((num >> 1) >= den) {
        if (den <= (UINT64_MAX >> 1)) den <<= 1;
        else num >>= 1;
        exp++;
        if (exp >= 255) return 0x7F800000u;
    }
    /* Normalized quotient is in [1,2). Keep 24 fraction bits including
     * the rounding bit. Typical vertex inputs fit in one integer divide. */
    uint32_t sig;
    if (num <= (UINT64_MAX >> 24)) {
        sig = (uint32_t)((num << 24) / den);
    } else {
        sig = 0u;
        uint64_t rem = num;
        for (unsigned b = 0u; b < 25u; ++b) {
            sig <<= 1;
            if (rem >= den) { rem -= den; sig |= 1u; }
            if (rem <= (UINT64_MAX >> 1)) rem <<= 1;
            else den >>= 1;
        }
    }
    uint32_t mant = (sig + 1u) >> 1;
    if (mant >= (1u << 24)) { mant >>= 1; exp++; }
    if (exp >= 255) return 0x7F800000u;
    return ((uint32_t)exp << 23) | (mant & 0x7FFFFFu);
}

/* Software-only signed IEEE-754 binary32 homogeneous clip coordinate: ((2*subpx/(16*dim)) - 1.0) * (q_max / q_i) */
static uint32_t subpx_to_clip_f32_bits(uint32_t subpx, uint32_t dim, uint32_t q_max, uint32_t q_i)
{
    if (dim == 0u || q_i == 0u) return 0u;
    const uint64_t num2 = (uint64_t)subpx * 2ull;
    const uint64_t den  = (uint64_t)dim * 16ull;
    if (num2 == den) return 0u;
    const bool neg = (num2 < den);
    const uint64_t mag = neg ? (den - num2) : (num2 - den);
    const uint32_t bits = u64_ratio_to_f32_bits(mag * (uint64_t)q_max, den * (uint64_t)q_i);
    return neg ? (bits | 0x80000000u) : bits;
}

static uint32_t uv_to_f32_bits(uint32_t raw, bool is_signed_clamped)
{
    if (is_signed_clamped && (raw & 0x80000000u) != 0u) {
        const uint32_t mag = 0u - raw;
        return u32_ratio_to_f32_bits(mag, 65536u) | 0x80000000u;
    }
    return u32_ratio_to_f32_bits(raw, 65536u);
}

/* P178: Populate GPU-mapped 40-byte homogeneous perspective-correct VBO (3 vertices x 10 IEEE-754 floats):
 *   +0x00: R32G32B32A32_FLOAT (clip_x = ndc_x*w, clip_y = ndc_y*w, clip_z = ndc_z*w, clip_w = w = q_max/q_i)
 *   +0x10: R32G32B32A32_FLOAT (r, g, b, a in [0.0, 1.0])
 *   +0x20: R32G32_FLOAT       (u = u/65536, v = v/65536 [signed 16.16 on clamped per-axis])
 * Hardware perspective division (clip.xyz / clip_w = ndc.xyz) + 1/clip_w = q_i/q_max gives exact
 * perspective-correct UV & color interpolation across all 35 Intel/AMD/NVIDIA GPU architectures! */
static void populate_vbo(uint32_t *st, const BareGpuTriOp *op)
{
    const uint32_t mixed  = op->tex_flags & WGPU_TEXTURE_MIXED_AXES;
    const uint32_t mirror = op->tex_flags & WGPU_TEXTURE_MIRROR_AXES;
    const bool per_axis   = (mixed != 0u || mirror != 0u);
    const bool periodic_u = ((op->tex_flags & WGPU_TEXTURE_REPEAT) != 0u) ||
                            ((mixed & WGPU_TEXTURE_REPEAT_U) != 0u) ||
                            ((mirror & WGPU_TEXTURE_MIRROR_U) != 0u);
    const bool periodic_v = ((op->tex_flags & WGPU_TEXTURE_REPEAT) != 0u) ||
                            ((mixed & WGPU_TEXTURE_REPEAT_V) != 0u) ||
                            ((mirror & WGPU_TEXTURE_MIRROR_V) != 0u);
    const bool signed_u   = per_axis && !periodic_u;
    const bool signed_v   = per_axis && !periodic_v;
    const bool fog = (op->tex_flags & WGPU_TEXTURE_FOG) != 0;
    const unsigned stride = fog ? 11u : 10u;
    uint32_t q_max = 1u;
    const bool has_tex = (op->flags & BARE_GPU_3D_TEXTURE) != 0u;
    if (has_tex) {
        q_max = (op->v[0].q & 65535u);
        if ((op->v[1].q & 65535u) > q_max) q_max = (op->v[1].q & 65535u);
        if ((op->v[2].q & 65535u) > q_max) q_max = (op->v[2].q & 65535u);
        if (q_max == 0u) q_max = 1u;
    }
    uint32_t *vb = &st[STATE_VB_OFF / 4u];
    for (unsigned i = 0; i < 3u; ++i) {
        const uint32_t argb = op->v[i].argb;
        const uint32_t qi = (has_tex && (op->v[i].q & 65535u)) ? (op->v[i].q & 65535u) : q_max;
        vb[i * stride + 0u] = subpx_to_clip_f32_bits(op->v[i].x, op->width, q_max, qi);
        vb[i * stride + 1u] = subpx_to_clip_f32_bits(op->v[i].y, op->height, q_max, qi);
        vb[i * stride + 2u] = u64_ratio_to_f32_bits((uint64_t)op->v[i].z16 * (uint64_t)q_max, 65535ull * (uint64_t)qi);
        vb[i * stride + 3u] = u64_ratio_to_f32_bits((uint64_t)q_max, (uint64_t)qi);
        vb[i * stride + 4u] = u32_ratio_to_f32_bits((argb >> 16) & 0xFFu, 255u);
        vb[i * stride + 5u] = u32_ratio_to_f32_bits((argb >>  8) & 0xFFu, 255u);
        vb[i * stride + 6u] = u32_ratio_to_f32_bits( argb        & 0xFFu, 255u);
        vb[i * stride + 7u] = u32_ratio_to_f32_bits((argb >> 24) & 0xFFu, 255u);
        vb[i * stride + 8u] = uv_to_f32_bits(op->v[i].u, signed_u);
        vb[i * stride + 9u] = uv_to_f32_bits(op->v[i].v, signed_v);
        if (fog)
            vb[i * stride + 10u] = u32_ratio_to_f32_bits((op->v[i].q >> 16) & 255u, 255u);
    }
}

/* C197 uses a 32-byte vertex with either RGBA or UV in attribute 1.
 * The current texture shader interpolates affinely. Refuse varying q
 * rather than distorting perspective-correct guest geometry. */
bool gp107_vertices(uint32_t *dst, size_t words, const WgpuTriangleCommand *cmd,
                    const WgpuTriangleTexture *tex)
{
    if (!dst || words < 24 || !cmd || !cmd->width || !cmd->height ||
        cmd->width > WGPU_TRIANGLE_MAX_DIMENSION || cmd->height > WGPU_TRIANGLE_MAX_DIMENSION ||
        (cmd->pixel_bytes != 2 && cmd->pixel_bytes != 4))
        return false;
    const bool smooth = (cmd->flags & WGPU_TRIANGLE_GOURAUD) != 0;
    for (unsigned i=0; i<3; ++i) {
        const WgpuTriangleVertex *v = cmd->vertices+i;
        if (v->x > cmd->width*16 || v->y > cmd->height*16 || v->z > 65535)
            return false;
        if (tex) {
            const WgpuTextureVertex *t = tex->vertices+i;
            if (!t->q || t->q > 65535 || t->q != tex->vertices[0].q ||
                t->u > WGPU_TEXTURE_ONE || t->v > WGPU_TEXTURE_ONE)
                return false;
        }
    }
    const uint32_t colors[] = { cmd->color, cmd->color1, cmd->color2 };
    for (unsigned i=0; i<3; ++i, dst+=8) {
        const WgpuTriangleVertex *v = cmd->vertices+i;
        dst[0] = subpx_to_clip_f32_bits(v->x, cmd->width, 1, 1);
        dst[1] = subpx_to_clip_f32_bits(v->y, cmd->height, 1, 1);
        dst[2] = u64_ratio_to_f32_bits(v->z, 65535);
        dst[3] = 0x3f800000u;
        if (tex) {
            dst[4] = uv_to_f32_bits(tex->vertices[i].u, false);
            dst[5] = uv_to_f32_bits(tex->vertices[i].v, false);
            dst[6] = 0;
        } else {
            const uint32_t c = colors[smooth ? i : 0];
            const bool packed = !smooth && cmd->pixel_bytes == 2;
            dst[4] = packed ? u32_ratio_to_f32_bits((c>>11)&31,31) : u32_ratio_to_f32_bits((c>>16)&255,255);
            dst[5] = packed ? u32_ratio_to_f32_bits((c>>5)&63,63) : u32_ratio_to_f32_bits((c>>8)&255,255);
            dst[6] = packed ? u32_ratio_to_f32_bits(c&31,31) : u32_ratio_to_f32_bits(c&255,255);
        }
        dst[7] = 0x3f800000u;
    }
    return true;
}

static uint32_t intel_tex_format(uint32_t bpp, uint32_t tex_flags)
{
    if (bpp == 4u) return INTEL_FMT_B8G8R8A8_UNORM;
    if (tex_flags & WGPU_TEXTURE_ARGB1555) return INTEL_FMT_B5G5R5A1_UNORM;
    if (tex_flags & WGPU_TEXTURE_ARGB4444) return INTEL_FMT_B4G4R4A4_UNORM;
    return INTEL_FMT_B5G6R5_UNORM;
}

static uint32_t intel_mocs_internal(BareGpuArch arch)
{
    /* Official Mesa src/intel/isl/isl.c per-generation internal MOCS field values (bits [6:0]):
     *   - Gen 8 (BDW/CHV):          0x78 (WT/WB LLC+L3)
     *   - Gen 9..Gen 12.0 (SKL..TGL): index 2 (WB) << 1 = 0x04
     *   - Gen 12.5 (DG2 / Xe-HPG):  index 3 (L3CC=WB) << 1 = 0x06
     *   - Xe2 / Xe3 (ver >= 20):    index 1 (L3+L4=WB) << 1 = 0x02 */
    if (arch == BARE_GPU_INTEL_GEN8)   return 0x78u;
    if (arch <= BARE_GPU_INTEL_XE_LP)  return (2u << 1);
    if (arch == BARE_GPU_INTEL_XE_HPG) return (3u << 1);
    return (1u << 1);
}

static void write_intel_surface_state(BareGpuArch arch, uint32_t *ss, uint64_t addr,
                                      uint32_t fmt, uint32_t w, uint32_t h, uint32_t pitch, bool is_rt)
{
    for (unsigned i = 0; i < 16u; ++i) ss[i] = 0u;
    if (arch <= BARE_GPU_INTEL_GEN6) {
        /* Gen 4.5..6: 6-dword RENDER_SURFACE_STATE (gen5.xml / gen6.xml) */
        ss[0] = (1u << 29) | ((fmt & 0x1FFu) << 18); /* SURFTYPE_2D | format */
        ss[1] = (uint32_t)addr;                      /* 32-bit GGTT Surface Base Address */
        ss[2] = (((h - 1u) & 0x1FFFu) << 19) | (((w - 1u) & 0x1FFFu) << 6);
        ss[3] = ((pitch - 1u) & 0x1FFFFu) << 1;
    } else if (arch <= BARE_GPU_INTEL_GEN7_5) {
        /* Gen 7..7.5: 8-dword RENDER_SURFACE_STATE (gen7.xml / gen75.xml);
         * Shader Channel Select in DW7[27:16] was added in Gen 7.5 Haswell (MBZ on Gen 7 Ivy Bridge!). */
        ss[0] = (1u << 29) | ((fmt & 0x1FFu) << 18) | (is_rt ? (1u << 8) : 0u);
        ss[1] = (uint32_t)addr;                      /* 32-bit GGTT Surface Base Address */
        ss[2] = (((h - 1u) & 0x3FFFu) << 16) | ((w - 1u) & 0x3FFFu);
        ss[3] = (pitch - 1u) & 0x3FFFFu;
        if (arch == BARE_GPU_INTEL_GEN7_5)
            ss[7] = (4u << 25) | (5u << 22) | (6u << 19) | (7u << 16);
    } else {
        /* Gen 8..Xe3: 16-dword RENDER_SURFACE_STATE (Mesa gen80..gen20.xml & isl.c):
         *   DW0: SURFTYPE_2D [31:29], Format [26:18], VALIGN_4 [16], HALIGN_4 [14], RenderCacheRW [8] (RT only!)
         *   DW1: MemoryObjectControlState in [30:24] per isl.c! */
        ss[0] = (1u << 29) | ((fmt & 0x1FFu) << 18) | (1u << 16) | (1u << 14) | (is_rt ? (1u << 8) : 0u);
        ss[1] = (intel_mocs_internal(arch) & 0x7Fu) << 24;
        ss[2] = (((h - 1u) & 0x3FFFu) << 16) | ((w - 1u) & 0x3FFFu);
        ss[3] = (pitch - 1u) & 0x3FFFFu;
        ss[7] = (4u << 25) | (5u << 22) | (6u << 19) | (7u << 16);
        ss[8] = (uint32_t)addr;
        ss[9] = (uint32_t)(addr >> 32);
    }
}

/* Intel 3D state-object encoder covering ALL 13 Intel architectures (Gen 4.5 .. Xe3). */
static size_t encode_intel_3d(const BareGpuProfile *prof, const BareGpuTriOp *op,
                              const BareGpuVertex3D *more, unsigned count,
                              uint32_t *out, size_t max_dwords)
{
    if (max_dwords < 232u) return 0;
    const BareGpuArch arch = prof->arch;
    const bool fog = (op->tex_flags & WGPU_TEXTURE_FOG) != 0;
    if (fog && (arch != BARE_GPU_INTEL_GEN9 || count > BARE_GEN9_FOG_LIMIT)) return 0;
    const unsigned vertex_stride = fog ? 44u : 40u;
    const bool addr64 = (arch >= BARE_GPU_INTEL_GEN8);
    if (!addr64 && ((op->color_gpu >> 32) || (op->depth_gpu >> 32) || (op->tex_gpu >> 32) ||
                    (op->state_gpu >> 32) || (op->shader_gpu >> 32) || (op->fence_gpu >> 32)))
        return 0;

    uint32_t *st = op->state_cpu;
    for (unsigned i = 0; i < 256u; ++i) st[i] = 0u;

    /* 1. Build generation-accurate Binding Table, RENDER_SURFACE_STATEs, SAMPLER_STATE, BLEND_STATE, VBO */
    const uint32_t rt_fmt = (op->bpp == 4u) ? INTEL_FMT_B8G8R8X8_UNORM : INTEL_FMT_B5G6R5_UNORM;
    write_intel_surface_state(arch, &st[STATE_SS_RT_OFF / 4u], op->color_gpu, rt_fmt,
                              op->width, op->height, op->color_pitch, true);
    st[STATE_BT_OR_RSRC_OFF / 4u + 0u] = STATE_SS_RT_OFF;
    if (op->flags & BARE_GPU_3D_TEXTURE) {
        write_intel_surface_state(arch, &st[STATE_SS_TEX_OFF / 4u], op->tex_gpu,
                                  intel_tex_format(op->tex_bpp, op->tex_flags),
                                  op->tex_width, op->tex_height, op->tex_pitch, false);
        st[STATE_BT_OR_RSRC_OFF / 4u + 1u] = STATE_SS_TEX_OFF;
    }

    /* Intel SAMPLER_STATE (4 DW per WyseDOS v9x_intel_gen8_sampler / Mesa gen5..gen20.xml):
     *   Gen 4.5..6 DW0: MagMode [29:27], MinMode [26:24] (0=NEAREST, 1=LINEAR)
     *   Gen 7..Xe3 DW0: MipMode [21:20]=0, MagMode [19:17], MinMode [16:14] (0=NEAREST, 1=LINEAR)
     *   DW1: Min/Max LOD = 0
     *   DW2: Indirect State Pointer (Border Color) = 0
     *   DW3: TCX [8:6], TCY [5:3], TCZ [2:0] (0=WRAP, 1=MIRROR, 2=CLAMP);
     *        Gen 7..Xe3 LINEAR also sets U/V/R Mag & Min Filter Rounding Enable [18:13] = 0x3F! */
    uint32_t *smp = &st[STATE_SAMPLER_OFF / 4u];
    const uint32_t filt = (op->tex_flags & WGPU_TEXTURE_FILTER_LINEAR) ? 1u : 0u;
    const uint32_t wrap_all = (op->tex_flags & WGPU_TEXTURE_REPEAT) ? 0u : 2u;
    const uint32_t s_wrap = (op->tex_flags & WGPU_TEXTURE_MIRROR_U) ? 1u :
                            (op->tex_flags & WGPU_TEXTURE_REPEAT_U) ? 0u : wrap_all;
    const uint32_t t_wrap = (op->tex_flags & WGPU_TEXTURE_MIRROR_V) ? 1u :
                            (op->tex_flags & WGPU_TEXTURE_REPEAT_V) ? 0u : wrap_all;
    smp[0] = (arch >= BARE_GPU_INTEL_GEN7)
        ? ((filt << 17) | (filt << 14))
        : ((filt << 27) | (filt << 24));
    smp[1] = 0u;
    smp[2] = 0u;
    smp[3] = (s_wrap << 6) | (t_wrap << 3) | wrap_all |
             ((arch >= BARE_GPU_INTEL_GEN7 && filt != 0u) ? (0x3Fu << 13) : 0u);

    /* Intel BLEND_STATE + COLOR_CALC_STATE (verified against WyseDOS v9x_intel_gen8_blend / Mesa gen80..gen20.xml):
     *   BLEND_STATE DW0 (header): AlphaTestEnable [27], AlphaTestFunction [26:24] (0=ALWAYS, 1=NEVER, 2=LESS..7=GEQUAL)
     *   BLEND_STATE_ENTRY DW0 (bld[1]): ColorBufferBlendEnable [31],
     *     SrcBlendFactor [30:26], DstBlendFactor [25:21], ColorBlendFunc=ADD(0) [20:18],
     *     SrcAlphaFactor [17:13], DstAlphaFactor [12:8], AlphaBlendFunc=ADD(0) [7:5]
     *     Real Intel 3D_Color_Buffer_Blend_Factor enums:
     *       ONE=0x01, SRC_ALPHA=0x03, DST_COLOR=0x05, ZERO=0x11, INV_SRC_ALPHA=0x13
     *     - MULTIPLY: SRC=DST_COLOR(0x05), DST=ZERO(0x11)
     *     - ADDITIVE: SRC=SRC_ALPHA(0x03), DST=ONE(0x01)
     *     - ALPHA:    SRC=SRC_ALPHA(0x03), DST=INV_SRC_ALPHA(0x13)
     *   BLEND_STATE_ENTRY DW1 (bld[2]): Pre-Blend Color Clamp Enable [1] = 1
     *   COLOR_CALC_STATE (+0x180): DW0=0 (ALPHATEST_UNORM8), DW1=alpha_ref (0..255 UNORM8) */
    uint32_t *bld = &st[STATE_BLEND_OFF / 4u];
    uint32_t *cc  = &st[STATE_CC_OFF / 4u];
    const bool alpha_test = (op->wgpu_flags & WGPU_TRIANGLE_ALPHA_TEST) != 0u;
    const uint32_t alpha_cmp = (op->wgpu_flags & WGPU_TRIANGLE_ALPHA_COMPARE_MASK) >> WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT;
    const uint32_t alpha_ref = (op->wgpu_flags & WGPU_TRIANGLE_ALPHA_REF_MASK) >> WGPU_TRIANGLE_ALPHA_REF_SHIFT;
    const bool additive = (op->wgpu_flags & WGPU_TRIANGLE_BLEND_ADDITIVE) != 0u;
    const bool multiply = (op->wgpu_flags & WGPU_TRIANGLE_BLEND_MULTIPLY) != 0u;
    const uint32_t src_fac = multiply ? 0x05u : 0x03u;
    const uint32_t dst_fac = multiply ? 0x11u : (additive ? 0x01u : 0x13u);
    if (arch <= BARE_GPU_INTEL_GEN5) {
        /* Gen 4.5..5 COLOR_CALC_STATE (8 DW at STATE_BLEND_OFF per official Mesa gen45.xml / gen5.xml):
         *   DW2: DepthTestEnable[15], DepthTestFunction[14:12], DepthBufferWriteEnable[11]
         *   DW3: AlphaTestFormat=UNORM8(0)[15], ColorBufferBlendEnable[12], AlphaTestEnable[11], AlphaTestFunc[10:8]
         *   DW5: AlphaBlendFunc=ADD(0)[14:12], SrcAlpha[11:7], DstAlpha[6:2]
         *   DW6: ColorBlendFunc=ADD(0)[31:29], SrcColor[28:24], DstColor[23:19], PreBlendColorClamp[1]
         *   DW7: AlphaReferenceValueAsUNORM8[31:0] */
        bld[0] = 0u;
        bld[1] = 0u;
        bld[2] = (op->flags & BARE_GPU_3D_DEPTH_TEST)
            ? ((1u << 15) | (((uint32_t)op->depth_func & 7u) << 12) | ((op->flags & BARE_GPU_3D_DEPTH_WRITE) ? (1u << 11) : 0u))
            : 0u;
        bld[3] = ((op->flags & BARE_GPU_3D_ALPHA_BLEND) ? (1u << 12) : 0u) |
                 (alpha_test ? ((1u << 11) | ((alpha_cmp & 7u) << 8)) : 0u);
        bld[4] = 0u;
        bld[5] = (op->flags & BARE_GPU_3D_ALPHA_BLEND)
            ? ((src_fac << 7) | (dst_fac << 2))
            : ((0x01u << 7) | (0x11u << 2));
        bld[6] = (1u << 1) | ((op->flags & BARE_GPU_3D_ALPHA_BLEND)
            ? ((src_fac << 24) | (dst_fac << 19))
            : ((0x01u << 24) | (0x11u << 19)));
        bld[7] = alpha_test ? (alpha_ref & 0xFFu) : 0u;
    } else if (arch <= BARE_GPU_INTEL_GEN7_5) {
        /* Gen 6..7.5 BLEND_STATE_ENTRY (Mesa gen60.xml, 2 DW, NO 1-DW header!):
         *   DW0 (bld[0]): ColorBufferBlendEnable[31], SrcAlpha[24:20], DstAlpha[19:15], SrcColor[9:5], DstColor[4:0]
         *   DW1 (bld[1]): AlphaTestEnable[16], AlphaTestFunc[15:13], PreBlendColorClamp[1] */
        bld[0] = (op->flags & BARE_GPU_3D_ALPHA_BLEND)
            ? ((1u << 31) | (src_fac << 20) | (dst_fac << 15) | (src_fac << 5) | (dst_fac << 0))
            : ((0x01u << 5) | 0x11u);
        bld[1] = (1u << 1) | (alpha_test ? ((1u << 16) | ((alpha_cmp & 7u) << 13)) : 0u);
        bld[2] = 0u;
    } else {
        bld[0] = alpha_test ? ((1u << 27) | ((alpha_cmp & 7u) << 24)) : 0u;
        bld[1] = (op->flags & BARE_GPU_3D_ALPHA_BLEND)
            ? ((1u << 31) | (src_fac << 26) | (dst_fac << 21) | (src_fac << 13) | (dst_fac << 8))
            : ((0x01u << 26) | (0x11u << 21));
        bld[2] = (1u << 1);
    }
    cc[0]  = 0u;
    cc[1]  = alpha_test ? (alpha_ref & 0xFFu) : 0u;

    /* Intel Gen 6..7.5 DEPTH_STENCIL_STATE (3 DW at +0x1C0 per Mesa gen60.xml):
     *   DW2: DepthTestEnable[31], DepthTestFunction[29:27], DepthBufferWriteEnable[26] */
    if (arch >= BARE_GPU_INTEL_GEN6 && arch <= BARE_GPU_INTEL_GEN7_5) {
        uint32_t *ds = &st[STATE_DS_OFF / 4u];
        ds[0] = 0u;
        ds[1] = 0u;
        ds[2] = (op->flags & BARE_GPU_3D_DEPTH_TEST)
            ? ((1u << 31) | (((uint32_t)op->depth_func & 7u) << 27) | ((op->flags & BARE_GPU_3D_DEPTH_WRITE) ? (1u << 26) : 0u))
            : 0u;
    }

    /* Populate SF_CLIP_VIEWPORT (16 DW = 64 B at +0x140 per Mesa gen80.xml):
     *   DW0..5:   m00, m11, m22, m30, m31, m32
     *   DW8..11:  X/Y Min/Max Clip Guardband = [-1.0f, +1.0f]
     *   DW12..15: X/Y Min/Max ViewPort = [0.0f, width-1] x [0.0f, height-1] (0.0f max would clip all pixels!) */
    uint32_t *vp = &st[STATE_VIEWPORT_OFF / 4u];
    vp[0]  = u32_ratio_to_f32_bits(op->width, 2u);  /* m00 = width/2 */
    vp[1]  = u32_ratio_to_f32_bits(op->height, 2u); /* m11 = height/2 */
    vp[2]  = 0x3F800000u;                           /* m22 = 1.0f */
    vp[3]  = u32_ratio_to_f32_bits(op->width, 2u);  /* m30 = width/2 */
    vp[4]  = u32_ratio_to_f32_bits(op->height, 2u); /* m31 = height/2 */
    vp[5]  = 0u;                                    /* m32 = 0.0f */
    vp[8]  = 0xBF800000u;                           /* X Min Clip Guardband = -1.0f */
    vp[9]  = 0x3F800000u;                           /* X Max Clip Guardband = +1.0f */
    vp[10] = 0xBF800000u;                           /* Y Min Clip Guardband = -1.0f */
    vp[11] = 0x3F800000u;                           /* Y Max Clip Guardband = +1.0f */
    vp[12] = 0u;                                    /* X Min ViewPort = 0.0f */
    vp[13] = u32_ratio_to_f32_bits(op->width - 1u, 1u);  /* X Max ViewPort = width - 1 (float32!) */
    vp[14] = 0u;                                    /* Y Min ViewPort = 0.0f */
    vp[15] = u32_ratio_to_f32_bits(op->height - 1u, 1u); /* Y Max ViewPort = height - 1 (float32!) */

    populate_vbo(st, op);
    for (unsigned i = 1; i < count; ++i) {
        BareGpuTriOp next = *op;
        for (unsigned j = 0; j < 3; ++j)
            next.v[j] = more[(i - 1u) * 3u + j];
        if (!tri_op_valid(&next)) return 0;
        /* Each triangle keeps its own reciprocal-W normalization. */
        populate_vbo(st + i * (3u * vertex_stride / 4u), &next);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);

    size_t n = 0;

    /* PIPELINE_SELECT (1 DW: 0x6904 | 3D | MASK) */
    out[n++] = (3u << 29) | (1u << 27) | (1u << 24) | (4u << 16) | (3u << 8) | 0u;

    /* STATE_BASE_ADDRESS: exact per-generation length (8 DW Gen4.5-5, 10 DW Gen6-7.5, 16 DW Gen8-11, 22 DW Xe) */
    if (arch <= BARE_GPU_INTEL_GEN5) {
        /* Populate Gen 4.5-5 General State objects (VS_STATE, CLIP_STATE, SF_STATE, WM_STATE per Mesa gen45.xml/gen5.xml) */
        uint32_t *vs_st   = &st[STATE_GEN45_VS_OFF / 4u];
        uint32_t *clip_st = &st[STATE_GEN45_CLIP_OFF / 4u];
        uint32_t *sf_st   = &st[STATE_GEN45_SF_OFF / 4u];
        uint32_t *wm_st   = &st[STATE_GEN45_WM_OFF / 4u];
        vs_st[0] = SHADER_VS_BYTE_OFF | (1u << 1);    /* DW0: KernelStartPointer[31:6] (+0x800) | GRFRegisterCount[3:1]=1 */
        vs_st[1] = 0u;                                /* DW1: BindingTableEntryCount=0 */
        vs_st[3] = (2u << 11) | (0u << 4) | 1u;       /* DW3: URBReadLen[16:11]=2 | ReadOff[9:4]=0 | DispatchGRFStart[3:0]=1 */
        vs_st[4] = (31u << 25) | (1u << 19) | (8u << 11); /* DW4: MaxThreads=31 | URBAllocSize=1 | NumURBEntries=8 */
        vs_st[6] = 1u;                                /* DW6: Enable[0]=1 */
        clip_st[5] = (1u << 30) | (1u << 28) | (1u << 27); /* DW5: APIMode=D3D[30] | VPXYClip[28] | VPZClip[27] | ClipMode=NORMAL(0) */
        sf_st[3] = (2u << 11) | (1u << 4) | 1u;       /* DW3: URBReadLen[16:11]=2 | ReadOff[9:4]=1 | DispatchGRFStart[3:0]=1 */
        sf_st[5] = STATE_VIEWPORT_OFF | (1u << 1) | 1u; /* DW5: SetupVPStateOffset[31:5] | ViewportTransformEnable[1] | FrontWinding=CCW[0] */
        sf_st[6] = 0u;
        wm_st[0] = 0u;                                /* DW0: KernelStartPointer0 (+0x000) */
        wm_st[1] = (2u << 18);                        /* DW1: BindingTableEntryCount[25:18]=2 */
        wm_st[3] = (2u << 11) | 6u;                   /* DW3: SetupURBReadLen[16:11]=2 | DispatchGRFStartReg0[3:0]=g6 */
        wm_st[4] = STATE_SAMPLER_OFF | (((op->flags & BARE_GPU_3D_TEXTURE) ? 1u : 0u) << 2); /* DW4: SamplerPtr[31:5] | SamplerCount[4:2] */
        wm_st[5] = (39u << 25) | (1u << 19) | (1u << 1); /* DW5: MaxThreads=39 | ThreadDispatchEn[19] | 16-Px Dispatch[1] */
        wm_st[6] = 0u;                                /* DW6: GlobalDepthOffsetConstant=0.0f */

        out[n++] = (3u << 29) | (0u << 27) | (1u << 24) | (1u << 16) | (8u - 2u);
        out[n++] = (uint32_t)(op->state_gpu | 1ull);    /* DW1: GeneralStateBase (VS/CLIP/SF/WM/CC/VP) */
        out[n++] = (uint32_t)(op->state_gpu | 1ull);    /* DW2: Surface */
        out[n++] = (uint32_t)(op->state_gpu | 1ull);    /* DW3: Media/Dynamic */
        out[n++] = (uint32_t)(op->shader_gpu | 1ull);   /* DW4: Instruction */
        out[n++] = 0xFFFFF001u; out[n++] = 0x1001u; out[n++] = 0x1001u;
    } else if (arch <= BARE_GPU_INTEL_GEN7_5) {
        out[n++] = (3u << 29) | (0u << 27) | (1u << 24) | (1u << 16) | (10u - 2u);
        out[n++] = 1u;                                  /* DW1: General */
        out[n++] = (uint32_t)(op->state_gpu | 1ull);    /* DW2: Surface */
        out[n++] = (uint32_t)(op->state_gpu | 1ull);    /* DW3: Dynamic */
        out[n++] = 0u;                                  /* DW4: Indirect */
        out[n++] = (uint32_t)(op->shader_gpu | 1ull);   /* DW5: Instruction */
        out[n++] = 0xFFFFF001u; out[n++] = 0x1001u; out[n++] = 0xFFFFF001u; out[n++] = 0x1001u;
    } else {
        /* Gen 8 (16 DW, gen80.xml), Gen 9..11 (19 DW, gen90.xml), Xe-LP..Xe3 (22 DW, gen120/gen125.xml):
         * All MOCS fields are nonzero="true" per genxml; L1CC=WB (2<<23) on Gen 12.5+ (WBP/UC are dont_use). */
        const uint32_t sba_dw = (arch == BARE_GPU_INTEL_GEN8) ? 16u :
                                (arch <= BARE_GPU_INTEL_GEN11) ? 19u : 22u;
        const uint32_t mocs = intel_mocs_internal(arch) & 0x7Fu;
        const uint32_t mocs_sh4 = (mocs << 4);
        const uint32_t dw3_stateless = (mocs << 16) | ((arch >= BARE_GPU_INTEL_XE_HPG) ? (2u << 23) : 0u) | 1u;
        out[n++] = (3u << 29) | (0u << 27) | (1u << 24) | (1u << 16) | (sba_dw - 2u);
        out[n++] = mocs_sh4 | 1u;                                  /* DW1: GeneralStateBase + MOCS[10:4] */
        out[n++] = 0u;                                             /* DW2: GeneralStateBase Hi */
        out[n++] = dw3_stateless;                                  /* DW3: StatelessDataPortMOCS[22:16] | L1CC */
        out[n++] = (uint32_t)(op->state_gpu | mocs_sh4 | 1ull);    /* DW4: SurfaceStateBase + MOCS[10:4] */
        out[n++] = (uint32_t)(op->state_gpu >> 32);                /* DW5 */
        out[n++] = (uint32_t)(op->state_gpu | mocs_sh4 | 1ull);    /* DW6: DynamicStateBase + MOCS[10:4] */
        out[n++] = (uint32_t)(op->state_gpu >> 32);                /* DW7 */
        out[n++] = mocs_sh4;                                       /* DW8: IndirectObjectBase + MOCS[10:4] */
        out[n++] = 0u;                                             /* DW9 */
        out[n++] = (uint32_t)(op->shader_gpu | mocs_sh4 | 1ull);   /* DW10: InstructionBase + MOCS[10:4] */
        out[n++] = (uint32_t)(op->shader_gpu >> 32);               /* DW11 */
        out[n++] = 0xFFFFF001u; out[n++] = 0x1001u; out[n++] = 0xFFFFF001u; out[n++] = 0x1001u; /* DW12..15 */
        if (sba_dw >= 19u) {
            out[n++] = mocs_sh4; out[n++] = 0u; out[n++] = 0u;     /* DW16..18: Bindless Surface MOCS + Base/Size */
        }
        if (sba_dw >= 22u) {
            out[n++] = mocs_sh4; out[n++] = 0u; out[n++] = 0u;     /* DW19..21: Bindless Sampler MOCS + Base/Size */
        }
    }

    /* Binding Table, Sampler, Blend, Depth, PS commands per generation */
    if (arch <= BARE_GPU_INTEL_GEN5) {
        /* Gen 4.5-5: 3DSTATE_BINDING_TABLE_POINTERS (0x7801, 6 DW: VS/GS/CLIP/SF/WM) */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x01u << 16) | (6u - 2u);
        out[n++] = 0u; out[n++] = 0u; out[n++] = 0u; out[n++] = 0u; out[n++] = STATE_BT_OR_RSRC_OFF;
        /* 3DSTATE_PIPELINED_POINTERS (0x7800, 7 DW per gen45/gen5.xml: VS/GS/CLIP/SF/WM/CC) */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x00u << 16) | (7u - 2u);
        out[n++] = STATE_GEN45_VS_OFF;          /* DW1: VS_STATE */
        out[n++] = 0u;                          /* DW2: GS_STATE (disabled) */
        out[n++] = STATE_GEN45_CLIP_OFF | 1u;   /* DW3: CLIP_STATE | Enable=1 */
        out[n++] = STATE_GEN45_SF_OFF;          /* DW4: SF_STATE */
        out[n++] = STATE_GEN45_WM_OFF;          /* DW5: WM_STATE (-> SamplerState + PS) */
        out[n++] = STATE_BLEND_OFF;             /* DW6: COLOR_CALC_STATE */
        /* 3DSTATE_DEPTH_BUFFER (0x7905, 6 DW on Gen4.5-5) */
        out[n++] = (3u << 29) | (3u << 27) | (1u << 24) | (0x05u << 16) | (6u - 2u);
        if (op->flags & BARE_GPU_3D_DEPTH_TEST) {
            out[n++] = ((op->depth_pitch - 1u) & 0x1FFFFu) | (5u << 18) |
                       ((op->flags & BARE_GPU_3D_DEPTH_WRITE) ? (1u << 28) : 0u) | (1u << 29);
            out[n++] = (uint32_t)op->depth_gpu;
            out[n++] = (((op->height - 1u) & 0x1FFFu) << 19) | (((op->width - 1u) & 0x1FFFu) << 6);
            out[n++] = 0u; out[n++] = 0u;
        } else {
            out[n++] = (7u << 29); for (unsigned z = 0; z < 4u; ++z) out[n++] = 0u;
        }
    } else if (arch == BARE_GPU_INTEL_GEN6) {
        /* Gen 6: 3DSTATE_BINDING_TABLE_POINTERS (0x7801, 4 DW: VS/GS/PS) */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x01u << 16) | (4u - 2u);
        out[n++] = 0u; out[n++] = 0u; out[n++] = STATE_BT_OR_RSRC_OFF;
        /* Gen 6: 3DSTATE_SAMPLER_STATE_POINTERS (0x7802, 4 DW: VS/GS/PS) */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x02u << 16) | (4u - 2u);
        out[n++] = 0u; out[n++] = 0u; out[n++] = STATE_SAMPLER_OFF;
        /* Gen 6: 3DSTATE_CC_STATE_POINTERS (0x780E, 4 DW: DW1=BLEND_STATE, DW2=DEPTH_STENCIL, DW3=COLOR_CALC_STATE) */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x0Eu << 16) | (4u - 2u);
        out[n++] = STATE_BLEND_OFF | 1u; out[n++] = STATE_DS_OFF | 1u; out[n++] = STATE_CC_OFF | 1u;
        /* Gen 6: 3DSTATE_DEPTH_BUFFER (0x7905, 7 DW per gen6.xml) */
        out[n++] = (3u << 29) | (3u << 27) | (1u << 24) | (0x05u << 16) | (7u - 2u);
        if (op->flags & BARE_GPU_3D_DEPTH_TEST) {
            out[n++] = ((op->depth_pitch - 1u) & 0x1FFFFu) | (5u << 18) |
                       ((op->flags & BARE_GPU_3D_DEPTH_WRITE) ? (1u << 28) : 0u) | (1u << 29);
            out[n++] = (uint32_t)op->depth_gpu;
            out[n++] = (((op->height - 1u) & 0x1FFFu) << 19) | (((op->width - 1u) & 0x1FFFu) << 6);
            out[n++] = 0u; out[n++] = 0u; out[n++] = 0u;
        } else {
            out[n++] = (7u << 29); for (unsigned z = 0; z < 5u; ++z) out[n++] = 0u;
        }
        /* Gen 6: 3DSTATE_VS (0x7810, 6 DW per gen6.xml): KSP=+0x800, GRFStart=1, URBReadLen=2, Enable=1 */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x10u << 16) | (6u - 2u);
        out[n++] = SHADER_VS_BYTE_OFF;
        out[n++] = 0u; out[n++] = 0u;
        out[n++] = (1u << 20) | (2u << 11);
        out[n++] = (23u << 25) | 1u;
        /* Gen 6: 3DSTATE_CLIP (0x7812, 4 DW per gen6.xml): ClipEnable | APIMode=D3D | VPXYClip */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x12u << 16) | (4u - 2u);
        out[n++] = 0u;
        out[n++] = (1u << 31) | (1u << 30) | (1u << 28);
        out[n++] = 0u;
        /* P153: Gen 6 3DSTATE_VIEWPORT_STATE_POINTERS (0x780D, 4 DW per gen6.xml): CLIP VP @ +0x160, SF VP @ +0x140 */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x0Du << 16) | (1u << 11) | (1u << 10) | (4u - 2u);
        out[n++] = STATE_VIEWPORT_OFF + 0x20u; /* DW1: CLIP_VIEWPORT (4 DW guardband [-1,+1] @ +0x160) */
        out[n++] = STATE_VIEWPORT_OFF;         /* DW2: SF_VIEWPORT (8 DW m00..m32 @ +0x140) */
        out[n++] = 0u;                         /* DW3: CC_VIEWPORT */
        /* P153: Gen 6 3DSTATE_SF (0x7813, 20 DW per gen6.xml): NumAttrs=2, URBReadLen=2, ReadOff=1, VPTransform, Cull=NONE */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x13u << 16) | (20u - 2u);
        out[n++] = (2u << 22) | (2u << 11) | (1u << 4); /* DW1: NumSFOutputAttrs=2 | ReadLen=2 | ReadOff=1 */
        out[n++] = (1u << 1) | 1u;                      /* DW2: ViewportTransformEnable=1 | FrontWinding=CCW */
        out[n++] = (1u << 29);                          /* DW3: CullMode=NONE(1) */
        for (unsigned z = 4u; z < 20u; ++z) out[n++] = 0u;
        /* Gen 6: 3DSTATE_WM (0x7814, 9 DW per gen6.xml): KSP0=0, GRFStart0=g6, ThreadDispatchEnable | 16-Px Dispatch */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x14u << 16) | (9u - 2u);
        out[n++] = 0u; /* DW1: KernelStartPointer0 (+0x000) */
        out[n++] = (((op->flags & BARE_GPU_3D_TEXTURE) ? 1u : 0u) << 27) | (2u << 18); /* DW2: Sampler/BT count */
        out[n++] = 0u; /* DW3: ScratchSpace */
        out[n++] = (6u << 16); /* DW4: DispatchGRFStartReg0 = g6 */
        out[n++] = (39u << 25) | (1u << 19) | (1u << 1); /* DW5: MaxThreads=40 | ThreadDispatchEnable | 16-Px Dispatch */
        out[n++] = (2u << 20) | (1u << 11); /* DW6: NumSFOutputAttr=2 | PerspectivePixelBarycentrics */
        out[n++] = 0u; /* DW7: KSP1 */
        out[n++] = 0u; /* DW8: KSP2 */
    } else {
        /* Gen 7 .. Xe3: Full 3D pipeline state per Intel PRM / Mesa gen75..gen20.xml:
         * 1. URB partitioning (3DSTATE_URB_VS/HS/DS/GS, 0x7830..0x7833, 2 DW each) */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x30u << 16) | (2u - 2u);
        out[n++] = (0u << 25) | (0u << 16) | 64u; /* VS URB: 64 entries, 64B each, start 0 */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x31u << 16) | (2u - 2u); out[n++] = 0u;
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x32u << 16) | (2u - 2u); out[n++] = 0u;
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x33u << 16) | (2u - 2u); out[n++] = 0u;

        /* 2. Gen 8..Xe3: 3DSTATE_VF_TOPOLOGY (0x784B, 2 DW), 3DSTATE_VF_SGVS (0x784A, 2 DW = 0),
         *    and 3DSTATE_VF_INSTANCING (0x7849, 3 DW x 4 elements = InstancingEnable=0) per Mesa gen8..gen125.xml */
        if (arch >= BARE_GPU_INTEL_GEN8) {
            out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x4Bu << 16) | (2u - 2u);
            out[n++] = 0x04u;
            out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x4Au << 16) | (2u - 2u);
            out[n++] = 0u; /* P162: 3DSTATE_VF_SGVS: VertexIDEnable=0 | InstanceIDEnable=0 */
            for (uint32_t ve = 0u; ve < 4u; ++ve) {
                out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x49u << 16) | (3u - 2u);
                out[n++] = ve; /* P162: VertexElementIndex=ve, InstancingEnable[8]=0 */
                out[n++] = 0u; /* InstanceDataStepRate=0 */
            }
        }

        /* 3. Enabled VS (3DSTATE_VS -> dedicated EU VS at +0x800) + disabled HS/TE/DS/GS/SOL (exact per-gen lengths) */
        const uint32_t vs_dw  = (arch >= BARE_GPU_INTEL_GEN8) ? 9u  : 6u;
        const uint32_t hs_dw  = (arch >= BARE_GPU_INTEL_GEN8) ? 9u  : 7u;
        const uint32_t ds_dw  = (arch >= BARE_GPU_INTEL_GEN8) ? 9u  : 6u;
        const uint32_t gs_dw  = (arch >= BARE_GPU_INTEL_GEN8) ? 10u : 7u;
        const uint32_t sol_dw = (arch >= BARE_GPU_INTEL_GEN8) ? 5u  : 3u;
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x10u << 16) | (vs_dw - 2u);
        if (arch <= BARE_GPU_INTEL_GEN7_5) {
            /* Gen 7-7.5 3DSTATE_VS (6 DW per gen75.xml): KSP=+0x800, GRFStart=1, URBReadLen=2, MaxThreads=31, Enable=1 */
            out[n++] = SHADER_VS_BYTE_OFF;           /* DW1: KernelStartPointer */
            out[n++] = 0u;                           /* DW2: FloatingPointMode/Sampler/BT */
            out[n++] = 0u;                           /* DW3: ScratchSpace */
            out[n++] = (1u << 20) | (2u << 11);      /* DW4: DispatchGRFStartReg=1 | VertexURBEntryReadLength=2 */
            out[n++] = (31u << 25) | (1u << 0);      /* DW5: MaximumNumberOfThreads=31 | Enable=1 */
        } else {
            /* Gen 8..Xe3 3DSTATE_VS (9 DW per Mesa gen8.xml/gen9.xml/gen125.xml):
             *   DW7: MaxThreads[31:23] | SIMD8DispatchEnable[2] (bit 1 is VertexCacheDisable!) | Enable[0]
             *   DW8: VertexURBEntryOutputLength[20:16]=2 (bits [7:0] are UserClipDistanceCullTest!) */
            out[n++] = SHADER_VS_BYTE_OFF;           /* DW1: KernelStartPointer Lo */
            out[n++] = 0u;                           /* DW2: KernelStartPointer Hi */
            out[n++] = 0u;                           /* DW3: SingleVertexDispatch/Sampler/BT */
            out[n++] = 0u;                           /* DW4: ScratchSpace Lo */
            out[n++] = 0u;                           /* DW5: ScratchSpace Hi */
            out[n++] = (1u << 20) | (2u << 11);      /* DW6: DispatchGRFStartReg=1 | VertexURBEntryReadLength=2 */
            out[n++] = (31u << 23) | (1u << 2) | 1u; /* DW7: MaxThreads=31 | SIMD8DispatchEnable[2] | Enable[0] */
            out[n++] = (2u << 16);                   /* DW8: VertexURBEntryOutputLength[20:16]=2 (pos+color+uv) */
        }
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x1Bu << 16) | (hs_dw - 2u);
        for (unsigned z = 1u; z < hs_dw; ++z) out[n++] = 0u;
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x1Cu << 16) | (4u - 2u);
        out[n++] = 0u; out[n++] = 0u; out[n++] = 0u;
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x1Du << 16) | (ds_dw - 2u);
        for (unsigned z = 1u; z < ds_dw; ++z) out[n++] = 0u;
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x11u << 16) | (gs_dw - 2u);
        for (unsigned z = 1u; z < gs_dw; ++z) out[n++] = 0u;
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x1Eu << 16) | (sol_dw - 2u);
        for (unsigned z = 1u; z < sol_dw; ++z) out[n++] = 0u;

        /* 4. Rasterizer, Viewport, Attribute Interpolation (CLIP, SF, SBE, WM, VP_SF_CLIP) */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x21u << 16) | (2u - 2u);
        out[n++] = STATE_VIEWPORT_OFF; /* 3DSTATE_VIEWPORT_STATE_POINTERS_SF_CLIP */
        if (arch == BARE_GPU_INTEL_GEN9 || arch == BARE_GPU_INTEL_GEN9_5) {
            /* D3D viewport depth range after perspective division. */
            st[STATE_CC_VP_OFF / 4u] = 0u;
            st[STATE_CC_VP_OFF / 4u + 1u] = 0x3f800000u;
            out[n++] = 0x78230000u; /* 3DSTATE_VIEWPORT_STATE_POINTERS_CC */
            out[n++] = STATE_CC_VP_OFF;
        }

        /* P152: 3DSTATE_CLIP (gen75..gen125.xml):
         *   DW1[18] = EarlyCullEnable (NOT bit 31!); Gen 7-7.5 DW1[17:16] = CullMode=NONE(1) (0 is CULLMODE_BOTH!) */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x12u << 16) | (4u - 2u);
        out[n++] = (1u << 18) | ((arch <= BARE_GPU_INTEL_GEN7_5) ? (1u << 16) : 0u);
        out[n++] = (1u << 31) | (1u << 30) | (1u << 28); /* DW2: ClipEnable | APIMode=D3D([0,1] Z) | ViewportXYClipTestEnable */
        out[n++] = 0u;

        /* P152: 3DSTATE_SF (gen75.xml: 7 DW, DW2[30:29] = CullMode=NONE(1); gen8..gen125.xml: 4 DW) */
        const uint32_t sf_dw = (arch >= BARE_GPU_INTEL_GEN8) ? 4u : 7u;
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x13u << 16) | (sf_dw - 2u); /* 3DSTATE_SF */
        out[n++] = (1u << 1); /* DW1: ViewportTransformEnable=1 (NDC [-1,+1] -> screen) */
        for (unsigned z = 2u; z < sf_dw; ++z)
            out[n++] = (z == 2u && arch <= BARE_GPU_INTEL_GEN7_5) ? (1u << 29) : 0u; /* Gen7-7.5 DW2: CullMode=NONE(1) */

        /* P152: 3DSTATE_SBE (0x781F) per Mesa gen75.xml vs gen8..gen125.xml:
         *   - Gen 7-7.5 (14 DW): NumOutputs=2 [27:22] | ReadLen=2 [15:11] | ReadOff=1 [9:4] (NO bits 28..29!)
         *   - Gen 8 (4 DW) / Gen 9..Xe3 (6 DW): ForceLen[29] | ForceOff[28] | NumOutputs=2[27:22] | ReadLen=2[15:11] | ReadOff=1[10:5] */
        const uint32_t sbe_dw = (arch <= BARE_GPU_INTEL_GEN7_5) ? 14u :
                                (arch == BARE_GPU_INTEL_GEN8) ? 4u : 6u;
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x1Fu << 16) | (sbe_dw - 2u);
        out[n++] = (arch <= BARE_GPU_INTEL_GEN7_5)
            ? ((2u << 22) | (2u << 11) | (1u << 4))
            : ((1u << 29) | (1u << 28) | (2u << 22) | (2u << 11) | (1u << 5));
        for (unsigned z = 2u; z < sbe_dw; ++z) out[n++] = (z == 4u && sbe_dw == 6u) ? 0x000000FFu : 0u;

        /* 3DSTATE_MULTISAMPLE (0x780D, 2 DW Gen8+) + 3DSTATE_SAMPLE_MASK (0x7818, 2 DW Gen7+: SampleMask=1)
         * + 3DSTATE_RASTER (0x7850, 5 DW Gen8+: FrontWinding=CCW | CullMode=NONE) per WyseDOS gen8_3d.c */
        if (arch >= BARE_GPU_INTEL_GEN8) {
            out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x0Du << 16) | (2u - 2u);
            out[n++] = 0u; /* 1x MSAA */
        }
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x18u << 16) | (2u - 2u);
        out[n++] = 1u; /* SampleMask = 1 (required so sample 0 is not masked off after GPU reset) */
        if (arch >= BARE_GPU_INTEL_GEN8) {
            out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x50u << 16) | (5u - 2u);
            out[n++] = (1u << 21) | (1u << 16); /* FrontWinding=CCW | CullMode=NONE(1) */
            out[n++] = 0u; out[n++] = 0u; out[n++] = 0u;
        }

        /* P158: 3DSTATE_WM (0x7814) per Mesa gen7.xml/gen75.xml vs gen8..gen125.xml:
         *   - Gen 7-7.5 (3 DW): DW1[29]=ThreadDispatchEnable (required or 0 PS threads!),
         *                       DW1[25]=PixelShaderKillsPixel (alpha test), DW1[11]=PERSPECTIVE_PIXEL
         *   - Gen 8..Xe3 (2 DW): DW1[11]=PERSPECTIVE_PIXEL (bit 29 is LegacyDepthBufferResolve, MUST be 0!) */
        const uint32_t wm_dw = (arch >= BARE_GPU_INTEL_GEN8) ? 2u : 3u;
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x14u << 16) | (wm_dw - 2u);
        out[n++] = (1u << 11) |
                   ((arch <= BARE_GPU_INTEL_GEN7_5)
                        ? ((1u << 29) | (alpha_test ? (1u << 25) : 0u))
                        : 0u);
        if (wm_dw == 3u) out[n++] = 0u;

        /* 5. 2-DW 3DSTATE_BINDING_TABLE_POINTERS_PS (0x782A), SAMPLER (0x782F), BLEND (0x7824), CC_STATE (0x780E) */
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x2Au << 16) | (2u - 2u);
        out[n++] = STATE_BT_OR_RSRC_OFF;
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x2Fu << 16) | (2u - 2u);
        out[n++] = STATE_SAMPLER_OFF;
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x24u << 16) | (2u - 2u);
        out[n++] = STATE_BLEND_OFF | 1u;
        out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x0Eu << 16) | (2u - 2u);
        out[n++] = STATE_CC_OFF | 1u; /* 3DSTATE_CC_STATE_POINTERS -> COLOR_CALC_STATE (AlphaRef float32) */

        if (arch <= BARE_GPU_INTEL_GEN7_5) {
            /* Gen 7..7.5: 3DSTATE_DEPTH_STENCIL_STATE_POINTERS (0x7825, 2 DW per gen70.xml) -> +0x1C0 */
            out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x25u << 16) | (2u - 2u);
            out[n++] = STATE_DS_OFF | 1u;
        } else {
            /* 3DSTATE_WM_DEPTH_STENCIL: 3 DW on Gen8-11, 4 DW on Gen12+ (gen80..gen20.xml)
             * Mask depth_func with & 7u so WGPU_DEPTH_ALWAYS (8) maps to 0 (CMP_ALWAYS) without overflowing into bit 8 (StencilTestEnable)! */
            const uint32_t wmds_dw = (arch >= BARE_GPU_INTEL_XE_LP) ? 4u : 3u;
            out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x4Eu << 16) | (wmds_dw - 2u);
            out[n++] = (op->flags & BARE_GPU_3D_DEPTH_TEST)
                ? ((((uint32_t)op->depth_func & 7u) << 5) | 2u | ((op->flags & BARE_GPU_3D_DEPTH_WRITE) ? 1u : 0u))
                : 0u;
            out[n++] = 0u;
            if (wmds_dw == 4u) out[n++] = 0u;
        }

        if (arch <= BARE_GPU_INTEL_GEN7_5) {
            /* Gen 7-7.5: 3DSTATE_DEPTH_BUFFER (0x7805, 7 DW per gen75.xml!) */
            out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x05u << 16) | (7u - 2u);
            if (op->flags & BARE_GPU_3D_DEPTH_TEST) {
                out[n++] = ((op->depth_pitch - 1u) & 0x3FFFFu) | (5u << 18) |
                           ((op->flags & BARE_GPU_3D_DEPTH_WRITE) ? (1u << 28) : 0u) | (1u << 29);
                out[n++] = (uint32_t)op->depth_gpu;
                out[n++] = (((op->height - 1u) & 0x3FFFu) << 18) | (((op->width - 1u) & 0x3FFFu) << 4);
                out[n++] = 0u; out[n++] = 0u; out[n++] = 0u;
            } else {
                out[n++] = (7u << 29); for (unsigned z = 0; z < 5u; ++z) out[n++] = 0u;
            }
            /* Gen 7-7.5: 3DSTATE_PS (0x7820, 8 DW per gen75.xml)
             * DW1: KSP0=0 (offset from Instruction Base), DW2: SamplerCount/BTCount,
             * DW4: MaxThreads=16 + 16-Pixel Dispatch Enable, DW5: DispatchGRFStartReg0=g6 */
            out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x20u << 16) | (8u - 2u);
            out[n++] = 0u; /* DW1: Kernel Start Pointer 0 */
            out[n++] = (((op->flags & BARE_GPU_3D_TEXTURE) ? 1u : 0u) << 27) | (2u << 18); /* DW2 */
            out[n++] = 0u; /* DW3: Scratch Space */
            out[n++] = (15u << 23) | (1u << 1); /* DW4: MaxThreads=16, 16-Pixel Dispatch Enable */
            out[n++] = (6u << 16); /* DW5: Dispatch GRF Start Register 0 = g6 */
            out[n++] = 0u; /* DW6: KSP1 */
            out[n++] = 0u; /* DW7: KSP2 */
        } else {
            /* Gen 8..Xe3: 3DSTATE_DEPTH_BUFFER (0x7805) per official Mesa gen90.xml / gen120.xml / gen125.xml:
             *   - Gen 8..11:          8 DW, SurfaceFormat[20:18], Width[17:4] | Height[31:18]
             *   - Gen 12.0 (Xe-LP):   8 DW, SurfaceFormat[26:24], Width[14:1] | Height[30:17]
             *   - Gen 12.5+ (Xe-HPG/Xe2/Xe3): 10 DW, SurfaceFormat[26:24], Width[14:1] | Height[30:17] */
            const bool is_xe = (arch >= BARE_GPU_INTEL_XE_LP);
            const uint32_t db_dw = (arch >= BARE_GPU_INTEL_XE_HPG) ? 10u : 8u;
            out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x05u << 16) | (db_dw - 2u);
            if (op->flags & BARE_GPU_3D_DEPTH_TEST) {
                out[n++] = ((op->depth_pitch - 1u) & 0x3FFFFu) | (is_xe ? (5u << 24) : (5u << 18)) |
                           ((op->flags & BARE_GPU_3D_DEPTH_WRITE) ? (1u << 28) : 0u) | (1u << 29);
                out[n++] = (uint32_t)op->depth_gpu;
                out[n++] = (uint32_t)(op->depth_gpu >> 32);
                out[n++] = is_xe
                    ? ((((op->height - 1u) & 0x3FFFu) << 17) | (((op->width - 1u) & 0x3FFFu) << 1))
                    : ((((op->height - 1u) & 0x3FFFu) << 18) | (((op->width - 1u) & 0x3FFFu) << 4));
                out[n++] = intel_mocs_internal(arch) & 0x7Fu; /* DW5: MOCS[6:0] per Mesa isl.c */
                for (unsigned z = 6u; z < db_dw; ++z) out[n++] = 0u;
            } else {
                out[n++] = (7u << 29) | (is_xe ? (1u << 24) : (1u << 18));
                for (unsigned z = 2u; z < db_dw; ++z)
                    out[n++] = (z == 5u) ? (intel_mocs_internal(arch) & 0x7Fu) : 0u;
            }
            out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x20u << 16) | (12u - 2u);
            out[n++] = 0u; out[n++] = 0u; /* DW1-2: Kernel Start Pointer 0 (64-bit offset 0 from Instruction Base) */
            out[n++] = (((op->flags & BARE_GPU_3D_TEXTURE) ? 1u : 0u) << 27) | (2u << 18); /* DW3: Sampler/BT */
            out[n++] = 0u; out[n++] = 0u; /* DW4-5: Scratch Space */
            out[n++] = (15u << 23) | (1u << 1); /* DW6: MaxThreads=16, 16-Pixel Dispatch Enable */
            out[n++] = (6u << 16); /* DW7: Dispatch GRF Start Register 0 = g6 */
            out[n++] = 0u; out[n++] = 0u; /* DW8-9: KSP1 */
            out[n++] = 0u; out[n++] = 0u; /* DW10-11: KSP2 */
            /* Gen 8..Xe3: 3DSTATE_PS_BLEND (0x784D, 2 DW per WyseDOS gen8_3d.c / Mesa gen80..gen20.xml):
             *   DW1: [30]=HasWriteableRT, [29]=ColorBufferBlendEnable, [28:24]/[23:19]=AlphaSrc/Dst,
             *        [18:14]/[13:9]=ColorSrc/Dst, [8]=AlphaTestEnable */
            uint32_t ps_blend = (1u << 30);
            if (op->flags & BARE_GPU_3D_ALPHA_BLEND) {
                ps_blend |= (1u << 29) | (src_fac << 24) | (dst_fac << 19) | (src_fac << 14) | (dst_fac << 9);
            }
            if (alpha_test) {
                ps_blend |= (1u << 8);
            }
            out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x4Du << 16) | (2u - 2u);
            out[n++] = ps_blend;
            /* Gen 8..Xe3: 3DSTATE_PS_EXTRA (0x784F, 2 DW per WyseDOS gen8_3d.c / Mesa gen80..gen20.xml):
             *   DW1: [31]=PixelShaderValid, [28]=PixelShaderKillsPixel (alpha test), [8]=AttributeEnable */
            out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x4Fu << 16) | (2u - 2u);
            out[n++] = (1u << 31) | (1u << 8) | (alpha_test ? (1u << 28) : 0u);
        }
    }

    /* 3DSTATE_VERTEX_BUFFERS (5 DW, stride=40 B; Gen8+ requires MOCS[22:16] & AddressModifyEnable[14] per gen8/gen125.xml!) */
    const uint64_t vb_gpu = op->state_gpu + STATE_VB_OFF;
    out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x08u << 16) | (5u - 2u);
    out[n++] = (0u << 26) | (addr64 ? (((intel_mocs_internal(arch) & 0x7Fu) << 16) | (1u << 14)) : 0u) |
               (vertex_stride & 0xFFFu);
    out[n++] = (uint32_t)vb_gpu;
    out[n++] = addr64 ? (uint32_t)(vb_gpu >> 32) : (uint32_t)(vb_gpu + 3u * vertex_stride - 1u);
    out[n++] = addr64 ? (count * 3u * vertex_stride) : 0u;

    /* P47b/P156/P178: 3DSTATE_VERTEX_ELEMENTS (9 DW = 4 elements per Intel PRM / Mesa gen45..gen125.xml):
     *   Gen 4.5-5 require explicit Destination Element Offset in DW1[7:0] (0, 4, 8, 12 dwords); Gen 6+ MBZ!
     *   Slot 0: VUE Header (0,0,0,0 via VFCOMP_STORE_0 = 0x22220000)
     *   Slot 1: Clip Pos   (clip.xyzw @ +0, R32G32B32A32_FLOAT = 0x11110000)
     *   Slot 2: Color      (color.rgba @ +16, R32G32B32A32_FLOAT = 0x11110000)
     *   Slot 3: Texcoord   (u,v,0,1 @ +32, R32G32_FLOAT = 0x11230000) */
    /* Gen6+ moves Valid down one bit to make room for a 6-bit VB index. */
    const uint32_t ve_valid = arch <= BARE_GPU_INTEL_GEN5 ? (1u << 26) : (1u << 25);
    const bool ve_dest_off = (arch <= BARE_GPU_INTEL_GEN5);
    out[n++] = (3u << 29) | (3u << 27) | (0u << 24) | (0x09u << 16) | (9u - 2u);
    out[n++] = ve_valid | (INTEL_FMT_R32G32B32A32_FLOAT << 16) | 0u;  out[n++] = 0x22220000u | (ve_dest_off ? 0u  : 0u); /* Slot 0 */
    out[n++] = ve_valid | (INTEL_FMT_R32G32B32A32_FLOAT << 16) | 0u;  out[n++] = 0x11110000u | (ve_dest_off ? 4u  : 0u); /* Slot 1 */
    out[n++] = ve_valid | (INTEL_FMT_R32G32B32A32_FLOAT << 16) | 16u; out[n++] = 0x11110000u | (ve_dest_off ? 8u  : 0u); /* Slot 2 */
    /* Gen9 fog uses the third component of the existing UV varying. */
    out[n++] = ve_valid | ((fog ? INTEL_FMT_R32G32B32_FLOAT : INTEL_FMT_R32G32_FLOAT) << 16) | 32u;
    out[n++] = (fog ? 0x11130000u : 0x11230000u) | (ve_dest_off ? 12u : 0u);

    /* 3DSTATE_DRAWING_RECTANGLE (4 DW across all Intel gens) */
    out[n++] = (3u << 29) | (3u << 27) | (1u << 24) | (0x00u << 16) | (4u - 2u);
    out[n++] = 0u;
    out[n++] = (((op->height - 1u) & 0xFFFFu) << 16) | ((op->width - 1u) & 0xFFFFu);
    out[n++] = 0u;

    /* 3DPRIMITIVE: 6 DW on Gen4.5-6, 7 DW on Gen7..Xe3 (ZERO inline vertices!) */
    if (arch <= BARE_GPU_INTEL_GEN6) {
        out[n++] = (3u << 29) | (3u << 27) | (3u << 24) | (0x00u << 16) | (0x04u << 10) | (6u - 2u);
        out[n++] = 3u; out[n++] = 0u; out[n++] = 1u; out[n++] = 0u; out[n++] = 0u;
    } else {
        out[n++] = (3u << 29) | (3u << 27) | (3u << 24) | (0x00u << 16) | (7u - 2u);
        out[n++] = 0x04u; out[n++] = count * 3u; out[n++] = 0u; out[n++] = 1u; out[n++] = 0u; out[n++] = 0u;
    }

    /* PIPE_CONTROL per official Mesa gen45/gen50/gen60/gen70/gen90/gen125.xml:
     *   - Gen 4.5-5 (4 DW): WriteCacheFlush(1<<12) | PostSync=WriteImm(1<<14) in DW0;
     *                       Address[31:3] | DAT_GGTT(1<<2) in DW1; ImmData in DW2..3.
     *   - Gen 6     (5 DW): RenderTargetFlush(1<<12) | WriteImm(1<<14) | CSStall(1<<20) | DepthFlush in DW1;
     *                       Address | DAT_GGTT(1<<2) in DW2; ImmData in DW3..4.
     *   - Gen 7-7.5 (5 DW): DAT_GGTT(1<<24) | RenderTargetFlush | WriteImm | CSStall | DepthFlush in DW1;
     *                       Address in DW2; ImmData in DW3..4.
     *   - Gen 8-Xe3 (6 DW): DAT_GGTT(1<<24) | RenderTargetFlush | WriteImm | CSStall | DepthFlush in DW1;
     *                       Address64 in DW2..3; ImmData in DW4..5. */
    const uint32_t pc_depth_flush = (op->flags & BARE_GPU_3D_DEPTH_WRITE) ? (1u << 0) : 0u;
    if (arch <= BARE_GPU_INTEL_GEN5) {
        out[n++] = (3u << 29) | (3u << 27) | (2u << 24) | (0x00u << 16) | (1u << 14) | (1u << 12) | (4u - 2u);
        out[n++] = ((uint32_t)op->fence_gpu & ~7u) | (1u << 2); /* DW1: Address[31:3] | DAT_GGTT(1<<2) */
        out[n++] = op->fence_value;
        out[n++] = 0u;
    } else if (arch == BARE_GPU_INTEL_GEN6) {
        out[n++] = (3u << 29) | (3u << 27) | (2u << 24) | (0x00u << 16) | (5u - 2u);
        out[n++] = pc_depth_flush | (1u << 12) | (1u << 14) | (1u << 20);
        out[n++] = ((uint32_t)op->fence_gpu & ~7u) | (1u << 2); /* DW2: Address[31:3] | DAT_GGTT(1<<2) */
        out[n++] = op->fence_value;
        out[n++] = 0u;
    } else if (arch <= BARE_GPU_INTEL_GEN7_5) {
        out[n++] = (3u << 29) | (3u << 27) | (2u << 24) | (0x00u << 16) | (5u - 2u);
        out[n++] = pc_depth_flush | (1u << 12) | (1u << 14) | (1u << 20) | (1u << 24); /* DAT_GGTT(1<<24) */
        out[n++] = (uint32_t)op->fence_gpu;
        out[n++] = op->fence_value;
        out[n++] = 0u;
    } else {
        out[n++] = (3u << 29) | (3u << 27) | (2u << 24) | (0x00u << 16) | (6u - 2u);
        out[n++] = pc_depth_flush | (1u << 12) | (1u << 14) | (1u << 20) | (1u << 24); /* DAT_GGTT(1<<24) */
        out[n++] = (uint32_t)op->fence_gpu;
        out[n++] = (uint32_t)(op->fence_gpu >> 32);
        out[n++] = op->fence_value;
        out[n++] = 0u;
    }

    out[n++] = (0x0Au << 23); /* MI_BATCH_BUFFER_END */
    return n;
}

static uint32_t amd_pkt3(uint32_t opcode, uint32_t body_dwords)
{
    return (3u << 30) | (((body_dwords - 1u) & 0x3FFFu) << 16) | ((opcode & 0xFFu) << 8);
}

/* AMD 3D PM4 + SQ Descriptor encoder covering ALL 12 AMD architectures (TeraScale 1 .. RDNA 4).
 * Uses real SQ_IMG_RSRC (8 DW), SQ_IMG_SAMP (4 DW), SQ_BUF_RSRC VBO (4 DW), SET_CONTEXT_REG,
 * SET_SH_REG, and exact 3-DW PACKET3_DRAW_INDEX_AUTO (ZERO inline vertices!). */
static size_t encode_amd_3d(const BareGpuProfile *prof, const BareGpuTriOp *op,
                            const BareGpuVertex3D *more, unsigned count,
                            uint32_t *out, size_t max_dwords)
{
    if (max_dwords < 148u) return 0;
    const bool tiled_z = prof->fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI &&
                         (op->flags & BARE_GPU_3D_DEPTH_TEST);
    /* Only the dedicated staging window contains Morton-ordered Z16. */
    if (tiled_z && (op->depth_gpu != GFX7_DEPTH_STAGE_PAGE * 4096ull ||
                    !op->width || !op->height || op->height > 2048u || op->width > 2048u ||
                    op->depth_pitch != ((op->width + 7u) & ~7u) * 2u)) return 0;
    /* AMD CB_COLOR0_BASE, DB_Z_READ/WRITE_BASE, and SQ_IMG_RSRC[0] all shift GPU VA >> 8 (256-byte aligned).
     * Fail closed to CPU fallback rather than silently truncating sub-256B offsets into adjacent memory! */
    if ((op->color_gpu & 0xFFull) != 0ull) return 0;
    if ((op->flags & BARE_GPU_3D_DEPTH_TEST) && (op->depth_gpu & 0xFFull) != 0ull) return 0;
    if ((op->flags & BARE_GPU_3D_TEXTURE) && (op->tex_gpu & 0xFFull) != 0ull) return 0;
    uint32_t *st = op->state_cpu;
    for (unsigned i = 0; i < 256u; ++i) st[i] = 0u;

    /* 1. Populate SQ_IMG_RSRC (8 DW at +0x000), SQ_IMG_SAMP (4 DW at +0x040), SQ_BUF_RSRC (4 DW at +0x080), VBO (+0x200)
     *    per Linux amdgpu sid.h / gfx_8_0_d.h (GCN 1-5) and Mesa gfx10_format_table.h (RDNA 1-4):
     *      DW0: BASE_ADDRESS (tex_gpu >> 8)
     *      DW1: BASE_ADDRESS_HI [7:0] | DATA_FORMAT [25:20] + NUM_FORMAT=UNORM(0) [29:26] (GCN) or FORMAT [28:20] (RDNA)
     *      DW2: HEIGHT-1 [27:14] | WIDTH-1 [13:0]
     *      DW3: TYPE=SQ_RSRC_IMG_2D(9) [31:28] | DST_SEL_XYZW=BGRA (6,5,4,7) [11:0]
     *      DW4: PITCH-1 in pixels [13:0] (linear 2D texture pitch) */
    const bool is_terascale = (prof->submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY);
    if (op->flags & BARE_GPU_3D_TEXTURE) {
        uint32_t *img = &st[STATE_BT_OR_RSRC_OFF / 4u];
        const bool is_rdna = (prof->arch >= BARE_GPU_AMD_RDNA1);
        const uint32_t tex_pitch_px = (op->tex_bpp > 0u) ? (op->tex_pitch / op->tex_bpp) : op->tex_width;
        const uint32_t w_m1 = op->tex_width - 1u;
        const uint32_t h_m1 = op->tex_height - 1u;
        const uint32_t p_m1 = (tex_pitch_px > 0u) ? (tex_pitch_px - 1u) : 0u;
        const bool tex_has_alpha = (op->tex_bpp == 4u) ||
            ((op->tex_flags & (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444)) != 0u);
        if (is_terascale) {
            /* P149/P174: Official Mesa r600 evergreend.h SQ_TEX_RESOURCE_WORD0..7 (8 DW):
             *   WORD0.PITCH is strictly in 8-texel tiles (min 8 texels); fail closed if pitch is not 8-texel-aligned!
             *   WORD0: DIM=2D(1)[2:0] | PITCH=((pitch_px/8)-1)[17:6] | TEX_WIDTH=(w-1)[31:18]
             *   WORD1: TEX_HEIGHT=(h-1)[13:0] | ARRAY_MODE=LINEAR_ALIGNED(1)[31:28]
             *   WORD2: BASE_ADDRESS = tex_gpu >> 8; WORD3: MIP_ADDRESS = tex_gpu >> 8
             *   WORD4: DST_SEL_XYZW = (Z=2, Y=1, X=0, W=3 or SQ_SEL_1=5 for RGB565) at [27:16]
             *   WORD7: DATA_FORMAT[5:0] (0x1A=8_8_8_8, 0x08=5_6_5, 0x0B=4_4_4_4, 0x0A=1_5_5_5) | TYPE=VALID_TEXTURE(2)[31:30] */
            if (tex_pitch_px < 8u || (tex_pitch_px & 7u) != 0u) return 0u;
            const uint32_t ts_fmt = (op->tex_bpp == 4u) ? 0x1Au :
                (op->tex_flags & WGPU_TEXTURE_ARGB4444) ? 0x0Bu :
                (op->tex_flags & WGPU_TEXTURE_ARGB1555) ? 0x0Au : 0x08u;
            const uint32_t ts_pitch_tiles = (tex_pitch_px / 8u) - 1u;
            const uint32_t ts_sel_w = tex_has_alpha ? 3u : 5u; /* SQ_SEL_W(3) vs SQ_SEL_1(5) */
            img[0] = 1u | ((ts_pitch_tiles & 0xFFFu) << 6) | ((w_m1 & 0x3FFFu) << 18);
            img[1] = (h_m1 & 0x3FFFu) | (1u << 28);
            img[2] = (uint32_t)(op->tex_gpu >> 8);
            img[3] = (uint32_t)(op->tex_gpu >> 8);
            img[4] = (2u << 16) | (1u << 19) | (0u << 22) | (ts_sel_w << 25);
            img[5] = 0u;
            img[6] = 0u;
            img[7] = ts_fmt | (2u << 30);
        } else {
            const bool gfx7 = prof->arch == BARE_GPU_AMD_GCN2;
            uint32_t img_fmt = is_rdna ? 0x39u : 10u;
            if (op->tex_bpp != 4u) {
                /* GFX7 IMG_DATA_FORMAT codes are distinct from buffer formats. */
                if (op->tex_flags & WGPU_TEXTURE_ARGB4444)
                    img_fmt = is_rdna ? 0x16u : gfx7 ? 0x13u : 3u;
                else if (op->tex_flags & WGPU_TEXTURE_ARGB1555)
                    img_fmt = is_rdna ? 0x18u : gfx7 ? 0x11u : 4u;
                else
                    img_fmt = is_rdna ? 0x15u : gfx7 ? 0x10u : 2u;
            }
            const uint32_t sq_sel_w = tex_has_alpha ? 7u : 1u; /* P174: SQ_SEL_W(7) vs SQ_SEL_1(1) for RGB565 */
            img[0] = (uint32_t)(op->tex_gpu >> 8);
            img[3] = (9u << 28) | (prof->fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI ? 8u << 20 : 0u) | (6u << 0) | (5u << 3) | (4u << 6) | (sq_sel_w << 9);
            if (is_rdna) {
                /* P131: Official Mesa gfx10-rsrc.json & ac_descriptors.c (RDNA 1..4 / GFX10..12):
                 *   WORD1: BASE_ADDRESS_HI[7:0] | FORMAT[28:20] | WIDTH_LO[31:30] = (width - 1) & 3
                 *   WORD2: WIDTH_HI[11:0] = (width - 1) >> 2 | HEIGHT[27:14] | RESOURCE_LEVEL[31] = 1
                 *   WORD4: Linear 2D PITCH-1 in DEPTH[12:0] + PITCH_MSB[13] (BASE_ARRAY[28:16] == 0!) */
                img[1] = ((uint32_t)(op->tex_gpu >> 40) & 0xFFu) | (img_fmt << 20) | ((w_m1 & 3u) << 30);
                img[2] = (h_m1 << 14) | ((w_m1 >> 2) & 0xFFFu) | (1u << 31);
                img[4] = p_m1 & 0x3FFFu;
            } else {
                /* GCN 1..5 (gfx_8_0_sh_mask.h):
                 *   WORD1: BASE_ADDRESS_HI[7:0] | DATA_FORMAT[25:20] | NUM_FORMAT=UNORM(0)[29:26]
                 *   WORD2: HEIGHT-1[27:14] | WIDTH-1[13:0]
                 *   WORD4: DEPTH[12:0] = 0 | PITCH[26:13] = (tex_pitch_px - 1) << 13 */
                img[1] = ((uint32_t)(op->tex_gpu >> 40) & 0xFFu) | (img_fmt << 20);
                img[2] = (h_m1 << 14) | (w_m1 & 0x3FFFu);
                img[4] = (p_m1 & 0x3FFFu) << 13;
            }
        }

        /* Sampler descriptor: TeraScale SQ_TEX_SAMPLER_WORD0..2 (evergreend.h) vs GCN/RDNA SQ_IMG_SAMP (4 DW) */
        uint32_t *smp = &st[STATE_SS_RT_OFF / 4u];
        const uint32_t filt = (op->tex_flags & WGPU_TEXTURE_FILTER_LINEAR) ? 1u : 0u;
        const uint32_t w_all = (op->tex_flags & WGPU_TEXTURE_REPEAT) ? 0u : 2u;
        const uint32_t cx = (op->tex_flags & WGPU_TEXTURE_MIRROR_U) ? 1u :
                            (op->tex_flags & WGPU_TEXTURE_REPEAT_U) ? 0u : w_all;
        const uint32_t cy = (op->tex_flags & WGPU_TEXTURE_MIRROR_V) ? 1u :
                            (op->tex_flags & WGPU_TEXTURE_REPEAT_V) ? 0u : w_all;
        if (is_terascale) {
            smp[0] = (cx & 7u) | ((cy & 7u) << 3) | ((w_all & 7u) << 6) | (filt << 9) | (filt << 11);
            smp[1] = 0u;
            smp[2] = (1u << 31); /* S_03C008_TYPE(1): normal texture sampler */
            smp[3] = 0u;
        } else {
            smp[0] = (cx & 7u) | ((cy & 7u) << 3) | ((w_all & 7u) << 6);
            smp[1] = 0u;
            smp[2] = (filt << 20) | (filt << 22);
            smp[3] = 0u; /* BorderColorType=TRANSPARENT_BLACK (NO software flags!) */
        }
    } else if (!is_terascale && ((op->wgpu_flags & WGPU_TRIANGLE_ALPHA_TEST) != 0u)) {
        /* P191: Untextured alpha-test on AMD GCN 1..RDNA 4 binds a 256B-aligned 1x1 opaque white
         * B8G8R8A8_UNORM texel (1,1,1,1) at state_gpu + 0x300 so BARE_SHADER_ALPHA_TEST_DISCARD
         * computes diffuse.rgba * (1,1,1,1) = diffuse.rgba and runs exact 8-func HW discard on diffuse.a. */
        const uint64_t white_gpu = op->state_gpu + 0x300ull;
        st[0x300u / 4u] = 0xFFFFFFFFu;
        uint32_t *img = &st[STATE_BT_OR_RSRC_OFF / 4u];
        const bool is_rdna = (prof->arch >= BARE_GPU_AMD_RDNA1);
        const uint32_t img_fmt = is_rdna ? 0x39u : 10u; /* B8G8R8A8_UNORM */
        img[0] = (uint32_t)(white_gpu >> 8);
        img[3] = (9u << 28) | (prof->fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI ? 8u << 20 : 0u) | (6u << 0) | (5u << 3) | (4u << 6) | (7u << 9);
        if (is_rdna) {
            img[1] = ((uint32_t)(white_gpu >> 40) & 0xFFu) | (img_fmt << 20);
            img[2] = (1u << 31);
            img[4] = 0u;
        } else {
            img[1] = ((uint32_t)(white_gpu >> 40) & 0xFFu) | (img_fmt << 20);
            img[2] = 0u;
            img[4] = 0u;
        }
        uint32_t *smp = &st[STATE_SS_RT_OFF / 4u];
        smp[0] = (2u << 0) | (2u << 3) | (2u << 6); /* CLAMP_LAST_TEXEL */
        smp[1] = 0u; smp[2] = 0u; smp[3] = 0u;
    }
    const uint64_t vb_gpu = op->state_gpu + STATE_VB_OFF;
    uint32_t *vbr = &st[STATE_SS_TEX_OFF / 4u];
    const bool vbr_rdna = (prof->arch >= BARE_GPU_AMD_RDNA1);
    if (is_terascale) {
        /* P149: Official Mesa r600 evergreend.h SQ_VTX_CONSTANT_WORD0..7 (8 DW):
         *   WORD0: BASE_ADDRESS_LO; WORD1: SIZE = (3*40 - 1) bytes
         *   WORD2: BASE_ADDRESS_HI[7:0] | STRIDE(40)[18:8] | DATA_FORMAT=32_32_32_32_FLOAT(0x23)[25:20]
         *   WORD3: DST_SEL_XYZW = (X=0, Y=1, Z=2, W=3); WORD7: TYPE=VALID_BUFFER(3)[31:30] */
        vbr[0] = (uint32_t)vb_gpu;
        vbr[1] = (3u * VERTEX_STRIDE_BYTES) - 1u;
        vbr[2] = ((uint32_t)(vb_gpu >> 32) & 0xFFu) | (VERTEX_STRIDE_BYTES << 8) | (0x23u << 20);
        vbr[3] = (0u << 0) | (1u << 3) | (2u << 6) | (3u << 9);
        vbr[4] = 0u; vbr[5] = 0u; vbr[6] = 0u;
        vbr[7] = (3u << 30);
    } else {
        vbr[0] = (uint32_t)vb_gpu;
        vbr[1] = ((uint32_t)(vb_gpu >> 32) & 0xFFFFu) | (VERTEX_STRIDE_BYTES << 16); /* stride = 40 bytes */
        vbr[2] = 3u * count;
        /* SQ_BUF_RSRC_WORD3: DST_SEL_XYZW=(4,5,6,7)=0xFAC + 32_32_32_32_FLOAT (GCN sid.h / RDNA gfx10_format_table.h) */
        vbr[3] = vbr_rdna
            ? ((3u << 28) | (0x4Du << 12) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9))
            : ((14u << 15) | (7u << 12) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9));
    }

    populate_vbo(st, op);
    for (unsigned i = 1u; i < count; ++i) {
        BareGpuTriOp next = *op;
        for (unsigned j = 0; j < 3u; ++j) next.v[j] = more[3u * (i - 1u) + j];
        if (!tri_op_valid(&next)) return 0;
        populate_vbo(st + i * (3u * VERTEX_STRIDE_BYTES / 4u), &next);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);

    size_t n = 0;
    const bool is_gfx12 = (prof->arch == BARE_GPU_AMD_RDNA4);
    if (prof->arch == BARE_GPU_AMD_GCN2) {
        /* GFX7 starts without an OS-installed context on BIOS systems.
         * Only override raster topology on the known single-RB family. */
        static const uint32_t setup[] = {
            /* SURFACE_SYNC: refresh reused shader, vertex and texture addresses. */
            0xc0034300,0x28c40000,0xffffffff,0,10,
            /* CONTEXT_CONTROL, index type and a single instance. */
            0xc0012800,0x80000000,0x80000000,
            0xc0002f00,1,0xc0002a00,0,
            /* VGT limits, window and viewport scissor, sample masks. */
            0xc0036900,0x295,0x100,0x80,2,
            0xc0036900,0x81,0x80000000,0x40004000,0xffff,
            0xc0026900,0x90,0x80000000,0x40004000,
            0xc0026900,0x94,0x80000000,0x40004000,
            0xc0026900,0x30e,0xffffffff,0xffffffff,
            /* VS/PS CU masks, vertex reuse, interpolation and raster state. */
            0xc0017600,0x46,0xffff,0xc0017600,0x07,0xffff,
            0xc0026900,0x316,0xe,0x10,
            0xc0016900,0x1c3,4,0xc0016900,0x1b6,2,
            0xc0016900,0x206,0x43f,0xc0016900,0x100,0xffffffff,
            0xc0016900,0x100002aa,0xff,
            /* Clip rectangles, depth range and guard bands. */
            0xc0016900,0x8c,0xaa99aaaa,
            0xc0086900,0x84,0,0x40004000,0,0x40004000,0,0x40004000,0,0x40004000,
            0xc0016900,0xb5,0x3f800000,
            0xc0016900,0x2f7,0x1000,
            0xc0016900,0x2f9,5,
            0xc0046900,0x2fa,0x3f800000,0x3f800000,0x3f800000,0x3f800000
        };
        const size_t words = sizeof(setup) / sizeof(setup[0]);
        const bool kabini = prof->fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI;
        if (max_dwords < 148u + words + (kabini ? 4u : 0u) + (tiled_z ? 6u : 0u)) return 0;
        for (size_t i = 0; i < words; ++i) out[n++] = setup[i];
        if (kabini) {
            /* Single render backend. A stale mapping drops alternate 8x8 tiles. */
            out[n++] = amd_pkt3(0x69u, 3u);
            out[n++] = 0xD4u; /* PA_SC_RASTER_CONFIG, PA_SC_RASTER_CONFIG_1 */
            out[n++] = 0;
            out[n++] = 0;
        }
    }
    /* SET_CONTEXT_REG (0x69): PA_SC_SCREEN_SCISSOR_TL/BR (0x000C GFX6-11, 0x0060 GFX12 gc_12_0_0_offset.h) */
    out[n++] = amd_pkt3(0x69u, 3u);
    out[n++] = is_gfx12 ? 0x0060u : 0x000Cu;
    out[n++] = 0u;
    out[n++] = ((op->height & 0xFFFFu) << 16) | (op->width & 0xFFFFu);

    /* SET_CONTEXT_REG (0x69): PA_CL_VPORT_XSCALE..ZOFFSET (0x010F across GFX6..GFX12) */
    out[n++] = amd_pkt3(0x69u, 7u);
    out[n++] = 0x010Fu;
    out[n++] = u32_ratio_to_f32_bits(op->width, 2u);
    out[n++] = u32_ratio_to_f32_bits(op->width, 2u);
    out[n++] = u32_ratio_to_f32_bits(op->height, 2u);
    out[n++] = u32_ratio_to_f32_bits(op->height, 2u);
    out[n++] = 0x3F800000u; /* ZSCALE = 1.0 */
    out[n++] = 0u;          /* ZOFFSET = 0.0 */

    /* SET_CONTEXT_REG (0x69): CB_TARGET_MASK + CB_SHADER_MASK (0x008E..0x008F GFX6-11, 0x0214..0x0215 GFX12) */
    out[n++] = amd_pkt3(0x69u, is_gfx12 ? 4u : 3u);
    out[n++] = is_gfx12 ? 0x0214u : 0x008Eu;
    out[n++] = 0x0Fu; /* RT0 RGBA write enable */
    out[n++] = 0x0Fu; /* PS export 0 RGBA */
    if (is_gfx12) out[n++] = (1u << 4) | (0xCCu << 16); /* 0x0216 CB_COLOR_CONTROL: NORMAL | ROP3=COPY */

    /* SET_CONTEXT_REG (0x69): CB_BLEND0_CONTROL (0x01E0) per AMD sid.h / gfx_8_0_d.h / gc_12_0_0_offset.h:
     *   BLEND_ZERO=0, BLEND_ONE=1, BLEND_SRC_ALPHA=4, BLEND_ONE_MINUS_SRC_ALPHA=5, BLEND_DST_COLOR=8 */
    const bool amd_additive = (op->wgpu_flags & WGPU_TRIANGLE_BLEND_ADDITIVE) != 0u;
    const bool amd_multiply = (op->wgpu_flags & WGPU_TRIANGLE_BLEND_MULTIPLY) != 0u;
    const uint32_t amd_src_b = amd_multiply ? 8u : 4u;
    const uint32_t amd_dst_b = amd_multiply ? 0u : (amd_additive ? 1u : 5u);
    out[n++] = amd_pkt3(0x69u, 2u);
    out[n++] = 0x01E0u;
    out[n++] = (op->flags & BARE_GPU_3D_ALPHA_BLEND)
        ? ((1u << 31) | (1u << 30) | (amd_src_b << 0) | (amd_dst_b << 8)) /* DISABLE_ROP3 | ENABLE */
        : 0u;

    /* TeraScale 1-3 ONLY (r600d.h / evergreend.h): SX_ALPHA_TEST_CONTROL (0x0104) + SX_ALPHA_REF (0x0105).
     * On GCN 1..RDNA 4 (gfx_8_0_d.h), 0xa104 does NOT exist and 0xa105 is mmCB_BLEND_RED â€” NEVER write 0x0104 on GCN+!
     * GCN+ passes alpha-test state & ref to the PS via SPI_SHADER_USER_DATA_PS_6..7 (0x0012) below. */
    const bool amd_atest = (op->wgpu_flags & WGPU_TRIANGLE_ALPHA_TEST) != 0u;
    const uint32_t amd_acmp = (op->wgpu_flags & WGPU_TRIANGLE_ALPHA_COMPARE_MASK) >> WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT;
    const uint32_t amd_aref = (op->wgpu_flags & WGPU_TRIANGLE_ALPHA_REF_MASK) >> WGPU_TRIANGLE_ALPHA_REF_SHIFT;
    /* P191: AMD GCN 1..RDNA 4 execute ALL 8 alpha-test compare functions (NEVER..ALWAYS) for BOTH
     * textured and untextured draws natively in BARE_SHADER_ALPHA_TEST_DISCARD via s4=center, s5=sign,
     * s7=thresh (v11 = s5 * |v5 - s4|; v_cmpx_le_f32 s7, v11). Zero CPU fallback on valid alpha-test! */
    if (amd_atest && prof->submit_model != BARE_GPU_SUBMIT_AMD_PM4_LEGACY) {
        if (amd_acmp < WGPU_DEPTH_NEVER || amd_acmp > WGPU_DEPTH_ALWAYS)
            return 0u;
    }
    if (prof->submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY) {
        out[n++] = amd_pkt3(0x69u, 3u);
        out[n++] = 0x0104u;
        out[n++] = amd_atest ? ((1u << 3) | (((amd_acmp ? amd_acmp : 1u) - 1u) & 7u)) : 0u;
        /* P132: TeraScale SX_ALPHA_REF (0x0105) is fixed-function HW alpha-test -> exact aref/255.0f for ALL 8 funcs! */
        out[n++] = amd_atest ? u32_ratio_to_f32_bits(amd_aref, 255u) : 0u;
    }

    const uint32_t db_depth_ctrl = (op->flags & BARE_GPU_3D_DEPTH_TEST)
        ? (2u | ((op->flags & BARE_GPU_3D_DEPTH_WRITE) ? 4u : 0u) | ((((uint32_t)op->depth_func - 1u) & 7u) << 4))
        : 0u;
    const uint32_t db_shader_ctrl = (1u << 4) | ((op->wgpu_flags & WGPU_TRIANGLE_ALPHA_TEST) ? (1u << 6) : 0u);
    if (is_gfx12) {
        /* P160: Official Linux gc_12_0_0_offset.h (RDNA 4 / GFX12) context register map */
        out[n++] = amd_pkt3(0x69u, 3u);
        out[n++] = 0x001Bu;
        out[n++] = db_shader_ctrl; /* 0x001B DB_SHADER_CONTROL */
        out[n++] = db_depth_ctrl;  /* 0x001C DB_DEPTH_CONTROL */
        out[n++] = amd_pkt3(0x69u, 2u);
        out[n++] = 0x0204u;
        out[n++] = 0x00080000u;    /* 0x0204 PA_CL_CLIP_CNTL: DX_CLIP_SPACE_DEF */
        out[n++] = amd_pkt3(0x69u, 2u);
        out[n++] = 0x0207u;
        out[n++] = 0u;             /* 0x0207 PA_SU_SC_MODE_CNTL: cull disabled */
        out[n++] = amd_pkt3(0x69u, 3u);
        out[n++] = 0x0194u;
        out[n++] = 0u;             /* 0x0194 SPI_SHADER_Z_FORMAT = NONE */
        out[n++] = 0x09u;          /* 0x0195 SPI_SHADER_COL_FORMAT: RT0 = 32_ABGR */
        out[n++] = amd_pkt3(0x69u, 5u);
        out[n++] = 0x0197u;
        out[n++] = 0x00000202u;    /* 0x0197 SPI_PS_INPUT_ENA */
        out[n++] = 0x00000202u;    /* 0x0198 SPI_PS_INPUT_ADDR */
        out[n++] = 0u;             /* 0x0199 SPI_PS_INPUT_CNTL_0 (color) */
        out[n++] = 1u;             /* 0x019A SPI_PS_INPUT_CNTL_1 (uv) */
    } else {
        /* SET_CONTEXT_REG (0x69): DB_DEPTH_CONTROL (0x0200), CB_COLOR_CONTROL (0x0202),
         * DB_SHADER_CONTROL (0x0203), PA_CL_CLIP_CNTL (0x0204), PA_SU_SC_MODE_CNTL (0x0205) */
        out[n++] = amd_pkt3(0x69u, 2u);
        out[n++] = 0x0200u;
        out[n++] = db_depth_ctrl;
        out[n++] = amd_pkt3(0x69u, 5u);
        out[n++] = 0x0202u;
        out[n++] = (1u << 4) | (0xCCu << 16); /* 0x0202 CB_COLOR_CONTROL: NORMAL | ROP3=COPY */
        out[n++] = db_shader_ctrl;            /* 0x0203 DB_SHADER_CONTROL: EARLY_Z | KILL_ENABLE */
        out[n++] = 0x00080000u;               /* 0x0204 PA_CL_CLIP_CNTL: DX_CLIP_SPACE_DEF (Z in [0,1]) */
        out[n++] = 0u;                        /* 0x0205 PA_SU_SC_MODE_CNTL: CULL_FRONT=0 | CULL_BACK=0 */

        /* SET_CONTEXT_REG (0x69): SPI_PS_INPUT_CNTL_0..1 (0x0191), SPI_VS_OUT_CONFIG (0x01B1),
         * SPI_PS_INPUT_ENA/ADDR (0x01B3), SPI_SHADER_Z/COL_FORMAT (0x01C4) */
        out[n++] = amd_pkt3(0x69u, 3u);
        out[n++] = 0x0191u;
        out[n++] = 0u; /* attr0: color */
        out[n++] = 1u; /* attr1: uv */
        out[n++] = amd_pkt3(0x69u, 2u);
        out[n++] = 0x01B1u;
        out[n++] = (1u << 1); /* SPI_VS_OUT_CONFIG: VS_EXPORT_COUNT[5:1] = 1 (2 param exports: color + uv) */
        out[n++] = amd_pkt3(0x69u, 3u);
        out[n++] = 0x01B3u;
        out[n++] = 0x00000202u; /* SPI_PS_INPUT_ENA: PERSP_SAMPLE + PERSP_CENTER */
        out[n++] = 0x00000202u; /* SPI_PS_INPUT_ADDR */
        out[n++] = amd_pkt3(0x69u, 3u);
        out[n++] = 0x01C4u;
        out[n++] = 0u;    /* SPI_SHADER_Z_FORMAT = NONE */
        /* Match emit_amd_gcn_shader: FP16_ABGR on Kabini, 32_ABGR elsewhere. */
        out[n++] = (prof->arch == BARE_GPU_AMD_GCN2 &&
                    prof->fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI) ? 4u : 9u;
    }

    /* VGT_PRIMITIVE_TYPE = 4 (DI_PT_TRILIST):
     *   - TeraScale 1-3 (r600d.h / evergreend.h): PACKET3_SET_CONFIG_REG (0x68) @ 0x0256 (0x8958 - 0x8000 >> 2)
     *   - GCN 1..RDNA 4 (sid.h / gc_12_0_0):      PACKET3_SET_UCONFIG_REG (0x79) @ 0x0242 */
    if (prof->submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY) {
        out[n++] = amd_pkt3(0x68u, 2u);
        out[n++] = 0x0256u;
        out[n++] = 4u;
    } else {
        out[n++] = amd_pkt3(0x79u, 2u);
        out[n++] = prof->arch == BARE_GPU_AMD_GCN2 ? 0x10000242u : 0x0242u;
        out[n++] = 4u;
    }

    /* SET_CONTEXT_REG (0x69): CB_COLOR0_* per amdgpu gfx_8_0_d.h / gc_11_0_0_offset.h / gc_12_0_0_offset.h */
    const uint32_t pitch_px = op->color_pitch / op->bpp;
    const uint32_t cb_pitch_tiles = (pitch_px >= 8u) ? ((pitch_px / 8u) - 1u) : 0u;
    const uint32_t cb_slice_tiles = (pitch_px * op->height >= 64u) ? (((pitch_px * op->height) / 64u) - 1u) : 0u;
    const uint32_t cb_fmt = is_terascale
        ? ((op->bpp == 4u) ? 0x1Au : 0x08u)  /* evergreend.h: COLOR_8_8_8_8=0x1A, COLOR_5_6_5=0x08 */
        : ((op->bpp == 4u) ? 10u : (prof->arch == BARE_GPU_AMD_GCN2 ? 0x10u : 4u)); /* GFX7 COLOR_5_6_5 */
    const bool cb_gfx9_plus = (prof->arch >= BARE_GPU_AMD_VEGA);
    const uint32_t cb_fmt_shift = (prof->arch >= BARE_GPU_AMD_RDNA3) ? 0u : 2u; /* P159: gc_11_0_0/gc_12_0_0 FORMAT[4:0], pre-GFX11 [6:2] */
    const uint32_t cb_swap = (op->bpp == 4u) ? 1u : 2u; /* P173: Mesa ac_formats.c: SWAP_ALT(1) BGRA8888, SWAP_STD_REV(2) B5G6R5! */
    const uint32_t cb_info_val = (cb_fmt << cb_fmt_shift) | (cb_gfx9_plus ? (1u << 7) : 0u) |
                                 (cb_swap << (is_terascale ? 15u : 11u));
    const uint32_t cb_attr2_val = ((op->height - 1u) & 0x3FFFu) | (((pitch_px > 0u ? (pitch_px - 1u) : 0u) & 0x3FFFu) << 14);
    if (is_gfx12) {
        /* P160: gc_12_0_0_offset.h: 0x0318 BASE, 0x0319 VIEW, 0x031A VIEW2, 0x031B ATTRIB, 0x031C FDCC_CONTROL;
         *       0x031E ATTRIB2, 0x031F ATTRIB3; 0x0390 BASE_EXT; 0x03B0 INFO */
        out[n++] = amd_pkt3(0x69u, 6u);
        out[n++] = 0x0318u;
        out[n++] = (uint32_t)(op->color_gpu >> 8);
        out[n++] = 0u; /* 0x0319 CB_COLOR0_VIEW */
        out[n++] = 0u; /* 0x031A CB_COLOR0_VIEW2 */
        out[n++] = 0u; /* 0x031B CB_COLOR0_ATTRIB */
        out[n++] = 0u; /* 0x031C CB_COLOR0_FDCC_CONTROL */
        out[n++] = amd_pkt3(0x69u, 3u);
        out[n++] = 0x031Eu;
        out[n++] = cb_attr2_val; /* 0x031E CB_COLOR0_ATTRIB2 */
        out[n++] = 0u;           /* 0x031F CB_COLOR0_ATTRIB3 (SW_LINEAR) */
        out[n++] = amd_pkt3(0x69u, 2u);
        out[n++] = 0x0390u;
        out[n++] = (uint32_t)(op->color_gpu >> 40) & 0xFFu;
        out[n++] = amd_pkt3(0x69u, 2u);
        out[n++] = 0x03B0u;
        out[n++] = cb_info_val;  /* 0x03B0 CB_COLOR0_INFO */
    } else {
        out[n++] = amd_pkt3(0x69u, 7u);
        out[n++] = 0x0318u;
        out[n++] = (uint32_t)(op->color_gpu >> 8);
        out[n++] = cb_pitch_tiles & 0x7FFu;
        out[n++] = cb_slice_tiles & 0x3FFFFFu;
        out[n++] = 0u;
        out[n++] = cb_info_val;
        out[n++] = 0u; /* 0x031D CB_COLOR0_ATTRIB: TILE_MODE_INDEX=0 (linear) */
        if (cb_gfx9_plus) {
            out[n++] = amd_pkt3(0x69u, 2u);
            out[n++] = 0x0390u;
            out[n++] = (uint32_t)(op->color_gpu >> 40) & 0xFFu;
            out[n++] = amd_pkt3(0x69u, 2u);
            out[n++] = 0x03B0u;
            out[n++] = cb_attr2_val;
            out[n++] = amd_pkt3(0x69u, 2u);
            out[n++] = 0x03B8u;
            out[n++] = 0u;
        }
    }

    /* SET_CONTEXT_REG (0x69): DB_* per Linux amdgpu sid.h / gfx_8_0_d.h / gc_11_0_0 / gc_12_0_0 */
    const uint32_t db_pitch_px = op->depth_pitch / 2u;
    const uint32_t db_pitch_tiles = (db_pitch_px >= 8u) ? ((db_pitch_px / 8u) - 1u) : 0u;
    const uint32_t db_x_max = (db_pitch_px > 0u) ? (db_pitch_px - 1u) : (op->width - 1u);
    const uint32_t db_hi = (op->flags & BARE_GPU_3D_DEPTH_TEST) ? ((uint32_t)(op->depth_gpu >> 40) & 0xFFu) : 0u;
    if (is_gfx12) {
        /* P160: gc_12_0_0_offset.h: 0x0005 DB_DEPTH_SIZE_XY, 0x0006 DB_Z_INFO, 0x0007 DB_STENCIL_INFO,
         *       0x0008..0x000B DB_Z_READ/WRITE_BASE(_HI) */
        out[n++] = amd_pkt3(0x69u, 8u);
        out[n++] = 0x0005u;
        out[n++] = (db_x_max & 0x3FFFu) | (((op->height - 1u) & 0x3FFFu) << 16);
        out[n++] = (op->flags & BARE_GPU_3D_DEPTH_TEST) ? 1u : 0u;
        out[n++] = 0u;
        out[n++] = (op->flags & BARE_GPU_3D_DEPTH_TEST) ? (uint32_t)(op->depth_gpu >> 8) : 0u;
        out[n++] = db_hi;
        out[n++] = (op->flags & BARE_GPU_3D_DEPTH_TEST) ? (uint32_t)(op->depth_gpu >> 8) : 0u;
        out[n++] = db_hi;
    } else {
        const uint32_t tile_rows = tiled_z ? (op->height + 7u) / 8u : 1u;
        if (tiled_z) {
            out[n++] = amd_pkt3(0x69u, 2u);
            out[n++] = 0x000Fu; /* DB_DEPTH_INFO */
            out[n++] = 2u << 4; /* ARRAY_1D_TILED_THIN1 */
        }
        out[n++] = amd_pkt3(0x69u, 8u);
        out[n++] = 0x0010u;
        out[n++] = (op->flags & BARE_GPU_3D_DEPTH_TEST) ? 1u : 0u; /* 0x0010 DB_Z_INFO: FORMAT=Z_16(1), NUM_SAMPLES=0(1x) */
        out[n++] = 0u;                                                                                  /* 0x0011 DB_STENCIL_INFO */
        out[n++] = (op->flags & BARE_GPU_3D_DEPTH_TEST) ? (uint32_t)(op->depth_gpu >> 8) : 0u;         /* 0x0012 DB_Z_READ_BASE */
        out[n++] = 0u;                                                                                  /* 0x0013 DB_STENCIL_READ_BASE */
        out[n++] = (op->flags & BARE_GPU_3D_DEPTH_TEST) ? (uint32_t)(op->depth_gpu >> 8) : 0u;         /* 0x0014 DB_Z_WRITE_BASE */
        out[n++] = 0u;                                                                                  /* 0x0015 DB_STENCIL_WRITE_BASE */
        out[n++] = (db_pitch_tiles & 0x7FFu) | ((tile_rows - 1u) << 11); /* DB_DEPTH_SIZE */
        if (tiled_z) {
            out[n++] = amd_pkt3(0x69u, 2u);
            out[n++] = 0x0017u; /* DB_DEPTH_SLICE */
            out[n++] = (db_pitch_tiles + 1u) * tile_rows - 1u;
        }
        if (cb_gfx9_plus) {
            out[n++] = amd_pkt3(0x69u, 2u);
            out[n++] = 0x0007u;
            out[n++] = (db_x_max & 0x3FFFu) | (((op->height - 1u) & 0x3FFFu) << 16);
            out[n++] = amd_pkt3(0x69u, 5u);
            out[n++] = 0x001Au;
            out[n++] = db_hi; /* 0x001A DB_Z_READ_BASE_HI */
            out[n++] = 0u;    /* 0x001B DB_STENCIL_READ_BASE_HI */
            out[n++] = db_hi; /* 0x001C DB_Z_WRITE_BASE_HI */
            out[n++] = 0u;    /* 0x001D DB_STENCIL_WRITE_BASE_HI */
        }
    }

    /* SET_CONTEXT_REG (0x69): VGT_SHADER_STAGES_EN (0x02D5 GFX6-11, 0x02A6 GFX12 gc_12_0_0_offset.h) */
    out[n++] = amd_pkt3(0x69u, 2u);
    out[n++] = is_gfx12 ? 0x02A6u : 0x02D5u;
    out[n++] = is_gfx12 ? (1u << 5) :
               (prof->arch == BARE_GPU_AMD_RDNA3) ? ((2u << 3) | (1u << 5) | (1u << 13)) : 0u;

    const uint64_t vs_gpu = op->shader_gpu + SHADER_VS_BYTE_OFF;
    const bool amd_uses_tex = ((op->flags & BARE_GPU_3D_TEXTURE) != 0u) || (!is_terascale && amd_atest);
    const uint64_t rsrc_gpu = amd_uses_tex ? (op->state_gpu + STATE_BT_OR_RSRC_OFF) : 0ull;
    const uint64_t samp_gpu = amd_uses_tex ? (op->state_gpu + STATE_SS_RT_OFF) : 0ull;
    const uint64_t vbr_gpu  = op->state_gpu + STATE_SS_TEX_OFF;

    if (is_terascale) {
        /* P149: TeraScale 1-3 (evergreend.h / r600d.h): NO SET_SH_REG (0x76) and NO fake 0x0220!
         *   - SET_CONTEXT_REG (0x69): SQ_PGM_START_PS (0x0210), SQ_PGM_START_VS (0x0217)
         *   - PACKET3_SET_RESOURCE (0x6D): inline 8-DW SQ_TEX_RESOURCE (slot 0) + SQ_VTX_CONSTANT (slot 1, offset 8)
         *   - PACKET3_SET_SAMPLER  (0x6E): inline 3-DW SQ_TEX_SAMPLER (slot 0) */
        out[n++] = amd_pkt3(0x69u, 3u);
        out[n++] = 0x0210u; /* SQ_PGM_START_PS */
        out[n++] = (uint32_t)(op->shader_gpu >> 8);
        out[n++] = (8u << 0) | (1u << 8); /* 8 GPRs, 1 stack entry */
        out[n++] = amd_pkt3(0x69u, 3u);
        out[n++] = 0x0217u; /* SQ_PGM_START_VS (separate VS at +0x800!) */
        out[n++] = (uint32_t)(vs_gpu >> 8);
        out[n++] = (4u << 0) | (1u << 8);
        if (op->flags & BARE_GPU_3D_TEXTURE) {
            const uint32_t *img = &st[STATE_BT_OR_RSRC_OFF / 4u];
            const uint32_t *smp = &st[STATE_SS_RT_OFF / 4u];
            out[n++] = amd_pkt3(0x6Du, 9u); /* PACKET3_SET_RESOURCE: offset 0 + 8 DW SQ_TEX_RESOURCE */
            out[n++] = 0u;
            for (unsigned w = 0u; w < 8u; ++w) out[n++] = img[w];
            out[n++] = amd_pkt3(0x6Eu, 4u); /* PACKET3_SET_SAMPLER: offset 0 + 3 DW SQ_TEX_SAMPLER */
            out[n++] = 0u;
            out[n++] = smp[0]; out[n++] = smp[1]; out[n++] = smp[2];
        }
        out[n++] = amd_pkt3(0x6Du, 9u); /* PACKET3_SET_RESOURCE: offset 8 (slot 1) + 8 DW SQ_VTX_CONSTANT VBO */
        out[n++] = 8u;
        for (unsigned w = 0u; w < 8u; ++w) out[n++] = vbr[w];
    } else {
        if (is_gfx12) {
            /* P160: Official Linux gc_12_0_0_offset.h (GFX12 / RDNA 4):
             *   0x0031 SPI_SHADER_GS_OUT_CONFIG_PS (VS_EXPORT_COUNT[4:0]=1 | NUM_INTERP[16:11]=2)
             *   0x0084..0x0085 SPI_SHADER_PGM_LO/HI_GS; 0x008A..0x008B RSRC1/RSRC2_GS; 0x008C..0x008D USER_DATA_GS_0..1 */
            out[n++] = amd_pkt3(0x76u, 2u);
            out[n++] = 0x0031u;
            out[n++] = 1u | (2u << 11);
            out[n++] = amd_pkt3(0x76u, 3u);
            out[n++] = 0x0084u;
            out[n++] = (uint32_t)(vs_gpu >> 8);
            out[n++] = (uint32_t)(vs_gpu >> 40);
            out[n++] = amd_pkt3(0x76u, 5u);
            out[n++] = 0x008Au;
            out[n++] = (1u << 0) | (1u << 6) | (0xC0u << 12); /* RSRC1_GS */
            out[n++] = (2u << 1);                             /* RSRC2_GS: USER_SGPR = 2 */
            out[n++] = (uint32_t)vbr_gpu;                     /* USER_DATA_GS_0 */
            out[n++] = (uint32_t)(vbr_gpu >> 32);             /* USER_DATA_GS_1 */
        } else {
            /* GCN 1..RDNA 2: SET_SH_REG (0x76) SPI_SHADER_PGM_LO/HI_VS (0x0048) + USER_DATA_VS_0..1 (0x004C)
             * RDNA 3 (GFX11, gc_11_0_0_offset.h): NGG SPI_SHADER_PGM_LO/HI_GS (0x0088) + USER_DATA_GS_0..1 (0x008C) */
            const uint32_t vs_sh_reg = (prof->arch >= BARE_GPU_AMD_RDNA3) ? 0x0088u : 0x0048u;
            out[n++] = amd_pkt3(0x76u, 5u);
            out[n++] = vs_sh_reg;
            out[n++] = (uint32_t)(vs_gpu >> 8);
            out[n++] = (uint32_t)(vs_gpu >> 40);
            /* GFX7 uses v0..v9. RSRC1 counts groups of four VGPRs minus one. */
            out[n++] = (prof->arch == BARE_GPU_AMD_GCN2 ? 2u : 1u) | (1u << 6) | (0xC0u << 12);
            out[n++] = (2u << 1);                             /* RSRC2_VS: USER_SGPR = 2 (VBO ptr) */
            out[n++] = amd_pkt3(0x76u, 3u);
            out[n++] = vs_sh_reg + 4u;
            out[n++] = (uint32_t)vbr_gpu;
            out[n++] = (uint32_t)(vbr_gpu >> 32);
        }

        /* SET_SH_REG (0x76): SPI_SHADER_PGM_LO/HI_PS (0x0008..0x0009) + RSRC1_PS (0x000A) + RSRC2_PS (0x000B) */
        out[n++] = amd_pkt3(0x76u, 5u);
        out[n++] = 0x0008u;
        out[n++] = (uint32_t)(op->shader_gpu >> 8);
        out[n++] = (uint32_t)(op->shader_gpu >> 40);
        /* GFX7 samples into v8..v11 with descriptors in s8..s19. */
        const unsigned ps_groups = prof->arch == BARE_GPU_AMD_GCN2 ? 2u : 1u;
        out[n++] = ps_groups | (ps_groups << 6) | (0xC0u << 12);
        out[n++] = (8u << 1);                             /* RSRC2_PS: USER_SGPR = 8 (3x 64-bit ptrs + alpha-test ctrl/ref) */

        /* SET_SH_REG (0x76): SPI_SHADER_USER_DATA_PS_0..7 (0x000C..0x0013):
         *   PS_0..3: SQ_IMG_RSRC, SQ_IMG_SAMP 64-bit pointers
         *   PS_4..5: P191 alpha-test center (s4) & sign (s5: +1.0f / -1.0f) for branchless 8-func discard
         *   PS_6..7: alpha-test control (bit3=en | cmp[2:0]) + IEEE-754 float threshold (s7) */
        out[n++] = amd_pkt3(0x76u, 9u);
        out[n++] = 0x000Cu;
        out[n++] = (uint32_t)rsrc_gpu; out[n++] = (uint32_t)(rsrc_gpu >> 32);
        out[n++] = (uint32_t)samp_gpu; out[n++] = (uint32_t)(samp_gpu >> 32);
        uint32_t amd_s4_center = 0u;
        uint32_t amd_s5_sign   = 0x3F800000u; /* +1.0f */
        uint32_t amd_s7_thresh = 0u;
        if (amd_atest) {
            switch (amd_acmp) {
            case WGPU_DEPTH_NEVER:
                amd_s7_thresh = 0x40000000u; /* +2.0f -> always false */
                break;
            case WGPU_DEPTH_LESS:
                amd_s5_sign   = 0xBF800000u; /* -1.0f */
                amd_s7_thresh = (amd_aref == 0u) ? 0x40000000u
                                                 : (0x80000000u | u32_ratio_to_f32_bits(amd_aref * 2u - 1u, 510u));
                break;
            case WGPU_DEPTH_EQUAL:
                amd_s4_center = u32_ratio_to_f32_bits(amd_aref, 255u);
                amd_s5_sign   = 0xBF800000u; /* -1.0f: -|a - ref/255| >= -0.5/255 */
                amd_s7_thresh = 0x80000000u | u32_ratio_to_f32_bits(1u, 510u);
                break;
            case WGPU_DEPTH_LEQUAL:
                amd_s5_sign   = 0xBF800000u; /* -1.0f */
                amd_s7_thresh = (amd_aref >= 255u) ? 0xC0000000u
                                                   : (0x80000000u | u32_ratio_to_f32_bits(amd_aref * 2u + 1u, 510u));
                break;
            case WGPU_DEPTH_GREATER:
                amd_s7_thresh = (amd_aref >= 255u) ? 0x40000000u
                                                   : u32_ratio_to_f32_bits(amd_aref * 2u + 1u, 510u);
                break;
            case WGPU_DEPTH_NOT_EQUAL:
                amd_s4_center = u32_ratio_to_f32_bits(amd_aref, 255u);
                amd_s5_sign   = 0x3F800000u; /* +1.0f: +|a - ref/255| >= +0.5/255 */
                amd_s7_thresh = u32_ratio_to_f32_bits(1u, 510u);
                break;
            case WGPU_DEPTH_GEQUAL:
                amd_s7_thresh = (amd_aref == 0u) ? 0u : u32_ratio_to_f32_bits(amd_aref * 2u - 1u, 510u);
                break;
            default: /* WGPU_DEPTH_ALWAYS */
                amd_s7_thresh = 0xC0000000u; /* -2.0f -> always true */
                break;
            }
        }
        out[n++] = amd_s4_center;
        out[n++] = amd_s5_sign;
        out[n++] = amd_atest ? ((1u << 3) | (((amd_acmp ? amd_acmp : 1u) - 1u) & 7u)) : 0u;
        out[n++] = amd_s7_thresh;
    }

    /* PACKET3_DRAW_INDEX_AUTO (0x2D): EXACTLY 3 DWORDS (header + index_count + initiator, ZERO inline vertices!) */
    out[n++] = amd_pkt3(0x2Du, 2u);
    out[n++] = 3u * count;
    out[n++] = 2u; /* VGT_DI_SOURCE_SELECT: AUTO_INDEX. 1 needs inline indices. */

    if (prof->arch == BARE_GPU_AMD_GCN2) {
        if (n + GFX7_FENCE_DWORDS > max_dwords || (op->fence_gpu >> 48) || (op->fence_gpu & 3u))
            return 0;
        gfx7_fence(out + n, op->fence_gpu, op->fence_value);
        return n + GFX7_FENCE_DWORDS;
    }
    /* Fence write per official Linux amdgpu:
     *   - TeraScale 1..3 & GCN 1 (GFX6, gfx_v6_0.c): PACKET3_EVENT_WRITE_EOP (0x47, 5-DW body)
     *   - GCN 3..4 (GFX8, gfx_v8_0.c): PACKET3_RELEASE_MEM (0x49, 6-DW body)
     *   - Vega & RDNA 1..4 (GFX9..12, gfx_v9_0.c+):  PACKET3_RELEASE_MEM (0x49, 7-DW body) */
    if (prof->arch <= BARE_GPU_AMD_GCN1) {
        out[n++] = amd_pkt3(0x47u, 5u);
        out[n++] = 0x14u | (5u << 8);
        out[n++] = (uint32_t)op->fence_gpu;
        out[n++] = (1u << 29) | ((uint32_t)(op->fence_gpu >> 32) & 0xFFFFu);
        out[n++] = op->fence_value;
        out[n++] = 0u;
    } else {
        const uint32_t rel_body = (prof->arch >= BARE_GPU_AMD_VEGA) ? 7u : 6u;
        out[n++] = amd_pkt3(0x49u, rel_body);
        out[n++] = 0x14u | (5u << 8) | (1u << 16);
        out[n++] = (1u << 29);
        out[n++] = (uint32_t)op->fence_gpu;
        out[n++] = (uint32_t)(op->fence_gpu >> 32);
        out[n++] = op->fence_value;
        out[n++] = 0u;
        if (rel_body == 7u) out[n++] = 0u;
    }
    return n;
}

static uint32_t nv_mthd_gen(bool is_tesla, unsigned method, unsigned count)
{
    if (is_tesla)
        return ((count & 0x7FFu) << 18) | (method & 0x1FFCu); /* NV506F / BEGIN_NV04 */
    return (1u << 29) | ((count & 0x1FFFu) << 16) | (0u << 13) | ((method >> 2) & 0xFFFu); /* NV906F / BEGIN_NVC0 */
}

/* NVIDIA 3D pushbuffer + TIC/TSC/VBO encoder covering ALL 10 NVIDIA architectures (Tesla 5097 .. Blackwell C997).
 * Uses NV50_3D (nv50_3d.xml.h) methods & NV506F headers on Tesla, and NV9097+ (cl9097.h) on Fermi..Blackwell. */
static size_t encode_nvidia_3d(const BareGpuProfile *prof, const BareGpuTriOp *op,
                               uint32_t *out, size_t max_dwords)
{
    if (max_dwords < 148u) return 0;
    uint32_t cls = bare_gpu_nv_3d_class(prof->arch);
    /* Nouveau v6.14, nvkm/engine/gr/gp100.c and gp10{2,4,7}.c:
     * GP106 uses GP104 GR and GP108 uses GP107 GR. Keep Pascal A
     * for GP100 and the architecture-only encoder profile. */
    if (prof->arch == BARE_GPU_NV_PASCAL) {
        switch (prof->fw_chip) {
        case BARE_GPU_FW_CHIP_NV_GP102:
        case BARE_GPU_FW_CHIP_NV_GP104:
        case BARE_GPU_FW_CHIP_NV_GP106:
        case BARE_GPU_FW_CHIP_NV_GP107:
        case BARE_GPU_FW_CHIP_NV_GP108:
            cls = 0xc197u;
            break;
        default:
            break;
        }
    }
    if (!cls) return 0;
    const bool is_tesla = (prof->arch == BARE_GPU_NV_TESLA);

    uint32_t *st = op->state_cpu;
    for (unsigned i = 0; i < 256u; ++i) st[i] = 0u;

    /* 1. Populate 8-DW TIC (+0x000), 8-DW TSC (+0x040), and VBO (+0x200) per NVIDIA open-gpu-doc:
     *    - Tesla..Kepler (cl9097tex.h, TIC v1):
     *        DW0: COMPONENT_SIZES[5:0] | R/G/B/A_DATA_TYPE=NUM_UNORM(2)[17:6] | X/Y/Z/W_SOURCE=BGRA(4,3,2,5)[29:18]
     *        DW1: OFFSET_LOWER; DW2: OFFSET_UPPER[7:0] | TEXTURE_TYPE=TWO_D(1)[17:14] | LAYOUT=PITCH(1)[18] | NORM[31]
     *        DW3: PITCH[19:0] (bytes); DW4: WIDTH_MINUS_ONE[29:0]; DW5: HEIGHT_MINUS_ONE[15:0]
     *    - Maxwell..Blackwell (clb097tex.h, TIC v2 NVB097_TEXHEAD_PITCH_*):
     *        DW0: COMPONENTS[6:0] | R/G/B/A_DATA_TYPE=NUM_UNORM(2)[18:7] | X/Y/Z/W_SOURCE=BGRA(4,3,2,5)[30:19]
     *        DW1: ADDRESS_BITS31TO5[31:5] (32B aligned!); DW2: ADDRESS_BITS47TO32[15:0] | HEADER_VERSION=SELECT_PITCH(2)[23:21]
     *        DW3: PITCH_BITS20TO5[15:0] (tex_pitch >> 5, 32B aligned!);
     *        DW4: WIDTH_MINUS_ONE[15:0] | TEXTURE_TYPE=TWO_D(1)[26:23];
     *        DW5: HEIGHT_MINUS_ONE[15:0] | NORMALIZED_COORDS[31] */
    if (op->flags & BARE_GPU_3D_TEXTURE) {
        uint32_t *tic = &st[STATE_BT_OR_RSRC_OFF / 4u];
        const uint32_t comp_sz = (op->tex_bpp == 4u) ? 0x08u :
                                 (op->tex_flags & WGPU_TEXTURE_ARGB4444) ? 0x12u :
                                 (op->tex_flags & WGPU_TEXTURE_ARGB1555) ? 0x14u : 0x15u;
        const bool nv_has_alpha = (op->tex_bpp == 4u) ||
            ((op->tex_flags & (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444)) != 0u);
        const uint32_t nv_w_src = nv_has_alpha ? 5u : 7u; /* P174: IN_A(5) vs IN_ONE_FLOAT(7) for RGB565 per clb097tex.h */
        if (prof->arch >= BARE_GPU_NV_MAXWELL) {
            /* NVB097_TEXHEAD_PITCH requires 32-byte-aligned address and pitch (ADDRESS_BITS31TO5 / PITCH_BITS20TO5). */
            if ((op->tex_gpu & 31ull) != 0ull || op->tex_pitch < 32u || (op->tex_pitch & 31u) != 0u)
                return 0u;
            const uint32_t unorm4_v2 = (2u << 7) | (2u << 10) | (2u << 13) | (2u << 16);
            const uint32_t swiz_v2   = (4u << 19) | (3u << 22) | (2u << 25) | (nv_w_src << 28);
            tic[0] = comp_sz | unorm4_v2 | swiz_v2;
            tic[1] = (uint32_t)op->tex_gpu & ~31u;
            tic[2] = ((uint32_t)(op->tex_gpu >> 32) & 0xFFFFu) | (2u << 21); /* HEADER_VERSION = SELECT_PITCH(2) */
            tic[3] = (op->tex_pitch >> 5) & 0xFFFFu;
            tic[4] = ((op->tex_width - 1u) & 0xFFFFu) | (1u << 23);         /* TEXTURE_TYPE = TWO_D(1) */
            tic[5] = ((op->tex_height - 1u) & 0xFFFFu) | (1u << 31);        /* NORMALIZED_COORDS = 1 */
            tic[6] = 0u;
        } else {
            const uint32_t unorm4 = (2u << 6) | (2u << 9) | (2u << 12) | (2u << 15);
            const uint32_t swiz_bgra = (4u << 18) | (3u << 21) | (2u << 24) | (nv_w_src << 27);
            tic[0] = comp_sz | unorm4 | swiz_bgra;
            tic[1] = (uint32_t)op->tex_gpu;
            tic[2] = ((uint32_t)(op->tex_gpu >> 32) & 0xFFu) | (1u << 14) | (1u << 18) | (1u << 31);
            tic[3] = op->tex_pitch & 0xFFFFFu;
            tic[4] = (op->tex_width - 1u) & 0x3FFFFFFFu;
            tic[5] = (op->tex_height - 1u) & 0xFFFFu;
            tic[6] = 0u;
        }

        /* NVIDIA TSC (NV9097): DW0 ADDRESS_U/V/P (0=WRAP, 1=MIRROR, 2=CLAMP_TO_EDGE); DW1 MAG/MIN (1=NEAREST, 2=LINEAR) */
        uint32_t *tsc = &st[STATE_SS_RT_OFF / 4u];
        const uint32_t filt = (op->tex_flags & WGPU_TEXTURE_FILTER_LINEAR) ? 2u : 1u;
        const uint32_t w_all = (op->tex_flags & WGPU_TEXTURE_REPEAT) ? 0u : 2u;
        const uint32_t au = (op->tex_flags & WGPU_TEXTURE_MIRROR_U) ? 1u :
                            (op->tex_flags & WGPU_TEXTURE_REPEAT_U) ? 0u : w_all;
        const uint32_t av = (op->tex_flags & WGPU_TEXTURE_MIRROR_V) ? 1u :
                            (op->tex_flags & WGPU_TEXTURE_REPEAT_V) ? 0u : w_all;
        tsc[0] = (au & 7u) | ((av & 7u) << 3) | ((w_all & 7u) << 6);
        /* NVB097_TEXSAMP1 (clb097tex.h): MAG[2:0], MIN[5:4], MIP_FILTER[7:6]=1 (MIP_NONE, NOT 0!) */
        tsc[1] = (filt << 0) | (filt << 4) | (1u << 6);
        tsc[2] = 0u; /* NO software flags! */
    }
    populate_vbo(st, op);
    __atomic_thread_fence(__ATOMIC_RELEASE);

    size_t n = 0;
    out[n++] = nv_mthd_gen(is_tesla, 0x0000u, 1u);
    out[n++] = cls;

    if (is_tesla) {
        /* NV50_3D (nv50_3d.xml.h): RT_ADDRESS_HIGH(0) 0x0200 (4 DW) + RT_HORIZ/RT_VERT(0) 0x1240 (2 DW) */
        out[n++] = nv_mthd_gen(true, 0x0200u, 4u);
        out[n++] = (uint32_t)(op->color_gpu >> 32);
        out[n++] = (uint32_t)op->color_gpu;
        out[n++] = (op->bpp == 4u) ? 0xCFu : 0xE8u;
        out[n++] = 0u; /* RT_TILE_MODE = 0 (linear) */
        out[n++] = nv_mthd_gen(true, 0x1240u, 2u);
        out[n++] = (1u << 31) | (op->color_pitch & 0x0FFFFFFFu); /* NV50_3D_RT_HORIZ_LINEAR | pitch */
        out[n++] = op->height;
    } else {
        /* NV9097_SET_COLOR_TARGET_A..MEMORY (0x0800..0x0814) per open-gpu-kernel-modules cl9097.h */
        out[n++] = nv_mthd_gen(false, 0x0800u, 6u);
        out[n++] = (uint32_t)(op->color_gpu >> 32);
        out[n++] = (uint32_t)op->color_gpu;
        out[n++] = op->color_pitch;
        out[n++] = op->height;
        out[n++] = (op->bpp == 4u) ? 0xCFu : 0xE8u;
        out[n++] = (1u << 12); /* LAYOUT_PITCH */
    }
    out[n++] = nv_mthd_gen(is_tesla, 0x121Cu, 1u);
    out[n++] = 1u; /* RT_CONTROL: COUNT=1, MAP0=0 */
    out[n++] = nv_mthd_gen(is_tesla, 0x1A00u, 1u);
    out[n++] = 0x1111u; /* P161: SET_CT_WRITE(0) / COLOR_MASK(0): R[0]|G[4]|B[8]|A[12] enable per cl9097.h/nv50_3d.xml.h */

    /* SET_VIEWPORT_SCALE (0x0A00) + OFFSET (0x0A0C) + VIEWPORT_CLIP_H/V (0x0C00..0x0C04) + WINDOW_OFFSET (0x0DF8) + SCISSOR (0x0E00) */
    out[n++] = nv_mthd_gen(is_tesla, 0x0A00u, 3u);
    out[n++] = u32_ratio_to_f32_bits(op->width, 2u);
    out[n++] = u32_ratio_to_f32_bits(op->height, 2u);
    out[n++] = 0x3F800000u;
    out[n++] = nv_mthd_gen(is_tesla, 0x0A0Cu, 3u);
    out[n++] = u32_ratio_to_f32_bits(op->width, 2u);
    out[n++] = u32_ratio_to_f32_bits(op->height, 2u);
    out[n++] = 0u;
    out[n++] = nv_mthd_gen(is_tesla, 0x0C00u, 2u);
    out[n++] = (op->width & 0xFFFFu) << 16;  /* P161: SET_VIEWPORT_CLIP_HORIZONTAL(0): X0=0 | WIDTH<<16 */
    out[n++] = (op->height & 0xFFFFu) << 16; /* P161: SET_VIEWPORT_CLIP_VERTICAL(0):   Y0=0 | HEIGHT<<16 */
    out[n++] = nv_mthd_gen(is_tesla, 0x0DF8u, 2u);
    out[n++] = 0u; /* P161: SET_WINDOW_OFFSET_X = 0 */
    out[n++] = 0u; /* P161: SET_WINDOW_OFFSET_Y = 0 */
    out[n++] = nv_mthd_gen(is_tesla, 0x0E00u, 3u);
    out[n++] = 1u; /* SCISSOR_ENABLE */
    out[n++] = (op->width & 0xFFFFu) << 16;
    out[n++] = (op->height & 0xFFFFu) << 16;
    out[n++] = nv_mthd_gen(is_tesla, 0x1918u, 1u);
    out[n++] = 0u; /* CULL_FACE_ENABLE = 0 (no stale face culling) */
    if (!is_tesla) {
        /* P156/P157: Official NVIDIA cl9097.h: Z in [0,1] + RASTER_ENABLE=1 */
        out[n++] = nv_mthd_gen(false, 0x037Cu, 1u);
        out[n++] = 1u;          /* SET_RASTER_ENABLE = 1 */
        out[n++] = nv_mthd_gen(false, 0x0C08u, 2u);
        out[n++] = 0u;          /* SET_VIEWPORT_CLIP_MIN_Z(0) = 0.0f */
        out[n++] = 0x3F800000u; /* SET_VIEWPORT_CLIP_MAX_Z(0) = 1.0f */
        out[n++] = nv_mthd_gen(false, 0x193Cu, 1u);
        out[n++] = 1u;          /* SET_VIEWPORT_CLIP_CONTROL: MIN_Z_ZERO_MAX_Z_ONE_TRUE */
    }

    /* SET_SURFACE_CLIP_HORIZONTAL (0x0FF4) + VERTICAL (0x0FF8) */
    out[n++] = nv_mthd_gen(is_tesla, 0x0FF4u, 2u);
    out[n++] = (op->width & 0xFFFFu) << 16;
    out[n++] = (op->height & 0xFFFFu) << 16;

    const bool nv_atest = (op->wgpu_flags & WGPU_TRIANGLE_ALPHA_TEST) != 0u;
    const uint32_t nv_acmp = (op->wgpu_flags & WGPU_TRIANGLE_ALPHA_COMPARE_MASK) >> WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT;
    const uint32_t nv_aref = (op->wgpu_flags & WGPU_TRIANGLE_ALPHA_REF_MASK) >> WGPU_TRIANGLE_ALPHA_REF_SHIFT;
    const bool nv_mul = (op->wgpu_flags & WGPU_TRIANGLE_BLEND_MULTIPLY) != 0u;
    const bool nv_add = (op->wgpu_flags & WGPU_TRIANGLE_BLEND_ADDITIVE) != 0u;
    const uint32_t nv_src_c = nv_mul ? 0x4306u : 0x4302u; /* OGL_DST_COLOR : OGL_SRC_ALPHA */
    const uint32_t nv_dst_c = nv_mul ? 0x4000u : (nv_add ? 0x4001u : 0x4303u); /* OGL_ZERO / OGL_ONE / OGL_ONE_MINUS_SRC_ALPHA */

    out[n++] = nv_mthd_gen(is_tesla, 0x12CCu, 1u);
    out[n++] = (op->flags & BARE_GPU_3D_DEPTH_TEST) ? 1u : 0u; /* DEPTH_TEST_ENABLE */
    out[n++] = nv_mthd_gen(is_tesla, 0x12E4u, 3u);
    out[n++] = 0u;                                             /* 0x12E4 SET_BLEND_STATE_PER_TARGET = FALSE */
    out[n++] = ((op->flags & (BARE_GPU_3D_DEPTH_TEST | BARE_GPU_3D_DEPTH_WRITE)) ==
                (BARE_GPU_3D_DEPTH_TEST | BARE_GPU_3D_DEPTH_WRITE)) ? 1u : 0u; /* 0x12E8 DEPTH_WRITE_ENABLE */
    out[n++] = nv_atest ? 1u : 0u;                             /* 0x12EC ALPHA_TEST_ENABLE */
    out[n++] = nv_mthd_gen(is_tesla, 0x130Cu, 3u);
    out[n++] = (op->flags & BARE_GPU_3D_DEPTH_TEST) ? (0x0200u | (((uint32_t)op->depth_func - 1u) & 7u)) : 0x0207u;
    out[n++] = nv_atest ? u32_ratio_to_f32_bits(nv_aref, 255u) : 0u;
    out[n++] = nv_atest ? (0x0200u | (((nv_acmp ? nv_acmp : 1u) - 1u) & 7u)) : 0x0207u;

    out[n++] = nv_mthd_gen(is_tesla, 0x1340u, 5u);
    out[n++] = 0x8006u;  /* 0x1340 BLEND_EQUATION_RGB = OGL_FUNC_ADD */
    out[n++] = nv_src_c; /* 0x1344 BLEND_FUNC_SRC_RGB */
    out[n++] = nv_dst_c; /* 0x1348 BLEND_FUNC_DST_RGB */
    out[n++] = 0x8006u;  /* 0x134C BLEND_EQUATION_ALPHA = OGL_FUNC_ADD */
    out[n++] = nv_src_c; /* 0x1350 BLEND_FUNC_SRC_ALPHA */
    out[n++] = nv_mthd_gen(is_tesla, 0x1358u, 1u);
    out[n++] = nv_dst_c; /* 0x1358 BLEND_FUNC_DST_ALPHA */
    out[n++] = nv_mthd_gen(is_tesla, 0x1360u, 1u);
    out[n++] = (op->flags & BARE_GPU_3D_ALPHA_BLEND) ? 1u : 0u; /* 0x1360 BLEND_ENABLE(0) */

    if (is_tesla) {
        /* P178: NV50_3D_VERTEX_ARRAY_ATTRIB(0..2) (0x1AC0..0x1AC8, TYPE_FLOAT=0x7E000000 per nv50_3d.xml.h) */
        out[n++] = nv_mthd_gen(true, 0x1AC0u, 3u);
        out[n++] = 0x7E000000u | 0x00080000u | (0u  << 5); /* attr0: 32_32_32_32 FLOAT (clip.xyzw) @ +0 */
        out[n++] = 0x7E000000u | 0x00080000u | (16u << 5); /* attr1: 32_32_32_32 FLOAT (color)     @ +16 */
        out[n++] = 0x7E000000u | 0x00200000u | (32u << 5); /* attr2: 32_32 FLOAT (uv)              @ +32 */
    } else {
        /* P178: NV9097_SET_VERTEX_ATTRIBUTE_A(0..2) (0x1160..0x1168) with NUMERICAL_TYPE_NUM_FLOAT (7 << 27) per cl9097.h! */
        out[n++] = nv_mthd_gen(false, 0x1160u, 3u);
        out[n++] = (7u << 27) | (0x01u << 21) | (0u  << 7); /* attr0: R32G32B32A32_FLOAT (clip.xyzw) @ +0 */
        out[n++] = (7u << 27) | (0x01u << 21) | (16u << 7); /* attr1: R32G32B32A32_FLOAT (color)     @ +16 */
        out[n++] = (7u << 27) | (0x04u << 21) | (32u << 7); /* attr2: R32G32_FLOAT (uv)              @ +32 */
    }

    /* ZT_A..ARRAY_PITCH (0x0FE0, 5 DW) + ZT_SIZE_A/B/C (0x1228, 3 DW) + ZT_SELECT / ZETA_ENABLE (0x1538) */
    if (op->flags & BARE_GPU_3D_DEPTH_TEST) {
        out[n++] = nv_mthd_gen(is_tesla, 0x0FE0u, 5u);
        out[n++] = (uint32_t)(op->depth_gpu >> 32);
        out[n++] = (uint32_t)op->depth_gpu;
        out[n++] = 0x13u; /* Z16_UNORM */
        out[n++] = 0u;
        out[n++] = op->depth_pitch;
        out[n++] = nv_mthd_gen(is_tesla, 0x1228u, 3u);
        out[n++] = op->width;
        out[n++] = op->height;
        out[n++] = (1u << 16) | 1u;
    }
    out[n++] = nv_mthd_gen(is_tesla, 0x1538u, 1u);
    out[n++] = (op->flags & BARE_GPU_3D_DEPTH_TEST) ? 1u : 0u;

    /* TSC (0x155C) + TIC (0x1574) */
    const uint64_t tic_gpu = (op->flags & BARE_GPU_3D_TEXTURE) ? (op->state_gpu + STATE_BT_OR_RSRC_OFF) : 0ull;
    const uint64_t tsc_gpu = (op->flags & BARE_GPU_3D_TEXTURE) ? (op->state_gpu + STATE_SS_RT_OFF) : 0ull;
    out[n++] = nv_mthd_gen(is_tesla, 0x155Cu, 3u);
    out[n++] = (uint32_t)(tsc_gpu >> 32); out[n++] = (uint32_t)tsc_gpu; out[n++] = tsc_gpu ? 1u : 0u;
    out[n++] = nv_mthd_gen(is_tesla, 0x1574u, 3u);
    out[n++] = (uint32_t)(tic_gpu >> 32); out[n++] = (uint32_t)tic_gpu; out[n++] = tic_gpu ? 1u : 0u;

    const uint64_t vb_gpu = op->state_gpu + STATE_VB_OFF;
    const uint64_t vb_limit = vb_gpu + 3ull * VERTEX_STRIDE_BYTES - 1ull;
    if (is_tesla) {
        /* NV50_3D (nv50_3d.xml.h): VP_ADDRESS_HIGH (0x0F7C), FP_ADDRESS_HIGH (0x0FA4),
         * VP_START_ID (0x140C = 0x800), FP_START_ID (0x1414 = 0),
         * VERTEX_ARRAY_FETCH(0) + START (0x0900, 3 DW), VERTEX_ARRAY_LIMIT(0) (0x1080, 2 DW),
         * VERTEX_BEGIN_GL (0x15DC), DRAW (0x0D74), VERTEX_END_GL (0x15E0) */
        out[n++] = nv_mthd_gen(true, 0x0F7Cu, 2u);
        out[n++] = (uint32_t)(op->shader_gpu >> 32); out[n++] = (uint32_t)op->shader_gpu;
        out[n++] = nv_mthd_gen(true, 0x0FA4u, 2u);
        out[n++] = (uint32_t)(op->shader_gpu >> 32); out[n++] = (uint32_t)op->shader_gpu;
        out[n++] = nv_mthd_gen(true, 0x140Cu, 1u); out[n++] = SHADER_VS_BYTE_OFF;
        out[n++] = nv_mthd_gen(true, 0x1414u, 1u); out[n++] = 0u;
        out[n++] = nv_mthd_gen(true, 0x0900u, 3u);
        out[n++] = (1u << 29) | VERTEX_STRIDE_BYTES; /* NV50_3D_VERTEX_ARRAY_FETCH_ENABLE | stride=40 */
        out[n++] = (uint32_t)(vb_gpu >> 32); out[n++] = (uint32_t)vb_gpu;
        out[n++] = nv_mthd_gen(true, 0x1080u, 2u); /* P172: NV50_3D_VERTEX_ARRAY_LIMIT_HIGH/LOW(0) */
        out[n++] = (uint32_t)(vb_limit >> 32); out[n++] = (uint32_t)vb_limit;
        out[n++] = nv_mthd_gen(true, 0x15DCu, 1u); out[n++] = 4u; /* NV50_3D_VERTEX_BEGIN_GL TRIANGLES */
        out[n++] = nv_mthd_gen(true, 0x0D74u, 2u); out[n++] = 0u; out[n++] = 3u;
        out[n++] = nv_mthd_gen(true, 0x15E0u, 1u); out[n++] = 0u; /* NV50_3D_VERTEX_END_GL */
    } else {
        /* P150: Official NVIDIA open-gpu-doc cl9097..clc697.h:
         *   - Fermi..Pascal (9097..C197): SET_PROGRAM_REGION_A/B (0x1608) + 32-bit SET_PIPELINE_PROGRAM (0x2044/0x2144)
         *   - Volta..Blackwell (C397..C997): 0x1608 & 0x2044/0x2144 REMOVED -> 64-bit SET_PIPELINE_PROGRAM_ADDRESS_A/B (0x2054/0x2154)! */
        if (prof->arch >= BARE_GPU_NV_VOLTA) {
            const uint64_t vs_gpu = op->shader_gpu + SHADER_VS_BYTE_OFF;
            out[n++] = nv_mthd_gen(false, 0x2040u, 1u);
            out[n++] = (1u << 0) | (1u << 4);
            out[n++] = nv_mthd_gen(false, 0x2054u, 2u);
            out[n++] = (uint32_t)(vs_gpu >> 32); out[n++] = (uint32_t)vs_gpu;
            out[n++] = nv_mthd_gen(false, 0x2140u, 1u);
            out[n++] = (1u << 0) | (5u << 4);
            out[n++] = nv_mthd_gen(false, 0x2154u, 2u);
            out[n++] = (uint32_t)(op->shader_gpu >> 32); out[n++] = (uint32_t)op->shader_gpu;
        } else {
            out[n++] = nv_mthd_gen(false, 0x1608u, 2u);
            out[n++] = (uint32_t)(op->shader_gpu >> 32); out[n++] = (uint32_t)op->shader_gpu;
            out[n++] = nv_mthd_gen(false, 0x2040u, 2u);
            out[n++] = (1u << 0) | (1u << 4);
            out[n++] = SHADER_VS_BYTE_OFF;
            out[n++] = nv_mthd_gen(false, 0x2140u, 2u);
            out[n++] = (1u << 0) | (5u << 4);
            out[n++] = 0u;
        }
        out[n++] = nv_mthd_gen(false, 0x1C00u, 1u);
        out[n++] = (1u << 12) | VERTEX_STRIDE_BYTES;
        out[n++] = nv_mthd_gen(false, 0x1C04u, 2u);
        out[n++] = (uint32_t)(vb_gpu >> 32); out[n++] = (uint32_t)vb_gpu;
        out[n++] = nv_mthd_gen(false, 0x1F00u, 2u); /* P172: NV9097_SET_VERTEX_STREAM_LIMIT_A_A/B(0) */
        out[n++] = (uint32_t)(vb_limit >> 32); out[n++] = (uint32_t)vb_limit;
        out[n++] = nv_mthd_gen(false, 0x1618u, 1u); out[n++] = 4u;
        out[n++] = nv_mthd_gen(false, 0x0D74u, 2u); out[n++] = 0u; out[n++] = 3u;
        out[n++] = nv_mthd_gen(false, 0x1614u, 1u); out[n++] = 0u;
    }

    /* SET_REPORT_SEMAPHORE / QUERY_ADDRESS_HIGH..QUERY_GET (0x1B00, 4 DW) */
    out[n++] = nv_mthd_gen(is_tesla, 0x1B00u, 4u);
    out[n++] = (uint32_t)(op->fence_gpu >> 32);
    out[n++] = (uint32_t)op->fence_gpu;
    out[n++] = op->fence_value;
    out[n++] = (0u << 0) | (1u << 4) | (0xFu << 12) | (1u << 28);
    return n;
}

size_t bare_gpu_encode_triangle(const BareGpuProfile *prof, const BareGpuTriOp *op,
                                uint32_t *out_dwords, size_t max_dwords)
{
    if (!prof || !tri_op_valid(op) || !out_dwords || !max_dwords)
        return 0;
    if ((op->tex_flags & WGPU_TEXTURE_FOG) &&
        (prof->vendor != BARE_GPU_VENDOR_INTEL || prof->arch != BARE_GPU_INTEL_GEN9)) return 0;
    switch (prof->vendor) {
    case BARE_GPU_VENDOR_INTEL:  return encode_intel_3d(prof, op, NULL, 1u, out_dwords, max_dwords);
    case BARE_GPU_VENDOR_AMD:    return encode_amd_3d(prof, op, NULL, 1u, out_dwords, max_dwords);
    case BARE_GPU_VENDOR_NVIDIA: return encode_nvidia_3d(prof, op, out_dwords, max_dwords);
    default: return 0;
    }
}

_Static_assert(STATE_VB_OFF + BARE_GEN9_FOG_LIMIT * 3u * 44u <= 4096u, "fog vertex overflow");
_Static_assert(STATE_VB_OFF + BARE_GEN9_TRI_LIMIT * 3u * VERTEX_STRIDE_BYTES <= 4096u,
               "Gen9 triangle list exceeds the mapped state page");
size_t bare_gpu_encode_gen9_list(const BareGpuProfile *prof, const BareGpuTriOp *op,
                                 const BareGpuVertex3D *more, unsigned count,
                                 uint32_t *out, size_t max_dwords)
{
    if (prof && prof->vendor == BARE_GPU_VENDOR_AMD && prof->arch == BARE_GPU_AMD_GCN2 &&
        prof->fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI && tri_op_valid(op) && out && more &&
        count >= 2u && count <= BARE_GEN9_TRI_LIMIT && (op->flags & BARE_GPU_3D_TEXTURE) &&
        !(op->tex_flags & WGPU_TEXTURE_FOG))
        return encode_amd_3d(prof, op, more, count, out, max_dwords);
    if (!prof || prof->vendor != BARE_GPU_VENDOR_INTEL || prof->arch != BARE_GPU_INTEL_GEN9 ||
        !tri_op_valid(op) || !out || !more || count < 2u || count > BARE_GEN9_TRI_LIMIT)
        return 0;
    return encode_intel_3d(prof, op, more, count, out, max_dwords);
}
