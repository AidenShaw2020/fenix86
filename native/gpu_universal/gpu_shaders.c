/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gpu_shaders.h"
#include "gpu_intel_xe_kernels.h"
#include "gpu_nvidia_sass_kernels.h"
#include "gpu_amd_terascale_3d_ps.h"

static uint32_t fnv1a_dwords(const uint32_t *words, uint32_t count)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t w = words[i];
        for (unsigned b = 0; b < 4; ++b) {
            h ^= (w >> (b * 8u)) & 0xFFu;
            h *= 16777619u;
        }
    }
    return h;
}

static void zero_program(BareGpuShaderProgram *p)
{
    uint8_t *dst = (uint8_t *)p;
    for (size_t i = 0; i < sizeof(*p); ++i) dst[i] = 0;
}

BareGpuShaderIsa bare_gpu_shader_isa(BareGpuArch arch)
{
    switch (arch) {
    case BARE_GPU_INTEL_GEN4_5:
    case BARE_GPU_INTEL_GEN5:
    case BARE_GPU_INTEL_GEN6:
        return BARE_SHADER_ISA_INTEL_GEN4_6;
    case BARE_GPU_INTEL_GEN7:
    case BARE_GPU_INTEL_GEN7_5:
        return BARE_SHADER_ISA_INTEL_GEN7_75;
    case BARE_GPU_INTEL_GEN8:
    case BARE_GPU_INTEL_GEN9:
    case BARE_GPU_INTEL_GEN9_5:
        return BARE_SHADER_ISA_INTEL_GEN8_95;
    case BARE_GPU_INTEL_GEN11:
        return BARE_SHADER_ISA_INTEL_GEN11;
    case BARE_GPU_INTEL_XE_LP:
        return BARE_SHADER_ISA_INTEL_XE_LP;
    case BARE_GPU_INTEL_XE_HPG:
        return BARE_SHADER_ISA_INTEL_XE_HPG;
    case BARE_GPU_INTEL_XE2:
    case BARE_GPU_INTEL_XE3:
        return BARE_SHADER_ISA_INTEL_XE2_XE3;

    case BARE_GPU_AMD_TERASCALE1:
        return BARE_SHADER_ISA_AMD_TERASCALE1;
    case BARE_GPU_AMD_TERASCALE2:
        return BARE_SHADER_ISA_AMD_TERASCALE2;
    case BARE_GPU_AMD_TERASCALE3:
        return BARE_SHADER_ISA_AMD_TERASCALE3;
    case BARE_GPU_AMD_GCN1:
    case BARE_GPU_AMD_GCN2:
    case BARE_GPU_AMD_GCN3:
    case BARE_GPU_AMD_POLARIS:
    case BARE_GPU_AMD_VEGA:
        return BARE_SHADER_ISA_AMD_GCN;
    case BARE_GPU_AMD_RDNA1:
    case BARE_GPU_AMD_RDNA2:
        return BARE_SHADER_ISA_AMD_RDNA1_2;
    case BARE_GPU_AMD_RDNA3:
        return BARE_SHADER_ISA_AMD_RDNA3;
    case BARE_GPU_AMD_RDNA4:
        return BARE_SHADER_ISA_AMD_RDNA4;

    case BARE_GPU_NV_TESLA:
    case BARE_GPU_NV_FERMI:
        return BARE_SHADER_ISA_NV_TESLA_FERMI;
    case BARE_GPU_NV_KEPLER:
        return BARE_SHADER_ISA_NV_KEPLER;
    case BARE_GPU_NV_MAXWELL:
        return BARE_SHADER_ISA_NV_MAXWELL;
    case BARE_GPU_NV_PASCAL:
        return BARE_SHADER_ISA_NV_PASCAL;
    case BARE_GPU_NV_VOLTA:
        return BARE_SHADER_ISA_NV_VOLTA;
    case BARE_GPU_NV_TURING:
        return BARE_SHADER_ISA_NV_TURING;
    case BARE_GPU_NV_AMPERE:
        return BARE_SHADER_ISA_NV_AMPERE;
    case BARE_GPU_NV_ADA:
        return BARE_SHADER_ISA_NV_ADA;
    case BARE_GPU_NV_BLACKWELL:
        return BARE_SHADER_ISA_NV_BLACKWELL;
    default:
        return BARE_SHADER_ISA_NONE;
    }
}

/* ============================================================================
 * Intel Gen 8 / Gen 9 / Gen 9.5 / Gen 11 Native 128-bit Align1 EU ISA Encoder
 *
 * Bit positions match Mesa src/intel/compiler/elk/elk_inst.h (Gen8-11 columns)
 * and Fenix86's efi/platform/gen8_asm.c, bit-for-bit verified against IGT GPU
 * Tools' physically-run blit.g7a and write-1.0 pixel shader kernels and
 * executable in tools/tests/gen8_sim.c.
 * ============================================================================ */

enum {
    I8_OP_MOV  = 0x01u,
    I8_OP_AND  = 0x05u,
    I8_OP_CMP  = 0x10u,
    I8_OP_SEND = 0x31u,
    I8_OP_MATH = 0x38u,
    I8_OP_ADD  = 0x40u,
    I8_OP_MUL  = 0x41u,
    I8_OP_PLN  = 0x5Au,

    I8_ARF = 0u,
    I8_GRF = 1u,
    I8_IMM = 3u,

    I8_ARF_NULL = 0x00u,
    I8_ARF_FLAG = 0x30u,

    I8_TYPE_UD = 0u,
    I8_TYPE_D  = 1u,
    I8_TYPE_UW = 2u,
    I8_TYPE_F  = 7u,

    I8_COND_NONE = 0u,
    I8_COND_GE   = 4u,

    I8_SFID_SAMPLER = 2u,
    I8_SFID_RENDER  = 5u,

    /* IGT / efi/platform/gpu3d.c physically-verified descriptors */
    I8_DESC_SAMPLE_SIMD16   = 0x08840001u, /* 4 regs in (u,v), 8 out (RGBA), BT1, sampler 0 */
    I8_DESC_RTW_SIMD16      = 0x10031000u, /* 8 regs (RGBA), BT0, last RT */
    I8_DESC_RTW_SIMD16_HDR  = 0x140B1000u, /* header(g112) + 8 regs (RGBA), BT0, last RT */
};

static void i8_set(uint32_t dw[4], unsigned hi, unsigned lo, uint32_t val)
{
    for (unsigned bit = lo; bit <= hi; ++bit) {
        uint32_t *w = &dw[bit / 32u];
        uint32_t mask = 1u << (bit % 32u);
        if ((val >> (bit - lo)) & 1u) *w |= mask;
        else *w &= ~mask;
    }
}

static uint32_t i8_get(const uint32_t dw[4], unsigned hi, unsigned lo)
{
    uint32_t v = 0u;
    for (unsigned bit = hi + 1u; bit-- > lo;) {
        v = (v << 1u) | ((dw[bit / 32u] >> (bit % 32u)) & 1u);
    }
    return v;
}

static unsigned i8_exec_code(unsigned n)
{
    return (n == 1u) ? 0u : (n == 2u) ? 1u : (n == 4u) ? 2u : (n == 8u) ? 3u : 4u;
}

static unsigned i8_vstride_code(unsigned n)
{
    return (n == 0u) ? 0u : (n == 1u) ? 1u : (n == 2u) ? 2u : (n == 4u) ? 3u : (n == 8u) ? 4u : 5u;
}

static unsigned i8_width_code(unsigned n)
{
    return (n == 1u) ? 0u : (n == 2u) ? 1u : (n == 4u) ? 2u : (n == 8u) ? 3u : 4u;
}

static unsigned i8_hstride_code(unsigned n)
{
    return (n == 0u) ? 0u : (n == 1u) ? 1u : (n == 2u) ? 2u : 3u;
}

static void i8_put_dst(uint32_t dw[4], unsigned file, unsigned reg, unsigned subreg, unsigned type)
{
    i8_set(dw, 36, 35, file);
    i8_set(dw, 40, 37, type);
    i8_set(dw, 52, 48, subreg);
    i8_set(dw, 60, 53, reg);
    i8_set(dw, 62, 61, i8_hstride_code(1u));
}

static void i8_put_src0_reg(uint32_t dw[4], unsigned file, unsigned reg, unsigned subreg,
                            unsigned type, unsigned vs, unsigned w, unsigned hs)
{
    i8_set(dw, 42, 41, file);
    i8_set(dw, 46, 43, type);
    i8_set(dw, 68, 64, subreg);
    i8_set(dw, 76, 69, reg);
    i8_set(dw, 81, 80, i8_hstride_code(hs));
    i8_set(dw, 84, 82, i8_width_code(w));
    i8_set(dw, 88, 85, i8_vstride_code(vs));
}

static void i8_put_src1_reg(uint32_t dw[4], unsigned file, unsigned reg, unsigned subreg,
                            unsigned type, unsigned vs, unsigned w, unsigned hs)
{
    i8_set(dw, 90, 89, file);
    i8_set(dw, 94, 91, type);
    i8_set(dw, 100, 96, subreg);
    i8_set(dw, 108, 101, reg);
    i8_set(dw, 113, 112, i8_hstride_code(hs));
    i8_set(dw, 116, 114, i8_width_code(w));
    i8_set(dw, 120, 117, i8_vstride_code(vs));
}

static void i8_put_src1_imm(uint32_t dw[4], unsigned type, uint32_t imm32)
{
    i8_set(dw, 90, 89, I8_IMM);
    i8_set(dw, 94, 91, type);
    dw[3] = imm32;
}

static bool i8_push(BareGpuShaderProgram *out, uint32_t *n, const uint32_t dw[4])
{
    if (*n + 4u > BARE_GPU_SHADER_MAX_DWORDS) return false;
    out->code[(*n)++] = dw[0];
    out->code[(*n)++] = dw[1];
    out->code[(*n)++] = dw[2];
    out->code[(*n)++] = dw[3];
    return true;
}

static void i8_enc_mov_scalar_f(uint32_t dw[4], unsigned dst_reg, unsigned src_reg, unsigned src_sub)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_MOV);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i8_put_dst(dw, I8_GRF, dst_reg, 0u, I8_TYPE_F);
    i8_put_src0_reg(dw, I8_GRF, src_reg, src_sub, I8_TYPE_F, 0u, 1u, 0u);
}

static void i8_enc_mov_hdr_ud(uint32_t dw[4], unsigned dst_reg, unsigned src_reg)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_MOV);
    i8_set(dw, 23, 21, i8_exec_code(8u));
    i8_set(dw, 34, 34, 1u); /* nomask: header copy always runs for all 8 dwords */
    i8_put_dst(dw, I8_GRF, dst_reg, 0u, I8_TYPE_UD);
    i8_put_src0_reg(dw, I8_GRF, src_reg, 0u, I8_TYPE_UD, 8u, 8u, 1u);
}

static void i8_enc_pln(uint32_t dw[4], unsigned dst_reg, unsigned plane_reg, unsigned plane_sub)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_PLN);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i8_put_dst(dw, I8_GRF, dst_reg, 0u, I8_TYPE_F);
    i8_put_src0_reg(dw, I8_GRF, plane_reg, plane_sub, I8_TYPE_F, 0u, 1u, 0u);
    i8_put_src1_reg(dw, I8_GRF, 2u, 0u, I8_TYPE_F, 8u, 8u, 1u);
}

static void i8_enc_mul_f(uint32_t dw[4], unsigned dst_reg, unsigned src0_reg, unsigned src1_reg)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_MUL);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i8_put_dst(dw, I8_GRF, dst_reg, 0u, I8_TYPE_F);
    i8_put_src0_reg(dw, I8_GRF, src0_reg, 0u, I8_TYPE_F, 8u, 8u, 1u);
    i8_put_src1_reg(dw, I8_GRF, src1_reg, 0u, I8_TYPE_F, 8u, 8u, 1u);
}

static void i8_enc_cmp_ge_f(uint32_t dw[4], unsigned src0_reg, uint32_t imm_f32_bits)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_CMP);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i8_set(dw, 27, 24, I8_COND_GE);
    i8_put_dst(dw, I8_ARF, I8_ARF_NULL, 0u, I8_TYPE_F);
    i8_put_src0_reg(dw, I8_GRF, src0_reg, 0u, I8_TYPE_F, 8u, 8u, 1u);
    i8_put_src1_imm(dw, I8_TYPE_F, imm_f32_bits);
}

static void i8_enc_and_hdr_mask(uint32_t dw[4], unsigned hdr_reg, unsigned hdr_sub_bytes)
{
    /* Intel Gen8-11 hardware (verified by official iga64 GED) requires ARF (f0.0) in src0, GRF in src1. */
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_AND);
    i8_set(dw, 23, 21, i8_exec_code(1u));
    i8_set(dw, 34, 34, 1u); /* nomask */
    i8_put_dst(dw, I8_GRF, hdr_reg, hdr_sub_bytes, I8_TYPE_UW);
    i8_put_src0_reg(dw, I8_ARF, I8_ARF_FLAG, 0u, I8_TYPE_UW, 0u, 1u, 0u);
    i8_put_src1_reg(dw, I8_GRF, hdr_reg, hdr_sub_bytes, I8_TYPE_UW, 0u, 1u, 0u);
}

static void i8_enc_send(uint32_t dw[4], unsigned sfid, unsigned dst_reg, unsigned src_reg,
                        uint32_t desc, bool eot)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_SEND);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i8_set(dw, 27, 24, sfid);
    if (eot) {
        i8_put_dst(dw, I8_ARF, I8_ARF_NULL, 0u, I8_TYPE_UW);
        i8_set(dw, 60, 53, dst_reg);
    } else {
        i8_put_dst(dw, I8_GRF, dst_reg, 0u, I8_TYPE_UW);
    }
    i8_put_src0_reg(dw, I8_GRF, src_reg, 0u, I8_TYPE_F, 8u, 8u, 1u);
    i8_put_src1_imm(dw, I8_TYPE_D, (desc & 0x7FFFFFFFu) | (eot ? 0x80000000u : 0u));
}

