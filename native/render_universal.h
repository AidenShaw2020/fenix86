/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_RENDER_UNIVERSAL_H
#define FENIX86_RENDER_UNIVERSAL_H

#include "boot.h"
#include "gpu_universal/gpu_fw_loader.h"
#include "gpu_universal/gpu_velocity_bridge.h"
#include "wgpu_rect.h"
#include "wgpu_triangle.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    BARE_GPU_BACKEND_CPU_FALLBACK = 0,
    BARE_GPU_BACKEND_VIRGL,          /* Emulated VirtIO-GPU VirGL (1af4:1050) */
    BARE_GPU_BACKEND_GEN8_HW,        /* Intel Gen8 Cherryview/Broadwell active HW path */
    BARE_GPU_BACKEND_INTEL_NATIVE,   /* Intel Gen 4.5..7.5, Gen 9..Xe3 (12 archs) */
    BARE_GPU_BACKEND_AMD_NATIVE,     /* AMD TeraScale 1..RDNA 4 (12 archs) */
    BARE_GPU_BACKEND_NVIDIA_NATIVE,  /* NVIDIA Tesla..Blackwell (10 archs) */
} BareGpuActiveBackend;

typedef enum {
    BARE_GPU_ENGINE_2D_BLT = 0,      /* Intel BCS (0x22030, Gen6+) / RCS (Gen4.5-5), AMD CP PM4, NVIDIA Copy Subch 4 */
    BARE_GPU_ENGINE_3D_RENDER = 1,   /* Intel RCS (0x02030), AMD CP PM4, NVIDIA 3D Subch 0 */
} BareGpuEngineKind;

typedef enum {
    BARE_GPU_MMU_NONE = 0,
    BARE_GPU_MMU_INTEL_GGTT_32,      /* Gen 4.5..7.5: 32-bit GGTT PTEs in BAR0 + 0x200000 */
    BARE_GPU_MMU_INTEL_GGTT_64,      /* Gen 8..Xe3:   64-bit GGTT PTEs in BAR0 + 0x800000 */
    BARE_GPU_MMU_AMD_GART_VM0,       /* TeraScale..Polaris: VM_CONTEXT0 (0x153C/0x155C/0x157C) + VM_INV (0x1478) */
    BARE_GPU_MMU_AMD_GCVM0,          /* Vega..RDNA 4: GCVM_CONTEXT0 (0x1540..0x1550) + GCVM_INV (0x14A0) */
    BARE_GPU_MMU_NV_V1_PD_PT,        /* Tesla..Pascal: RAMIN(0x200) + BAR2_BLOCK(0x1714) + 2-level MMU v1 + 0x100CB0 */
    BARE_GPU_MMU_NV_V2_PD_PT,        /* Volta..Blackwell: RAMIN(0x200) + BAR2_BLOCK(0x1714) + 2-level MMU v2 + 0x100CB0 */
} BareGpuMmuModel;

typedef struct {
    uint32_t (*read32)(void *ctx, uintptr_t mmio_base, uint32_t reg_off);
    void     (*write32)(void *ctx, uintptr_t mmio_base, uint32_t reg_off, uint32_t val);
    void     (*write64)(void *ctx, uintptr_t mmio_base, uint32_t reg_off, uint64_t val);
    void     *ctx;
    void     (*on_dma_flush)(void *ctx, const void *ptr, size_t bytes);
} BareGpuMmioHooks;

/* DMA direction flags for BareGpuDmaOps.map_dma */
enum {
    BARE_GPU_DMA_READ  = 1u,
    BARE_GPU_DMA_WRITE = 2u,
    BARE_GPU_DMA_RW    = 3u,
};

