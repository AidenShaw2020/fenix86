/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_GPU_SHADERS_H
#define FENIX86_GPU_SHADERS_H

#include "gpu_arch.h"

typedef enum {
    BARE_SHADER_FLAT_COLOR = 0,
    BARE_SHADER_GOURAUD_COLOR,
    BARE_SHADER_TEX2D_MODULATE,
    BARE_SHADER_ALPHA_TEST_DISCARD,
    BARE_SHADER_KIND_COUNT
} BareGpuShaderKind;

typedef enum {
    BARE_SHADER_ISA_NONE = 0,
    /* Intel EU / Xe ISA families (Gen 4.5 .. Xe3) */
    BARE_SHADER_ISA_INTEL_GEN4_6,
    BARE_SHADER_ISA_INTEL_GEN7_75,
    BARE_SHADER_ISA_INTEL_GEN8_95,
    BARE_SHADER_ISA_INTEL_GEN11,
    BARE_SHADER_ISA_INTEL_XE_LP,
    BARE_SHADER_ISA_INTEL_XE_HPG,
    BARE_SHADER_ISA_INTEL_XE2_XE3,
    /* AMD VLIW / GCN / RDNA ISA families (TeraScale 1 .. RDNA 4) */
    BARE_SHADER_ISA_AMD_TERASCALE1,
    BARE_SHADER_ISA_AMD_TERASCALE2,
    BARE_SHADER_ISA_AMD_TERASCALE3,
    BARE_SHADER_ISA_AMD_GCN,
    BARE_SHADER_ISA_AMD_RDNA1_2,
    BARE_SHADER_ISA_AMD_RDNA3,
    BARE_SHADER_ISA_AMD_RDNA4,
    /* NVIDIA SASS families (Tesla .. Blackwell) */
    BARE_SHADER_ISA_NV_TESLA_FERMI,
    BARE_SHADER_ISA_NV_KEPLER,
    BARE_SHADER_ISA_NV_MAXWELL,
    BARE_SHADER_ISA_NV_PASCAL,
    BARE_SHADER_ISA_NV_VOLTA,
    BARE_SHADER_ISA_NV_TURING,
    BARE_SHADER_ISA_NV_AMPERE,
    BARE_SHADER_ISA_NV_ADA,
    BARE_SHADER_ISA_NV_BLACKWELL,
} BareGpuShaderIsa;

enum {
    BARE_GPU_SHADER_MAX_DWORDS = 128,
    BARE_GPU_SHADER_FLAG_NEEDS_SAMPLER  = 1u << 0,
    BARE_GPU_SHADER_FLAG_NEEDS_ALPHA    = 1u << 1,
    BARE_GPU_SHADER_FLAG_INTERP_COLOR   = 1u << 2,
    BARE_GPU_SHADER_FLAG_SIMD16         = 1u << 3,
    BARE_GPU_SHADER_FLAG_WAVE32         = 1u << 4,
    BARE_GPU_SHADER_FLAG_WAVE64         = 1u << 5,
};

typedef struct {
    BareGpuArch       arch;
    BareGpuShaderIsa  isa;
    BareGpuShaderKind kind;
    uint32_t          flags;
    uint32_t          align_bytes;
    uint16_t          reg_count;      /* GRF (Intel), VGPR (AMD), R-regs (NVIDIA) */
    uint16_t          scalar_regs;    /* SGPR (AMD) or uniform/payload regs */
    uint32_t          dword_count;
    uint32_t          fnv1a_32;
    uint32_t          code[BARE_GPU_SHADER_MAX_DWORDS];
} BareGpuShaderProgram;

/* Map any of the 35 GPU architectures to its shader ISA family. */
BareGpuShaderIsa bare_gpu_shader_isa(BareGpuArch arch);

/* Build a freestanding binary shader program for any of the 35 GPU architectures. */
bool bare_gpu_shader_build(const BareGpuProfile *prof, BareGpuShaderKind kind,
                           BareGpuShaderProgram *out);

/* Verify shader binary header, terminator opcode, alignment, and FNV-1a checksum. */
bool bare_gpu_gen9_fog_kernel(const BareGpuShaderProgram *prog, uint32_t *dst,
                             unsigned capacity, const uint8_t rgb[3]);
bool bare_gpu_shader_verify(const BareGpuShaderProgram *prog);

#endif