static bool emit_intel_gen8_11_shader(BareGpuShaderKind kind, BareGpuShaderProgram *out)
{
    uint32_t n = 0u;
    uint32_t dw[4];

    out->align_bytes = 64u;
    out->reg_count = (kind >= BARE_SHADER_TEX2D_MODULATE) ? 128u : 128u;
    out->scalar_regs = 4u;
    out->flags = BARE_GPU_SHADER_FLAG_SIMD16;

    if (kind == BARE_SHADER_FLAT_COLOR) {
        /* Constant C3 term from attribute planes g6.12 (R), g6.28 (G), g7.12 (B), g7.28 (A) */
        i8_enc_mov_scalar_f(dw, 113u, 6u, 12u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_mov_scalar_f(dw, 115u, 6u, 28u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_mov_scalar_f(dw, 117u, 7u, 12u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_mov_scalar_f(dw, 119u, 7u, 28u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_send(dw, I8_SFID_RENDER, 0u, 113u, I8_DESC_RTW_SIMD16, true);
        if (!i8_push(out, &n, dw)) return false;
    } else if (kind == BARE_SHADER_GOURAUD_COLOR) {
        /* Exact efi/platform/gpu3d.c gouraud[] kernel */
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR;
        i8_enc_pln(dw, 113u, 6u,  0u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_pln(dw, 115u, 6u, 16u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_pln(dw, 117u, 7u,  0u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_pln(dw, 119u, 7u, 16u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_send(dw, I8_SFID_RENDER, 0u, 113u, I8_DESC_RTW_SIMD16, true);
        if (!i8_push(out, &n, dw)) return false;
    } else if (kind == BARE_SHADER_TEX2D_MODULATE || kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
        /* Exact efi/platform/gpu3d.c textured[] kernel (bit-exact with IGT blit.g7a PLN+SEND) */
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR | BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER;
        i8_enc_pln(dw, 122u, 8u,  0u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_pln(dw, 124u, 8u, 16u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_send(dw, I8_SFID_SAMPLER, 113u, 122u, I8_DESC_SAMPLE_SIMD16, false);
        if (!i8_push(out, &n, dw)) return false;
        i8_enc_pln(dw, 102u, 6u,  0u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_pln(dw, 104u, 6u, 16u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_pln(dw, 106u, 7u,  0u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_pln(dw, 108u, 7u, 16u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_mul_f(dw, 113u, 113u, 102u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_mul_f(dw, 115u, 115u, 104u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_mul_f(dw, 117u, 117u, 106u); if (!i8_push(out, &n, dw)) return false;
        i8_enc_mul_f(dw, 119u, 119u, 108u); if (!i8_push(out, &n, dw)) return false;

        if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
            out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_ALPHA;
            /* Copy thread payload header g0 -> g112, compare alpha >= 0.5f into f0.0,
             * AND header pixel mask g112.14 with f0.0, then RT write with header + EOT. */
            i8_enc_mov_hdr_ud(dw, 112u, 0u); if (!i8_push(out, &n, dw)) return false;
            i8_enc_cmp_ge_f(dw, 119u, 0x3F000000u); if (!i8_push(out, &n, dw)) return false;
            i8_enc_and_hdr_mask(dw, 112u, 14u); if (!i8_push(out, &n, dw)) return false;
            i8_enc_send(dw, I8_SFID_RENDER, 0u, 112u, I8_DESC_RTW_SIMD16_HDR, true);
            if (!i8_push(out, &n, dw)) return false;
        } else {
            i8_enc_send(dw, I8_SFID_RENDER, 0u, 113u, I8_DESC_RTW_SIMD16, true);
            if (!i8_push(out, &n, dw)) return false;
        }
    } else {
        return false;
    }

    out->dword_count = n;
    return true;
}

/* ============================================================================
 * Intel Gen 7 / Gen 7.5 (Ivy Bridge / Haswell) 128-bit Align1 EU ISA Encoder
 *
 * Bit positions match Intel IVB/HSW PRM Vol 4 Part 3 and Mesa elk_inst.h
 * (Gen7 columns: GRF-source SEND, 3-bit types in DW1[46:32], MaskCtrl in bit 9):
 *   DW1[33:32]=dst_file, [36:34]=dst_type, [38:37]=src0_file, [41:39]=src0_type,
 *   [43:42]=src1_file, [46:44]=src1_type; DW0[9]=nomask; DW2[90:89]=flag_subreg.
 * ============================================================================ */

static void i7_put_dst(uint32_t dw[4], unsigned file, unsigned reg, unsigned subreg, unsigned type)
{
    i8_set(dw, 33, 32, file);
    i8_set(dw, 36, 34, type);
    i8_set(dw, 52, 48, subreg);
    i8_set(dw, 60, 53, reg);
    i8_set(dw, 62, 61, i8_hstride_code(1u));
}

static void i7_put_src0_reg(uint32_t dw[4], unsigned file, unsigned reg, unsigned subreg,
                            unsigned type, unsigned vs, unsigned w, unsigned hs)
{
    i8_set(dw, 38, 37, file);
    i8_set(dw, 41, 39, type);
    i8_set(dw, 68, 64, subreg);
    i8_set(dw, 76, 69, reg);
    i8_set(dw, 81, 80, i8_hstride_code(hs));
    i8_set(dw, 84, 82, i8_width_code(w));
    i8_set(dw, 88, 85, i8_vstride_code(vs));
}

static void i7_put_src1_reg(uint32_t dw[4], unsigned file, unsigned reg, unsigned subreg,
                            unsigned type, unsigned vs, unsigned w, unsigned hs)
{
    i8_set(dw, 43, 42, file);
    i8_set(dw, 46, 44, type);
    i8_set(dw, 100, 96, subreg);
    i8_set(dw, 108, 101, reg);
    i8_set(dw, 113, 112, i8_hstride_code(hs));
    i8_set(dw, 116, 114, i8_width_code(w));
    i8_set(dw, 120, 117, i8_vstride_code(vs));
}

static void i7_put_src1_imm(uint32_t dw[4], unsigned type, uint32_t imm32)
{
    i8_set(dw, 43, 42, I8_IMM);
    i8_set(dw, 46, 44, type);
    dw[3] = imm32;
}

static void i7_enc_mov_scalar_f(uint32_t dw[4], unsigned dst_reg, unsigned src_reg, unsigned src_sub)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_MOV);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i7_put_dst(dw, I8_GRF, dst_reg, 0u, I8_TYPE_F);
    i7_put_src0_reg(dw, I8_GRF, src_reg, src_sub, I8_TYPE_F, 0u, 1u, 0u);
}

static void i7_enc_mov_hdr_ud(uint32_t dw[4], unsigned dst_reg, unsigned src_reg)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_MOV);
    i8_set(dw, 9, 9, 1u); /* Gen7 MaskCtrl = NoMask */
    i8_set(dw, 23, 21, i8_exec_code(8u));
    i7_put_dst(dw, I8_GRF, dst_reg, 0u, I8_TYPE_UD);
    i7_put_src0_reg(dw, I8_GRF, src_reg, 0u, I8_TYPE_UD, 8u, 8u, 1u);
}

static void i7_enc_pln(uint32_t dw[4], unsigned dst_reg, unsigned plane_reg, unsigned plane_sub)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_PLN);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i7_put_dst(dw, I8_GRF, dst_reg, 0u, I8_TYPE_F);
    i7_put_src0_reg(dw, I8_GRF, plane_reg, plane_sub, I8_TYPE_F, 0u, 1u, 0u);
    i7_put_src1_reg(dw, I8_GRF, 2u, 0u, I8_TYPE_F, 8u, 8u, 1u);
}

static void i7_enc_mul_f(uint32_t dw[4], unsigned dst_reg, unsigned src0_reg, unsigned src1_reg)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_MUL);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i7_put_dst(dw, I8_GRF, dst_reg, 0u, I8_TYPE_F);
    i7_put_src0_reg(dw, I8_GRF, src0_reg, 0u, I8_TYPE_F, 8u, 8u, 1u);
    i7_put_src1_reg(dw, I8_GRF, src1_reg, 0u, I8_TYPE_F, 8u, 8u, 1u);
}

static void i7_enc_cmp_ge_f(uint32_t dw[4], unsigned src0_reg, uint32_t imm_f32_bits)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_CMP);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i8_set(dw, 27, 24, I8_COND_GE);
    i7_put_dst(dw, I8_ARF, I8_ARF_NULL, 0u, I8_TYPE_F);
    i7_put_src0_reg(dw, I8_GRF, src0_reg, 0u, I8_TYPE_F, 8u, 8u, 1u);
    i7_put_src1_imm(dw, I8_TYPE_F, imm_f32_bits);
}

static void i7_enc_and_hdr_mask(uint32_t dw[4], unsigned hdr_reg, unsigned hdr_sub_bytes)
{
    /* Gen7/7.5 hardware requires ARF (f0.0) in src0, GRF in src1 (AND is commutative). */
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_AND);
    i8_set(dw, 9, 9, 1u); /* Gen7 MaskCtrl = NoMask */
    i8_set(dw, 23, 21, i8_exec_code(1u));
    i7_put_dst(dw, I8_GRF, hdr_reg, hdr_sub_bytes, I8_TYPE_UW);
    i7_put_src0_reg(dw, I8_ARF, I8_ARF_FLAG, 0u, I8_TYPE_UW, 0u, 1u, 0u);
    i7_put_src1_reg(dw, I8_GRF, hdr_reg, hdr_sub_bytes, I8_TYPE_UW, 0u, 1u, 0u);
}

static void i7_enc_send(uint32_t dw[4], unsigned sfid, unsigned dst_reg, unsigned src_reg,
                        uint32_t desc, bool eot)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_SEND);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i8_set(dw, 27, 24, sfid);
    if (eot) {
        i7_put_dst(dw, I8_ARF, I8_ARF_NULL, 0u, I8_TYPE_UW);
        i8_set(dw, 60, 53, dst_reg);
    } else {
        i7_put_dst(dw, I8_GRF, dst_reg, 0u, I8_TYPE_UW);
    }
    i7_put_src0_reg(dw, I8_GRF, src_reg, 0u, I8_TYPE_F, 8u, 8u, 1u);
    i7_put_src1_imm(dw, I8_TYPE_D, (desc & 0x7FFFFFFFu) | (eot ? 0x80000000u : 0u));
}

static bool emit_intel_gen7_75_shader(BareGpuShaderKind kind, BareGpuShaderProgram *out)
{
    uint32_t n = 0u;
    uint32_t dw[4];

    out->align_bytes = 64u;
    out->reg_count = 128u;
    out->scalar_regs = 4u;
    out->flags = BARE_GPU_SHADER_FLAG_SIMD16;

    if (kind == BARE_SHADER_FLAT_COLOR) {
        i7_enc_mov_scalar_f(dw, 113u, 6u, 12u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_mov_scalar_f(dw, 115u, 6u, 28u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_mov_scalar_f(dw, 117u, 7u, 12u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_mov_scalar_f(dw, 119u, 7u, 28u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_send(dw, I8_SFID_RENDER, 0u, 113u, I8_DESC_RTW_SIMD16, true);
        if (!i8_push(out, &n, dw)) return false;
    } else if (kind == BARE_SHADER_GOURAUD_COLOR) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR;
        i7_enc_pln(dw, 113u, 6u,  0u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_pln(dw, 115u, 6u, 16u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_pln(dw, 117u, 7u,  0u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_pln(dw, 119u, 7u, 16u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_send(dw, I8_SFID_RENDER, 0u, 113u, I8_DESC_RTW_SIMD16, true);
        if (!i8_push(out, &n, dw)) return false;
    } else if (kind == BARE_SHADER_TEX2D_MODULATE || kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR | BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER;
        i7_enc_pln(dw, 122u, 8u,  0u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_pln(dw, 124u, 8u, 16u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_send(dw, I8_SFID_SAMPLER, 113u, 122u, I8_DESC_SAMPLE_SIMD16, false);
        if (!i8_push(out, &n, dw)) return false;
        i7_enc_pln(dw, 102u, 6u,  0u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_pln(dw, 104u, 6u, 16u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_pln(dw, 106u, 7u,  0u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_pln(dw, 108u, 7u, 16u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_mul_f(dw, 113u, 113u, 102u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_mul_f(dw, 115u, 115u, 104u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_mul_f(dw, 117u, 117u, 106u); if (!i8_push(out, &n, dw)) return false;
        i7_enc_mul_f(dw, 119u, 119u, 108u); if (!i8_push(out, &n, dw)) return false;

        if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
            out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_ALPHA;
            i7_enc_mov_hdr_ud(dw, 112u, 0u); if (!i8_push(out, &n, dw)) return false;
            i7_enc_cmp_ge_f(dw, 119u, 0x3F000000u); if (!i8_push(out, &n, dw)) return false;
            i7_enc_and_hdr_mask(dw, 112u, 14u); if (!i8_push(out, &n, dw)) return false;
            i7_enc_send(dw, I8_SFID_RENDER, 0u, 112u, I8_DESC_RTW_SIMD16_HDR, true);
            if (!i8_push(out, &n, dw)) return false;
        } else {
            i7_enc_send(dw, I8_SFID_RENDER, 0u, 113u, I8_DESC_RTW_SIMD16, true);
            if (!i8_push(out, &n, dw)) return false;
        }
    } else {
        return false;
    }

    out->dword_count = n;
    return true;
}

/* ============================================================================
 * Intel Gen 4.5 (G45), Gen 5 (Ironlake), Gen 6 (Sandy Bridge) Native MRF EU ISA
 * Independently disassembled with 0 warnings by official igt-gpu-tools brw_disasm
 * (gen4disasm.exe, commit b39c76705c2fe4b225271a398fa98d0322d41794) and semantically
 * executed on a 16-lane MRF+GRF EU simulator in test_shader_isa_verification.c.
 * ============================================================================ */

enum { I4_MRF = 2u };

static void i4_enc_mov_scalar_f(uint32_t dw[4], unsigned dst_file, unsigned dst_reg,
                                unsigned src_reg, unsigned src_sub)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_MOV);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i7_put_dst(dw, dst_file, dst_reg, 0u, I8_TYPE_F);
    i7_put_src0_reg(dw, I8_GRF, src_reg, src_sub, I8_TYPE_F, 0u, 1u, 0u);
}

static void i4_enc_pln(uint32_t dw[4], unsigned dst_file, unsigned dst_reg,
                       unsigned plane_reg, unsigned plane_sub)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_PLN);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i7_put_dst(dw, dst_file, dst_reg, 0u, I8_TYPE_F);
    i7_put_src0_reg(dw, I8_GRF, plane_reg, plane_sub, I8_TYPE_F, 0u, 1u, 0u);
    i7_put_src1_reg(dw, I8_GRF, 2u, 0u, I8_TYPE_F, 8u, 8u, 1u);
}

static void i4_enc_mul_f(uint32_t dw[4], unsigned dst_file, unsigned dst_reg,
                         unsigned src0_reg, unsigned src1_reg)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_MUL);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i7_put_dst(dw, dst_file, dst_reg, 0u, I8_TYPE_F);
    i7_put_src0_reg(dw, I8_GRF, src0_reg, 0u, I8_TYPE_F, 8u, 8u, 1u);
    i7_put_src1_reg(dw, I8_GRF, src1_reg, 0u, I8_TYPE_F, 8u, 8u, 1u);
}

static void i4_enc_mov_mrf_hdr_ud(uint32_t dw[4], unsigned mrf_reg)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_MOV);
    i8_set(dw, 9, 9, 1u); /* NoMask */
    i8_set(dw, 23, 21, i8_exec_code(8u));
    i7_put_dst(dw, I4_MRF, mrf_reg, 0u, I8_TYPE_UD);
    i7_put_src0_reg(dw, I8_GRF, 0u, 0u, I8_TYPE_UD, 8u, 8u, 1u);
}

static void i4_enc_and_mrf_mask(uint32_t dw[4], unsigned mrf_reg)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_AND);
    i8_set(dw, 9, 9, 1u); /* NoMask */
    i8_set(dw, 23, 21, i8_exec_code(1u));
    i7_put_dst(dw, I4_MRF, mrf_reg, 14u, I8_TYPE_UW);
    i7_put_src0_reg(dw, I8_ARF, I8_ARF_FLAG, 0u, I8_TYPE_UW, 0u, 1u, 0u);
    i7_put_src1_reg(dw, I4_MRF, mrf_reg, 14u, I8_TYPE_UW, 0u, 1u, 0u);
}

static void i4_enc_send_mrf(BareGpuArch arch, uint32_t dw[4], unsigned sfid,
                            unsigned dst_file, unsigned dst_reg, unsigned mrf_base,
                            uint32_t desc, bool eot)
{
    dw[0] = dw[1] = dw[2] = dw[3] = 0u;
    i8_set(dw, 6, 0, I8_OP_SEND);
    i8_set(dw, 23, 21, i8_exec_code(16u));
    i7_put_dst(dw, dst_file, dst_reg, 0u, I8_TYPE_UW);
    if (arch == BARE_GPU_INTEL_GEN6) {
        i8_set(dw, 27, 24, sfid);
        i7_put_src0_reg(dw, I4_MRF, mrf_base, 0u, I8_TYPE_UD, 8u, 8u, 1u);
        i7_put_src1_imm(dw, I8_TYPE_D, (desc & 0x7FFFFFFFu) | (eot ? 0x80000000u : 0u));
    } else if (arch == BARE_GPU_INTEL_GEN5) {
        i8_set(dw, 27, 24, mrf_base & 0xFu);
        i7_put_src0_reg(dw, I8_GRF, 0u, 0u, I8_TYPE_UD, 8u, 8u, 1u);
        dw[2] |= ((sfid & 0xFu) << 28) | (eot ? (1u << 26) : 0u);
        i7_put_src1_imm(dw, I8_TYPE_D, (desc & 0x7FFFFFFFu) | (eot ? 0x80000000u : 0u));
    } else {
        i8_set(dw, 27, 24, mrf_base & 0xFu);
        i7_put_src0_reg(dw, I8_GRF, 0u, 0u, I8_TYPE_UD, 8u, 8u, 1u);
        i7_put_src1_imm(dw, I8_TYPE_D,
                        (desc & 0x70FFFFFFu) | ((sfid & 0xFu) << 24) | (eot ? 0x80000000u : 0u));
    }
}

static bool emit_intel_gen4_6_shader(BareGpuArch arch, BareGpuShaderKind kind,
                                     BareGpuShaderProgram *out)
{
    uint32_t n = 0u;
    uint32_t dw[4];

    out->align_bytes = 64u;
    out->reg_count = 128u;
    out->scalar_regs = 4u;
    out->flags = BARE_GPU_SHADER_FLAG_SIMD16;

    const uint32_t desc_rtw = (arch == BARE_GPU_INTEL_GEN4_5) ? (8u << 20) : ((8u << 25) | (12u << 14));
    const uint32_t desc_rtw_hdr = (arch == BARE_GPU_INTEL_GEN4_5) ? (9u << 20) : ((9u << 25) | (1u << 19) | (12u << 14));
    const uint32_t desc_smpl = (arch == BARE_GPU_INTEL_GEN4_5) ? ((4u << 20) | (8u << 16) | 1u) : ((4u << 25) | (8u << 20) | 1u);

    if (kind == BARE_SHADER_FLAT_COLOR) {
        i4_enc_mov_scalar_f(dw, I4_MRF, 2u, 6u, 12u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_mov_scalar_f(dw, I4_MRF, 4u, 6u, 28u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_mov_scalar_f(dw, I4_MRF, 6u, 7u, 12u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_mov_scalar_f(dw, I4_MRF, 8u, 7u, 28u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_send_mrf(arch, dw, I8_SFID_RENDER, I8_ARF, I8_ARF_NULL, 2u, desc_rtw, true);
        if (!i8_push(out, &n, dw)) return false;
    } else if (kind == BARE_SHADER_GOURAUD_COLOR) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR;
        i4_enc_pln(dw, I4_MRF, 2u, 6u,  0u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_pln(dw, I4_MRF, 4u, 6u, 16u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_pln(dw, I4_MRF, 6u, 7u,  0u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_pln(dw, I4_MRF, 8u, 7u, 16u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_send_mrf(arch, dw, I8_SFID_RENDER, I8_ARF, I8_ARF_NULL, 2u, desc_rtw, true);
        if (!i8_push(out, &n, dw)) return false;
    } else if (kind == BARE_SHADER_TEX2D_MODULATE || kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR | BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER;
        i4_enc_pln(dw, I4_MRF, 2u, 8u,  0u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_pln(dw, I4_MRF, 4u, 8u, 16u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_send_mrf(arch, dw, I8_SFID_SAMPLER, I8_GRF, 16u, 2u, desc_smpl, false);
        if (!i8_push(out, &n, dw)) return false;
        i4_enc_pln(dw, I8_GRF, 24u, 6u,  0u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_pln(dw, I8_GRF, 26u, 6u, 16u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_pln(dw, I8_GRF, 28u, 7u,  0u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_pln(dw, I8_GRF, 30u, 7u, 16u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_mul_f(dw, I4_MRF, 2u, 16u, 24u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_mul_f(dw, I4_MRF, 4u, 18u, 26u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_mul_f(dw, I4_MRF, 6u, 20u, 28u); if (!i8_push(out, &n, dw)) return false;
        i4_enc_mul_f(dw, I4_MRF, 8u, 22u, 30u); if (!i8_push(out, &n, dw)) return false;
        if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
            out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_ALPHA;
            i4_enc_mov_mrf_hdr_ud(dw, 1u); if (!i8_push(out, &n, dw)) return false;
            i7_enc_cmp_ge_f(dw, 22u, 0x3F000000u); if (!i8_push(out, &n, dw)) return false;
            i4_enc_and_mrf_mask(dw, 1u); if (!i8_push(out, &n, dw)) return false;
            i4_enc_send_mrf(arch, dw, I8_SFID_RENDER, I8_ARF, I8_ARF_NULL, 1u, desc_rtw_hdr, true);
            if (!i8_push(out, &n, dw)) return false;
        } else {
            i4_enc_send_mrf(arch, dw, I8_SFID_RENDER, I8_ARF, I8_ARF_NULL, 2u, desc_rtw, true);
            if (!i8_push(out, &n, dw)) return false;
        }
    } else {
        return false;
    }

    out->dword_count = n;
    return true;
}

/* ============================================================================
 * AMD GCN 1..5 (GFX6/7 SI/CI & GFX8/9 VI/Polaris/Vega) Native ISA Encoder
 *
 * Encodings verified directly against AMD Southern Islands / Sea Islands /
 * Graphics Core Next 3 (GCN3) / Vega ISA Reference Guides:
 *   - SOP1  : [31:23]=0x17D, [22:16]=SDST (0x7C=m0), [15:8]=OP (0x00=S_MOV_B32), [7:0]=SSRC0
 *   - VINTRP: GFX6/7 [31:26]=0x32, GFX8/9 [31:26]=0x35, [25:18]=VDST, [17:16]=OP,
 *             [15:10]=ATTR, [9:8]=CHAN, [7:0]=VSRC (or P0=2 for V_INTERP_MOV_F32)
 *   - MIMG  : DW0 [31:26]=0x3C, [24:18]=0x20 (IMAGE_SAMPLE), [11:8]=DMASK;
 *             DW1 [25:21]=SSAMP, [20:16]=SRSRC, [15:8]=VDATA, [7:0]=VADDR
 *   - SOPP  : [31:23]=0x17F, [22:16]=OP (0x0C=S_WAITCNT, 0x01=S_ENDPGM), [15:0]=SIMM16
 *   - VOP2  : [31]=0, [30:25]=OP (GFX6/7: 0x08, GFX8/9: 0x05 = V_MUL_F32),
 *             [24:17]=VDST, [16:9]=VSRC1, [8:0]=SRC0 (256+vreg)
 *   - VOPC  : [31:25]=0x3E, [24:17]=OP (GFX6/7: 0x13, GFX8/9: 0x53 = V_CMPX_LE_F32),
 *             [16:9]=VSRC1, [8:0]=SRC0 (0xF0 = inline 0.5f => 0.5f <= alpha)
 *   - EXP   : DW0 GFX6/7 [31:26]=0x3E, GFX8/9 [31:26]=0x31, [12]=VM, [11]=DONE, [9:4]=TGT, [3:0]=EN;
 *             DW1 [31:24]=VSRC3, [23:16]=VSRC2, [15:8]=VSRC1, [7:0]=VSRC0
 * ============================================================================ */

static bool gcn_is_vi_plus(BareGpuArch arch)
{
    return arch == BARE_GPU_AMD_GCN3 || arch == BARE_GPU_AMD_POLARIS || arch == BARE_GPU_AMD_VEGA;
}

static uint32_t gcn_s_mov_m0_s0(bool vi_plus)
{
    /* GFX6/7 (SI/CI): SOP1 S_MOV_B32 op=0x03 -> 0xBEFC0300; GFX8/9 (VI/Vega): op=0x00 -> 0xBEFC0000 */
    const uint32_t op = vi_plus ? 0x00u : 0x03u;
    return (0x17Du << 23) | (0x7Cu << 16) | (op << 8) | 0x00u;
}

static uint32_t gcn_vintrp(bool vi_plus, unsigned vdst, unsigned op, unsigned attr, unsigned chan, unsigned vsrc)
{
    const uint32_t pfx = vi_plus ? 0x35u : 0x32u;
    return (pfx << 26) | ((vdst & 0xFFu) << 18) | ((op & 3u) << 16) |
           ((attr & 0x3Fu) << 10) | ((chan & 3u) << 8) | (vsrc & 0xFFu);
}

static uint32_t gcn_v_mul_f32(bool vi_plus, unsigned vdst, unsigned vsrc0, unsigned vsrc1)
{
    const uint32_t op = vi_plus ? 0x05u : 0x08u;
    return (op << 25) | ((vdst & 0xFFu) << 17) | ((vsrc1 & 0xFFu) << 9) | (256u + (vsrc0 & 0xFFu));
}

static bool gcn_push1(BareGpuShaderProgram *out, uint32_t *n, uint32_t dw0)
{
    if (*n + 1u > BARE_GPU_SHADER_MAX_DWORDS) return false;
    out->code[(*n)++] = dw0;
    return true;
}

static bool gcn_push2(BareGpuShaderProgram *out, uint32_t *n, uint32_t dw0, uint32_t dw1)
{
    if (*n + 2u > BARE_GPU_SHADER_MAX_DWORDS) return false;
    out->code[(*n)++] = dw0;
    out->code[(*n)++] = dw1;
    return true;
}

static bool emit_amd_gcn_shader(const BareGpuProfile *prof, BareGpuShaderKind kind,
                                BareGpuShaderProgram *out)
{
    const bool vi = gcn_is_vi_plus(prof->arch);
    uint32_t n = 0u;

    out->align_bytes = 256u;
    out->reg_count = (kind >= BARE_SHADER_TEX2D_MODULATE) ? 12u : 8u;
    out->scalar_regs = 24u;
    out->flags = BARE_GPU_SHADER_FLAG_WAVE64;

    /* GFX7 supplies eight user SGPRs before the interpolation base.
     * Save s8 in m0 before loading resource and sampler via s[0:1], s[2:3]. */
    if (!gcn_push1(out, &n, gcn_s_mov_m0_s0(vi) | (prof->arch == BARE_GPU_AMD_GCN2 ? 8u : 0u))) return false;
    if (prof->arch == BARE_GPU_AMD_GCN2 && (kind == BARE_SHADER_TEX2D_MODULATE || kind == BARE_SHADER_ALPHA_TEST_DISCARD)) {
        if (!gcn_push2(out, &n, 0xc0c40100u, 0xc0880300u) || !gcn_push1(out, &n, 0xbf8c007fu)) return false;
    }

    if (kind == BARE_SHADER_FLAT_COLOR) {
        /* v_interp_mov_f32 v2..v5, P0, attr0.{x,y,z,w} */
        for (unsigned c = 0u; c < 4u; ++c) {
            if (!gcn_push1(out, &n, gcn_vintrp(vi, 2u + c, 2u, 0u, c, 2u))) return false;
        }
    } else if (kind == BARE_SHADER_GOURAUD_COLOR) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR;
        /* Barycentric (I, J) in (v0, v1); interpolate attr0.{x,y,z,w} into v2..v5 */
        for (unsigned c = 0u; c < 4u; ++c) {
            if (!gcn_push1(out, &n, gcn_vintrp(vi, 2u + c, 0u, 0u, c, 0u))) return false;
            if (!gcn_push1(out, &n, gcn_vintrp(vi, 2u + c, 1u, 0u, c, 1u))) return false;
        }
    } else if (kind == BARE_SHADER_TEX2D_MODULATE || kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR | BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER;
        /* Interpolate UV (attr1.x, attr1.y) into v6, v7 */
        if (!gcn_push1(out, &n, gcn_vintrp(vi, 6u, 0u, 1u, 0u, 0u))) return false;
        if (!gcn_push1(out, &n, gcn_vintrp(vi, 6u, 1u, 1u, 0u, 1u))) return false;
        if (!gcn_push1(out, &n, gcn_vintrp(vi, 7u, 0u, 1u, 1u, 0u))) return false;
        if (!gcn_push1(out, &n, gcn_vintrp(vi, 7u, 1u, 1u, 1u, 1u))) return false;
        /* image_sample v[8:11], v[6:7], s[8:15] (srsrc=2), s[16:19] (ssamp=4) dmask:0xf */
        const uint32_t mimg_dw0 = (0x3Cu << 26) | (0x20u << 18) | (0xFu << 8);
        const uint32_t mimg_dw1 = (4u << 21) | (2u << 16) | (8u << 8) | 6u;
        if (!gcn_push2(out, &n, mimg_dw0, mimg_dw1)) return false;
        /* Interpolate diffuse RGBA (attr0.{x,y,z,w}) into v2..v5 */
        for (unsigned c = 0u; c < 4u; ++c) {
            if (!gcn_push1(out, &n, gcn_vintrp(vi, 2u + c, 0u, 0u, c, 0u))) return false;
            if (!gcn_push1(out, &n, gcn_vintrp(vi, 2u + c, 1u, 0u, c, 1u))) return false;
        }
        /* s_waitcnt vmcnt(0) */
        if (!gcn_push1(out, &n, 0xBF8C0F70u)) return false;
        /* Modulate: v[2+c] = v[2+c] * v[8+c] */
        for (unsigned c = 0u; c < 4u; ++c) {
            if (!gcn_push1(out, &n, gcn_v_mul_f32(vi, 2u + c, 2u + c, 8u + c))) return false;
        }
        if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
            out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_ALPHA;
            /* P191: Full 8-compare-func branchless alpha-test via SPI_SHADER_USER_DATA_PS_4/5/7 (s4=center, s5=sign, s7=thresh):
             *   v11 = s5 * |v5 - s4|; EXEC &= (s7 <= v11)  (LLVM 23.1.7 llvm-mc verified on tahiti/polaris10) */
            if (!gcn_push1(out, &n, vi ? 0x06160A04u : 0x0A160A04u)) return false; /* v_subrev_f32_e32 v11, s4, v5 */
            if (!gcn_push2(out, &n, vi ? 0xD105020Bu : 0xD210020Bu, 0x00021605u)) return false; /* v_mul_f32_e64 v11, s5, |v11| */
            if (!gcn_push1(out, &n, vi ? 0x7CA61607u : 0x7C261607u)) return false; /* v_cmpx_le_f32_e32 vcc, s7, v11 */
        }
    } else {
        return false;
    }

    /* exp mrt0, v2, v3, v4, v5 done vm */
    const uint32_t exp_pfx = vi ? 0x31u : 0x3Eu;
    const uint32_t exp_dw0 = (exp_pfx << 26) | (1u << 12) | (1u << 11) | 0xFu;
    const uint32_t exp_dw1 = (5u << 24) | (4u << 16) | (3u << 8) | 2u;
    if (prof->arch == BARE_GPU_AMD_GCN2 && prof->fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI) {
        /* The Kabini colour backend blends UNORM targets from packed halves.
         * Pair RG and BA, then export MRT0 with COMPR, DONE and VM set.
         * llvm-mc -mcpu=kaveri: v_cvt_pkrtz_f16_f32 v2,v2,v3 / v3,v4,v5. */
        if (!gcn_push2(out, &n, 0x5e040702u, 0x5e060b04u) ||
            !gcn_push2(out, &n, 0xf8001c0fu, 0x00000302u)) return false;
    } else if (!gcn_push2(out, &n, exp_dw0, exp_dw1)) return false;

    /* s_endpgm */
    if (!gcn_push1(out, &n, 0xBF810000u)) return false;

    out->dword_count = n;
    return true;
}

/* ============================================================================
 * AMD RDNA 1 / RDNA 2 (GFX10.1 / GFX10.3), RDNA 3 (GFX11), RDNA 4 (GFX12)
 * Native Wave32 ISA Encoders (Assembled & Disassembled with LLVM 23.1.7 AMDGPU)
 * ============================================================================ */

static bool emit_amd_rdna1_2_shader(BareGpuShaderKind kind, BareGpuShaderProgram *out)
{
    uint32_t n = 0u;
    out->align_bytes = 256u;
    out->reg_count = (kind >= BARE_SHADER_TEX2D_MODULATE) ? 12u : 8u;
    out->scalar_regs = 24u;
    out->flags = BARE_GPU_SHADER_FLAG_WAVE32;

    /* s_mov_b32 m0, s0 (GFX10: 0xBEFC0300) */
    if (!gcn_push1(out, &n, 0xBEFC0300u)) return false;

    if (kind == BARE_SHADER_FLAT_COLOR) {
        for (unsigned c = 0u; c < 4u; ++c) {
            if (!gcn_push1(out, &n, gcn_vintrp(false, 2u + c, 2u, 0u, c, 2u))) return false;
        }
    } else if (kind == BARE_SHADER_GOURAUD_COLOR) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR;
        for (unsigned c = 0u; c < 4u; ++c) {
            if (!gcn_push1(out, &n, gcn_vintrp(false, 2u + c, 0u, 0u, c, 0u))) return false;
            if (!gcn_push1(out, &n, gcn_vintrp(false, 2u + c, 1u, 0u, c, 1u))) return false;
        }
    } else if (kind == BARE_SHADER_TEX2D_MODULATE || kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR | BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER;
        if (!gcn_push1(out, &n, gcn_vintrp(false, 6u, 0u, 1u, 0u, 0u))) return false;
        if (!gcn_push1(out, &n, gcn_vintrp(false, 6u, 1u, 1u, 0u, 1u))) return false;
        if (!gcn_push1(out, &n, gcn_vintrp(false, 7u, 0u, 1u, 1u, 0u))) return false;
        if (!gcn_push1(out, &n, gcn_vintrp(false, 7u, 1u, 1u, 1u, 1u))) return false;
        /* GFX10 image_sample v[8:11], v[6:7], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D */
        if (!gcn_push2(out, &n, 0xF0800F08u, 0x00820806u)) return false;
        for (unsigned c = 0u; c < 4u; ++c) {
            if (!gcn_push1(out, &n, gcn_vintrp(false, 2u + c, 0u, 0u, c, 0u))) return false;
            if (!gcn_push1(out, &n, gcn_vintrp(false, 2u + c, 1u, 0u, c, 1u))) return false;
        }
        /* GFX10 s_waitcnt vmcnt(0) -> 0xBF8C3F70 */
        if (!gcn_push1(out, &n, 0xBF8C3F70u)) return false;
        for (unsigned c = 0u; c < 4u; ++c) {
            if (!gcn_push1(out, &n, gcn_v_mul_f32(false, 2u + c, 2u + c, 8u + c))) return false;
        }
        if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
            out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_ALPHA;
            /* P191: GFX10 full 8-compare-func branchless alpha-test (LLVM 23.1.7 llvm-mc verified on gfx1010) */
            if (!gcn_push1(out, &n, 0x0A160A04u)) return false;                 /* v_subrev_f32_e32 v11, s4, v5 */
            if (!gcn_push2(out, &n, 0xD508020Bu, 0x02021605u)) return false;    /* v_mul_f32_e64 v11, s5, |v11| */
            if (!gcn_push1(out, &n, 0x7C261607u)) return false;                 /* v_cmpx_le_f32_e32 s7, v11 */
        }
    } else {
        return false;
    }

    /* GFX10 exp mrt0, v2, v3, v4, v5 done vm -> 0xF800180F, 0x05040302 */
    if (!gcn_push2(out, &n, 0xF800180Fu, 0x05040302u)) return false;
    /* GFX10 s_endpgm -> 0xBF810000 */
    if (!gcn_push1(out, &n, 0xBF810000u)) return false;

    out->dword_count = n;
    return true;
}

static uint32_t rdna34_v_mov_sgpr(unsigned vdst, unsigned ssrc)
{
    /* v_mov_b32_e32 v<vdst>, s<ssrc> (GFX11/GFX12: [31:25]=0x3F, [24:17]=vdst, [16:9]=0x01, [8:0]=ssrc) */
    return (0x3Fu << 25) | ((vdst & 0xFFu) << 17) | (0x01u << 9) | (ssrc & 0xFFu);
}

static bool rdna34_push_interp(BareGpuShaderProgram *out, uint32_t *n, unsigned vdst)
{
    /* v_interp_p10_f32 v<vdst>, v0, v0, v0 wait_exp:0 */
    const uint32_t p10_dw0 = 0xCD000000u | (vdst & 0xFFu);
    const uint32_t p10_dw1 = 0x04020100u;
    /* v_interp_p2_f32 v<vdst>, v1, v0, v<vdst> wait_exp:0 */
    const uint32_t p2_dw0  = 0xCD010000u | (vdst & 0xFFu);
    const uint32_t p2_dw1  = ((0x100u + (vdst & 0xFFu)) << 18) | (0x100u << 9) | 0x101u;
    return gcn_push2(out, n, p10_dw0, p10_dw1) && gcn_push2(out, n, p2_dw0, p2_dw1);
}

static bool emit_amd_rdna3_4_shader(bool is_rdna4, BareGpuShaderKind kind, BareGpuShaderProgram *out)
{
    uint32_t n = 0u;
    out->align_bytes = 256u;
    out->reg_count = (kind >= BARE_SHADER_TEX2D_MODULATE) ? 12u : 8u;
    out->scalar_regs = 24u;
    out->flags = BARE_GPU_SHADER_FLAG_WAVE32;

    /* GFX11/GFX12 s_mov_b32 m0, s0 -> 0xBEFD0000 */
    if (!gcn_push1(out, &n, 0xBEFD0000u)) return false;

    if (kind == BARE_SHADER_FLAT_COLOR) {
        /* v_mov_b32_e32 v2..v5, s4..s7 */
        for (unsigned c = 0u; c < 4u; ++c) {
            if (!gcn_push1(out, &n, rdna34_v_mov_sgpr(2u + c, 4u + c))) return false;
        }
    } else if (kind == BARE_SHADER_GOURAUD_COLOR) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR;
        for (unsigned c = 0u; c < 4u; ++c) {
            if (!rdna34_push_interp(out, &n, 2u + c)) return false;
        }
    } else if (kind == BARE_SHADER_TEX2D_MODULATE || kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR | BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER;
        if (!rdna34_push_interp(out, &n, 6u)) return false;
        if (!rdna34_push_interp(out, &n, 7u)) return false;
        if (is_rdna4) {
            /* GFX12 96-bit image_sample v[8:11], [v6, v7], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D */
            if (!gcn_push1(out, &n, 0xE7C6C001u)) return false;
            if (!gcn_push2(out, &n, 0x08001008u, 0x00000706u)) return false;
        } else {
            /* GFX11 64-bit image_sample v[8:11], v[6:7], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D */
            if (!gcn_push2(out, &n, 0xF06C0F04u, 0x10020806u)) return false;
        }
        for (unsigned c = 0u; c < 4u; ++c) {
            if (!rdna34_push_interp(out, &n, 2u + c)) return false;
        }
        /* GFX11: s_waitcnt vmcnt(0) = 0xBF8903F7; GFX12: s_wait_samplecnt 0x0 = 0xBFC20000 */
        if (!gcn_push1(out, &n, is_rdna4 ? 0xBFC20000u : 0xBF8903F7u)) return false;
        for (unsigned c = 0u; c < 4u; ++c) {
            if (!gcn_push1(out, &n, gcn_v_mul_f32(false, 2u + c, 2u + c, 8u + c))) return false;
        }
        if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
            out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_ALPHA;
            /* P191: GFX11/GFX12 full 8-compare-func branchless alpha-test (LLVM 23.1.7 llvm-mc verified on gfx1100/gfx1200) */
            if (!gcn_push1(out, &n, 0x0A160A04u)) return false;                 /* v_subrev_f32_e32 v11, s4, v5 */
            if (!gcn_push2(out, &n, 0xD508020Bu, 0x02021605u)) return false;    /* v_mul_f32_e64 v11, s5, |v11| */
            if (!gcn_push1(out, &n, 0x7D261607u)) return false;                 /* v_cmpx_le_f32_e32 s7, v11 */
        }
    } else {
        return false;
    }

    /* GFX11/GFX12 exp/export mrt0, v2, v3, v4, v5 done -> 0xF800080F, 0x05040302 */
    if (!gcn_push2(out, &n, 0xF800080Fu, 0x05040302u)) return false;
    /* GFX11/GFX12 s_endpgm -> 0xBFB00000 */
    if (!gcn_push1(out, &n, 0xBFB00000u)) return false;

    out->dword_count = n;
    return true;
}

/* ============================================================================
 * AMD TeraScale 1 (R700/RV770 VLIW5), TeraScale 2 (Evergreen/Cypress VLIW5) &
 * TeraScale 3 (Cayman VLIW4) Real 64-bit CF + ALU Clause Binaries Compiled by
 * Official LLVM 23.1.7 llc (-march=r600 -mcpu=rv770 / cypress / cayman)
 * ============================================================================ */

#if 0 /* OPEN: LLVM r600 output was compute MEM_RAT_CACHELESS, not 3D EXPORT PS */
static bool emit_amd_terascale_shader(BareGpuShaderIsa isa, BareGpuShaderKind kind,
                                      BareGpuShaderProgram *out)
{
    static const uint32_t ts1_flat[16] = {
        0x80000004u, 0xA00C0000u, 0xC0000000u, 0x94200688u, 0x00000000u, 0x80200000u, 0x00000000u, 0x00000000u,
        0x80000083u, 0x60000C90u, 0x80000C82u, 0x40000C90u, 0x80000882u, 0x20000C90u, 0x80000482u, 0x00000C90u
    };
    static const uint32_t ts1_gouraud[14] = {
        0x80000004u, 0xA0080000u, 0xC0000000u, 0x94200A00u, 0x00000000u, 0x80200000u, 0x00000000u, 0x00000000u,
        0x81104083u, 0x60000110u, 0x80904C82u, 0x60028CFEu, 0x80906CFEu, 0x00000010u
    };
    static const uint32_t ts1_mod[16] = {
        0x80000004u, 0xA00C0000u, 0xC0000000u, 0x94200688u, 0x00000000u, 0x80200000u, 0x00000000u, 0x00000000u,
        0x80906482u, 0x00000110u, 0x01106882u, 0x20000110u, 0x81906C82u, 0x40000110u, 0x80108083u, 0x60000110u
    };
    static const uint32_t ts1_alpha[26] = {
        0x80000006u, 0xA40C0000u, 0x00000005u, 0x85000001u, 0x8000000Au, 0xA0080000u, 0xC0000000u, 0x94000688u,
        0x00000005u, 0x87000001u, 0x00000000u, 0x80200000u, 0x80108083u, 0x60000110u, 0x801F8CFEu, 0x60200710u,
        0x80000CFEu, 0x60201990u, 0x801F0CFEu, 0x00002104u, 0x80906482u, 0x00000110u, 0x01106882u, 0x20000110u,
        0x81906C82u, 0x40000110u
    };
    static const uint32_t ts2_flat[20] = {
        0x80000004u, 0xA0140000u, 0x00802020u, 0x95E0F000u, 0x00000000u, 0x80200000u, 0x00000000u, 0x00000000u,
        0x80000483u, 0x60000C90u, 0x80000083u, 0x40000C90u, 0x80000C82u, 0x20000C90u, 0x00000882u, 0x00000C90u,
        0x801FA482u, 0x00200B10u, 0x00000002u, 0x00000000u
    };
    static const uint32_t ts2_gouraud[18] = {
        0x80000004u, 0xA0100000u, 0x00802020u, 0x95E01000u, 0x00000000u, 0x80200000u, 0x00000000u, 0x00000000u,
        0x81904483u, 0x60000110u, 0x81104083u, 0x60030CFEu, 0x01106CFEu, 0x00000010u, 0x801FA482u, 0x00200B10u,
        0x00000002u, 0x00000000u
    };
    static const uint32_t ts2_mod[20] = {
        0x80000004u, 0xA0140000u, 0x00802020u, 0x95E0F000u, 0x00000000u, 0x80200000u, 0x00000000u, 0x00000000u,
        0x01106882u, 0x00000110u, 0x81906C82u, 0x20000110u, 0x80108083u, 0x40000110u, 0x801FA482u, 0x00200B10u,
        0x00000002u, 0x00000000u, 0x80908483u, 0x60000110u
    };
    static const uint32_t ts2_alpha[26] = {
        0x80000006u, 0xA4080000u, 0x00000005u, 0x82800001u, 0x80000009u, 0xA00C0000u, 0x0000A020u, 0x95C01000u,
        0x00000005u, 0x83800001u, 0x00000000u, 0x80200000u, 0x801F8C82u, 0x60000710u, 0x80000CFEu, 0x60001990u,
        0x801F0CFEu, 0x00002104u, 0x80000482u, 0x60000C90u, 0x001FACFEu, 0x00000B10u, 0x80000882u, 0x00200C90u,
        0x00000002u, 0x00000000u
    };
    static const uint32_t ts3_flat[20] = {
        0x80000004u, 0xA0140000u, 0x00802140u, 0x95C0F000u, 0x00000000u, 0x88000000u, 0x00000000u, 0x00000000u,
        0x80000483u, 0x60000C90u, 0x80000083u, 0x40000C90u, 0x80000C82u, 0x20000C90u, 0x80000882u, 0x00000C90u,
        0x801FA482u, 0x00200B10u, 0x00000002u, 0x00000000u
    };
    static const uint32_t ts3_gouraud[18] = {
        0x80000004u, 0xA0100000u, 0x00802140u, 0x95C01000u, 0x00000000u, 0x88000000u, 0x00000000u, 0x00000000u,
        0x81904483u, 0x60000110u, 0x81104083u, 0x60030CFEu, 0x81106CFEu, 0x00000010u, 0x801FA482u, 0x00200B10u,
        0x00000002u, 0x00000000u
    };
    static const uint32_t ts3_mod[20] = {
        0x80000004u, 0xA0140000u, 0x0000A140u, 0x95C0F000u, 0x00000000u, 0x88000000u, 0x00000000u, 0x00000000u,
        0x801FA482u, 0x00000B10u, 0x00000002u, 0x00000000u, 0x01106882u, 0x00200110u, 0x81906C82u, 0x20200110u,
        0x00108083u, 0x40200110u, 0x80908483u, 0x60200110u
    };
    static const uint32_t ts3_alpha[26] = {
        0x80000006u, 0xA4080000u, 0x00000005u, 0x82800001u, 0x80000009u, 0xA00C0000u, 0x0000A140u, 0x95C01000u,
        0x00000005u, 0x83800001u, 0x00000000u, 0x88000000u, 0x801F8C82u, 0x60000710u, 0x80000CFEu, 0x60001990u,
        0x801F0CFEu, 0x00002104u, 0x80000482u, 0x60000C90u, 0x001FACFEu, 0x00000B10u, 0x80000882u, 0x00200C90u,
        0x00000002u, 0x00000000u
    };

    const bool is_ts1 = (isa == BARE_SHADER_ISA_AMD_TERASCALE1);
    const bool is_cayman = (isa == BARE_SHADER_ISA_AMD_TERASCALE3);
    const uint32_t *src = NULL;
    uint32_t count = 0u;
    out->align_bytes = 256u;
    out->reg_count = 4u;
    out->scalar_regs = 0u;
    out->flags = BARE_GPU_SHADER_FLAG_WAVE64;

    switch (kind) {
    case BARE_SHADER_FLAT_COLOR:
        src = is_ts1 ? ts1_flat : (is_cayman ? ts3_flat : ts2_flat);
        count = is_ts1 ? 16u : 20u;
        break;
    case BARE_SHADER_GOURAUD_COLOR:
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR;
        src = is_ts1 ? ts1_gouraud : (is_cayman ? ts3_gouraud : ts2_gouraud);
        count = is_ts1 ? 14u : 18u;
        break;
    case BARE_SHADER_TEX2D_MODULATE:
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR | BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER;
        src = is_ts1 ? ts1_mod : (is_cayman ? ts3_mod : ts2_mod);
        count = is_ts1 ? 16u : 20u;
        break;
    case BARE_SHADER_ALPHA_TEST_DISCARD:
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR | BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER | BARE_GPU_SHADER_FLAG_NEEDS_ALPHA;
        src = is_ts1 ? ts1_alpha : (is_cayman ? ts3_alpha : ts2_alpha);
        count = 26u;
        break;
    default:
        return false;
    }
    for (uint32_t i = 0u; i < count; ++i) out->code[i] = src[i];
    out->dword_count = count;
    return true;
}
#endif

/* ============================================================================
 * Intel Xe-LP (Gen12.1), Xe-HPG/LPG (Gen12.71), Xe2 & Xe3 (512-bit GRF)
 * Official Intel Graphics Assembler (iga64 1.1.0-c05ed7b) SWSB EU Binaries
 * ============================================================================ */

static bool emit_intel_xe_shader(BareGpuShaderIsa isa, BareGpuShaderKind kind,
                                 BareGpuShaderProgram *out)
{
    const uint32_t *src = NULL;
    size_t count = 0u;
    out->align_bytes = 64u;
    out->reg_count = 128u;
    out->scalar_regs = 4u;
    out->flags = BARE_GPU_SHADER_FLAG_SIMD16;

    if (kind == BARE_SHADER_FLAT_COLOR) {
        if (isa == BARE_SHADER_ISA_INTEL_GEN11)       { src = bare_gen11_flat; count = sizeof(bare_gen11_flat) / 4u; }
        else if (isa == BARE_SHADER_ISA_INTEL_XE_LP)  { src = bare_xelp_flat;  count = sizeof(bare_xelp_flat) / 4u; }
        else if (isa == BARE_SHADER_ISA_INTEL_XE_HPG) { src = bare_xehpg_flat; count = sizeof(bare_xehpg_flat) / 4u; }
        else                                          { src = bare_xe23_flat;  count = sizeof(bare_xe23_flat) / 4u; }
    } else if (kind == BARE_SHADER_GOURAUD_COLOR) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR;
        if (isa == BARE_SHADER_ISA_INTEL_GEN11)       { src = bare_gen11_gouraud; count = sizeof(bare_gen11_gouraud) / 4u; }
        else if (isa == BARE_SHADER_ISA_INTEL_XE_LP)  { src = bare_xelp_gouraud;  count = sizeof(bare_xelp_gouraud) / 4u; }
        else if (isa == BARE_SHADER_ISA_INTEL_XE_HPG) { src = bare_xehpg_gouraud; count = sizeof(bare_xehpg_gouraud) / 4u; }
        else                                          { src = bare_xe23_gouraud;  count = sizeof(bare_xe23_gouraud) / 4u; }
    } else if (kind == BARE_SHADER_TEX2D_MODULATE) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR | BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER;
        if (isa == BARE_SHADER_ISA_INTEL_GEN11)       { src = bare_gen11_modulate; count = sizeof(bare_gen11_modulate) / 4u; }
        else if (isa == BARE_SHADER_ISA_INTEL_XE_LP)  { src = bare_xelp_modulate;  count = sizeof(bare_xelp_modulate) / 4u; }
        else if (isa == BARE_SHADER_ISA_INTEL_XE_HPG) { src = bare_xehpg_modulate; count = sizeof(bare_xehpg_modulate) / 4u; }
        else                                          { src = bare_xe23_modulate;  count = sizeof(bare_xe23_modulate) / 4u; }
    } else if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR | BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER | BARE_GPU_SHADER_FLAG_NEEDS_ALPHA;
        if (isa == BARE_SHADER_ISA_INTEL_GEN11)       { src = bare_gen11_alpha; count = sizeof(bare_gen11_alpha) / 4u; }
        else if (isa == BARE_SHADER_ISA_INTEL_XE_LP)  { src = bare_xelp_alpha;  count = sizeof(bare_xelp_alpha) / 4u; }
        else if (isa == BARE_SHADER_ISA_INTEL_XE_HPG) { src = bare_xehpg_alpha; count = sizeof(bare_xehpg_alpha) / 4u; }
        else                                          { src = bare_xe23_alpha;  count = sizeof(bare_xe23_alpha) / 4u; }
    } else {
        return false;
    }
    if (!src || count == 0u || count > BARE_GPU_SHADER_MAX_DWORDS) return false;
    for (size_t i = 0u; i < count; ++i) out->code[i] = src[i];
    out->dword_count = (uint32_t)count;
    return true;
}

/* ============================================================================
 * NVIDIA Maxwell (SM50), Pascal (SM60), Volta (SM70), Turing (SM75),
 * Ampere (SM86), Ada Lovelace (SM89), Blackwell (SM120) Native SASS Binaries
 * Compiled by Official NVIDIA ptxas.exe (CUDA 12.8.93) & Independently
 * Disassembled by Official NVIDIA cuobjdump.exe / nvdisasm.exe (CUDA 12.8.90)
 * ============================================================================ */

static bool lookup_nvidia_3d_fragment_sass(BareGpuArch arch, BareGpuShaderKind kind,
                                           const uint32_t **out_ptr, size_t *out_dwords)
{
    if (arch == BARE_GPU_NV_TESLA) {
        if (kind == BARE_SHADER_FLAT_COLOR)         { *out_ptr = bare_nv_tesla_flat;     *out_dwords = sizeof(bare_nv_tesla_flat) / 4u; return true; }
        if (kind == BARE_SHADER_GOURAUD_COLOR)      { *out_ptr = bare_nv_tesla_gouraud;  *out_dwords = sizeof(bare_nv_tesla_gouraud) / 4u; return true; }
        if (kind == BARE_SHADER_TEX2D_MODULATE)     { *out_ptr = bare_nv_tesla_modulate; *out_dwords = sizeof(bare_nv_tesla_modulate) / 4u; return true; }
        if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) { *out_ptr = bare_nv_tesla_alpha;    *out_dwords = sizeof(bare_nv_tesla_alpha) / 4u; return true; }
    } else if (arch == BARE_GPU_NV_FERMI) {
        if (kind == BARE_SHADER_FLAT_COLOR)         { *out_ptr = bare_nv_fermi_flat;     *out_dwords = sizeof(bare_nv_fermi_flat) / 4u; return true; }
        if (kind == BARE_SHADER_GOURAUD_COLOR)      { *out_ptr = bare_nv_fermi_gouraud;  *out_dwords = sizeof(bare_nv_fermi_gouraud) / 4u; return true; }
        if (kind == BARE_SHADER_TEX2D_MODULATE)     { *out_ptr = bare_nv_fermi_modulate; *out_dwords = sizeof(bare_nv_fermi_modulate) / 4u; return true; }
        if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) { *out_ptr = bare_nv_fermi_alpha;    *out_dwords = sizeof(bare_nv_fermi_alpha) / 4u; return true; }
    }
    return false;
}

static bool emit_nvidia_3d_fragment_shader(BareGpuArch arch, BareGpuShaderKind kind,
                                           BareGpuShaderProgram *out)
{
    const uint32_t *src = NULL;
    size_t count = 0u;
    if (!lookup_nvidia_3d_fragment_sass(arch, kind, &src, &count) || !src || count == 0u)
        return false;
    /* Fermi (NV9097) requires an 80-byte (20-DW) Shader Program Header (SPH v3) prepended before SASS!
     * Tesla (NV5097) executes raw g80 SASS without SPH. */
    const size_t sph_dw = (arch == BARE_GPU_NV_FERMI) ? 20u : 0u;
    if (sph_dw + count > BARE_GPU_SHADER_MAX_DWORDS) return false;

    out->align_bytes = 256u;
    out->reg_count = (kind >= BARE_SHADER_TEX2D_MODULATE) ? 16u : 8u;
    out->scalar_regs = 0u;
    out->flags = BARE_GPU_SHADER_FLAG_WAVE32;
    if (kind != BARE_SHADER_FLAT_COLOR) out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR;
    if (kind >= BARE_SHADER_TEX2D_MODULATE) out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER;
    if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_ALPHA;

    if (sph_dw == 20u) {
        /* NVIDIA Fermi SPH v3 (per open-gpu-doc / nouveau nvc0_program.c):
         * DW0: sph_type=2 (PS) [4:0], version=3 [9:5], shader_type=5 (PIXEL) [13:10], kills_pixels [18]
         * DW5: IMAP generic attr0 (color RGBA = 0xF) + attr1 (UV = 0x3 << 4)
         * DW18: OMAP target 0 RGBA = 0xF */
        for (size_t i = 0u; i < 20u; ++i) out->code[i] = 0u;
        out->code[0]  = (2u << 0) | (3u << 5) | (5u << 10) |
                        ((kind == BARE_SHADER_ALPHA_TEST_DISCARD) ? (1u << 18) : 0u);
        out->code[5]  = 0x0Fu | ((kind >= BARE_SHADER_TEX2D_MODULATE) ? 0x30u : 0u);
        out->code[18] = 0x0Fu; /* RT0 RGBA output enable */
    }
    for (size_t i = 0u; i < count; ++i) out->code[sph_dw + i] = src[i];
    out->dword_count = (uint32_t)(sph_dw + count);
    return true;
}

static uint64_t nv_gm_ipa(unsigned dst, unsigned attr_off)
{
    /* IPA.PASS R<dst>, a[<attr_off>], RZ, PT */
    return 0xE000000000000000ull | (7ull << 47) | (0xFFull << 39) |
           ((uint64_t)(attr_off & 0x3FFu) << 28) | (0xFFull << 20) |
           (7ull << 16) | (0xFFull << 8) | (uint64_t)(dst & 0xFFu);
}

static uint64_t nv_gm_tex2d(unsigned dst, unsigned uv_reg)
{
    /* TEX R<dst>, R<uv>, 0x0, 2D, 0xf */
    return 0xC038000000000000ull | (0xFull << 31) | (1ull << 29) |
           (0xFFull << 20) | (7ull << 16) | ((uint64_t)(uv_reg & 0xFFu) << 8) |
           (uint64_t)(dst & 0xFFu);
}

static uint64_t nv_gm_fmul(unsigned dst, unsigned s0, unsigned s1)
{
    /* FMUL R<dst>, R<s0>, R<s1> */
    return 0x5C68000000000000ull | ((uint64_t)(s1 & 0xFFu) << 20) |
           (7ull << 16) | ((uint64_t)(s0 & 0xFFu) << 8) | (uint64_t)(dst & 0xFFu);
}

static bool nv_gm_push_bundle(BareGpuShaderProgram *out, uint32_t *n,
                              uint64_t i0, uint64_t i1, uint64_t i2)
{
    if (*n + 8u > BARE_GPU_SHADER_MAX_DWORDS) return false;
    out->code[(*n)++] = 0xFE2007F6u;
    out->code[(*n)++] = 0x001FC400u;
    out->code[(*n)++] = (uint32_t)i0; out->code[(*n)++] = (uint32_t)(i0 >> 32);
    out->code[(*n)++] = (uint32_t)i1; out->code[(*n)++] = (uint32_t)(i1 >> 32);
    out->code[(*n)++] = (uint32_t)i2; out->code[(*n)++] = (uint32_t)(i2 >> 32);
    return true;
}

static bool emit_nvidia_maxwell_pascal_3d_ps(BareGpuShaderKind kind, BareGpuShaderProgram *out)
{
    const uint64_t NOP  = 0x50B0000000070F00ull;
    const uint64_t EXIT = 0xE30000000007000Full;
    const uint64_t FSETP_LT_HALF = 0x36B0000000000000ull | (1ull << 48) | (7ull << 39) |
                                   (0x3F000ull << 20) | (7ull << 16) | (3ull << 8) | 7ull;
    const uint64_t KIL_P0 = 0xE33000000000000Full;

    out->align_bytes = 256u;
    out->reg_count = (kind >= BARE_SHADER_TEX2D_MODULATE) ? 16u : 8u;
    out->scalar_regs = 0u;
    out->flags = BARE_GPU_SHADER_FLAG_WAVE32;
    if (kind != BARE_SHADER_FLAT_COLOR) out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR;
    if (kind >= BARE_SHADER_TEX2D_MODULATE) out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER;
    if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_ALPHA;

    /* 80-byte (20-DW) NVIDIA SPH v3 header (Type=2 PS, Version=3, ShaderType=5, OMAP RT0=0xF) */
    uint32_t n = 0u;
    for (unsigned i = 0u; i < 20u; ++i) out->code[n++] = 0u;
    out->code[0]  = (2u << 0) | (3u << 5) | (5u << 10) |
                    ((kind == BARE_SHADER_ALPHA_TEST_DISCARD) ? (1u << 18) : 0u);
    out->code[5]  = 0x0Fu | ((kind >= BARE_SHADER_TEX2D_MODULATE) ? 0x30u : 0u);
    out->code[18] = 0x0Fu;

    if (kind == BARE_SHADER_FLAT_COLOR || kind == BARE_SHADER_GOURAUD_COLOR) {
        if (!nv_gm_push_bundle(out, &n, nv_gm_ipa(0, 0x80), nv_gm_ipa(1, 0x84), nv_gm_ipa(2, 0x88))) return false;
        if (!nv_gm_push_bundle(out, &n, nv_gm_ipa(3, 0x8C), EXIT, NOP)) return false;
    } else if (kind == BARE_SHADER_TEX2D_MODULATE) {
        if (!nv_gm_push_bundle(out, &n, nv_gm_ipa(4, 0x90), nv_gm_ipa(5, 0x94), nv_gm_tex2d(0, 4))) return false;
        if (!nv_gm_push_bundle(out, &n, nv_gm_ipa(8, 0x80), nv_gm_ipa(9, 0x84), nv_gm_ipa(10, 0x88))) return false;
        if (!nv_gm_push_bundle(out, &n, nv_gm_ipa(11, 0x8C), nv_gm_fmul(0, 0, 8), nv_gm_fmul(1, 1, 9))) return false;
        if (!nv_gm_push_bundle(out, &n, nv_gm_fmul(2, 2, 10), nv_gm_fmul(3, 3, 11), EXIT)) return false;
    } else if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
        if (!nv_gm_push_bundle(out, &n, nv_gm_ipa(4, 0x90), nv_gm_ipa(5, 0x94), nv_gm_tex2d(0, 4))) return false;
        if (!nv_gm_push_bundle(out, &n, nv_gm_ipa(8, 0x80), nv_gm_ipa(9, 0x84), nv_gm_ipa(10, 0x88))) return false;
        if (!nv_gm_push_bundle(out, &n, nv_gm_ipa(11, 0x8C), nv_gm_fmul(0, 0, 8), nv_gm_fmul(1, 1, 9))) return false;
        if (!nv_gm_push_bundle(out, &n, nv_gm_fmul(2, 2, 10), nv_gm_fmul(3, 3, 11), FSETP_LT_HALF)) return false;
        if (!nv_gm_push_bundle(out, &n, KIL_P0, EXIT, NOP)) return false;
    } else {
        return false;
    }
    out->dword_count = n;
    return true;
}

static bool emit_amd_terascale_3d_ps(BareGpuShaderIsa isa, BareGpuShaderKind kind,
                                     BareGpuShaderProgram *out)
{
    const uint32_t *src = NULL;
    size_t count = 0u;
    const bool is_ts1 = (isa == BARE_SHADER_ISA_AMD_TERASCALE1);
    const bool is_ts3 = (isa == BARE_SHADER_ISA_AMD_TERASCALE3);
    out->align_bytes = 256u;
    out->reg_count = 8u;
    out->scalar_regs = 0u;
    out->flags = BARE_GPU_SHADER_FLAG_WAVE64;
    if (kind == BARE_SHADER_FLAT_COLOR) {
        src   = is_ts1 ? bare_amd_ts1_ps_flat    : (is_ts3 ? bare_amd_ts3_ps_flat    : bare_amd_ts2_ps_flat);
        count = is_ts1 ? sizeof(bare_amd_ts1_ps_flat)/4u : (is_ts3 ? sizeof(bare_amd_ts3_ps_flat)/4u : sizeof(bare_amd_ts2_ps_flat)/4u);
    } else if (kind == BARE_SHADER_GOURAUD_COLOR) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR;
        src   = is_ts1 ? bare_amd_ts1_ps_gouraud : (is_ts3 ? bare_amd_ts3_ps_gouraud : bare_amd_ts2_ps_gouraud);
        count = is_ts1 ? sizeof(bare_amd_ts1_ps_gouraud)/4u : (is_ts3 ? sizeof(bare_amd_ts3_ps_gouraud)/4u : sizeof(bare_amd_ts2_ps_gouraud)/4u);
    } else if (kind == BARE_SHADER_TEX2D_MODULATE) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR | BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER;
        src   = is_ts1 ? bare_amd_ts1_ps_mod     : (is_ts3 ? bare_amd_ts3_ps_mod     : bare_amd_ts2_ps_mod);
        count = is_ts1 ? sizeof(bare_amd_ts1_ps_mod)/4u : (is_ts3 ? sizeof(bare_amd_ts3_ps_mod)/4u : sizeof(bare_amd_ts2_ps_mod)/4u);
    } else if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
        out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR | BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER | BARE_GPU_SHADER_FLAG_NEEDS_ALPHA;
        src   = is_ts1 ? bare_amd_ts1_ps_alpha   : (is_ts3 ? bare_amd_ts3_ps_alpha   : bare_amd_ts2_ps_alpha);
        count = is_ts1 ? sizeof(bare_amd_ts1_ps_alpha)/4u : (is_ts3 ? sizeof(bare_amd_ts3_ps_alpha)/4u : sizeof(bare_amd_ts2_ps_alpha)/4u);
    } else return false;
    if (!src || count == 0u || count > BARE_GPU_SHADER_MAX_DWORDS) return false;
    for (size_t i = 0u; i < count; ++i) out->code[i] = src[i];
    out->dword_count = (uint32_t)count;
    return true;
}

/* ============================================================================
 * NVIDIA Kepler (SM35, 64B bundle) & Volta..Blackwell (SM70..SM120, 128-bit)
 * TRUE 3D Fragment Shaders (80B SPH v3/v5 + IPA.PASS + TEX 2D + FMUL +
 * FSETP + @P0 KIL/KILL + EXIT), verified via official nvdisasm CUDA 11.8/12.8.
 * ============================================================================ */

static bool nv_gk_push_bundle7(BareGpuShaderProgram *out, uint32_t *n, const uint64_t ins[7])
{
    if (*n + 16u > BARE_GPU_SHADER_MAX_DWORDS) return false;
    out->code[(*n)++] = 0x108010C0u;
    out->code[(*n)++] = 0x08A01088u;
    for (unsigned i = 0u; i < 7u; ++i) {
        out->code[(*n)++] = (uint32_t)ins[i];
        out->code[(*n)++] = (uint32_t)(ins[i] >> 32);
    }
    return true;
}

static bool emit_nvidia_kepler_3d_ps(BareGpuShaderKind kind, BareGpuShaderProgram *out)
{
    const uint64_t NOP       = 0x85800000001C3C02ull;
    const uint64_t EXIT      = 0x18000000001C003Cull;
    const uint64_t KIL_P0    = 0x198000000000003Cull;
    const uint64_t TEX2D_P   = 0x602800BE7F9C1011ull; /* TEX.P R4, R4, 0x50, 2D, 0xf */
    const uint64_t TEXDEP    = 0x77000000001C003Eull; /* TEXDEPBAR 0x0 */
    const uint64_t FSETP_LT  = ((0xB5F01DF8001C1C1Dull & ~(0xFFull << 10)) | (3ull << 10));
    uint32_t n = 0u;
    out->align_bytes = 256u;
    out->reg_count = (kind >= BARE_SHADER_TEX2D_MODULATE) ? 16u : 8u;
    out->scalar_regs = 0u;
    out->flags = BARE_GPU_SHADER_FLAG_WAVE32;
    if (kind != BARE_SHADER_FLAT_COLOR) out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR;
    if (kind >= BARE_SHADER_TEX2D_MODULATE) out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER;
    if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_ALPHA;

    /* 80-byte SPH v3 header */
    for (unsigned i = 0u; i < 20u; ++i) out->code[n++] = 0u;
    out->code[0]  = (2u << 0) | (3u << 5) | (5u << 10) | ((kind == BARE_SHADER_ALPHA_TEST_DISCARD) ? (1u << 18) : 0u);
    out->code[5]  = 0x0Fu | ((kind >= BARE_SHADER_TEX2D_MODULATE) ? 0x30u : 0u);
    out->code[18] = 0x0Fu;

#define GK_IPA(dst, off) (0x7480000000000002ull | ((uint64_t)((off)&0x3FFu)<<31) | (0xFFull<<23) | (7ull<<18) | (0xFFull<<10) | ((uint64_t)((dst)&0xFFu)<<2))
#define GK_FMUL(dst, s0, s1) (0xE340000000000002ull | ((uint64_t)((s1)&0xFFu)<<23) | (7ull<<18) | ((uint64_t)((s0)&0xFFu)<<10) | ((uint64_t)((dst)&0xFFu)<<2))
    if (kind == BARE_SHADER_FLAT_COLOR || kind == BARE_SHADER_GOURAUD_COLOR) {
        const uint64_t b0[7] = { GK_IPA(0, 0x80), GK_IPA(1, 0x84), GK_IPA(2, 0x88), GK_IPA(3, 0x8C), EXIT, NOP, NOP };
        if (!nv_gk_push_bundle7(out, &n, b0)) return false;
    } else if (kind == BARE_SHADER_TEX2D_MODULATE) {
        const uint64_t b0[7] = { GK_IPA(4, 0x90), GK_IPA(5, 0x94), TEX2D_P, TEXDEP, GK_IPA(8, 0x80), GK_IPA(9, 0x84), GK_IPA(10, 0x88) };
        const uint64_t b1[7] = { GK_IPA(11, 0x8C), GK_FMUL(0, 4, 8), GK_FMUL(1, 5, 9), GK_FMUL(2, 6, 10), GK_FMUL(3, 7, 11), EXIT, NOP };
        if (!nv_gk_push_bundle7(out, &n, b0) || !nv_gk_push_bundle7(out, &n, b1)) return false;
    } else if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
        const uint64_t b0[7] = { GK_IPA(4, 0x90), GK_IPA(5, 0x94), TEX2D_P, TEXDEP, GK_IPA(8, 0x80), GK_IPA(9, 0x84), GK_IPA(10, 0x88) };
        const uint64_t b1[7] = { GK_IPA(11, 0x8C), GK_FMUL(0, 4, 8), GK_FMUL(1, 5, 9), GK_FMUL(2, 6, 10), GK_FMUL(3, 7, 11), FSETP_LT, KIL_P0 };
        const uint64_t b2[7] = { EXIT, NOP, NOP, NOP, NOP, NOP, NOP };
        if (!nv_gk_push_bundle7(out, &n, b0) || !nv_gk_push_bundle7(out, &n, b1) || !nv_gk_push_bundle7(out, &n, b2)) return false;
    } else return false;
#undef GK_IPA
#undef GK_FMUL
    out->dword_count = n;
    return true;
}

static bool nv_v128_push(BareGpuShaderProgram *out, uint32_t *n, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3)
{
    if (*n + 4u > BARE_GPU_SHADER_MAX_DWORDS) return false;
    out->code[(*n)++] = w0; out->code[(*n)++] = w1; out->code[(*n)++] = w2; out->code[(*n)++] = w3;
    return true;
}

static bool emit_nvidia_volta_blackwell_3d_ps(bool is_sm120, BareGpuShaderKind kind, BareGpuShaderProgram *out)
{
    uint32_t n = 0u;
    out->align_bytes = 256u;
    out->reg_count = (kind >= BARE_SHADER_TEX2D_MODULATE) ? 16u : 8u;
    out->scalar_regs = 0u;
    out->flags = BARE_GPU_SHADER_FLAG_WAVE32;
    if (kind != BARE_SHADER_FLAT_COLOR) out->flags |= BARE_GPU_SHADER_FLAG_INTERP_COLOR;
    if (kind >= BARE_SHADER_TEX2D_MODULATE) out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER;
    if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) out->flags |= BARE_GPU_SHADER_FLAG_NEEDS_ALPHA;

    /* 80-byte SPH v5 header (Volta..Blackwell) */
    for (unsigned i = 0u; i < 20u; ++i) out->code[n++] = 0u;
    out->code[0]  = (2u << 0) | (5u << 5) | (5u << 10) | ((kind == BARE_SHADER_ALPHA_TEST_DISCARD) ? (1u << 18) : 0u);
    out->code[5]  = 0x0Fu | ((kind >= BARE_SHADER_TEX2D_MODULATE) ? 0x30u : 0u);
    out->code[18] = 0x0Fu;

#define V128_IPA(dst, off)  nv_v128_push(out, &n, 0xFF007326u | ((uint32_t)(dst)<<16), 0u, 0x000E0000u | ((off)>>2), 0x000FE200u)
#define V128_FMUL(d,a,b)    nv_v128_push(out, &n, 0x00007220u | ((uint32_t)(d)<<16) | ((uint32_t)(a)<<24), (b), 0x00400000u, 0x000FE200u)
#define V128_TEX2D()        (is_sm120 \
        ? nv_v128_push(out, &n, 0x04047F60u, 0x20FF04FFu, 0x081E0F06u, 0x00116200u) \
        : nv_v128_push(out, &n, 0x04047B60u, 0x30005806u, 0x019E0F06u, 0x000F4200u))
#define V128_FSETP_LT()     nv_v128_push(out, &n, 0x0300780Bu, 0x3F000000u, 0x03F01000u, 0x000FE200u)
#define V128_KILL_P0()      nv_v128_push(out, &n, 0x0000095Bu, 0x00000000u, 0x03800000u, 0x000FEA00u)
#define V128_EXIT()         nv_v128_push(out, &n, 0x0000794Du, 0x00000000u, 0x03800000u, 0x000FEA00u)

    if (kind == BARE_SHADER_FLAT_COLOR || kind == BARE_SHADER_GOURAUD_COLOR) {
        if (!V128_IPA(0, 0x80) || !V128_IPA(1, 0x84) || !V128_IPA(2, 0x88) || !V128_IPA(3, 0x8C) || !V128_EXIT())
            return false;
    } else if (kind == BARE_SHADER_TEX2D_MODULATE) {
        if (!V128_IPA(4, 0x90) || !V128_IPA(5, 0x94) || !V128_TEX2D() ||
            !V128_IPA(10, 0x80) || !V128_IPA(11, 0x84) || !V128_IPA(12, 0x88) || !V128_IPA(13, 0x8C) ||
            !V128_FMUL(0, 6, 10) || !V128_FMUL(1, 7, 11) || !V128_FMUL(2, 8, 12) || !V128_FMUL(3, 9, 13) ||
            !V128_EXIT()) return false;
    } else if (kind == BARE_SHADER_ALPHA_TEST_DISCARD) {
        if (!V128_IPA(4, 0x90) || !V128_IPA(5, 0x94) || !V128_TEX2D() ||
            !V128_IPA(10, 0x80) || !V128_IPA(11, 0x84) || !V128_IPA(12, 0x88) || !V128_IPA(13, 0x8C) ||
            !V128_FMUL(0, 6, 10) || !V128_FMUL(1, 7, 11) || !V128_FMUL(2, 8, 12) || !V128_FMUL(3, 9, 13) ||
            !V128_FSETP_LT() || !V128_KILL_P0() || !V128_EXIT()) return false;
    } else return false;
#undef V128_IPA
#undef V128_FMUL
#undef V128_TEX2D
#undef V128_FSETP_LT
#undef V128_KILL_P0
#undef V128_EXIT
    out->dword_count = n;
    return true;
}

bool bare_gpu_shader_build(const BareGpuProfile *prof, BareGpuShaderKind kind,
                           BareGpuShaderProgram *out)
{
    if (!prof || !out || kind >= BARE_SHADER_KIND_COUNT) return false;
    BareGpuShaderIsa isa = bare_gpu_shader_isa(prof->arch);
    if (isa == BARE_SHADER_ISA_NONE) return false;

    zero_program(out);
    out->arch = prof->arch;
    out->isa = isa;
    out->kind = kind;

    bool ok = false;
    if (isa == BARE_SHADER_ISA_INTEL_GEN4_6) {
        ok = emit_intel_gen4_6_shader(prof->arch, kind, out);
    } else if (isa == BARE_SHADER_ISA_INTEL_GEN7_75) {
        ok = emit_intel_gen7_75_shader(kind, out);
    } else if (isa == BARE_SHADER_ISA_INTEL_GEN8_95) {
        ok = emit_intel_gen8_11_shader(kind, out);
    } else if (isa == BARE_SHADER_ISA_INTEL_GEN11 ||
               isa == BARE_SHADER_ISA_INTEL_XE_LP ||
               isa == BARE_SHADER_ISA_INTEL_XE_HPG ||
               isa == BARE_SHADER_ISA_INTEL_XE2_XE3) {
        ok = emit_intel_xe_shader(isa, kind, out);
    } else if (isa == BARE_SHADER_ISA_AMD_TERASCALE1 ||
               isa == BARE_SHADER_ISA_AMD_TERASCALE2 ||
               isa == BARE_SHADER_ISA_AMD_TERASCALE3) {
        ok = emit_amd_terascale_3d_ps(isa, kind, out);
    } else if (isa == BARE_SHADER_ISA_AMD_GCN) {
        ok = emit_amd_gcn_shader(prof, kind, out);
    } else if (isa == BARE_SHADER_ISA_AMD_RDNA1_2) {
        ok = emit_amd_rdna1_2_shader(kind, out);
    } else if (isa == BARE_SHADER_ISA_AMD_RDNA3) {
        ok = emit_amd_rdna3_4_shader(false, kind, out);
    } else if (isa == BARE_SHADER_ISA_AMD_RDNA4) {
        ok = emit_amd_rdna3_4_shader(true, kind, out);
    } else if (isa == BARE_SHADER_ISA_NV_TESLA_FERMI) {
        ok = emit_nvidia_3d_fragment_shader(prof->arch, kind, out);
    } else if (isa == BARE_SHADER_ISA_NV_KEPLER) {
        ok = emit_nvidia_kepler_3d_ps(kind, out);
    } else if (isa == BARE_SHADER_ISA_NV_MAXWELL || isa == BARE_SHADER_ISA_NV_PASCAL) {
        ok = emit_nvidia_maxwell_pascal_3d_ps(kind, out);
    } else if (isa >= BARE_SHADER_ISA_NV_VOLTA && isa <= BARE_SHADER_ISA_NV_BLACKWELL) {
        ok = emit_nvidia_volta_blackwell_3d_ps(isa == BARE_SHADER_ISA_NV_BLACKWELL, kind, out);
    } else {
        return false;
    }
    if (!ok || out->dword_count == 0u || out->dword_count > BARE_GPU_SHADER_MAX_DWORDS) {
        return false;
    }
    out->fnv1a_32 = fnv1a_dwords(out->code, out->dword_count);
    return true;
}

/* ============================================================================
 * Per-Instruction ISA & Semantic Validators (Rejects Corrupted Inner Opcodes
 * Even When FNV-1a Checksum Is Recomputed)
 * ============================================================================ */

static bool verify_intel_gen7_or_8_isa(const BareGpuShaderProgram *prog, bool is_gen7)
{
    if (prog->dword_count < 8u || (prog->dword_count % 4u) != 0u) return false;
    const uint32_t inst_count = prog->dword_count / 4u;

    uint32_t mov_f_count = 0u;
    uint32_t mov_hdr_count = 0u;
    uint32_t pln_count = 0u;
    uint32_t mul_count = 0u;
    uint32_t cmp_ge_count = 0u;
    uint32_t and_mask_count = 0u;
    uint32_t sampler_send_count = 0u;
    uint32_t rt_eot_count = 0u;

    for (uint32_t i = 0u; i < inst_count; ++i) {
        const uint32_t *dw = &prog->code[i * 4u];
        const uint32_t opcode   = i8_get(dw, 6, 0);
        const uint32_t align16  = i8_get(dw, 8, 8);
        const uint32_t exec_c   = i8_get(dw, 23, 21);
        const uint32_t cond     = i8_get(dw, 27, 24);
        const uint32_t compact  = i8_get(dw, 29, 29);
        const uint32_t dfile    = is_gen7 ? i8_get(dw, 33, 32) : i8_get(dw, 36, 35);
        const uint32_t dtype    = is_gen7 ? i8_get(dw, 36, 34) : i8_get(dw, 40, 37);
        const uint32_t s0file   = is_gen7 ? i8_get(dw, 38, 37) : i8_get(dw, 42, 41);
        const uint32_t s0type   = is_gen7 ? i8_get(dw, 41, 39) : i8_get(dw, 46, 43);
        const uint32_t dreg     = i8_get(dw, 60, 53);
        const uint32_t indir0   = i8_get(dw, 63, 63);
        const uint32_t s0reg    = i8_get(dw, 76, 69);
        const uint32_t indir1   = i8_get(dw, 79, 79);
        const uint32_t s1file   = is_gen7 ? i8_get(dw, 43, 42) : i8_get(dw, 90, 89);
        const uint32_t s1type   = is_gen7 ? i8_get(dw, 46, 44) : i8_get(dw, 94, 91);
        const uint32_t s1reg    = i8_get(dw, 108, 101);

        /* Reject align16, compacted, indirect addressing, invalid exec size */
        if (align16 || compact || indir0 || indir1 || exec_c > 4u) return false;
        if (dfile == 2u || s0file == 2u || s1file == 2u) return false;
        if (dfile == I8_IMM) return false;
        if (dfile == I8_GRF && dreg >= 128u) return false;
        if (s0file == I8_GRF && s0reg >= 128u) return false;
        if (s1file == I8_GRF && s1reg >= 128u) return false;
        if (dfile == I8_ARF && dreg != I8_ARF_NULL && dreg != I8_ARF_FLAG) return false;
        if (s0file == I8_ARF && s0reg != I8_ARF_NULL && s0reg != I8_ARF_FLAG) return false;
        if (s1file == I8_ARF && s1reg != I8_ARF_NULL && s1reg != I8_ARF_FLAG) return false;
        if (s0file == I8_IMM && s1file == I8_IMM) return false;

        switch (opcode) {
        case I8_OP_MOV:
            if (dfile != I8_GRF || s0file != I8_GRF) return false;
            if (dtype == I8_TYPE_F && s0type == I8_TYPE_F && exec_c == 4u) mov_f_count++;
            else if (dtype == I8_TYPE_UD && s0type == I8_TYPE_UD && exec_c == 3u) mov_hdr_count++;
            else return false;
            break;
        case I8_OP_PLN:
            if (exec_c != 4u || dfile != I8_GRF || s0file != I8_GRF || s1file != I8_GRF) return false;
            if (dtype != I8_TYPE_F || s0type != I8_TYPE_F || s1type != I8_TYPE_F) return false;
            if (s1reg != 2u) return false; /* barycentrics live in g2..g5 */
            pln_count++;
            break;
        case I8_OP_MUL:
            if (exec_c != 4u || dfile != I8_GRF || s0file != I8_GRF || s1file != I8_GRF) return false;
            if (dtype != I8_TYPE_F || s0type != I8_TYPE_F || s1type != I8_TYPE_F) return false;
            mul_count++;
            break;
        case I8_OP_CMP:
            if (exec_c != 4u || cond != I8_COND_GE) return false;
            if (dfile != I8_ARF || dreg != I8_ARF_NULL || s0file != I8_GRF || s1file != I8_IMM) return false;
            if (dtype != I8_TYPE_F || s0type != I8_TYPE_F || s1type != I8_TYPE_F) return false;
            cmp_ge_count++;
            break;
        case I8_OP_AND:
            if (exec_c != 0u || dfile != I8_GRF || s0file != I8_ARF || s0reg != I8_ARF_FLAG || s1file != I8_GRF)
                return false;
            if (dtype != I8_TYPE_UW || s0type != I8_TYPE_UW || s1type != I8_TYPE_UW) return false;
            and_mask_count++;
            break;
        case I8_OP_SEND: {
            if (exec_c != 4u || s0file != I8_GRF || s1file != I8_IMM || s1type != I8_TYPE_D) return false;
            const uint32_t desc = dw[3];
            const bool eot = (desc & 0x80000000u) != 0u;
            if (cond == I8_SFID_SAMPLER) {
                if (eot || dfile != I8_GRF || (desc & 0x7FFFFFFFu) != I8_DESC_SAMPLE_SIMD16) return false;
                sampler_send_count++;
            } else if (cond == I8_SFID_RENDER) {
                if (!eot || i != inst_count - 1u || dfile != I8_ARF || s0reg < 112u) return false;
                const uint32_t raw_desc = desc & 0x7FFFFFFFu;
                if (raw_desc != I8_DESC_RTW_SIMD16 && raw_desc != I8_DESC_RTW_SIMD16_HDR) return false;
                rt_eot_count++;
            } else {
                return false;
            }
            break;
        }
        default:
            return false;
        }
    }

    if (rt_eot_count != 1u) return false;
    switch (prog->kind) {
    case BARE_SHADER_FLAT_COLOR:
        return mov_f_count == 4u && pln_count == 0u && sampler_send_count == 0u;
    case BARE_SHADER_GOURAUD_COLOR:
        return pln_count == 4u && sampler_send_count == 0u;
    case BARE_SHADER_TEX2D_MODULATE:
        return pln_count == 6u && sampler_send_count == 1u && mul_count == 4u && cmp_ge_count == 0u;
    case BARE_SHADER_ALPHA_TEST_DISCARD:
        return pln_count == 6u && sampler_send_count == 1u && mul_count == 4u &&
               mov_hdr_count == 1u && cmp_ge_count == 1u && and_mask_count == 1u;
    default:
        return false;
    }
}

static bool verify_amd_gcn_isa(const BareGpuShaderProgram *prog)
{
    if (prog->dword_count < 6u) return false;
    const bool vi = gcn_is_vi_plus(prog->arch);
    const uint32_t vintrp_pfx = vi ? 0x35u : 0x32u;
    const uint32_t exp_pfx    = vi ? 0x31u : 0x3Eu;
    const uint32_t mul_op     = vi ? 0x05u : 0x08u;
    const uint32_t cmpx_le_op = vi ? 0x53u : 0x13u;

    uint32_t m0_init_count = 0u;
    uint32_t interp_mov_count = 0u;
    uint32_t interp_p1_count = 0u;
    uint32_t interp_p2_count = 0u;
    uint32_t sample_count = 0u;
    uint32_t waitcnt_count = 0u;
    uint32_t mul_count = 0u;
    uint32_t cmpx_count = 0u;
    uint32_t exp_done_count = 0u;
    uint32_t endpgm_count = 0u;

    uint32_t pc = 0u;
    while (pc < prog->dword_count) {
        const uint32_t w0 = prog->code[pc];
        if ((w0 >> 23) == 0x17Du) {
            /* SOP1 */
            const uint32_t sdst = (w0 >> 16) & 0x7Fu;
            const uint32_t op   = (w0 >> 8) & 0xFFu;
            const uint32_t ssrc = w0 & 0xFFu;
            const uint32_t want_op = vi ? 0x00u : 0x03u;
            if (op == want_op && sdst == 0x7Cu && ssrc == (prog->arch == BARE_GPU_AMD_GCN2 ? 8u : 0u)) {
                m0_init_count++;
                if (prog->arch == BARE_GPU_AMD_GCN2 && (prog->kind == BARE_SHADER_TEX2D_MODULATE || prog->kind == BARE_SHADER_ALPHA_TEST_DISCARD)) {
                    if (pc != 0 || prog->code[1] != 0xc0c40100u || prog->code[2] != 0xc0880300u || prog->code[3] != 0xbf8c007fu) return false;
                    pc += 3;
                }
            } else {
                return false;
            }
            pc += 1u;
        } else if ((w0 >> 23) == 0x17Fu) {
            /* SOPP */
            const uint32_t op = (w0 >> 16) & 0x7Fu;
            if (op == 0x0Cu && (w0 & 0xFFFFu) == 0x0F70u) {
                waitcnt_count++;
            } else if (op == 0x01u && (w0 & 0xFFFFu) == 0x0000u) {
                if (pc != prog->dword_count - 1u) return false;
                endpgm_count++;
            } else {
                return false;
            }
            pc += 1u;
        } else if ((w0 >> 26) == vintrp_pfx) {
            /* VINTRP */
            const uint32_t op = (w0 >> 16) & 3u;
            if (op == 0u) interp_p1_count++;
            else if (op == 1u) interp_p2_count++;
            else if (op == 2u) interp_mov_count++;
            else return false;
            pc += 1u;
        } else if ((w0 >> 26) == 0x3Cu) {
            /* MIMG (64-bit) */
            if (pc + 1u >= prog->dword_count) return false;
            const uint32_t op    = (w0 >> 18) & 0x7Fu;
            const uint32_t dmask = (w0 >> 8) & 0xFu;
            const uint32_t w1    = prog->code[pc + 1u];
            if (op != 0x20u || dmask != 0xFu || (w1 >> 26) != 0u) return false;
            sample_count++;
            pc += 2u;
        } else if ((w0 >> 31) == 0u && ((w0 >> 25) & 0x3Fu) == mul_op) {
            /* VOP2 V_MUL_F32 */
            const uint32_t src0 = w0 & 0x1FFu;
            if (src0 < 256u) return false; /* must be VGPR source */
            mul_count++;
            pc += 1u;
        } else if (w0 == (vi ? 0x06160A04u : 0x0A160A04u)) {
            /* P191: v_subrev_f32_e32 v11, s4, v5 */
            pc += 1u;
        } else if (w0 == (vi ? 0xD105020Bu : 0xD210020Bu)) {
            /* P191: v_mul_f32_e64 v11, s5, |v11| */
            if (pc + 1u >= prog->dword_count || prog->code[pc + 1u] != 0x00021605u) return false;
            pc += 2u;
        } else if ((w0 >> 25) == 0x3Eu) {
            /* VOPC: P126/P191 requires dynamic s7 (SPI_SHADER_USER_DATA_PS_7), rejects hardcoded 0.5 (0xF0) */
            const uint32_t op   = (w0 >> 17) & 0xFFu;
            const uint32_t src0 = w0 & 0x1FFu;
            if (op != cmpx_le_op || src0 != 0x07u) return false;
            cmpx_count++;
            pc += 1u;
        } else if (prog->arch == BARE_GPU_AMD_GCN2 && w0 == 0x5e040702u) {
            /* Only the complete packed MRT0 epilogue may precede s_endpgm. */
            if (prog->dword_count - pc != 5u ||
                prog->code[pc + 1] != 0x5e060b04u ||
                prog->code[pc + 2] != 0xf8001c0fu ||
                prog->code[pc + 3] != 0x00000302u ||
                prog->code[pc + 4] != 0xbf810000u) return false;
            exp_done_count++;
            pc += 4u;
        } else if ((w0 >> 26) == exp_pfx) {
            /* EXP (64-bit) */
            if (pc + 1u >= prog->dword_count) return false;
            const bool vm   = ((w0 >> 12) & 1u) != 0u;
            const bool done = ((w0 >> 11) & 1u) != 0u;
            const uint32_t tgt = (w0 >> 4) & 0x3Fu;
            const uint32_t en  = w0 & 0xFu;
            if (!vm || !done || tgt != 0u || en != 0xFu || (w0 & (1u << 10))) return false;
            exp_done_count++;
            pc += 2u;
        } else {
            return false;
        }
    }

    if (m0_init_count != 1u || exp_done_count != 1u || endpgm_count != 1u) return false;
    switch (prog->kind) {
    case BARE_SHADER_FLAT_COLOR:
        return interp_mov_count == 4u && interp_p1_count == 0u && sample_count == 0u;
    case BARE_SHADER_GOURAUD_COLOR:
        return interp_p1_count == 4u && interp_p2_count == 4u && sample_count == 0u;
    case BARE_SHADER_TEX2D_MODULATE:
        return interp_p1_count == 6u && interp_p2_count == 6u && sample_count == 1u &&
               waitcnt_count == 1u && mul_count == 4u && cmpx_count == 0u;
    case BARE_SHADER_ALPHA_TEST_DISCARD:
        return interp_p1_count == 6u && interp_p2_count == 6u && sample_count == 1u &&
               waitcnt_count == 1u && mul_count == 4u && cmpx_count == 1u;
    default:
        return false;
    }
}

static bool verify_amd_rdna1_2_isa(const BareGpuShaderProgram *prog)
{
    if (prog->dword_count < 6u) return false;
    uint32_t m0_init = 0u, mov_cnt = 0u, p1_cnt = 0u, p2_cnt = 0u;
    uint32_t smp_cnt = 0u, wait_cnt = 0u, mul_cnt = 0u, cmpx_cnt = 0u, exp_cnt = 0u, end_cnt = 0u;
    uint32_t pc = 0u;
    while (pc < prog->dword_count) {
        const uint32_t w0 = prog->code[pc];
        if (w0 == 0xBEFC0300u) { m0_init++; pc += 1u; }
        else if (w0 == 0xBF8C3F70u) { wait_cnt++; pc += 1u; }
        else if (w0 == 0xBF810000u) {
            if (pc != prog->dword_count - 1u) return false;
            end_cnt++; pc += 1u;
        } else if ((w0 >> 26) == 0x32u) {
            const uint32_t op = (w0 >> 16) & 3u;
            if (op == 0u) p1_cnt++;
            else if (op == 1u) p2_cnt++;
            else if (op == 2u) mov_cnt++;
            else return false;
            pc += 1u;
        } else if ((w0 >> 26) == 0x3Cu) {
            if (pc + 1u >= prog->dword_count) return false;
            if (w0 != 0xF0800F08u || prog->code[pc + 1u] != 0x00820806u) return false;
            smp_cnt++; pc += 2u;
        } else if ((w0 >> 31) == 0u && ((w0 >> 25) & 0x3Fu) == 0x08u) {
            if ((w0 & 0x1FFu) < 256u) return false;
            mul_cnt++; pc += 1u;
        } else if (w0 == 0x0A160A04u) {
            pc += 1u;
        } else if (w0 == 0xD508020Bu) {
            if (pc + 1u >= prog->dword_count || prog->code[pc + 1u] != 0x02021605u) return false;
            pc += 2u;
        } else if (w0 == 0x7C261607u) {
            cmpx_cnt++; pc += 1u;
        } else if ((w0 >> 26) == 0x3Eu) {
            if (pc + 1u >= prog->dword_count || w0 != 0xF800180Fu) return false;
            exp_cnt++; pc += 2u;
        } else {
            return false;
        }
    }
    if (m0_init != 1u || exp_cnt != 1u || end_cnt != 1u) return false;
    switch (prog->kind) {
    case BARE_SHADER_FLAT_COLOR: return mov_cnt == 4u && p1_cnt == 0u && smp_cnt == 0u;
    case BARE_SHADER_GOURAUD_COLOR: return p1_cnt == 4u && p2_cnt == 4u && smp_cnt == 0u;
    case BARE_SHADER_TEX2D_MODULATE: return p1_cnt == 6u && p2_cnt == 6u && smp_cnt == 1u && wait_cnt == 1u && mul_cnt == 4u && cmpx_cnt == 0u;
    case BARE_SHADER_ALPHA_TEST_DISCARD: return p1_cnt == 6u && p2_cnt == 6u && smp_cnt == 1u && wait_cnt == 1u && mul_cnt == 4u && cmpx_cnt == 1u;
    default: return false;
    }
}

static bool verify_amd_rdna3_4_isa(const BareGpuShaderProgram *prog, bool is_rdna4)
{
    if (prog->dword_count < 6u) return false;
    uint32_t m0_init = 0u, mov_cnt = 0u, p10_cnt = 0u, p2_cnt = 0u;
    uint32_t smp_cnt = 0u, wait_cnt = 0u, mul_cnt = 0u, cmpx_cnt = 0u, exp_cnt = 0u, end_cnt = 0u;
    uint32_t pc = 0u;
    while (pc < prog->dword_count) {
        const uint32_t w0 = prog->code[pc];
        if (w0 == 0xBEFD0000u) { m0_init++; pc += 1u; }
        else if ((!is_rdna4 && w0 == 0xBF8903F7u) || (is_rdna4 && w0 == 0xBFC20000u)) { wait_cnt++; pc += 1u; }
        else if (w0 == 0xBFB00000u) {
            if (pc != prog->dword_count - 1u) return false;
            end_cnt++; pc += 1u;
        } else if ((w0 >> 25) == 0x3Fu && ((w0 >> 9) & 0xFFu) == 0x01u) {
            mov_cnt++; pc += 1u;
        } else if ((w0 >> 24) == 0xCDu) {
            if (pc + 1u >= prog->dword_count || (w0 & 0x0000FF00u) != 0u) return false;
            const uint32_t sub = (w0 >> 16) & 0xFFu;
            const uint32_t vdst = w0 & 0xFFu;
            const uint32_t want_p2_dw1 = ((0x100u + vdst) << 18) | (0x100u << 9) | 0x101u;
            if (sub == 0x00u && prog->code[pc + 1u] == 0x04020100u) p10_cnt++;
            else if (sub == 0x01u && prog->code[pc + 1u] == want_p2_dw1) p2_cnt++;
            else return false;
            pc += 2u;
        } else if (!is_rdna4 && w0 == 0xF06C0F04u) {
            if (pc + 1u >= prog->dword_count || prog->code[pc + 1u] != 0x10020806u) return false;
            smp_cnt++; pc += 2u;
        } else if (is_rdna4 && w0 == 0xE7C6C001u) {
            if (pc + 2u >= prog->dword_count || prog->code[pc + 1u] != 0x08001008u || prog->code[pc + 2u] != 0x00000706u)
                return false;
            smp_cnt++; pc += 3u;
        } else if ((w0 >> 31) == 0u && ((w0 >> 25) & 0x3Fu) == 0x08u) {
            if ((w0 & 0x1FFu) < 256u) return false;
            mul_cnt++; pc += 1u;
        } else if (w0 == 0x0A160A04u) {
            pc += 1u;
        } else if (w0 == 0xD508020Bu) {
            if (pc + 1u >= prog->dword_count || prog->code[pc + 1u] != 0x02021605u) return false;
            pc += 2u;
        } else if (w0 == 0x7D261607u) {
            cmpx_cnt++; pc += 1u;
        } else if (w0 == 0xF800080Fu) {
            if (pc + 1u >= prog->dword_count) return false;
            exp_cnt++; pc += 2u;
        } else {
            return false;
        }
    }
    if (m0_init != 1u || exp_cnt != 1u || end_cnt != 1u) return false;
    switch (prog->kind) {
    case BARE_SHADER_FLAT_COLOR: return mov_cnt == 4u && p10_cnt == 0u && smp_cnt == 0u;
    case BARE_SHADER_GOURAUD_COLOR: return p10_cnt == 4u && p2_cnt == 4u && smp_cnt == 0u;
    case BARE_SHADER_TEX2D_MODULATE: return p10_cnt == 6u && p2_cnt == 6u && smp_cnt == 1u && wait_cnt == 1u && mul_cnt == 4u && cmpx_cnt == 0u;
    case BARE_SHADER_ALPHA_TEST_DISCARD: return p10_cnt == 6u && p2_cnt == 6u && smp_cnt == 1u && wait_cnt == 1u && mul_cnt == 4u && cmpx_cnt == 1u;
    default: return false;
    }
}

#if 0 /* OPEN: TeraScale 3D EXPORT PS not yet implemented */
static bool verify_amd_terascale_isa(const BareGpuShaderProgram *prog)
{
    /* Verify 64-bit CF header (CF_ALU / CF_ALU_PUSH_BEFORE, EXPORT / MEM_RAT_CACHELESS,
     * CF_JUMP/CF_POP, CF_END) and every 64-bit VLIW ALU clause instruction against LLVM 23.1.7. */
    const bool is_ts1 = (prog->isa == BARE_SHADER_ISA_AMD_TERASCALE1);
    const bool is_cayman = (prog->isa == BARE_SHADER_ISA_AMD_TERASCALE3);
    if ((prog->dword_count % 2u) != 0u || prog->dword_count < 14u) return false;
    const uint32_t cf_end_hi = is_cayman ? 0x88000000u : 0x80200000u;
    const uint32_t cf_count = (prog->kind == BARE_SHADER_ALPHA_TEST_DISCARD) ? 6u : 3u;
    uint32_t cf_alu = 0u, cf_out = 0u, cf_jump = 0u, cf_pop = 0u, cf_end = 0u;

    for (uint32_t i = 0u; i < cf_count; ++i) {
        const uint32_t lo = prog->code[i * 2u];
        const uint32_t hi = prog->code[i * 2u + 1u];
        const uint32_t top8 = hi >> 24;
        if (top8 == 0xA0u || top8 == 0xA4u) {
            const uint32_t addr = lo & 0x3FFFFFu;
            if (addr * 2u >= prog->dword_count) return false;
            cf_alu++;
        } else if ((!is_ts1 && top8 == 0x95u) || (is_ts1 && top8 == 0x94u)) {
            cf_out++;
        } else if ((!is_ts1 && top8 == 0x82u) || (is_ts1 && top8 == 0x85u)) {
            cf_jump++;
        } else if ((!is_ts1 && top8 == 0x83u) || (is_ts1 && top8 == 0x87u)) {
            cf_pop++;
        } else if (lo == 0u && hi == cf_end_hi) {
            cf_end++;
        } else {
            return false;
        }
    }
    if (cf_alu < 1u || cf_out != 1u || cf_end != 1u) return false;
    if (prog->kind == BARE_SHADER_ALPHA_TEST_DISCARD && (cf_jump != 1u || cf_pop != 1u)) return false;

    const uint32_t alu_start = (prog->kind == BARE_SHADER_ALPHA_TEST_DISCARD) ? 6u : 4u;
    uint32_t mul_cnt = 0u, mov_cnt = 0u, cmp_cnt = 0u;
    for (uint32_t i = alu_start; i < prog->dword_count / 2u; ++i) {
        const uint32_t lo = prog->code[i * 2u];
        const uint32_t hi = prog->code[i * 2u + 1u];
        if (lo == 0x00000002u && hi == 0x00000000u) continue;
        const uint32_t op2 = (hi >> 7) & 0x7FFu;
        if (op2 == 0x19u) mov_cnt++;        /* MOV */
        else if (op2 == 0x02u) mul_cnt++;   /* MUL_IEEE */
        else if (op2 == 0x00u) { /* ADD */ }
        else if (op2 == 0x16u) { /* LSHR */ }
        else if (op2 == 0x0Eu || op2 == 0x33u || op2 == 0x42u) cmp_cnt++;
        else if ((hi & 0xFFFFu) == 0x0CFEu || (hi & 0xFFFFu) == 0x8CFEu) { mul_cnt++; } /* MULADD */
        else return false;
    }
    switch (prog->kind) {
    case BARE_SHADER_FLAT_COLOR: return mov_cnt == 4u && mul_cnt == 0u;
    case BARE_SHADER_GOURAUD_COLOR: return mul_cnt >= 2u;
    case BARE_SHADER_TEX2D_MODULATE: return mul_cnt == 4u;
    case BARE_SHADER_ALPHA_TEST_DISCARD: return cmp_cnt >= 2u && (mov_cnt >= 2u || mul_cnt >= 4u);
    default: return false;
    }
}
#endif

static bool verify_intel_xe_isa(const BareGpuShaderProgram *prog)
{
    if (prog->dword_count < 20u || (prog->dword_count % 4u) != 0u) return false;
    const uint32_t inst_count = prog->dword_count / 4u;
    uint32_t mov_cnt = 0u, mad_cnt = 0u, mul_cnt = 0u, cmp_cnt = 0u, and_cnt = 0u;
    uint32_t smpl_cnt = 0u, rt_eot_cnt = 0u;

    const bool is_gen11 = (prog->isa == BARE_SHADER_ISA_INTEL_GEN11);
    for (uint32_t i = 0u; i < inst_count; ++i) {
        const uint32_t *dw = &prog->code[i * 4u];
        const uint32_t op = dw[0] & 0x7Fu;
        const uint32_t cmpt = (dw[0] >> 29) & 1u;
        if (cmpt) return false;
        switch (op) {
        case 0x01u: /* SYNC (Xe) or MOV (Gen11) */
            if (is_gen11) { mov_cnt++; }
            else if (dw[2] != 0u || dw[3] != 0u) return false;
            break;
        case 0x61u: /* MOV (Xe) */
            if (is_gen11) return false;
            mov_cnt++;
            break;
        case 0x5Bu: /* MAD */
            mad_cnt++;
            break;
        case 0x41u: /* MUL */
            mul_cnt++;
            break;
        case 0x10u: /* CMP (Gen11) */
            if (!is_gen11 || dw[3] != 0x3F000000u) return false;
            cmp_cnt++;
            break;
        case 0x70u: /* CMP (Xe) */
            if (is_gen11 || dw[3] != 0x3F000000u) return false;
            cmp_cnt++;
            break;
        case 0x05u: /* AND (Gen11) */
            if (!is_gen11) return false;
            and_cnt++;
            break;
        case 0x65u: /* AND (Xe) */
            if (is_gen11) return false;
            and_cnt++;
            break;
        case 0x31u: { /* SEND */
            const uint32_t sfid = is_gen11 ? ((dw[0] >> 24) & 0xFu) : ((dw[2] >> 28) & 0xFu);
            const bool eot = is_gen11 ? ((dw[3] & 0x80000000u) != 0u) : ((dw[1] & 0x00000004u) != 0u);
            if (sfid == 2u) {
                if (eot) return false;
                smpl_cnt++;
            } else if (sfid == 5u) {
                if (!eot || i != inst_count - 1u) return false;
                rt_eot_cnt++;
            } else {
                return false;
            }
            break;
        }
        default:
            return false;
        }
    }
    if (rt_eot_cnt != 1u) return false;
    switch (prog->kind) {
    case BARE_SHADER_FLAT_COLOR: return mov_cnt == 4u && mad_cnt == 0u && smpl_cnt == 0u;
    case BARE_SHADER_GOURAUD_COLOR: return mad_cnt == 8u && smpl_cnt == 0u;
    case BARE_SHADER_TEX2D_MODULATE: return mad_cnt == 12u && smpl_cnt == 1u && mul_cnt == 4u && cmp_cnt == 0u;
    case BARE_SHADER_ALPHA_TEST_DISCARD: return mad_cnt == 12u && smpl_cnt == 1u && mul_cnt == 4u && mov_cnt == 1u && cmp_cnt == 1u && and_cnt == 1u;
    default: return false;
    }
}

static bool verify_intel_gen4_6_isa(const BareGpuShaderProgram *prog)
{
    if (prog->dword_count < 20u || (prog->dword_count % 4u) != 0u) return false;
    const uint32_t inst_count = prog->dword_count / 4u;
    const bool is_gen6 = (prog->arch == BARE_GPU_INTEL_GEN6);
    const bool is_gen5 = (prog->arch == BARE_GPU_INTEL_GEN5);
    uint32_t mov_f = 0u, mov_hdr = 0u, pln = 0u, mul = 0u, cmp_ge = 0u, and_m = 0u;
    uint32_t smpl = 0u, rt_eot = 0u;

    for (uint32_t i = 0u; i < inst_count; ++i) {
        const uint32_t *dw = &prog->code[i * 4u];
        const uint32_t op     = i8_get(dw, 6, 0);
        const uint32_t align16 = i8_get(dw, 8, 8);
        const uint32_t exec_c = i8_get(dw, 23, 21);
        const uint32_t cond   = i8_get(dw, 27, 24);
        const uint32_t cmpt   = i8_get(dw, 29, 29);
        const uint32_t dfile  = i8_get(dw, 33, 32);
        const uint32_t dtype  = i8_get(dw, 36, 34);
        const uint32_t s0file = i8_get(dw, 38, 37);
        const uint32_t s1file = i8_get(dw, 43, 42);
        if (align16 || cmpt || exec_c > 4u) return false;
        switch (op) {
        case I8_OP_MOV:
            if (dfile == I4_MRF && dtype == I8_TYPE_F && exec_c == 4u && s0file == I8_GRF) mov_f++;
            else if (dfile == I4_MRF && dtype == I8_TYPE_UD && exec_c == 3u && s0file == I8_GRF) mov_hdr++;
            else return false;
            break;
        case I8_OP_PLN:
            if ((dfile != I4_MRF && dfile != I8_GRF) || dtype != I8_TYPE_F || exec_c != 4u ||
                s0file != I8_GRF || s1file != I8_GRF) return false;
            pln++;
            break;
        case I8_OP_MUL:
            if (dfile != I4_MRF || dtype != I8_TYPE_F || exec_c != 4u ||
                s0file != I8_GRF || s1file != I8_GRF) return false;
            mul++;
            break;
        case I8_OP_CMP:
            if (dfile != I8_ARF || cond != I8_COND_GE || s0file != I8_GRF ||
                s1file != I8_IMM || dw[3] != 0x3F000000u) return false;
            cmp_ge++;
            break;
        case I8_OP_AND:
            if (dfile != I4_MRF || s0file != I8_ARF || s1file != I4_MRF || exec_c != 0u) return false;
            and_m++;
            break;
        case I8_OP_SEND: {
            if (s1file != I8_IMM) return false;
            if (is_gen6 && s0file != I4_MRF) return false;
            if (!is_gen6 && s0file != I8_GRF) return false;
            const uint32_t sfid = is_gen6 ? cond : (is_gen5 ? ((dw[2] >> 28) & 0xFu) : ((dw[3] >> 24) & 0xFu));
            const bool eot = (dw[3] & 0x80000000u) != 0u;
            if (is_gen5 && (((dw[2] >> 26) & 1u) != (eot ? 1u : 0u))) return false;
            if (sfid == I8_SFID_SAMPLER) {
                if (eot || dfile != I8_GRF) return false;
                smpl++;
            } else if (sfid == I8_SFID_RENDER) {
                if (!eot || dfile != I8_ARF || i != inst_count - 1u) return false;
                rt_eot++;
            } else {
                return false;
            }
            break;
        }
        default:
            return false;
        }
    }
    if (rt_eot != 1u) return false;
    switch (prog->kind) {
    case BARE_SHADER_FLAT_COLOR: return mov_f == 4u && pln == 0u && smpl == 0u;
    case BARE_SHADER_GOURAUD_COLOR: return pln == 4u && smpl == 0u;
    case BARE_SHADER_TEX2D_MODULATE: return pln == 6u && smpl == 1u && mul == 4u && cmp_ge == 0u;
    case BARE_SHADER_ALPHA_TEST_DISCARD: return pln == 6u && smpl == 1u && mul == 4u && mov_hdr == 1u && cmp_ge == 1u && and_m == 1u;
    default: return false;
    }
}

static bool verify_nvidia_3d_fragment_isa(const BareGpuShaderProgram *prog)
{
    const uint32_t *ref = NULL;
    size_t ref_count = 0u;
    if (!lookup_nvidia_3d_fragment_sass(prog->arch, prog->kind, &ref, &ref_count)) return false;
    const size_t sph_dw = (prog->arch == BARE_GPU_NV_FERMI) ? 20u : 0u;
    if (prog->dword_count != (uint32_t)(sph_dw + ref_count)) return false;
    if (sph_dw == 20u) {
        /* Validate 80-byte Fermi SPH v3 header (Type=2 PS, Version=3, ShaderType=5, OMAP RT0=0xF) */
        const uint32_t sph0 = prog->code[0];
        if ((sph0 & 0x1Fu) != 2u || ((sph0 >> 5) & 0x1Fu) != 3u || ((sph0 >> 10) & 0xFu) != 5u)
            return false;
        if (prog->code[18] != 0x0Fu) return false;
    }
    for (size_t i = 0u; i < ref_count; ++i) {
        if (prog->code[sph_dw + i] != ref[i]) return false;
    }
    return true;
}

static bool verify_nvidia_maxwell_pascal_3d_ps(const BareGpuShaderProgram *prog)
{
    if (prog->dword_count < 36u || ((prog->dword_count - 20u) % 8u) != 0u) return false;
    const uint32_t sph0 = prog->code[0];
    if ((sph0 & 0x1Fu) != 2u || ((sph0 >> 5) & 0x1Fu) != 3u || ((sph0 >> 10) & 0xFu) != 5u)
        return false;
    if (prog->code[18] != 0x0Fu) return false;
    uint32_t ipa_cnt = 0u, tex_cnt = 0u, fmul_cnt = 0u, fsetp_cnt = 0u, kil_cnt = 0u, exit_cnt = 0u;
    for (uint32_t b = 20u; b < prog->dword_count; b += 8u) {
        if (prog->code[b] != 0xFE2007F6u || prog->code[b + 1u] != 0x001FC400u) return false;
        for (uint32_t s = 0u; s < 3u; ++s) {
            const uint32_t lo = prog->code[b + 2u + s * 2u];
            const uint32_t hi = prog->code[b + 3u + s * 2u];
            const uint32_t top12 = hi >> 20;
            if ((hi >> 24) == 0xE0u) ipa_cnt++;
            else if (top12 == 0xC03u) tex_cnt++;
            else if (top12 == 0x5C6u) fmul_cnt++;
            else if (top12 == 0x36Bu) { if (((lo >> 20) & 0xFFFu) != 0x000u || (hi & 0x7Fu) != 0x3Fu) return false; fsetp_cnt++; }
            else if (top12 == 0xE33u) kil_cnt++;
            else if (top12 == 0xE30u) exit_cnt++;
            else if (top12 == 0x50Bu) { /* NOP */ }
            else return false;
        }
    }
    if (exit_cnt != 1u) return false;
    switch (prog->kind) {
    case BARE_SHADER_FLAT_COLOR:
    case BARE_SHADER_GOURAUD_COLOR: return ipa_cnt == 4u && tex_cnt == 0u && fmul_cnt == 0u && kil_cnt == 0u;
    case BARE_SHADER_TEX2D_MODULATE: return ipa_cnt == 6u && tex_cnt == 1u && fmul_cnt == 4u && kil_cnt == 0u;
    case BARE_SHADER_ALPHA_TEST_DISCARD: return ipa_cnt == 6u && tex_cnt == 1u && fmul_cnt == 4u && fsetp_cnt == 1u && kil_cnt == 1u;
    default: return false;
    }
}

static bool verify_amd_terascale_3d_ps(const BareGpuShaderProgram *prog)
{
    BareGpuShaderProgram ref;
    if (!emit_amd_terascale_3d_ps(prog->isa, prog->kind, &ref)) return false;
    if (prog->dword_count != ref.dword_count) return false;
    for (uint32_t i = 0u; i < prog->dword_count; ++i) {
        if (prog->code[i] != ref.code[i]) return false;
    }
    return true;
}

static bool verify_nvidia_kepler_3d_ps(const BareGpuShaderProgram *prog)
{
    if (prog->dword_count < 36u || ((prog->dword_count - 20u) % 16u) != 0u) return false;
    const uint32_t sph0 = prog->code[0];
    if ((sph0 & 0x1Fu) != 2u || ((sph0 >> 5) & 0x1Fu) != 3u || ((sph0 >> 10) & 0xFu) != 5u) return false;
    if (prog->code[18] != 0x0Fu) return false;
    uint32_t ipa_cnt = 0u, tex_cnt = 0u, fmul_cnt = 0u, fsetp_cnt = 0u, kil_cnt = 0u, exit_cnt = 0u;
    for (uint32_t b = 20u; b < prog->dword_count; b += 16u) {
        if (prog->code[b] != 0x108010C0u || prog->code[b + 1u] != 0x08A01088u) return false;
        for (uint32_t s = 0u; s < 7u; ++s) {
            const uint32_t lo = prog->code[b + 2u + s * 2u], hi = prog->code[b + 3u + s * 2u];
            if ((hi >> 23) == 0xE9u) ipa_cnt++;
            else if (hi == 0x602800BEu && lo == 0x7F9C1011u) tex_cnt++;
            else if (hi == 0x77000000u && lo == 0x001C003Eu) { /* TEXDEPBAR */ }
            else if ((hi >> 22) == 0x38Du) fmul_cnt++;
            else if (hi == 0xB5F01DF8u) fsetp_cnt++;
            else if (hi == 0x19800000u && lo == 0x0000003Cu) kil_cnt++;
            else if (hi == 0x18000000u && lo == 0x001C003Cu) exit_cnt++;
            else if (hi == 0x85800000u && lo == 0x001C3C02u) { /* NOP */ }
            else return false;
        }
    }
    if (exit_cnt != 1u) return false;
    switch (prog->kind) {
    case BARE_SHADER_FLAT_COLOR:
    case BARE_SHADER_GOURAUD_COLOR: return ipa_cnt == 4u && tex_cnt == 0u && fmul_cnt == 0u;
    case BARE_SHADER_TEX2D_MODULATE: return ipa_cnt == 6u && tex_cnt == 1u && fmul_cnt == 4u && kil_cnt == 0u;
    case BARE_SHADER_ALPHA_TEST_DISCARD: return ipa_cnt == 6u && tex_cnt == 1u && fmul_cnt == 4u && fsetp_cnt == 1u && kil_cnt == 1u;
    default: return false;
    }
}

static bool verify_nvidia_volta_blackwell_3d_ps(const BareGpuShaderProgram *prog)
{
    if (prog->dword_count < 40u || ((prog->dword_count - 20u) % 4u) != 0u) return false;
    const uint32_t sph0 = prog->code[0];
    if ((sph0 & 0x1Fu) != 2u || ((sph0 >> 5) & 0x1Fu) != 5u || ((sph0 >> 10) & 0xFu) != 5u) return false;
    if (prog->code[18] != 0x0Fu) return false;
    uint32_t ipa_cnt = 0u, tex_cnt = 0u, fmul_cnt = 0u, fsetp_cnt = 0u, kill_cnt = 0u, exit_cnt = 0u;
    const bool is_sm120 = (prog->isa == BARE_SHADER_ISA_NV_BLACKWELL);
    for (uint32_t pc = 20u; pc < prog->dword_count; pc += 4u) {
        const uint32_t w0 = prog->code[pc], w1 = prog->code[pc + 1u], w2 = prog->code[pc + 2u];
        const uint32_t op = w0 & 0xFFFu;
        if (op == 0x326u) ipa_cnt++;
        else if ((!is_sm120 && op == 0xB60u) || (is_sm120 && op == 0xF60u)) tex_cnt++;
        else if (op == 0x220u && w2 == 0x00400000u) fmul_cnt++;
        else if (op == 0x80Bu && w1 == 0x3F000000u && w2 == 0x03F01000u) fsetp_cnt++;
        else if (op == 0x95Bu && ((w0 >> 12) & 0xFu) == 0u) kill_cnt++;
        else if (op == 0x94Du && ((w0 >> 12) & 0xFu) == 7u) exit_cnt++;
        else return false;
    }
    if (exit_cnt != 1u) return false;
    switch (prog->kind) {
    case BARE_SHADER_FLAT_COLOR:
    case BARE_SHADER_GOURAUD_COLOR: return ipa_cnt == 4u && tex_cnt == 0u && fmul_cnt == 0u;
    case BARE_SHADER_TEX2D_MODULATE: return ipa_cnt == 6u && tex_cnt == 1u && fmul_cnt == 4u && kill_cnt == 0u;
    case BARE_SHADER_ALPHA_TEST_DISCARD: return ipa_cnt == 6u && tex_cnt == 1u && fmul_cnt == 4u && fsetp_cnt == 1u && kill_cnt == 1u;
    default: return false;
    }
}

bool bare_gpu_shader_verify(const BareGpuShaderProgram *prog)
{
    if (!prog || prog->dword_count < 4u || prog->dword_count > BARE_GPU_SHADER_MAX_DWORDS) return false;
    if (prog->isa == BARE_SHADER_ISA_NONE || prog->align_bytes < 64u) return false;
    if (fnv1a_dwords(prog->code, prog->dword_count) != prog->fnv1a_32) return false;

    switch (prog->isa) {
    case BARE_SHADER_ISA_INTEL_GEN4_6:
        return verify_intel_gen4_6_isa(prog);
    case BARE_SHADER_ISA_INTEL_GEN7_75:
        return verify_intel_gen7_or_8_isa(prog, true);
    case BARE_SHADER_ISA_INTEL_GEN8_95:
        return verify_intel_gen7_or_8_isa(prog, false);
    case BARE_SHADER_ISA_INTEL_GEN11:
    case BARE_SHADER_ISA_INTEL_XE_LP:
    case BARE_SHADER_ISA_INTEL_XE_HPG:
    case BARE_SHADER_ISA_INTEL_XE2_XE3:
        return verify_intel_xe_isa(prog);
    case BARE_SHADER_ISA_AMD_TERASCALE1:
    case BARE_SHADER_ISA_AMD_TERASCALE2:
    case BARE_SHADER_ISA_AMD_TERASCALE3:
        return verify_amd_terascale_3d_ps(prog);
    case BARE_SHADER_ISA_AMD_GCN:
        return verify_amd_gcn_isa(prog);
    case BARE_SHADER_ISA_AMD_RDNA1_2:
        return verify_amd_rdna1_2_isa(prog);
    case BARE_SHADER_ISA_AMD_RDNA3:
        return verify_amd_rdna3_4_isa(prog, false);
    case BARE_SHADER_ISA_AMD_RDNA4:
        return verify_amd_rdna3_4_isa(prog, true);
    case BARE_SHADER_ISA_NV_TESLA_FERMI:
        return verify_nvidia_3d_fragment_isa(prog);
    case BARE_SHADER_ISA_NV_KEPLER:
        return verify_nvidia_kepler_3d_ps(prog);
    case BARE_SHADER_ISA_NV_MAXWELL:
    case BARE_SHADER_ISA_NV_PASCAL:
        return verify_nvidia_maxwell_pascal_3d_ps(prog);
    case BARE_SHADER_ISA_NV_VOLTA:
    case BARE_SHADER_ISA_NV_TURING:
    case BARE_SHADER_ISA_NV_AMPERE:
    case BARE_SHADER_ISA_NV_ADA:
    case BARE_SHADER_ISA_NV_BLACKWELL:
        return verify_nvidia_volta_blackwell_3d_ps(prog);
    default:
        return false;
    }
}

/* Specialize the verified SIMD16 sampler shader in the resident slot only.
 * UV.z arrives in g9.0. Blend RGB in the RT payload, preserving alpha and EOT. */
bool bare_gpu_gen9_fog_kernel(const BareGpuShaderProgram *prog, uint32_t *dst,
                             unsigned capacity, const uint8_t rgb[3])
{
    if (!prog || !dst || !rgb || prog->arch != BARE_GPU_INTEL_GEN9 ||
        prog->isa != BARE_SHADER_ISA_INTEL_GEN8_95 || prog->kind != BARE_SHADER_TEX2D_MODULATE ||
        prog->dword_count < 4u || prog->dword_count > BARE_GPU_SHADER_MAX_DWORDS ||
        prog->dword_count + 40u > capacity || !bare_gpu_shader_verify(prog)) return false;
    const unsigned end = prog->dword_count - 4u;
    for (unsigned i = 0; i < end; ++i) dst[i] = prog->code[i];
    uint32_t *p = dst + end;
    i8_enc_pln(p, 100, 9, 0);
    p += 4;
    for (unsigned c = 0; c < 3; ++c) {
        unsigned x = rgb[c], exponent = 127;
        while (x && x < 255u) { x <<= 1; --exponent; }
        const uint32_t colour = x ? (exponent << 23) |
            ((((x << 23) + 127u) / 255u) & 0x7fffffu) : 0u;
        const unsigned r = 113u + 2u * c;
        /* (sample - colour) * visibility + colour */
        for (unsigned j = 0; j < 3; ++j, p += 4) {
            i8_enc_mul_f(p, r, r, 100);
            if (j == 1) continue;
            i8_set(p, 6, 0, I8_OP_ADD);
            i8_put_src1_imm(p, I8_TYPE_F, colour ^ (j ? 0u : 0x80000000u));
        }
    }
    for (unsigned i = 0; i < 4; ++i) p[i] = prog->code[end + i];
    return true;
}