/* Physical / DMA address translation & IOMMU policy hook.
 * When NULL, active Fenix86 runtime checks ACPI DMAR/IVRS (refusing active IOMMU translation
 * without an IOMMU mapper) and walks CR3 on x64 (or flat physical on IA-32).
 * When iommu_managed == true with non-NULL map_dma/unmap_dma, the driver safely maps every
 * GPU-accessible page through the platform IOMMU (respecting max_dma_addr) and unmaps all
 * handles on error rollback, S3 suspend, and teardown without disabling or bypassing IOMMU. */
typedef struct {
    bool (*translate_dma)(void *ctx, const void *cpu_ptr, size_t len, uint64_t *out_dma_addr);
    bool (*iommu_active)(void *ctx);
    void *ctx;
    bool (*map_dma)(void *ctx, uint32_t pci_address, const void *cpu_ptr, size_t len,
                    uint32_t dma_flags, uint64_t *out_iova, uint64_t *out_handle);
    void (*unmap_dma)(void *ctx, uint64_t handle);
    uint64_t max_dma_addr; /* 0 = MMU hardware limit only; non-zero = upper inclusive DMA/IOVA bound */
    bool     iommu_managed;
} BareGpuDmaOps;

typedef struct {
    BareGpuActiveBackend backend;
    BareGpuMmuModel      mmu_model;
    uint16_t             pci_vendor;
    uint16_t             pci_device;
    BareGpuProfile       profile;          /* Valid for all 35 physical GPU architectures */
    const char          *name;
    bool                 has_35arch_bridge;
    bool                 hw_mmu_programmed;/* True ONLY when real HW page tables + TLB flush succeeded */
    bool                 gen9_resident_fog;
    bool                 hw_ring_armed;    /* True ONLY when DMA/IOMMU + MMU + FW gate + rings armed */
    bool                 fw_verified;      /* True when required signed GPU firmware passed header/CRC check */
    bool                 iommu_blocked;    /* True if active IOMMU/DMAR prevented unsafe raw-phys DMA */
    bool                 iommu_mapped;     /* True if active IOMMU is safely mapped via BareGpuDmaOps */
    bool                 quarantined;      /* Set on fence timeout or post-S3 MMIO loss */
    bool                 is_probed;
    bool                 is_emulated;
    bool                 can_2d_fill;
    bool                 can_2d_copy;
    bool                 can_3d_triangle;
    bool                 can_3d_texture;
    bool                 can_native_modeset;
    bool                 uses_cpu_fallback;
    uint32_t             fb_mapped_bytes;
    uint32_t             depth_mapped_bytes;
    uint32_t             tex_mapped_bytes;
    uint32_t             dma_active_mappings;
    uint32_t             hw_submissions_2d;
    uint32_t             hw_submissions_3d;
    uint32_t             hw_completions;
    uint32_t             hw_resets;
} BareGpuDriverCaps;

/* Voodoo2 translation snapshots colour, depth and textures before
 * submitting a triangle. Avoid that work when no backend can consume it.
 * A recognised PCI device alone does not imply a usable render ring. */
static inline bool bare_gpu_voodoo_route(const BareGpuDriverCaps *caps, bool isolated_gen8)
{
    if (!caps || !caps->is_probed || caps->quarantined)
        return false;
    if (caps->backend == BARE_GPU_BACKEND_VIRGL)
        return true;
    /* Kabini 9837: CPU spans won the paired 640x480 Glide test.
     * This policy applies only to the emulated Voodoo2. */
    if (caps->backend == BARE_GPU_BACKEND_AMD_NATIVE &&
        caps->pci_vendor == 0x1002 && caps->pci_device == 0x9837)
        return false;
    /* GM965 private Voodoo2 submissions cost more than CPU spans.
     * Keep native display, blits and Windows 3D selection independent. */
    if (caps->pci_vendor == 0x8086 && caps->pci_device == 0x2a02)
        return false;
    if (caps->backend == BARE_GPU_BACKEND_GEN8_HW && isolated_gen8)
        return true;
    return caps->hw_ring_armed && caps->can_3d_triangle;
}

