/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_GPU_3D_H
#define FENIX86_GPU_3D_H

#include "gpu_arch.h"

enum {
    BARE_GPU_3D_DEPTH_TEST  = 1u << 0,
    BARE_GPU_3D_DEPTH_WRITE = 1u << 1,
    BARE_GPU_3D_GOURAUD     = 1u << 2,
    BARE_GPU_3D_TEXTURE     = 1u << 3,
    BARE_GPU_3D_ALPHA_BLEND = 1u << 4,
};

typedef struct {
    uint32_t x;      /* 28.4 subpixel X (WGPU_TRIANGLE_SUBPIXEL = 16) */
    uint32_t y;      /* 28.4 subpixel Y (WGPU_TRIANGLE_SUBPIXEL = 16) */
    uint32_t z16;    /* unsigned Z16 depth */
    uint32_t argb;   /* 0xAARRGGBB */
    uint32_t u;      /* 16.16 fixed-point texture U */
    uint32_t v;      /* 16.16 fixed-point texture V */
    uint32_t q;      /* low 16 bits reciprocal W, Gen9 fog visibility in bits 16..23 */
} BareGpuVertex3D;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t bpp;          /* 2 = RGB565, 4 = XRGB8888 */
    uint32_t color_pitch;
    uint32_t depth_pitch;
    uint64_t color_gpu;
    uint64_t depth_gpu;
    uint64_t tex_gpu;
    uint64_t state_gpu;    /* 4 KiB GPU-mapped Surface/Dynamic/Vertex State Buffer */
    uint32_t *state_cpu;   /* CPU pointer to state_gpu (1024 dwords) */
    uint64_t shader_gpu;   /* 4 KiB GPU-mapped Instruction Base (EU shader binary) */
    uint32_t tex_width;
    uint32_t tex_height;
    uint32_t tex_pitch;
    uint32_t tex_bpp;      /* 2 or 4 */
    uint32_t tex_flags;    /* WGPU_TEXTURE_* */
    uint64_t fence_gpu;
    uint32_t fence_value;
    uint32_t flags;        /* BARE_GPU_3D_* */
    uint32_t wgpu_flags;   /* Full WGPU_TRIANGLE_* blend/alpha-test/depth/Gouraud state */
    uint8_t  depth_func;   /* 1=NEVER .. 8=ALWAYS */
    BareGpuVertex3D v[3];
} BareGpuTriOp;

/* Return canonical NVIDIA 3D engine class (0x5097 Tesla .. 0xC997 Blackwell), or 0 for non-NVIDIA. */
uint32_t bare_gpu_nv_3d_class(BareGpuArch arch);

/* Encode a hardware-accurate 3D triangle command buffer for ANY of the 35 primary GPU architectures.
 * Covers Intel (Gen 4.5..Xe3), AMD (TeraScale 1..RDNA 4), and NVIDIA (Tesla..Blackwell).
 * Returns number of 32-bit dwords written, or 0 on invalid/unsupported arguments. */
size_t bare_gpu_encode_triangle(const BareGpuProfile *prof, const BareGpuTriOp *op,
                                uint32_t *out_dwords, size_t max_dwords);

/* The 4 KiB state page holds one list of up to 29 triangles, each with three 40-byte vertices
 * starting at byte 512. The first triangle is supplied by op. */
#define BARE_GEN9_TRI_LIMIT 29u
#define BARE_GEN9_FOG_LIMIT 27u
size_t bare_gpu_encode_gen9_list(const BareGpuProfile *prof, const BareGpuTriOp *op,
                                 const BareGpuVertex3D *more, unsigned count,
                                 uint32_t *out, size_t max_dwords);

#endif