/* Keep the device match separate from per-API routing and diagnostics. */
static inline bool bare_cpu_i7_8700(const char *brand)
{
    if (!brand)
        return false;
    const char model[] = " i7-8700 ";
    for (; *brand; ++brand) {
        unsigned i = 0;
        while (model[i] && model[i] == brand[i])
            ++i;
        if (!model[i])
            return true;
    }
    return false;
}

static inline bool bare_gp107_i7_8700(const BareGpuDriverCaps *caps,
                                      const char *brand, bool accelerated, bool diagnostic)
{
    return accelerated && !diagnostic && caps && caps->backend == BARE_GPU_BACKEND_NVIDIA_NATIVE &&
           caps->pci_vendor == 0x10de && caps->pci_device == 0x1c82 && bare_cpu_i7_8700(brand);
}

/* Only the Windows command channel uses these callbacks. Row workers
 * require a successful CPU and device policy check at startup. Keep singles
 * with their CPU batches to avoid surface transfers on GP107 and horizontal
 * bands on UHD 630. This does not change 2D or Voodoo2 submissions. */
static inline bool bare_wgpu_cpu_single(const BareGpuDriverCaps *caps, unsigned helpers)
{
    if (!helpers || !caps)
        return false;
    if (caps->backend == BARE_GPU_BACKEND_NVIDIA_NATIVE)
        return caps->pci_vendor == 0x10de && caps->pci_device == 0x1c82 &&
               caps->profile.fw_chip == BARE_GPU_FW_CHIP_NV_GP107;
    return caps->backend == BARE_GPU_BACKEND_INTEL_NATIVE &&
           caps->pci_vendor == 0x8086 && caps->pci_device == 0x3e92 &&
           caps->profile.arch == BARE_GPU_INTEL_GEN9_5;
}

static inline bool bare_uhd630_cpu_batches(const BareGpuDriverCaps *caps, const char *brand,
                                           bool accelerated, bool diagnostic)
{
#if defined(__x86_64__)
    return accelerated && !diagnostic && caps && caps->backend == BARE_GPU_BACKEND_INTEL_NATIVE &&
           caps->pci_vendor == 0x8086 && caps->pci_device == 0x3e92 &&
           caps->profile.arch == BARE_GPU_INTEL_GEN9_5 && caps->gen9_resident_fog &&
           caps->hw_ring_armed && caps->can_3d_triangle && !caps->quarantined &&
           bare_cpu_i7_8700(brand);
#else
    (void)caps; (void)brand; (void)accelerated; (void)diagnostic;
    return false;
#endif
}

static inline bool bare_v2_cpu_preferred(const BareGpuDriverCaps *caps,
                                         const char *brand, bool accelerated, bool diagnostic)
{
    return bare_gp107_i7_8700(caps, brand, accelerated, diagnostic);
}

static inline bool bare_gpu_needs_textured_w_workaround(const BareGpuDriverCaps *caps)
{
    return caps && caps->backend == BARE_GPU_BACKEND_INTEL_NATIVE &&
           caps->profile.arch == BARE_GPU_INTEL_GEN9;
}

/* Single public GPU driver entry points for active native/render.c: */
void bare_gpu_prepare_display_audio(const BareBoot *boot);
void bare_gpu_driver_set_boot_info(const BareBoot *boot);
const BareGpuDriverCaps *bare_gpu_driver_probe(uint8_t *lfb, uint32_t lfb_size);
const BareGpuDriverCaps *bare_gpu_driver_caps(void);
void bare_gpu_driver_load_tick(uint64_t now);
uint32_t bare_gpu_driver_resets(void);

bool bare_gpu_driver_copy(uint8_t *lfb, const WgpuRectCommand *cmd);
bool bare_gpu_driver_fill(uint8_t *dst, uint32_t pitch, unsigned width, unsigned height,
                          uint32_t pixel_bytes, uint32_t color);
void bare_gpu_v2_buffer(uint8_t *base, size_t bytes);
bool bare_gpu_driver_triangle(uint8_t *lfb, const WgpuTriangleCommand *cmd,
                              const WgpuTriangleTexture *texture);
bool bare_gpu_driver_direct_triangle(uint8_t *lfb, const WgpuTriangleCommand *cmd,
                                     const WgpuTriangleTexture *texture);
int  bare_gpu_driver_texture_prefix(uint8_t *lfb, const WgpuTextureTriangleCommand *commands,
                                    unsigned count);

/* Resident RGB565 color surface lifecycle (WGPU_FEATURE_RESIDENT_COLOR/FLAT/FILL/SWITCH)
 * unified across VirtIO-GPU VirGL and all 35 native Intel/AMD/NVIDIA architectures. */
bool bare_gpu_driver_resident_begin(void *opaque, const WgpuColorWindow *window);
bool bare_gpu_driver_resident_switch(void *opaque, const WgpuColorWindow *window);
bool bare_gpu_driver_resident_draw(void *opaque, const WgpuTextureTriangleCommand *commands,
                                   unsigned count);
bool bare_gpu_driver_resident_flat(void *opaque, const WgpuTriangleCommand *cmd);
bool bare_gpu_driver_resident_fill(void *opaque, const WgpuRectCommand *cmd);
bool bare_gpu_driver_resident_end(void *opaque);

/* Power, sync, firmware registration & teardown lifecycle for active native GPU rings & page tables. */
void bare_gpu_driver_sync(const void *memory, uint32_t bytes);
bool bare_gpu_driver_register_fw(BareGpuFwKind kind, const uint8_t *data, size_t size);
void bare_gpu_driver_set_fw_bundle(BareSpan span);
bool bare_gpu_driver_has_fw_bundle(void);
unsigned bare_gpu_driver_load_boot_fw_bundle(void);
unsigned bare_gpu_driver_load_fw_bundle(const uint8_t *bundle, size_t bundle_bytes);
bool bare_gpu_driver_s3_suspend(void);
bool bare_gpu_driver_s3_resume(void);
void bare_gpu_driver_teardown(void);

/* Native modeset & command-stream encoders through the shared Velocity9x/UniVBE/WGPU bridge. */
bool   bare_gpu_driver_set_vbe_mode(const BareGpuModesetOps *ops, BareGpuConnectorType conn,
                                    const uint8_t edid[128], uint32_t bpp);
size_t bare_gpu_driver_encode_rect(const WgpuRectCommand *cmd, uint32_t *out, size_t max_dwords);
size_t bare_gpu_driver_encode_tri(const WgpuTriangleCommand *cmd, bool textured,
                                  BareGpuShaderKind *out_shader, uint32_t *out, size_t max_dwords);
size_t bare_gpu_driver_encode_tri_textured(const WgpuTriangleCommand *cmd,
                                           const WgpuTriangleTexture *texture,
                                           BareGpuShaderKind *out_shader,
                                           uint32_t *out, size_t max_dwords);

/* Pre-ExitBootServices UEFI hook: maps detected native Intel/AMD/NVIDIA GPU MMIO BAR (including >4 GiB Above-4G)
 * with CACHE_DISABLE into the post-handoff page tables; fails closed on map_mmio() failure. */
bool bare_gpu_driver_prepare_uefi(bool (*map_mmio)(BareSpan));
bool bare_gpu_driver_prepare_uefi_for(bool (*map_mmio)(BareSpan), uint32_t owner);

/* Hooks for MMIO & DMA/IOMMU translation (NULL = direct Fenix86 hardware / CR3 / ACPI DMAR). */
void bare_gpu_driver_set_mmio_hooks(const BareGpuMmioHooks *hooks);
void bare_gpu_driver_set_dma_ops(const BareGpuDmaOps *ops);
void bare_gpu_driver_reset(void);

#endif
