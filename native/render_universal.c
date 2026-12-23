/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Single unified public GPU driver for Fenix86:
 *  - Shared PCI detection & capability registry (VirtIO-GPU VirGL, Gen8, all 35 NVIDIA/AMD/Intel archs, CPU fallback)
 *  - Full multi-MiB framebuffer (up to 64 MiB), separate depth (up to 16 MiB) & texture (up to 16 MiB)
 *    disjoint GPU VA apertures with strict capacity, lifetime, and overlap protection
 *  - Real CPU->DMA physical address translation (CR3 walk on x64, flat physical on IA-32, or custom DMA ops)
 *    and ACPI DMAR/IVRS active-IOMMU detection (refuses unsafe raw-physical DMA when IOMMU is active)
 *  - Spec-verified hardware GPU page tables, TLB flushes, firmware/context gates & engine rings:
 *      * Intel Gen 4.5-5:   32-bit BAR0 GGTT (0x200000) + GFX_FLSH_CNTL (0x2170), unified RCS (0x02030)
 *      * Intel Gen 6-7.5:   32-bit BAR0 GGTT (0x200000) + GFX_FLSH_CNTL_GEN6 (0x101008), BCS (0x22030) + RCS (0x02030)
 *      * Intel Gen 8-Xe3:   64-bit BAR0 GGTT (0x800000) + GFX_FLSH_CNTL_GEN6 (0x101008), BCS (0x22030) + RCS (0x02030)
 *      * AMD TeraScale-Polaris: VM_CONTEXT0 (0x153C/0x155C/0x157C) + VM_INVALIDATE (0x1478) + CP_ME_CNTL (0x86D8)
 *      * AMD Vega-RDNA 4:       GCVM_CONTEXT0 (0x1540..0x1550) + GCVM_L2_INVALIDATE_REQ (0x14A0) + CP_ME_CNTL (0x86D8)
 *      * NVIDIA Tesla-Pascal:   RAMIN(0x200) + NV_PBUS_BAR2_BLOCK(0x1714) + 2-level MMU v1 + NV_PFB_PRI_MMU_INVALIDATE(0x100CB0)
 *                               + NV_PGRAPH_PRI_FECS_CTXSW_MAILBOX(0x409800 on Kepler..Pascal)
 *      * NVIDIA Volta-Blackwell: RAMIN(0x200) + NV_PBUS_BAR2_BLOCK(0x1714) + 2-level MMU v2 + NV_PFB_PRI_MMU_INVALIDATE(0x100CB0)
 *                               + NV_PGRAPH_PRI_FECS_CTXSW_MAILBOX(0x409800 Volta) / NV_PGSP_FALCON_MAILBOX0(0x110040 Turing..Blackwell) */
#include "gpu_universal/gpu_gfx7_depth.h"
#include "render_universal.h"
#include "payload.h"
#include "iommu_vtd.h"
#include "iommu_amdvi.h"
#include "boot.h"
#include "pci_host.h"
#include "render_gen8.h"
#include "render_virgl.h"
#include "x86.h"
#include <stdlib.h>

enum {
    PCI_VID_VIRTIO = 0x1af4u,
    PCI_DID_VIRTIO_GPU = 0x1050u,
    PCI_VID_BOCHS = 0x1234u,
    PCI_DID_BOCHS_VGA = 0x1111u,
    PCI_VID_CIRRUS = 0x1013u,
    PCI_VID_VMWARE = 0x15adu,

    GPU_MMIO_INTEL_32_BYTES = 4u * 1024u * 1024u,  /* 4 MiB GTTMMADR (Gen 4.5..7.5) */
    GPU_MMIO_INTEL_64_BYTES = 16u * 1024u * 1024u, /* 16 MiB GTTMMADR (Gen 8..Xe3) */
    GPU_MMIO_AMD_BYTES      = 256u * 1024u,        /* 256 KiB AMD MMIO BAR5/BAR2 (TeraScale..Polaris) */
    GPU_MMIO_AMD_SOC15_BYTES= 512u * 1024u,        /* 512 KiB AMD SOC15+ MMIO BAR5 (Vega..RDNA4 incl. MP0 0x58000) */
    GPU_MMIO_NV_BYTES       = 16u * 1024u * 1024u, /* 16 MiB NVIDIA BAR0 (covers 0x409800 FECS & 0x810090 USERMODE) */
    GPU_FENCE_TIMEOUT_US    = 50000u,
    GPU_FENCE_MAX_POLLS     = 200000u,
    GPU_CMD_RING_DWORDS     = 1024u,
    GPU_CMD_RING_BYTES      = GPU_CMD_RING_DWORDS * 4u,

    /* 4 KiB-page-indexed GPU virtual aperture layout (98 MiB total, ZERO 1 MiB cap):
     *   Pages [    0 .. 16383] (GPU VA 0x00000000 .. 0x03FFFFFF): Framebuffer (up to 64 MiB)
     *   Pages [16384 .. 20479] (GPU VA 0x04000000 .. 0x04FFFFFF): Separate Depth buffer (up to 16 MiB)
     *   Pages [20480 .. 24575] (GPU VA 0x05000000 .. 0x05FFFFFF): Separate Texture buffer (up to 16 MiB)
     *   Page   24576           (GPU VA 0x06000000):               2D command ring (ring_2d)
     *   Page   24577           (GPU VA 0x06001000):               3D command ring (ring_3d)
     *   Page   24578           (GPU VA 0x06002000):               completion fence page (hw_fence_page) */
    /* Intel shares its GGTT with the firmware display. Keep the low
     * 32 MiB for scanout and the next 32 MiB for guest video memory.
     * Other vendors have private page tables starting at zero. */
    GPU_VA_INTEL_FB_PAGE    = 8192u,
    GPU_VA_FB_MAX_PAGES     = 16384u, /* 64 MiB */
    GPU_VA_DEPTH_PAGE       = 16384u,
    GPU_VA_DEPTH_MAX_PAGES  = 4096u,  /* 16 MiB */
    GPU_VA_TEX_PAGE         = 20480u,
    GPU_VA_TEX_MAX_PAGES    = 4096u,  /* 16 MiB (0..3071 tex = 12 MiB, 3072..4095 ephemeral ext-FB = 4 MiB) */
    GPU_VA_RING2D_PAGE      = 24576u,
    GPU_VA_RING3D_PAGE      = 24577u,
    GPU_VA_FENCE_PAGE       = 24578u,
    GPU_VA_STATE_PAGE       = 24579u, /* 4 KiB Surface/Dynamic/Vertex State Buffer */
    GPU_VA_SHADER_PAGE      = 24580u, /* 4 KiB Instruction Base (compiled EU shader) */
    GPU_VA_CTX_PAGE         = 24581u, /* 4 KiB Intel Gen 8-11 LRC Page 0 (PPHWSP) / Xe GuC CTB+ADS */
    GPU_VA_CTX_PAGE_REG     = 24582u, /* 4 KiB Intel Gen 8-11 LRC Page 1 (Register State Context) */
    GPU_VA_GPFIFO_PAGE      = 24583u, /* 4 KiB NVIDIA 64-bit GPFIFO entry ring (512 x 8B entries) */
    GPU_VA_GUC_CTB_DESC_PAGE= 24584u, /* 4 KiB Intel GuC H2G (+0x00) & G2H (+0x40) CTB descriptors */
    GPU_VA_GUC_CTB_H2G_PAGE = 24585u, /* 4 KiB Intel GuC H2G circular CTB buffer (1024 dwords) */
    GPU_VA_GUC_CTB_G2H_PAGE = 24586u, /* 4 KiB Intel GuC G2H circular CTB buffer (1024 dwords) */
    GPU_VA_GUC_ADS_PAGE     = 24587u, /* 16 KiB (4 pages: 24587..24590) Intel GuC ADS + policies + sysinfo + private */
    GPU_VA_GUC_ADS_PAGES    = 4u,
    GPU_VA_PSP_RING_PAGE    = 24591u, /* 4 KiB AMD PSP v13/v14 KM GPCOM ring (64 x 64B psp_gfx_rb_frame) */
    GPU_VA_PSP_CMD_PAGE     = 24592u, /* 4 KiB AMD PSP psp_gfx_cmd_resp 1024B command/response buffer */
    GPU_VA_PSP_FENCE_PAGE   = 24593u, /* 4 KiB AMD PSP fence completion page */
    GPU_VA_AMD_WB_PAGE      = 24594u, /* 4 KiB AMD owned RPTR (+0x00) / WPTR poll (+0x40) writeback page */
    GPU_VA_CTRL_PAGE_COUNT  = 19u,    /* Pages 24576..24594 */
    GPU_VA_GUC_FW_PAGE      = 24640u, /* 256 pages = 1 MiB Intel GuC GGTT upload window (0x06040000) */
    GPU_VA_GUC_FW_MAX_PAGES = 256u,
    GPU_VA_PSP_FW_PAGE      = 24832u, /* 256 pages = 1 MiB AMD PSP FW upload window (0x06100000, exact 1 MiB aligned!) */
    GPU_VA_PSP_FW_MAX_PAGES = 256u,
    GPU_VA_ACR_HS_PAGE      = 24912u, /* 32 pages = 128 KiB NVIDIA HS ACR Falcon GPU VA window (ctx_dma=VIRT) */
    GPU_VA_ACR_HS_MAX_PAGES = 32u,
    GPU_VA_RESIDENT0_PAGE   = 25088u, /* 2048 pages = 8 MiB private GPU-mapped RGB565 resident slot 0 (up to 2048x2048) */
    GPU_VA_RESIDENT1_PAGE   = 27136u, /* 2048 pages = 8 MiB private GPU-mapped RGB565 resident slot 1 (up to 2048x2048) */
    GPU_VA_RESIDENT_PAGES   = 2048u,  /* 8 MiB per resident slot (covers full WGPU_TRIANGLE_MAX_DIMENSION = 2048x2048) */
    GPU_VA_STAGE_COLOR_PAGE      = 29184u, /* 4096 pages = 16 MiB AMD 256B-aligned staging color (up to 2048x2048x4) */
    GPU_VA_STAGE_COLOR_MAX_PAGES = 4096u,
    GPU_VA_STAGE_DEPTH_PAGE      = GFX7_DEPTH_STAGE_PAGE, /* 2048 pages =  8 MiB AMD 256B-aligned staging depth (up to 2048x2048x2) */
    GPU_VA_STAGE_DEPTH_MAX_PAGES = 2048u,
    GPU_VA_STAGE_TEX_PAGE        = 35328u, /* 4096 pages = 16 MiB AMD 256B-aligned staging texture (up to 2048x2048x4) */
    GPU_VA_STAGE_TEX_MAX_PAGES   = 4096u,
    GPU_VA_NV_PD_COUNT           = 77u,    /* 77 * 2 MiB = 154 MiB */
    GPU_VA_TOTAL_PAGES           = GPU_VA_NV_PD_COUNT * 512u, /* 39424 pages */

    /* Intel GGTT & Engine MMIO offsets (Intel PRM & Linux i915_reg.h) */
    INTEL_GGTT32_OFFSET     = 0x00200000u,
    INTEL_GGTT64_OFFSET     = 0x00800000u,
    INTEL_GFX_FLSH_GEN4     = 0x00002170u, /* GFX_FLSH_CNTL (Gen 4.5-5) */
    INTEL_GFX_FLSH_GEN6     = 0x00101008u, /* GFX_FLSH_CNTL_GEN6 (Gen 6..Xe3) */
    INTEL_BCS_RING_TAIL     = 0x00022030u, /* Blitter Command Streamer (Gen 6+) */
    INTEL_BCS_RING_HEAD     = 0x00022034u,
    INTEL_BCS_RING_START    = 0x00022038u, /* 32-bit GGTT address */
    INTEL_BCS_RING_CTL      = 0x0002203Cu,
    INTEL_RCS_RING_TAIL     = 0x00002030u, /* Render Command Streamer (Gen 4.5+) */
    INTEL_RCS_RING_HEAD     = 0x00002034u,
    INTEL_RCS_RING_START    = 0x00002038u, /* 32-bit GGTT address */
    INTEL_RCS_RING_CTL      = 0x0000203Cu,
    INTEL_RCS_CTX_CONTROL   = 0x00002244u, /* CTX_CONTEXT_CONTROL (Gen 8-11 LRC Page 1 Reg State) */
    INTEL_RCS_ELSP          = 0x00002230u, /* EXECLIST_SUBMITPORT (Gen 8-9.5 PRM Vol 2c) */
    INTEL_RCS_ELSQ0_LO      = 0x00002510u, /* RING_EXECLIST_SQ_CONTENTS (Gen 11 Ice Lake, i915 intel_engine_regs.h) */
    INTEL_RCS_ELSQ0_HI      = 0x00002514u,
    INTEL_RCS_EL_CTRL       = 0x00002550u, /* RING_EXECLIST_CONTROL: bit 0 = EL_CTRL_LOAD */
    INTEL_GUC_STATUS        = 0x0000C000u, /* GUC_STATUS (xe_guc_regs.h): [31:30]=AUTH, [15:8]=UKERNEL(0xF0), [7:1]=BOOTROM */
    INTEL_GUC_WOPCM_SIZE    = 0x0000C050u, /* GUC_WOPCM_SIZE (xe_guc_regs.h) */
    INTEL_GUC_SHIM_CONTROL  = 0x0000C064u, /* GUC_SHIM_CONTROL (xe_guc_regs.h) */
    INTEL_UOS_RSA_SCRATCH0  = 0x0000C200u, /* UOS_RSA_SCRATCH(0..63) (0xC200..0xC2FC) */
    INTEL_DMA_ADDR_0_LOW    = 0x0000C300u, /* GuC firmware DMA source low (GGTT) */
    INTEL_DMA_ADDR_0_HIGH   = 0x0000C304u, /* GuC firmware DMA source high | [20:16]=8 (GGTT) */
    INTEL_DMA_ADDR_1_LOW    = 0x0000C308u, /* GuC WOPCM destination low (0x2000) */
    INTEL_DMA_ADDR_1_HIGH   = 0x0000C30Cu, /* GuC WOPCM destination high | [20:16]=7 (WOPCM) */
    INTEL_DMA_COPY_SIZE     = 0x0000C310u, /* GuC DMA byte count (sizeof(uc_css_header) + ucode_size) */
    INTEL_DMA_CTRL          = 0x0000C314u, /* GuC DMA control (masked): UOS_MOVE(1<<4) | START_DMA(1<<0) */
    INTEL_DMA_GUC_WOPCM_OFF = 0x0000C340u, /* DMA_GUC_WOPCM_OFFSET */
    INTEL_GUC_SOFT_SCRATCH0 = 0x0000C180u, /* SOFT_SCRATCH(0..15): GuC boot params (GUC_CTL_*) ONLY */
    INTEL_GUC_HOST_INT      = 0x001901F0u, /* GUC_HOST_INTERRUPT (xe_guc.c: primary GT MMIO/CTB doorbell) */
    INTEL_GUC_VF_SW_FLAG0   = 0x00190240u, /* VF_SW_FLAG(0..3) (xe_guc.c:1267: primary GT MMIO HXG req/reply) */
    INTEL_GT_PM_CONFIG      = 0x0013816Cu, /* GT_PM_CONFIG: bit 0 = GT_DOORBELL_ENABLE */
    INTEL_GUC_CTB_DWORDS    = 1024u,       /* 4096 B circular H2G/G2H CTB (multiple of 4 KiB per guc_klvs_abi.h) */
    INTEL_GUC_CTX_ID        = 1u,          /* KMD GuC execution context ID for RCS LRC */

    /* AMD MM_INDEX/MM_DATA indirect VRAM access & MC_VM_FB_LOCATION (Linux v6.14 radeon_ttm.c & amdgpu_device.c) */
    AMD_MM_INDEX            = 0x00000000u, /* bit 31 (0x80000000) = RADEON_MM_APER VRAM aperture byte offset */
    AMD_MM_DATA             = 0x00000004u, /* 32-bit indirect VRAM data port */
    AMD_MM_INDEX_HI         = 0x00000018u, /* Evergreen+: VRAM offset >> 31 */
    AMD_MC_VM_FB_LOCATION   = 0x00002024u, /* RV7xx..Polaris MC_VM_FB_LOCATION (FB_BASE[15:0], FB_TOP[31:16] << 24) */
    AMD_MC_SYS_APER_LO      = 0x00002034u, /* RV7xx..Polaris MC_VM_SYSTEM_APERTURE_LOW_ADDR */
    AMD_MC_SYS_APER_HI      = 0x00002038u, /* RV7xx..Polaris MC_VM_SYSTEM_APERTURE_HIGH_ADDR */
    AMD_MC_SYS_APER_DEF     = 0x0000203Cu, /* RV7xx..Polaris MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR */
    AMD_R600_MC_VM_FB_LOC   = 0x00002180u, /* R600/RV6xx/RS780 MC_VM_FB_LOCATION */
    AMD_R600_SYS_APER_LO    = 0x00002190u, /* R600 MC_VM_SYSTEM_APERTURE_LOW_ADDR */
    AMD_R600_SYS_APER_HI    = 0x00002194u, /* R600 MC_VM_SYSTEM_APERTURE_HIGH_ADDR */
    AMD_R600_SYS_APER_DEF   = 0x00002198u, /* R600 MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR */
    AMD_CONFIG_MEMSIZE      = 0x00005428u, /* CONFIG_MEMSIZE (bytes on R600..NI; MiB on GCN1..4) */

    /* AMD GMC VM Context 0 / GCVM Context 0, CP Microcode Loader & CP PM4 Ring
     * (Linux v6.14 r600d.h / rv770d.h / evergreend.h / nid.h / gmc_{6_0,7_1,8_1}_d.h /
     *  gfx_{6_0,7_2,8_0}_d.h / gc_{9_0,10_1_0,11_0_0,12_0_0}_offset.h) */
    AMD_VM_L2_CNTL          = 0x00001400u, /* R600..Polaris VM_L2_CNTL */
    AMD_VM_L2_CNTL2         = 0x00001404u, /* R600..Polaris VM_L2_CNTL2 */
    AMD_VM_L2_CNTL3         = 0x00001408u, /* R600..Polaris VM_L2_CNTL3 */
    AMD_VM_L2_CNTL4         = 0x000015E0u, /* GMC v8 (GCN3/Polaris) VM_L2_CNTL4 */
    AMD_VM_CTX0_CNTL        = 0x00001410u, /* R600..Polaris VM_CONTEXT0_CNTL */
    AMD_VM_CTX1_CNTL        = 0x00001414u, /* Evergreen..Polaris VM_CONTEXT1_CNTL */
    AMD_VM_CTX0_CNTL2       = 0x00001430u, /* Cayman..Polaris VM_CONTEXT0_CNTL2 */
    AMD_VM_CTX0_REQ_RESP    = 0x00001470u, /* R600/RV7xx/Evergreen VM_CONTEXT0_REQUEST_RESPONSE */
    AMD_VM0_INVALIDATE_REQ  = 0x00001478u, /* Cayman..Polaris VM_INVALIDATE_REQUEST (0x51E * 4) */
    AMD_VM0_INVALIDATE_RESP = 0x0000147Cu, /* Cayman..Polaris VM_INVALIDATE_RESPONSE (0x51F * 4) */
    AMD_R600_VM_INV_LO      = 0x00001490u, /* R600/RV7xx VM_CONTEXT0_INVALIDATION_LOW_ADDR */
    AMD_R600_VM_INV_HI      = 0x000014B0u, /* R600/RV7xx VM_CONTEXT0_INVALIDATION_HIGH_ADDR */
    AMD_VM0_FAULT_DEF_ADDR  = 0x00001518u, /* RV7xx..Polaris VM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR */
    AMD_R600_FAULT_DEF_ADDR = 0x00001554u, /* R600 VM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR */
    AMD_VM0_PT_BASE_ADDR    = 0x0000153Cu, /* RV7xx..Polaris VM_CONTEXT0_PAGE_TABLE_BASE_ADDR (0x54F * 4) */
    AMD_VM0_PT_START_ADDR   = 0x0000155Cu, /* RV7xx..Polaris VM_CONTEXT0_PAGE_TABLE_START_ADDR (0x557 * 4) */
    AMD_VM0_PT_END_ADDR     = 0x0000157Cu, /* RV7xx..Polaris VM_CONTEXT0_PAGE_TABLE_END_ADDR (0x55F * 4) */
    AMD_R600_PT_BASE_ADDR   = 0x00001574u, /* R600/RV6xx/RS780 VM_CONTEXT0_PAGE_TABLE_BASE_ADDR */
    AMD_R600_PT_START_ADDR  = 0x00001594u, /* R600/RV6xx/RS780 VM_CONTEXT0_PAGE_TABLE_START_ADDR */
    AMD_R600_PT_END_ADDR    = 0x000015B4u, /* R600/RV6xx/RS780 VM_CONTEXT0_PAGE_TABLE_END_ADDR */
    AMD_MC_VM_MX_L1_TLB     = 0x00002064u, /* Cayman..Polaris MC_VM_MX_L1_TLB_CNTL */
    AMD_HDP_DEBUG1          = 0x00002F34u, /* RV770..RV740 HDP flush workaround (r600.c:1089) */
    AMD_HDP_MEM_COH_FLUSH   = 0x00005480u, /* R600/Evergreen/Cayman/GCN1-4 HDP_MEM_COHERENCY_FLUSH_CNTL */
    AMD_GRBM_STATUS         = 0x00008010u, /* mmGRBM_STATUS (0x2004 * 4) */
    AMD_GRBM_SOFT_RESET     = 0x00008020u, /* mmGRBM_SOFT_RESET (r600/rv770: CP=1; evergreen/ni: CP|PA|SH|VGT|SPI|SX=0x4721) */
    AMD_GRBM_RESET_CP_ONLY  = 0x00000001u,
    AMD_GRBM_RESET_EG_NI    = 0x00004721u, /* SOFT_RESET_CP|PA|SH|VGT|SPI|SX (evergreen.c:3070 / ni.c:1639) */
    AMD_CP_ME_CNTL          = 0x000086D8u, /* mmCP_ME_CNTL (R600..RDNA2: 0x21B6 * 4) */
    AMD_GC11_CP_ME_CNTL     = 0x0002A00Cu, /* regCP_ME_CNTL (GC 11/12: (0xA000 + 0x0803) * 4) */
    AMD_CP_ME_HALT_MASK     = 0x15000000u, /* GFX6..12 ME(28), PFP(26), CE(24). Bit 27 steps the PFP. */
    AMD_LEGACY_CP_HALT_MASK = 0x14000000u, /* R600..NI: CP_ME_HALT (1<<28) | CP_PFP_HALT (1<<26) */
    AMD_CP_RB0_RPTR         = 0x00008700u, /* mmCP_RB0_RPTR (0x21C0 * 4) */
    AMD_CP_RB_WPTR_POLL_CNTL= 0x00008708u, /* mmCP_RB_WPTR_POLL_CNTL (GCN1..RDNA4: 0x21C2*4 / (0x1260+0x0F62)*4) */
    AMD_CP_RB0_BASE         = 0x0000C100u, /* mmCP_RB0_BASE (0x3040 * 4) */
    AMD_CP_RB0_CNTL         = 0x0000C104u, /* mmCP_RB0_CNTL (0x3041 * 4) */
    AMD_CP_RB0_CNTL_NO_UPDATE = 0x08000000u, /* CP_RB0_CNTL__RB_NO_UPDATE_MASK (bit 27) */
    AMD_CP_RB0_RPTR_ADDR    = 0x0000C10Cu, /* mmCP_RB0_RPTR_ADDR    (TeraScale..RDNA4: 0x3043*4 / (0x1260+0x1DE3)*4) */
    AMD_CP_RB0_RPTR_ADDR_HI = 0x0000C110u, /* mmCP_RB0_RPTR_ADDR_HI (TeraScale..RDNA4: 0x3044*4 / (0x1260+0x1DE4)*4) */
    AMD_GFX6_WPTR_POLL_LO   = 0x0000C118u, /* mmCP_RB_WPTR_POLL_ADDR_LO (GCN1..Vega: 0x3046*4 / (0x2000+0x1046)*4) */
    AMD_GFX6_WPTR_POLL_HI   = 0x0000C11Cu, /* mmCP_RB_WPTR_POLL_ADDR_HI (GCN1..Vega: 0x3047*4 / (0x2000+0x1047)*4) */
    AMD_GFX8_DOORBELL_CNTL  = 0x0000C164u, /* mmCP_RB_DOORBELL_CONTROL  (GCN3/Polaris/Vega: 0x3059*4 / (0x2000+0x1059)*4) */
    AMD_GFX9_DOORBELL_LOWER = 0x0000C168u, /* regCP_RB_DOORBELL_RANGE_LOWER (Vega..RDNA4) */
    AMD_GFX9_DOORBELL_UPPER = 0x0000C16Cu, /* regCP_RB_DOORBELL_RANGE_UPPER (Vega..RDNA4) */
    AMD_GC10_WPTR_POLL_LO   = 0x0000C3ACu, /* regCP_RB_WPTR_POLL_ADDR_LO (RDNA1..4: (0x1260+0x1E8B)*4) */
    AMD_GC10_WPTR_POLL_HI   = 0x0000C3B0u, /* regCP_RB_WPTR_POLL_ADDR_HI (RDNA1..4: (0x1260+0x1E8C)*4) */
    AMD_GC10_DOORBELL_CNTL  = 0x0000C3B4u, /* regCP_RB_DOORBELL_CONTROL  (RDNA1..4: (0x1260+0x1E8D)*4) */
    AMD_CP_RB0_BASE_HI      = 0x0000C2C4u, /* mmCP_RB0_BASE_HI (0x30B1 * 4: GCN2..Polaris & Vega..RDNA 4) */
    AMD_LEGACY_CP_RB_RPTR_WR= 0x0000C108u, /* CP_RB_RPTR_WR (r600d.h / rv770d.h / evergreend.h) */
    AMD_CP_RB0_WPTR         = 0x0000C114u, /* mmCP_RB0_WPTR (0x3045 * 4: TeraScale..Polaris) */
    AMD_GFX9_CP_RB0_WPTR    = 0x0000C150u, /* mmCP_RB0_WPTR (Vega/GC9..RDNA4/GC12) */
    AMD_GFX9_CP_RB0_WPTR_HI = 0x0000C154u, /* mmCP_RB0_WPTR_HI (Vega/GC9..RDNA4/GC12) */
    AMD_CP_PFP_UCODE_ADDR   = 0x0000C150u, /* mmCP_PFP_UCODE_ADDR (TeraScale / GCN1-2) */
    AMD_CP_PFP_UCODE_DATA   = 0x0000C154u, /* mmCP_PFP_UCODE_DATA (TeraScale / GCN1-2) */
    AMD_LEGACY_CP_ME_RADDR  = 0x0000C158u, /* mmCP_ME_RAM_RADDR   (TeraScale / GCN1-2) */
    AMD_LEGACY_CP_ME_WADDR  = 0x0000C15Cu, /* mmCP_ME_RAM_WADDR   (TeraScale / GCN1-2) */
    AMD_LEGACY_CP_ME_DATA   = 0x0000C160u, /* mmCP_ME_RAM_DATA    (TeraScale / GCN1-2) */
    AMD_GFX6_CP_CE_ADDR     = 0x0000C168u, /* mmCP_CE_UCODE_ADDR  (GCN1-2 gfx_6_0_d.h / gfx_7_2_d.h) */
    AMD_GFX6_CP_CE_DATA     = 0x0000C16Cu, /* mmCP_CE_UCODE_DATA  (GCN1-2 gfx_6_0_d.h / gfx_7_2_d.h) */
    AMD_GFX8_CP_PFP_ADDR    = 0x0003E050u, /* mmCP_PFP_UCODE_ADDR (GCN3/Polaris/Vega/RDNA1-2: 0xF814 * 4) */
    AMD_GFX8_CP_PFP_DATA    = 0x0003E054u, /* mmCP_PFP_UCODE_DATA (GCN3/Polaris/Vega/RDNA1-2: 0xF815 * 4) */
    AMD_GFX8_CP_ME_WADDR    = 0x0003E058u, /* mmCP_ME_RAM_WADDR   (GCN3/Polaris/Vega/RDNA1-2: 0xF816 * 4) */
    AMD_GFX8_CP_ME_DATA     = 0x0003E05Cu, /* mmCP_ME_RAM_DATA    (GCN3/Polaris/Vega/RDNA1-2: 0xF817 * 4) */
    AMD_GFX8_CP_CE_ADDR     = 0x0003E060u, /* mmCP_CE_UCODE_ADDR  (GCN3/Polaris/Vega/RDNA1-2: 0xF818 * 4) */
    AMD_GFX8_CP_CE_DATA     = 0x0003E064u, /* mmCP_CE_UCODE_DATA  (GCN3/Polaris/Vega/RDNA1-2: 0xF819 * 4) */
    /* RDNA 3/4 CP RS64 / RB0, RLC & MES (gc_11_0_0 / gc_12_0_0 SEG0=0x1260, SEG1=0xA000) & PSP v13/v14 (MP0_SEG0=0x16000) */
    AMD_GC11_CP_STAT          = 0x00008680u, /* (0x1260 + 0x0F40) * 4: regCP_STAT */
    AMD_GC11_CP_RB_WPTR_DELAY = 0x00008704u, /* (0x1260 + 0x0F61) * 4: regCP_RB_WPTR_DELAY */
    AMD_GC11_CP_DEVICE_ID     = 0x0000C12Cu, /* (0x1260 + 0x1DEB) * 4: regCP_DEVICE_ID */
    AMD_GC11_CP_RB_VMID       = 0x0000C144u, /* (0x1260 + 0x1DF1) * 4: regCP_RB_VMID */
    AMD_GC11_CP_PFP_PRGRM_LO  = 0x0000C290u, /* (0x1260 + 0x1E44) * 4: regCP_PFP_PRGRM_CNTR_START */
    AMD_GC11_CP_ME_PRGRM_LO   = 0x0000C294u, /* (0x1260 + 0x1E45) * 4: regCP_ME_PRGRM_CNTR_START */
    AMD_GC11_CP_MAX_CONTEXT   = 0x0000C2B8u, /* (0x1260 + 0x1E4E) * 4: regCP_MAX_CONTEXT */
    AMD_GC11_CP_PFP_PRGRM_HI  = 0x0000C2E4u, /* (0x1260 + 0x1E59) * 4: regCP_PFP_PRGRM_CNTR_START_HI */
    AMD_GC11_CP_ME_PRGRM_HI   = 0x0000C364u, /* (0x1260 + 0x1E79) * 4: regCP_ME_PRGRM_CNTR_START_HI */
    AMD_GC11_CP_RB_ACTIVE     = 0x0000C680u, /* (0x1260 + 0x1F40) * 4: regCP_RB_ACTIVE */
    AMD_GC11_RLC_CNTL         = 0x0003B000u, /* (0xA000 + 0x4C00) * 4: regRLC_CNTL (bit 0 = RLC_ENABLE_F32) */
    AMD_GC11_RLC_SRM_CNTL     = 0x0003B200u, /* (0xA000 + 0x4C80) * 4: regRLC_SRM_CNTL (SRM_ENABLE|AUTO_INCR_ADDR) */
    AMD_GC12_RLC_BOOT_STAT    = 0x0003B9F0u, /* (0xA000 + 0x4E7C) * 4: GC12 regRLC_RLCS_BOOTLOAD_STATUS */
    AMD_GC11_APU_RLC_BOOT_STAT= 0x0003B9F8u, /* (0xA000 + 0x4E7E) * 4: GC11 APU regRLC_RLCS_BOOTLOAD_STATUS_gc_11_0_1 */
    AMD_GC11_RLC_BOOT_STAT    = 0x0003BA08u, /* (0xA000 + 0x4E82) * 4: GC11 discrete regRLC_RLCS_BOOTLOAD_STATUS */
    AMD_GC11_PFP_PIPE0_RESET  = 0x00040000u, /* CP_ME_CNTL__PFP_PIPE0_RESET_MASK (1<<18) */
    AMD_GC11_PFP_PIPE1_RESET  = 0x00080000u, /* CP_ME_CNTL__PFP_PIPE1_RESET_MASK (1<<19) */
    AMD_GC11_ME_PIPE0_RESET   = 0x00100000u, /* CP_ME_CNTL__ME_PIPE0_RESET_MASK  (1<<20) */
    AMD_GC11_ME_PIPE1_RESET   = 0x00200000u, /* CP_ME_CNTL__ME_PIPE1_RESET_MASK  (1<<21) */
    AMD_GC11_GRBM_GFX_CNTL  = 0x0002A400u, /* (0xA000 + 0x0900) * 4: regGRBM_GFX_CNTL (PIPEID[1:0], MEID[3:2]) */
    AMD_GC11_CP_MES_PRGRM_LO= 0x00032000u, /* (0xA000 + 0x2800) * 4: regCP_MES_PRGRM_CNTR_START */
    AMD_GC11_CP_MES_CNTL    = 0x0003201Cu, /* (0xA000 + 0x2807) * 4: regCP_MES_CNTL */
    AMD_GC11_CP_MES_PRGRM_HI= 0x00032274u, /* (0xA000 + 0x289D) * 4: regCP_MES_PRGRM_CNTR_START_HI */
    AMD_MES_INV_ICACHE      = 0x00000010u, /* CP_MES_CNTL__MES_INVALIDATE_ICACHE_MASK */
    AMD_MES_PIPE0_RESET     = 0x00010000u, /* CP_MES_CNTL__MES_PIPE0_RESET_MASK */
    AMD_MES_PIPE0_ACTIVE    = 0x04000000u, /* CP_MES_CNTL__MES_PIPE0_ACTIVE_MASK */
    AMD_MES_HALT            = 0x40000000u, /* CP_MES_CNTL__MES_HALT_MASK */
    AMD_MP0_C2PMSG_35       = 0x0005818Cu, /* (0x16000 + 0x0063) * 4: PSP BL cmd / READY bit 31 */
    AMD_MP0_C2PMSG_36       = 0x00058190u, /* (0x16000 + 0x0064) * 4: PSP BL FW MC addr >> 20 */
    AMD_MP0_C2PMSG_64       = 0x00058200u, /* (0x16000 + 0x0080) * 4: psp_gfx_ctrl.cmd_resp */
    AMD_MP0_C2PMSG_67       = 0x0005820Cu, /* (0x16000 + 0x0083) * 4: gpcom_wptr (DWORDs) */
    AMD_MP0_C2PMSG_68       = 0x00058210u, /* (0x16000 + 0x0084) * 4: gpcom_rptr */
    AMD_MP0_C2PMSG_69       = 0x00058214u, /* (0x16000 + 0x0085) * 4: ring_addr_lo (GPU VA) */
    AMD_MP0_C2PMSG_70       = 0x00058218u, /* (0x16000 + 0x0086) * 4: ring_addr_hi (GPU VA) */
    AMD_MP0_C2PMSG_71       = 0x0005821Cu, /* (0x16000 + 0x0087) * 4: ring_buf_size (bytes) */
    AMD_MP0_C2PMSG_81       = 0x00058244u, /* (0x16000 + 0x0091) * 4: PSP SOS sign-of-life */
    AMD_PSP_CTRL_INIT_KM    = 0x00020000u, /* GFX_CTRL_CMD_ID_INIT_GPCOM_RING (PSP_RING_TYPE__KM << 16) */
    AMD_PSP_CTRL_DESTROY    = 0x00030000u, /* GFX_CTRL_CMD_ID_DESTROY_RINGS */
    AMD_PSP_BL_LOAD_SYSDRV  = 0x00010000u, /* PSP_BL__LOAD_SYSDRV       (amdgpu_psp.h:71) */
    AMD_PSP_BL_LOAD_SOSDRV  = 0x00020000u, /* PSP_BL__LOAD_SOSDRV       (amdgpu_psp.h:72) */
    AMD_PSP_BL_LOAD_KDB     = 0x00080000u, /* PSP_BL__LOAD_KEY_DATABASE (amdgpu_psp.h:73) */
    AMD_PSP_BL_LOAD_SOCDRV  = 0x000B0000u, /* PSP_BL__LOAD_SOCDRV       (amdgpu_psp.h:74) */
    AMD_PSP_BL_LOAD_DBGDRV  = 0x000C0000u, /* PSP_BL__LOAD_DBGDRV/HADDRV(amdgpu_psp.h:75) */
    AMD_PSP_BL_LOAD_INTFDRV = 0x000D0000u, /* PSP_BL__LOAD_INTFDRV      (amdgpu_psp.h:77) */
    AMD_PSP_BL_LOAD_RASDRV  = 0x000E0000u, /* PSP_BL__LOAD_RASDRV       (amdgpu_psp.h:78) */
    AMD_PSP_BL_LOAD_KEYMGR  = 0x000F0000u, /* PSP_BL__LOAD_IPKEYMGRDRV  (amdgpu_psp.h:79) */
    AMD_PSP_BL_LOAD_SPL     = 0x10000000u, /* PSP_BL__LOAD_TOS_SPL_TABLE(amdgpu_psp.h:82) */
    AMD_PSP_BL_LOAD_SPDMDRV = 0x20000000u, /* PSP_BL__LOAD_SPDMDRV      (amdgpu_psp.h:83) */
    AMD_PSP_CMD_LOAD_IP_FW       = 0x00000006u, /* GFX_CMD_ID_LOAD_IP_FW   (psp_gfx_if.h:94) */
    AMD_PSP_CMD_AUTOLOAD_RLC     = 0x00000021u, /* GFX_CMD_ID_AUTOLOAD_RLC (psp_gfx_if.h:103) */
    AMD_PSP_FW_CP_ME             = 1u,          /* GFX_FW_TYPE_CP_ME             (psp_gfx_if.h:208, amdgpu_psp.c:2500) */
    AMD_PSP_FW_CP_PFP            = 2u,          /* GFX_FW_TYPE_CP_PFP            (psp_gfx_if.h:209, amdgpu_psp.c:2497) */
    AMD_PSP_FW_RLC_V             = 7u,          /* GFX_FW_TYPE_RLC_V             (psp_gfx_if.h:214) */
    AMD_PSP_FW_RLC_G             = 8u,          /* GFX_FW_TYPE_RLC_G             (psp_gfx_if.h:215) */
    AMD_PSP_FW_RLC_GPM           = 20u,         /* GFX_FW_TYPE_RLC_RESTORE_LIST_GPM_MEM  (psp_gfx_if.h:227) */
    AMD_PSP_FW_RLC_SRM           = 21u,         /* GFX_FW_TYPE_RLC_RESTORE_LIST_SRM_MEM  (psp_gfx_if.h:228) */
    AMD_PSP_FW_RLC_CNTL          = 22u,         /* GFX_FW_TYPE_RLC_RESTORE_LIST_SRM_CNTL (psp_gfx_if.h:229) */
    AMD_PSP_FW_RLC_P             = 25u,         /* GFX_FW_TYPE_RLC_P             (psp_gfx_if.h:232) */
    AMD_PSP_FW_RLC_IRAM          = 26u,         /* GFX_FW_TYPE_RLC_IRAM          (psp_gfx_if.h:233) */
    AMD_PSP_FW_CP_MES            = 33u,         /* GFX_FW_TYPE_CP_MES            (psp_gfx_if.h:240, amdgpu_psp.c:2482) */
    AMD_PSP_FW_MES_STACK         = 34u,         /* GFX_FW_TYPE_MES_STACK         (psp_gfx_if.h:241, amdgpu_psp.c:2485) */
    AMD_PSP_FW_RLC_DRAM_BOOT     = 48u,         /* GFX_FW_TYPE_RLC_DRAM_BOOT     (psp_gfx_if.h:255) */
    AMD_PSP_FW_IMU_I             = 68u,         /* GFX_FW_TYPE_IMU_I             (psp_gfx_if.h:270) */
    AMD_PSP_FW_IMU_D             = 69u,         /* GFX_FW_TYPE_IMU_D             (psp_gfx_if.h:271) */
    AMD_PSP_FW_RS64_PFP          = 87u,         /* GFX_FW_TYPE_RS64_PFP          (psp_gfx_if.h:289, amdgpu_psp.c:2603) */
    AMD_PSP_FW_RS64_ME           = 88u,         /* GFX_FW_TYPE_RS64_ME           (psp_gfx_if.h:290, amdgpu_psp.c:2606) */
    AMD_PSP_FW_RS64_PFP_P0_STACK = 90u,         /* GFX_FW_TYPE_RS64_PFP_P0_STACK (psp_gfx_if.h:292, amdgpu_psp.c:2612) */
    AMD_PSP_FW_RS64_PFP_P1_STACK = 91u,         /* GFX_FW_TYPE_RS64_PFP_P1_STACK (psp_gfx_if.h:293, amdgpu_psp.c:2615) */
    AMD_PSP_FW_RS64_ME_P0_STACK  = 92u,         /* GFX_FW_TYPE_RS64_ME_P0_STACK  (psp_gfx_if.h:294, amdgpu_psp.c:2618) */
    AMD_PSP_FW_RS64_ME_P1_STACK  = 93u,         /* GFX_FW_TYPE_RS64_ME_P1_STACK  (psp_gfx_if.h:295, amdgpu_psp.c:2621) */

    /* NVIDIA PMC / PBUS / PFIFO / PFB MMU / PGSP / PGRAPH FECS / USERMODE (open-gpu-kernel-modules & nouveau) */
    NV_PMC_BOOT_0                  = 0x00000000u,
    NV_PBUS_BAR0_WINDOW            = 0x00001700u, /* PRAMIN 1 MiB BAR0 VRAM window base >> 16 */
    NV_PBUS_BAR2_BLOCK             = 0x00001714u, /* Channel Instance Block (RAMIN) pointer */
    NV_PRAMIN_BASE                 = 0x00700000u, /* BAR0 PRAMIN aperture (1 MiB window into GPU VRAM/INST) */
    NV_PFB_CSTATUS                 = 0x0010020Cu, /* Maxwell/Pascal VRAM size in MiB (ram/gf100.c) */
    NV_PFIFO_GP_BASE               = 0x00002080u,
    NV_PFIFO_GP_BASE_HI            = 0x00002084u,
    NV_PFIFO_GP_PUT                = 0x00002088u,
    NV_PFIFO_GP_GET                = 0x0000208Cu,
    NV_PFIFO_RUNLIST_BASE          = 0x00002270u, /* Fermi..Volta runlist DMA >> 12 (gf100/gk104.c) */
    NV_PFIFO_RUNLIST_SUBMIT        = 0x00002274u, /* Fermi..Volta runlist entry count / submit */
    NV_NV50_PFIFO_CHAN_TABLE0      = 0x00002600u, /* Tesla NV50/G84 channel 0 RAMFC bind (0x2600 + 4*chid) */
    NV_GF100_PFIFO_CHAN_TABLE0     = 0x00003000u, /* Fermi GF100 channel 0 instance bind (0x3000 + 4*chid) */
    NV_NV50_PFIFO_RUNLIST_SUBMIT   = 0x000032ECu, /* Tesla NV50/G84 runlist count/submit (nv50.c/g84.c) */
    NV_NV50_PFIFO_RUNLIST_BASE     = 0x000032F4u, /* Tesla NV50/G84 runlist DMA >> 12 (nv50.c/g84.c) */
    NV_PCCSR_CHANNEL_INST0         = 0x00800000u, /* Kepler..Volta channel 0 CCSR instance bind (gk104.c) */
    NV_PFB_PRI_MMU_INVALIDATE      = 0x00100CB0u, /* bit 0=ALL_VA, bit 31=TRIGGER (0x80000001) */
    NV_PFB_PRI_MMU_INVALIDATE_PDB  = 0x00100CB8u, /* ((pd_dma >> 12) << 4) | SYS_COH(2) */
    NV_PFB_LOCAL_MEMORY_RANGE      = 0x00100CE0u, /* NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE (VRAM size) */
    NV_PFB_WPR2_LOW                = 0x001FA824u, /* NV_PFB_PRI_MMU_WPR2_ADDR_LO */
    NV_PFB_WPR2_HIGH               = 0x001FA828u, /* NV_PFB_PRI_MMU_WPR2_ADDR_HI */
    NV_PDISP_VGA_WORKSPACE_BASE    = 0x00625F04u, /* NV_PDISP_VGA_WORKSPACE_BASE */
    NV_PSEC_FALCON_MAILBOX0        = 0x00084040u, /* SEC2 signed booter WPR2 meta low */
    NV_PSEC_FALCON_MAILBOX1        = 0x00084044u, /* SEC2 signed booter WPR2 meta high */
    NV_PSEC_FALCON_CPUCTL          = 0x00084100u, /* SEC2 Falcon CPUCTL: bit 1 = STARTCPU */
    NV_PSEC_FALCON_BOOTVEC         = 0x00084104u, /* SEC2 Falcon boot vector */
    NV_PSEC_FALCON_DMATRFBASE      = 0x00084110u, /* SEC2 Falcon DMA transfer base >> 8 */
    NV_PSEC_FALCON_DMATRFBASE1     = 0x00084128u, /* SEC2 Falcon DMA transfer base >> 40 */
    NV_PSEC_FALCON_IMEMC           = 0x00084180u, /* SEC2 Falcon IMEM port 0 ctrl (bit 24=AUTO_WRITE, 28=SECURE) */
    NV_PSEC_FALCON_IMEMD           = 0x00084184u, /* SEC2 Falcon IMEM port 0 data */
    NV_PSEC_FALCON_IMEMT           = 0x00084188u, /* SEC2 Falcon IMEM port 0 tag */
    NV_PSEC_FALCON_DMEMC           = 0x000841C0u, /* SEC2 Falcon DMEM port 0 ctrl (bit 24=AUTO_WRITE) */
    NV_PSEC_FALCON_DMEMD           = 0x000841C4u, /* SEC2 Falcon DMEM port 0 data */
    NV_PGSP_FALCON_MAILBOX0        = 0x00110040u, /* GSP LibOS init args low / status mailbox */
    NV_PGSP_FALCON_MAILBOX1        = 0x00110044u, /* GSP LibOS init args high */
    NV_PGSP_FALCON_OS              = 0x00110080u, /* GSP boot app version (0 for R570.144) */
    NV_PGSP_FALCON_DMACTL          = 0x0011010Cu, /* GSP DMACTL: bits [2:1] = IMEM/DMEM scrubbing */
    NV_PGSP_FALCON_ENGINE_RESET    = 0x001103C0u, /* GSP ENGINE_RESET: bit 0 = RESET_ASSERTED */
    NV_PGSP_QUEUE_HEAD0            = 0x00110C00u, /* NV_PGSP_QUEUE_HEAD(0): R570.144 CMDQ doorbell */
    NV_PGSP_RISCV_ACTIVE           = 0x00111240u, /* NV_PRISCV_RISCV_CPUCTL / active bit 0 */
    NV_GSP_PAGE_BYTES              = 4096u,
    NV_GSP_QUEUE_BYTES             = 0x40000u,    /* 256 KiB per queue (1 header page + 63 x 4 KiB slots) */
    NV_GSP_QUEUE_SLOTS             = 63u,
    NV_GSP_PTE_COUNT               = 129u,        /* 1 PTE page + 64 CMDQ pages + 64 MSGQ pages */
    NV_GSP_SHARED_BYTES            = 0x81000u,    /* 129 * 4096 B */
    NV_GSP_LOG_BYTES               = 0x10000u,    /* 64 KiB per LibOS log ring (LOGINIT/LOGINTR/LOGRM) */
    NV_GSP_CMDQ_OFFSET             = 0x01000u,
    NV_GSP_MSGQ_OFFSET             = 0x41000u,
    NV_GSP_RPC_TIMEOUT_US          = 50000u,
    NV_GSP_RPC_POLL_LIMIT          = 200000u,
    NV_GSP_FN_FREE                 = 10u,         /* NV_VGPU_MSG_FUNCTION_FREE (R570.144 rpc_global_enums.h) */
    NV_GSP_FN_SET_SYSTEM_INFO      = 72u,         /* NV_VGPU_MSG_FUNCTION_GSP_SET_SYSTEM_INFO */
    NV_GSP_FN_SET_REGISTRY         = 73u,         /* NV_VGPU_MSG_FUNCTION_SET_REGISTRY */
    NV_GSP_FN_RM_ALLOC             = 103u,        /* NV_VGPU_MSG_FUNCTION_GSP_RM_ALLOC (R570.144) */
    NV_GSP_EV_INIT_DONE            = 0x1001u,     /* NV_VGPU_MSG_EVENT_GSP_INIT_DONE */
    NV_GSP_EV_LIBOS_PRINT          = 0x100Cu,     /* Nonfatal LibOS diagnostic print */
    NV_GSP_EV_LIBOS_DIAG           = 0x1020u,     /* Nonfatal LibOS diagnostic record */
    NV_GSP_CLASS_VASPACE           = 0x90F1u,     /* FERMI_VASPACE_A */
    NV_GSP_HANDLE_ROOT             = 0xC1D00001u,
    NV_GSP_HANDLE_DEVICE           = 0xDE1D0000u,
    NV_GSP_HANDLE_SUBDEVICE        = 0x5D1D0000u,
    NV_GSP_HANDLE_VASPACE          = 0x5D1D0001u,
    NV_GSP_HANDLE_CHANNEL          = 0xF1F00000u,
    NV_GSP_HANDLE_COPY             = 0xC0900001u,
    NV_GSP_HANDLE_3D               = 0x3D900001u,
    NV_PGRAPH_PRI_FECS_FALCON_CPUCTL = 0x00409100u, /* FECS Falcon CPUCTL (STARTCPU bit 1) */
    NV_PGRAPH_PRI_FECS_FALCON_BOOTVEC= 0x00409104u, /* FECS Falcon BOOTVEC */
    NV_PGRAPH_PRI_FECS_FALCON_DMACTL = 0x0040910Cu, /* FECS Falcon DMACTL */
    NV_PGRAPH_PRI_FECS_FALCON_DMATRFBASE = 0x00409110u,
    NV_PGRAPH_PRI_FECS_FALCON_DMATRFMOFFS= 0x00409114u,
    NV_PGRAPH_PRI_FECS_FALCON_DMATRFCMD  = 0x00409118u,
    NV_PGRAPH_PRI_FECS_FALCON_DMATRFFBOFFS = 0x0040911Cu,
    NV_PGRAPH_PRI_FECS_FALCON_DMATRFBASE1  = 0x00409128u,
    NV_PGRAPH_PRI_FECS_BASE          = 0x00409000u, /* PGRAPH FECS Falcon base */
    NV_PGRAPH_PRI_GPCCS_BASE         = 0x0041A000u, /* PGRAPH GPCCS Falcon base */
    NV_PPWR_FALCON_BASE              = 0x0010A000u, /* PMU Falcon base (GM200/GM206/GP100 HS ACR & unload) */
    NV_PSEC_FALCON_BASE              = 0x00084000u, /* SEC2 Falcon base (GP102..GV100 HS ACR & LS RTOS) */
    NV_PSEC_QUEUE_HEAD0              = 0x00084A00u, /* SEC2 RTOS CMDQ 0 head */
    NV_PSEC_QUEUE_TAIL0              = 0x00084A04u, /* SEC2 RTOS CMDQ 0 tail */
    NV_PSEC_MSGQ_HEAD                = 0x00084A30u, /* SEC2 RTOS MSGQ head */
    NV_PSEC_MSGQ_TAIL                = 0x00084A34u, /* SEC2 RTOS MSGQ tail */
    NV_PSEC_EMEMC0                   = 0x00084AC0u, /* SEC2 EMEM port 0 ctrl (bit 24 AINCW, bit 25 AINCR) */
    NV_PSEC_EMEMD0                   = 0x00084AC4u, /* SEC2 EMEM port 0 data */
    NV_PFB_PRI_MMU_WPR_INFO          = 0x00100CD4u, /* WPR region 1 start(2)/limit(3) lock check */
    NV_PGRAPH_PRI_FECS_METHOD_DATA   = 0x00409500u, /* GR FECS external method data (gf100.c:930-980) */
    NV_PGRAPH_PRI_FECS_METHOD_PUSH   = 0x00409504u, /* GR FECS external method push (0x10/0x16/0x21/0x25) */
    NV_PGRAPH_PRI_FECS_CTXSW_MB0     = 0x00409800u, /* GR FECS context-switch FW mailbox 0 (bit 31=int, bit 0=ext) */
    NV_PGRAPH_PRI_FECS_CTXSW_MB1     = 0x00409804u, /* GR FECS discovered context image size (internal fuc only) */
    NV_USERMODE_NOTIFY_CH_PENDING  = 0x00810090u, /* NV_USERMODE_NOTIFY_CHANNEL_PENDING (Volta..Blackwell) */
    NV_RAMIN_PDB_LO_DWORD          = 0x200u / 4u, /* Offset 0x200 inside 4 KiB Channel Instance Block */
    NV_RAMIN_PDB_HI_DWORD          = 0x204u / 4u,
    NV_RAMIN_ADR_LIMIT_LO_DWORD    = 0x208u / 4u,
    NV_RAMIN_ADR_LIMIT_HI_DWORD    = 0x20Cu / 4u,
    NV_RAMUSERD_GP_GET_DWORD       = 0x88u / 4u,  /* NV906F_GP_GET inside 4 KiB RAMUSERD */
    NV_RAMUSERD_GP_PUT_DWORD       = 0x8Cu / 4u,  /* NV906F_GP_PUT inside 4 KiB RAMUSERD */
};

static BareVelocityBridge universal_bridge;
static BareGpuDriverCaps active_caps;
static BarePci active_pci;
static const BareBoot *active_boot;
static uintptr_t active_mmio;
static uint8_t *active_lfb;
static uint32_t active_lfb_size;
static uint32_t active_fb_pages;
static uint32_t active_depth_base_off;
static uint32_t active_depth_pages;
static uint32_t active_tex_base_off;
static uint32_t active_tex_pages;
static const BareGpuMmioHooks *mmio_hooks;
static const BareGpuDmaOps *dma_ops;
static bool vtd_attached_auto;
static bool amdvi_attached_auto;
static uint64_t *gpu_page_dma_handles; /* Dynamically allocated only when dma_ops->map_dma is active */
static uint64_t hw_table_dma_handles[128];
static uint32_t hw_table_dma_count;
static uint64_t active_nv_pd_dma;
static uint64_t active_nv_inst_dma;
static uint64_t active_nv_runlist_dma;
static uint64_t active_nv_userd_dma;
static bool probed;
static bool torn_down;
static bool suspended;
static bool hw_owned;
static bool amd_cp_halt_unverified;
static bool amd_vm_active;
static bool uefi_mmio_map_failed;
static uint32_t uefi_render_pci;

/* 4 KiB-aligned DMA rings, fence page, NVIDIA Channel Instance Block (RAMIN),
 * and full 98 MiB hardware page tables (AMD GART & NVIDIA 2-level PD->PT). */
static _Alignas(4096) uint32_t ring_2d[GPU_CMD_RING_DWORDS];
static _Alignas(4096) uint32_t ring_3d[GPU_CMD_RING_DWORDS];
static _Alignas(4096) uint32_t hw_fence_page[1024];
static _Alignas(4096) uint32_t hw_state_page[1024];
static _Alignas(4096) uint32_t hw_shader_page[1024];
static _Alignas(4096) uint32_t hw_ctx_page[2048];          /* 8 KiB: Page 0 PPHWSP + Page 1 Gen8..Xe3 LRC Reg State */
static _Alignas(4096) uint32_t intel_guc_ctb_pages[3072];  /* 12 KiB: Page 0 H2G/G2H descs, Page 1 H2G buf, Page 2 G2H buf */
static _Alignas(4096) uint32_t intel_guc_ads_pages[4096];  /* 16 KiB (4 pages): struct guc_ads + policies + sysinfo + private */
static bool     intel_guc_ctb_enabled;
static bool     intel_guc_ctx_registered;
static bool     intel_guc_dereg_pending;
static bool     intel_guc_shutdown_unverified;
static bool     intel_ring_stop_unverified;
static uint16_t intel_guc_ct_fence;
static _Alignas(4096) uint32_t nv_gpfifo_ring[1024];  /* 4 KiB: 512 x 64-bit NV506F/C96F GPFIFO entries */
static _Alignas(4096) uint32_t nv_inst_block[4096];   /* 16 KiB: +0x000 RAMFC, +0x200 PDB, +0x1000 objs, +0x2000 RAMHT */
static _Alignas(4096) uint32_t nv_runlist_page[1024]; /* 4 KiB: PFIFO hardware runlist (NV50 4B / GK104 8B entries) */
static _Alignas(4096) uint32_t nv_userd_page[1024];
static _Alignas(4096) uint32_t nv_mthdbuf_page[1024]; /* 4 KiB channel method buffer (mthdbufMem) */
static _Alignas(4096) uint64_t nv_gsp_wpr_meta[32];   /* 256-byte R570.144 GspFwWprMeta (0xDC3AAE21371A60B3) */
static _Alignas(4096) uint8_t  nv_gsp_sig_page[4096]; /* 4 KiB GSP firmware signature buffer */
static _Alignas(4096) uint8_t  nv_gsp_rmargs[4096];   /* 4 KiB R570.144 MESSAGE_QUEUE_INIT_ARGUMENTS */
static _Alignas(4096) uint8_t  nv_gsp_libos[4096];    /* 4 KiB R570.144 LibosMemoryRegionInitArgument */
static _Alignas(4096) uint8_t  nv_gsp_rpc_buf[4096];  /* 4 KiB R570.144 GspMsgElement scratch/snapshot */
static void    *nv_gsp_shared_raw;                    /* Heap backing for 0x81000 CMDQ/MSGQ + 3*64 KiB LibOS logs */
static uint8_t *nv_gsp_shared;                        /* 4 KiB-aligned R570.144 PTE + CMDQ + MSGQ shared ring */
static void    *nv_gsp_radix_raw;                     /* Heap backing for 3-level Radix3 ELF page table */
static void    *nv_gsp_elf_raw;                       /* 4 KiB-aligned DMA staging copy of parsed .fwimage payload */
static void    *nv_gsp_boot_raw;                      /* 4 KiB-aligned DMA staging copy of parsed bootloader payload */
static uint64_t nv_gsp_dma_handles[512];
static uint32_t nv_gsp_dma_handle_count;
static uint32_t nv_gsp_next_rpc_seq;
static uint32_t nv_gsp_next_q_seq;
static uint32_t nv_gsp_alloc_mask;                    /* Bits 0..6: ROOT,DEV,SUBDEV,VASPACE,CHAN,COPY,3D */
static bool nv_gsp_dma_armed;                         /* True once GSP/SEC2 was started on our DMA buffers */
static bool nv_gsp_queue_dirty;
static bool nv_gsp_channel_active;
static bool nv_gsp_shutdown_unverified;
static bool nv_gsp_pending_free_valid;
static uint32_t nv_gsp_pending_free_bit;
static uint32_t nv_gsp_pending_free_parent;
static uint32_t nv_gsp_pending_free_obj;
static uint32_t nv_gsp_pending_free_seq;
static bool nv_acr_active;
static bool nv_acr_shutdown_unverified;
static bool nv_acr_is_v1;
static bool nv_acr_use_v2_bld;
static bool nv_sec2_unloaded;
static uint32_t nv_sec2_cmdq_off;
static uint32_t nv_sec2_cmdq_sz;
static uint32_t nv_sec2_msgq_off;
static uint32_t nv_sec2_msgq_sz;
static uint8_t  nv_sec2_seq;
static BareGpuFwParsed registered_fw[BARE_GPU_FW_KIND_COUNT];
static bool registered_fw_from_bundle;
static BareSpan boot_fw_bundle_span;
static _Alignas(4096) uint64_t amd_gart_pt[GPU_VA_TOTAL_PAGES];
static _Alignas(4096) uint8_t  amd_dummy_page[4096];
static _Alignas(4096) uint8_t  amd_psp_ring_page[4096];
static _Alignas(4096) uint8_t  amd_psp_cmd_page[4096];
static _Alignas(4096) uint8_t  amd_psp_fence_page[4096];
static _Alignas(4096) uint32_t amd_wb_page[1024];
static uint64_t amd_rb0_wptr64;
static bool     amd_gart_vram_active;
static uint64_t amd_gart_vram_off;
static uint64_t amd_gart_vram_mc;
static uint64_t amd_gart_vram_fb_base;
static uint64_t amd_gart_vram_fb_top;
static bool     amd_gart_vram_use_hi;
static bool     amd_psp_ring_active;
static bool     amd_psp_destroy_unverified;
static bool     amd_psp_bl_unverified;
static bool     amd_psp_bl_wait_sos;
static bool     amd_psp_fw_tlb_unverified;
static void    *amd_psp_fw_raw;
static uint32_t amd_psp_fw_pages;
static bool     amd_mes_active;
static bool     amd_rlc_active;
static bool     amd_rlc_stop_unverified;
static uint32_t amd_psp_fence_seq;

static bool amd_shutdown_unverified(void)
{
    return amd_cp_halt_unverified || amd_rlc_stop_unverified ||
           amd_psp_destroy_unverified || amd_psp_bl_unverified || amd_psp_fw_tlb_unverified;
}

static bool intel_shutdown_unverified(void)
{
    return intel_guc_shutdown_unverified || intel_ring_stop_unverified;
}

static bool nv_shutdown_unverified(void)
{
    return nv_gsp_shutdown_unverified || nv_acr_shutdown_unverified;
}

static bool hw_shutdown_unverified(void)
{
    return amd_shutdown_unverified() || intel_shutdown_unverified() || nv_shutdown_unverified();
}
/* GP107 uses the otherwise AMD-only staging window. The two surface
 * kinds below apply only to the tiled colour, depth and texture aliases. */
enum {
    GR_LINEAR_TEX = 1600,
    GR_TEX_PAGES = 256,
    GR_TILED_TEX = GR_LINEAR_TEX + GR_TEX_PAGES,
    GR_PAGES = GR_TILED_TEX + GR_TEX_PAGES,
    GR_PAGE = GPU_VA_STAGE_TEX_PAGE + 1,
    GR_BASE = GR_PAGE * 4096u
};
_Static_assert(GR_PAGE + GR_PAGES <= GPU_VA_TOTAL_PAGES, "GP107 VA window");
_Static_assert(2 * GPU_VA_NV_PD_COUNT <= 512, "GP107 small-page directory");
/* Only GP107 needs these pages. Keep them out of the fixed BIOS image.
 * The upper directory pages share the allocation, outside the GR mapping. */
enum { GR_BYTES = GR_PAGES * 4096u };
static void *gp107_storage;
static uint32_t (*gr_data)[1024];
static bool gr_mapped;
static uint64_t (*gp107_upper_pd)[512];
static _Alignas(4096) uint64_t nv_mmu_pd[512];
static _Alignas(4096) uint64_t nv_mmu_pt[GPU_VA_NV_PD_COUNT][512];
static uint32_t ring_2d_write_idx;
static bool kabini_needs_context;
static uint32_t ring_3d_write_idx;
static uint32_t nv_gp_put_idx;

typedef struct {
    bool active;
    WgpuColorWindow window;
    void *raw_alloc;   /* Heap allocation backing buf (freed on unmap/abort/reset) */
    uint8_t *buf;      /* 4 KiB-aligned pointer inside raw_alloc */
    uint32_t pitch;    /* 16-byte aligned row stride inside buf */
    uint32_t bytes;    /* pitch * window.height (up to 8 MiB = 2048x2048 RGB565) */
    uint32_t pages;    /* (bytes + 4095) >> 12 */
    uint32_t va_page;  /* GPU_VA_RESIDENT0_PAGE or GPU_VA_RESIDENT1_PAGE */
} NativeResidentSlot;

static NativeResidentSlot native_resident_slots[2];
static int native_resident_active_slot = -1;
static bool native_resident_failed;

static uint32_t mmio_r32(uint32_t off)
{
    if (mmio_hooks && mmio_hooks->read32)
        return mmio_hooks->read32(mmio_hooks->ctx, active_mmio, off);
    return *(volatile uint32_t *)(active_mmio + off);
}

static void mmio_w32(uint32_t off, uint32_t val)
{
    if (mmio_hooks && mmio_hooks->write32) {
        mmio_hooks->write32(mmio_hooks->ctx, active_mmio, off, val);
        return;
    }
    *(volatile uint32_t *)(active_mmio + off) = val;
}


#include "gpu_universal/gp107_audio.h"

void bare_gpu_prepare_display_audio(const BareBoot *boot)
{
    if (!boot || boot->firmware != BARE_UEFI || !(boot->flags & BARE_DISPLAY_AUDIO) ||
        !uefi_render_pci || uefi_render_pci != active_pci.address ||
        !active_mmio || !active_caps.is_probed || active_caps.quarantined ||
        active_caps.pci_vendor != 0x10de || active_caps.pci_device != 0x1c82)
        return;
    (void)gp107_publish_hdmi(boot->edid, boot->edid_bytes);
}

static void mmio_w64(uint32_t off, uint64_t val)
{
    if (mmio_hooks && mmio_hooks->write64) {
        mmio_hooks->write64(mmio_hooks->ctx, active_mmio, off, val);
        return;
    }
    *(volatile uint32_t *)(active_mmio + off) = (uint32_t)val;
    *(volatile uint32_t *)(active_mmio + off + 4u) = (uint32_t)(val >> 32);
}

static void zero_bytes(void *ptr, size_t n)
{
    uint8_t *p = (uint8_t *)ptr;
    for (size_t i = 0; i < n; ++i) p[i] = 0u;
}

/* Flush CPU write-back cache lines covering a DMA-visible buffer (page tables, command rings,
 * state/descriptor pages, uploaded shader binaries) before ringing any GPU MMIO doorbell. */
static void flush_dma_part(const void *ptr, size_t bytes, bool last)
{
    if (!ptr || bytes == 0u)
        return;
    if (mmio_hooks && mmio_hooks->on_dma_flush)
        mmio_hooks->on_dma_flush(mmio_hooks->ctx, ptr, bytes);
    __atomic_thread_fence(__ATOMIC_RELEASE);
#if defined(__x86_64__)
    const uintptr_t start = (uintptr_t)ptr & ~(uintptr_t)63u;
    const uintptr_t end   = (uintptr_t)ptr + bytes;
    /* Strided rows are one transfer. Fence after the final row, before
     * any submission or CPU read. All other transfers use flush_dma_range. */
    static int opt = -1;
    if (opt < 0) {
        uint32_t id[4];
        cpuid(0, 0, id);
        if (id[0] >= 7u) {
            cpuid(7, 0, id);
            opt = (id[1] >> 23) & 1u;
        } else {
            opt = 0;
        }
    }
    if (opt && (bytes > 64u || !last)) {
        for (uintptr_t p = start; p < end; p += 64u)
            __asm__ volatile("clflushopt (%0)" :: "r"(p) : "memory");
    } else {
        for (uintptr_t p = start; p < end; p += 64u)
            __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
    }
    if (last) __asm__ volatile("mfence" ::: "memory");
#elif defined(__i386__)
    (void)last;
    /* Runtime CPUID.01H:EDX[19] (CLFSH) probe so i586/non-SSE CPUs never fault. */
    static int clfsh_state = -1;
    if (clfsh_state < 0) {
        uint32_t eax = 1u, ebx = 0u, ecx = 0u, edx = 0u;
        __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
        clfsh_state = (edx & (1u << 19)) ? 1 : 0;
    }
    if (clfsh_state > 0) {
        const uintptr_t start = (uintptr_t)ptr & ~(uintptr_t)63u;
        const uintptr_t end   = (uintptr_t)ptr + bytes;
        for (uintptr_t p = start; p < end; p += 64u) {
            /* clflush (%eax) = 0F AE 38 (valid on i686/Atom with CLFSH even under -mno-sse) */
            __asm__ volatile(".byte 0x0f, 0xae, 0x38" :: "a"(p) : "memory");
        }
    }
    __asm__ volatile("lock addl $0, (%%esp)" ::: "memory", "cc");
#endif
}

static void flush_dma_range(const void *ptr, size_t bytes)
{
    flush_dma_part(ptr, bytes, true);
}

static void zero_caps(void)
{
    zero_bytes(&active_caps, sizeof(active_caps));
    active_caps.backend = BARE_GPU_BACKEND_CPU_FALLBACK;
    active_caps.name = "Software CPU fallback";
    active_caps.uses_cpu_fallback = true;
}

void bare_gpu_driver_set_boot_info(const BareBoot *boot)
{
    active_boot = boot;
}

void bare_gpu_driver_set_mmio_hooks(const BareGpuMmioHooks *hooks)
{
    mmio_hooks = hooks;
}

void bare_gpu_driver_set_dma_ops(const BareGpuDmaOps *ops)
{
    dma_ops = ops;
}

void bare_gpu_driver_reset(void)
{
    probed = false;
    torn_down = false;
    suspended = false;
    hw_owned = false;
    amd_cp_halt_unverified = false;
    amd_psp_destroy_unverified = false;
    amd_psp_bl_unverified = false;
    amd_psp_bl_wait_sos = false;
    amd_psp_fw_tlb_unverified = false;
    if (amd_psp_fw_raw) {
        free(amd_psp_fw_raw);
        amd_psp_fw_raw = NULL;
    }
    amd_psp_fw_pages = 0u;
    amd_psp_ring_active = false;
    amd_mes_active = false;
    amd_rlc_active = false;
    amd_rlc_stop_unverified = false;
    amd_vm_active = false;
    uefi_mmio_map_failed = false;
    uefi_render_pci = 0;
    active_mmio = 0u;
    active_lfb = NULL;
    active_lfb_size = 0u;
    active_fb_pages = 0u;
    active_depth_base_off = 0u;
    active_depth_pages = 0u;
    active_tex_base_off = 0u;
    active_tex_pages = 0u;
    active_pci.address = 0u;
    ring_2d_write_idx = 0u;
    ring_3d_write_idx = 0u;
    amd_rb0_wptr64 = 0ull;
    zero_bytes(amd_wb_page, sizeof(amd_wb_page));
    flush_dma_range(amd_wb_page, 128u);
    intel_guc_ctb_enabled = false;
    intel_guc_ctx_registered = false;
    intel_guc_dereg_pending = false;
    intel_guc_shutdown_unverified = false;
    intel_ring_stop_unverified = false;
    intel_guc_ct_fence = 0u;
    zero_bytes(intel_guc_ctb_pages, sizeof(intel_guc_ctb_pages));
    zero_bytes(intel_guc_ads_pages, sizeof(intel_guc_ads_pages));
    hw_fence_page[0] = 0u;
    flush_dma_range(hw_fence_page, 64u);
    zero_bytes(nv_inst_block, sizeof(nv_inst_block));
    zero_bytes(nv_runlist_page, sizeof(nv_runlist_page));
    zero_bytes(nv_userd_page, sizeof(nv_userd_page));
    active_nv_inst_dma = 0ull;
    active_nv_runlist_dma = 0ull;
    active_nv_userd_dma = 0ull;
    zero_bytes(nv_mthdbuf_page, sizeof(nv_mthdbuf_page));
    zero_bytes(nv_gsp_wpr_meta, sizeof(nv_gsp_wpr_meta));
    zero_bytes(nv_gsp_sig_page, sizeof(nv_gsp_sig_page));
    zero_bytes(nv_gsp_rmargs, sizeof(nv_gsp_rmargs));
    zero_bytes(nv_gsp_libos, sizeof(nv_gsp_libos));
    zero_bytes(nv_gsp_rpc_buf, sizeof(nv_gsp_rpc_buf));
    if (nv_gsp_shared_raw) {
        free(nv_gsp_shared_raw);
        nv_gsp_shared_raw = NULL;
    }
    if (nv_gsp_radix_raw) {
        free(nv_gsp_radix_raw);
        nv_gsp_radix_raw = NULL;
    }
    if (nv_gsp_elf_raw) {
        free(nv_gsp_elf_raw);
        nv_gsp_elf_raw = NULL;
    }
    if (nv_gsp_boot_raw) {
        free(nv_gsp_boot_raw);
        nv_gsp_boot_raw = NULL;
    }
    nv_gsp_shared = NULL;
    nv_gsp_dma_handle_count = 0u;
    nv_gsp_next_rpc_seq = 0u;
    nv_gsp_next_q_seq = 0u;
    nv_acr_active = false;
    nv_acr_shutdown_unverified = false;
    nv_acr_is_v1 = false;
    nv_acr_use_v2_bld = false;
    nv_sec2_unloaded = false;
    nv_sec2_cmdq_off = 0u;
    nv_sec2_cmdq_sz = 0u;
    nv_sec2_msgq_off = 0u;
    nv_sec2_msgq_sz = 0u;
    nv_sec2_seq = 0u;
    nv_gsp_alloc_mask = 0u;
    nv_gsp_dma_armed = false;
    nv_gsp_queue_dirty = false;
    nv_gsp_channel_active = false;
    nv_gsp_shutdown_unverified = false;
    nv_gsp_pending_free_valid = false;
    nv_gsp_pending_free_bit = 0u;
    nv_gsp_pending_free_parent = 0u;
    nv_gsp_pending_free_obj = 0u;
    nv_gsp_pending_free_seq = 0u;
    for (int i = 0; i < 2; ++i) {
        if (native_resident_slots[i].raw_alloc)
            free(native_resident_slots[i].raw_alloc);
    }
    zero_bytes(native_resident_slots, sizeof(native_resident_slots));
    native_resident_active_slot = -1;
    native_resident_failed = false;
    zero_bytes(registered_fw, sizeof(registered_fw));
    registered_fw_from_bundle = false;
    boot_fw_bundle_span = (BareSpan){0};
    zero_bytes(amd_gart_pt, sizeof(amd_gart_pt));
    zero_bytes(amd_dummy_page, sizeof(amd_dummy_page));
    zero_bytes(nv_mmu_pd, sizeof(nv_mmu_pd));
    zero_bytes(nv_mmu_pt, sizeof(nv_mmu_pt));
    if (vtd_attached_auto) {
        bare_iommu_vtd_detach();
        dma_ops = NULL;
        vtd_attached_auto = false;
    }
    if (amdvi_attached_auto) {
        bare_iommu_amdvi_detach();
        dma_ops = NULL;
        amdvi_attached_auto = false;
    }
    if (gpu_page_dma_handles) {
        free(gpu_page_dma_handles);
        gpu_page_dma_handles = NULL;
    }
    hw_table_dma_count = 0u;
    active_nv_pd_dma = 0u;
    zero_bytes(&universal_bridge, sizeof(universal_bridge));
    zero_caps();
}

static void quarantine_backend(const char *reason)
{
    active_caps.hw_ring_armed = false;
    active_caps.quarantined = true;
    active_caps.uses_cpu_fallback = true;
    active_caps.hw_resets++;
    if (native_resident_active_slot >= 0)
        native_resident_failed = true;
    bare_serial("Fenix86: universal GPU quarantined (");
    bare_serial(reason);
    bare_serial("), using CPU fallback\n");
}

uint32_t bare_gpu_driver_resets(void)
{
    return active_caps.hw_resets;
}

/* Check whether an active IOMMU prevents safe raw-physical DMA.
 * When a platform BareGpuDmaOps with iommu_managed == true + map_dma/unmap_dma is registered,
 * active IOMMU is supported safely via per-page IOVA mapping without disabling or bypassing IOMMU.
 * Note: ACPI DMAR/IVRS inspection is performed authoritatively by bare_iommu_vtd_attach() before
 * this call (via MMIO hooks in hosted tests and real MMIO on bare-metal), so we never perform a
 * duplicate raw physical DMAR dereference here when acpi_already_checked is true. */
static bool check_iommu_safe(bool acpi_already_checked)
{
    bool hw_iommu_on = false;
    if (dma_ops && dma_ops->iommu_active) {
        hw_iommu_on = dma_ops->iommu_active(dma_ops->ctx);
    } else if (!acpi_already_checked && active_boot && active_boot->rsdp) {
        if (bare_acpi_table(active_boot, "DMAR") != NULL ||
            bare_acpi_table(active_boot, "IVRS") != NULL)
            hw_iommu_on = true;
    }

    if (hw_iommu_on) {
        if (dma_ops && dma_ops->iommu_managed && dma_ops->map_dma && dma_ops->unmap_dma) {
            active_caps.iommu_blocked = false;
            active_caps.iommu_mapped = true;
            return true;
        }
        active_caps.iommu_blocked = true;
        active_caps.iommu_mapped = false;
        return false;
    }
    active_caps.iommu_blocked = false;
    active_caps.iommu_mapped = false;
    return true;
}

/* Translate a 4 KiB CPU page pointer to its real physical DMA address.
 *  - If custom BareGpuDmaOps is registered, always use it (supports non-identity & IOMMU maps).
 *  - In active Fenix86 x64 bare-metal runtime (active_boot != NULL), walk CR3 (PML4->PDPT->PD->PT).
 *  - In IA-32 flat protected mode (paging disabled) or hosted without custom dma_ops, identity. */
static bool translate_page_dma(const void *cpu_ptr, uint64_t *out_dma)
{
    if (!cpu_ptr || !out_dma)
        return false;
    if (dma_ops && dma_ops->translate_dma)
        return dma_ops->translate_dma(dma_ops->ctx, cpu_ptr, 4096u, out_dma);

#if UINTPTR_MAX > UINT32_MAX
    if (active_boot != NULL && !bare_iommu_vtd_using_hooks() && !bare_iommu_amdvi_using_hooks()) {
        const uint64_t va = (uint64_t)(uintptr_t)cpu_ptr;
        const uint64_t cr3 = (uint64_t)(bare_page_root() & ~(uintptr_t)0xFFFu);
        if (!cr3)
            return false;
        const uint64_t *pml4 = (const uint64_t *)(uintptr_t)cr3;
        const uint64_t e4 = pml4[(va >> 39) & 0x1FFu];
        if (!(e4 & 1ull))
            return false;
        const uint64_t *pdpt = (const uint64_t *)(uintptr_t)(e4 & 0x000FFFFFFFFFF000ull);
        const uint64_t e3 = pdpt[(va >> 30) & 0x1FFu];
        if (!(e3 & 1ull))
            return false;
        if (e3 & (1ull << 7)) { /* 1 GiB page */
            *out_dma = (e3 & 0x000FFFFFC0000000ull) | (va & 0x3FFFFFFFull);
            return true;
        }
        const uint64_t *pd = (const uint64_t *)(uintptr_t)(e3 & 0x000FFFFFFFFFF000ull);
        const uint64_t e2 = pd[(va >> 21) & 0x1FFu];
        if (!(e2 & 1ull))
            return false;
        if (e2 & (1ull << 7)) { /* 2 MiB page */
            *out_dma = (e2 & 0x000FFFFFFFE00000ull) | (va & 0x1FFFFFull);
            return true;
        }
        const uint64_t *pt = (const uint64_t *)(uintptr_t)(e2 & 0x000FFFFFFFFFF000ull);
        const uint64_t e1 = pt[(va >> 12) & 0x1FFu];
        if (!(e1 & 1ull))
            return false;
        *out_dma = (e1 & 0x000FFFFFFFFFF000ull) | (va & 0xFFFull);
        return true;
    }
#endif
    *out_dma = (uint64_t)(uintptr_t)cpu_ptr;
    return true;
}

static bool intel_has_bcs(const BareGpuProfile *prof)
{
    return prof->vendor == BARE_GPU_VENDOR_INTEL && prof->arch >= BARE_GPU_INTEL_GEN6;
}

static uint32_t intel_flush_reg(const BareGpuProfile *prof)
{
    return (prof->arch >= BARE_GPU_INTEL_GEN6) ? INTEL_GFX_FLSH_GEN6 : INTEL_GFX_FLSH_GEN4;
}

static BareGpuMmuModel select_mmu_model(const BareGpuProfile *prof)
{
    if (prof->vendor == BARE_GPU_VENDOR_INTEL) {
        return (prof->submit_model == BARE_GPU_SUBMIT_INTEL_RING_BLT)
            ? BARE_GPU_MMU_INTEL_GGTT_32
            : BARE_GPU_MMU_INTEL_GGTT_64;
    }
    if (prof->vendor == BARE_GPU_VENDOR_AMD) {
        return (prof->arch >= BARE_GPU_AMD_VEGA)
            ? BARE_GPU_MMU_AMD_GCVM0
            : BARE_GPU_MMU_AMD_GART_VM0;
    }
    if (prof->vendor == BARE_GPU_VENDOR_NVIDIA) {
        return (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107 || prof->arch >= BARE_GPU_NV_VOLTA)
            ? BARE_GPU_MMU_NV_V2_PD_PT
            : BARE_GPU_MMU_NV_V1_PD_PT;
    }
    return BARE_GPU_MMU_NONE;
}

static bool check_phys_limit(BareGpuMmuModel mmu, uint64_t phys)
{
    if ((phys & 0xFFFull) != 0ull)
        return false;
    if (mmu == BARE_GPU_MMU_INTEL_GGTT_32 && (phys >> 36) != 0ull)
        return false; /* 32-bit GGTT max 64 GiB (bits [35:32] in PTE [7:4]) */
    if ((mmu == BARE_GPU_MMU_NV_V1_PD_PT || mmu == BARE_GPU_MMU_AMD_GART_VM0) && (phys >> 40) != 0ull)
        return false; /* NVIDIA MMU v1 & AMD R600..Polaris GART VM0 support 40-bit physical addresses (max 1 TiB) */
    if ((phys >> 48) != 0ull)
        return false;
    return true;
}

static bool dma_use_mapper(void)
{
    return dma_ops != NULL && dma_ops->map_dma != NULL && dma_ops->unmap_dma != NULL;
}

static bool dma_check_addr_limit(BareGpuMmuModel mmu, uint64_t dma)
{
    if (!check_phys_limit(mmu, dma))
        return false;
    if (dma_ops && dma_ops->max_dma_addr != 0ull && (dma + 4095ull > dma_ops->max_dma_addr))
        return false;
    return true;
}

static bool dma_ensure_handle_table(void)
{
    if (!dma_use_mapper())
        return true;
    if (gpu_page_dma_handles)
        return true;
    gpu_page_dma_handles = (uint64_t *)malloc((size_t)GPU_VA_TOTAL_PAGES * sizeof(uint64_t));
    if (!gpu_page_dma_handles)
        return false;
    zero_bytes(gpu_page_dma_handles, (size_t)GPU_VA_TOTAL_PAGES * sizeof(uint64_t));
    return true;
}

static void dma_unmap_page_slot(uint32_t pg)
{
    if (gpu_page_dma_handles && pg < GPU_VA_TOTAL_PAGES && gpu_page_dma_handles[pg] != 0ull) {
        const uint64_t h = gpu_page_dma_handles[pg];
        gpu_page_dma_handles[pg] = 0ull;
        if (dma_ops && dma_ops->unmap_dma)
            dma_ops->unmap_dma(dma_ops->ctx, h);
        if (active_caps.dma_active_mappings > 0u)
            active_caps.dma_active_mappings--;
    }
}

static void dma_unmap_hw_tables(void)
{
    while (hw_table_dma_count > 0u) {
        hw_table_dma_count--;
        const uint64_t h = hw_table_dma_handles[hw_table_dma_count];
        hw_table_dma_handles[hw_table_dma_count] = 0ull;
        if (h != 0ull && dma_ops && dma_ops->unmap_dma) {
            dma_ops->unmap_dma(dma_ops->ctx, h);
            if (active_caps.dma_active_mappings > 0u)
                active_caps.dma_active_mappings--;
        }
    }
    active_nv_pd_dma = 0u;
    if (gp107_storage && !gr_mapped) {
        free(gp107_storage);
        gp107_storage = NULL;
        gr_data = NULL;
        gp107_upper_pd = NULL;
    }
}

static bool dma_map_hw_table_range(BareGpuMmuModel mmu, const void *cpu_ptr, size_t len, uint64_t *out_dma)
{
    if (!cpu_ptr || !out_dma || len == 0u)
        return false;
    if (dma_use_mapper()) {
        if (hw_table_dma_count >= (uint32_t)(sizeof(hw_table_dma_handles) / sizeof(hw_table_dma_handles[0])))
            return false;
        uint64_t iova = 0ull, handle = 0ull;
        if (!dma_ops->map_dma(dma_ops->ctx, active_pci.address, cpu_ptr, len, BARE_GPU_DMA_RW, &iova, &handle))
            return false;
        const uint64_t last_byte = iova + (uint64_t)(len - 1u);
        if (last_byte < iova ||
            !dma_check_addr_limit(mmu, iova) ||
            !dma_check_addr_limit(mmu, last_byte & ~4095ull)) {
            dma_ops->unmap_dma(dma_ops->ctx, handle);
            return false;
        }
        hw_table_dma_handles[hw_table_dma_count++] = handle;
        active_caps.dma_active_mappings++;
        *out_dma = iova;
        return true;
    }
    uint64_t phys = 0ull;
    if (!translate_page_dma(cpu_ptr, &phys))
        return false;
    const uint64_t last_byte = phys + (uint64_t)(len - 1u);
    if (last_byte < phys ||
        !dma_check_addr_limit(mmu, phys) ||
        !dma_check_addr_limit(mmu, last_byte & ~4095ull))
        return false;
    /* Verify every 4 KiB page of a multi-page HW table is physically contiguous and within DMA limits! */
    const uint8_t *base_u8 = (const uint8_t *)cpu_ptr;
    const size_t npages = (len + 4095u) / 4096u;
    for (size_t p = 1u; p < npages; ++p) {
        uint64_t pg_phys = 0ull;
        if (!translate_page_dma(base_u8 + p * 4096u, &pg_phys) ||
            pg_phys != phys + (uint64_t)p * 4096ull ||
            !dma_check_addr_limit(mmu, pg_phys))
            return false;
    }
    *out_dma = phys;
    return true;
}

static void amd_vram_w32(bool use_hi, uint64_t vram_off, uint32_t val)
{
    mmio_w32(AMD_MM_INDEX, ((uint32_t)vram_off) | 0x80000000u);
    if (use_hi)
        mmio_w32(AMD_MM_INDEX_HI, (uint32_t)(vram_off >> 31));
    mmio_w32(AMD_MM_DATA, val);
}

static uint32_t amd_vram_r32(bool use_hi, uint64_t vram_off)
{
    mmio_w32(AMD_MM_INDEX, ((uint32_t)vram_off) | 0x80000000u);
    if (use_hi)
        mmio_w32(AMD_MM_INDEX_HI, (uint32_t)(vram_off >> 31));
    return mmio_r32(AMD_MM_DATA);
}

static void amd_gart_vram_write_pte(uint32_t gpu_page, uint64_t pte)
{
    if (!amd_gart_vram_active || gpu_page >= GPU_VA_TOTAL_PAGES)
        return;
    const uint64_t off = amd_gart_vram_off + (uint64_t)gpu_page * 8ull;
    amd_vram_w32(amd_gart_vram_use_hi, off, (uint32_t)pte);
    amd_vram_w32(amd_gart_vram_use_hi, off + 4ull, (uint32_t)(pte >> 32));
}

static bool write_pte_single(BareGpuMmuModel mmu, uint32_t gpu_page, uint64_t phys)
{
    if (gpu_page >= GPU_VA_TOTAL_PAGES || !dma_check_addr_limit(mmu, phys))
        return false;

    if (mmu == BARE_GPU_MMU_INTEL_GGTT_32) {
        const uint32_t pte = ((uint32_t)phys & ~0xFFFu) | (((uint32_t)(phys >> 32) & 0xFu) << 4) | 1u;
        mmio_w32(INTEL_GGTT32_OFFSET + gpu_page * 4u, pte);
        return true;
    }
    if (mmu == BARE_GPU_MMU_INTEL_GGTT_64) {
        mmio_w64(INTEL_GGTT64_OFFSET + gpu_page * 8u, (phys & ~0xFFFull) | 1ull);
        return true;
    }
    if (mmu == BARE_GPU_MMU_AMD_GART_VM0) {
        /* R600..Polaris (40-bit PCI DMA phys [39:12]): VALID(0) | SYSTEM(1) | SNOOPED(2) | READ(5) | WRITE(6)
         * Stored in GPU VRAM GART table via MM_INDEX/MM_DATA (Linux v6.14 r600.c / gmc_v{6,7,8}_0.c). */
        const uint64_t pte_flags = 1ull | (1ull << 1) | (1ull << 2) | (1ull << 5) | (1ull << 6);
        const uint64_t pte = (phys & 0x000000FFFFFFF000ull) | pte_flags;
        amd_gart_pt[gpu_page] = pte;
        amd_gart_vram_write_pte(gpu_page, pte);
        return true;
    }
    if (mmu == BARE_GPU_MMU_AMD_GCVM0) {
        /* Vega..RDNA 4 (48-bit phys [47:12]): VALID(0) | SYSTEM(1) | SNOOPED(2) | READ(5) | WRITE(6) */
        const uint64_t pte_flags = 1ull | (1ull << 1) | (1ull << 2) | (1ull << 5) | (1ull << 6);
        amd_gart_pt[gpu_page] = (phys & 0x0000FFFFFFFFF000ull) | pte_flags;
        return true;
    }
    if (mmu == BARE_GPU_MMU_NV_V1_PD_PT || mmu == BARE_GPU_MMU_NV_V2_PD_PT) {
        const bool v2 = (mmu == BARE_GPU_MMU_NV_V2_PD_PT);
        const uint32_t pd_idx = gpu_page >> 9;
        const uint32_t pt_idx = gpu_page & 0x1FFu;
        const uint64_t pfn = phys >> 12;
        const bool gp107 = active_caps.profile.fw_chip == BARE_GPU_FW_CHIP_NV_GP107;
        nv_mmu_pt[pd_idx][pt_idx] = v2 ? ((pfn << 8) | (gp107 ? 13ull : 5ull))
                                       : ((pfn << 4) | 1ull | (2ull << 32));
        return true;
    }
    return false;
}

static bool map_page_for_gpu(BareGpuMmuModel mmu, uint32_t gpu_page,
                             const void *cpu_ptr, uint32_t dma_flags)
{
    if (gpu_page >= GPU_VA_TOTAL_PAGES || !cpu_ptr)
        return false;
    dma_unmap_page_slot(gpu_page);
    if (dma_use_mapper()) {
        if (!dma_ensure_handle_table())
            return false;
        uint64_t iova = 0ull, handle = 0ull;
        if (!dma_ops->map_dma(dma_ops->ctx, active_pci.address, cpu_ptr, 4096u, dma_flags, &iova, &handle))
            return false;
        if (!write_pte_single(mmu, gpu_page, iova)) {
            dma_ops->unmap_dma(dma_ops->ctx, handle);
            return false;
        }
        gpu_page_dma_handles[gpu_page] = handle;
        active_caps.dma_active_mappings++;
        return true;
    }
    uint64_t dma = 0ull;
    if (!translate_page_dma(cpu_ptr, &dma) || !write_pte_single(mmu, gpu_page, dma))
        return false;
    return true;
}

static void clear_pte_range(BareGpuMmuModel mmu, uint32_t start_page, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t pg = start_page + i;
        if (pg >= GPU_VA_TOTAL_PAGES) break;
        if (mmu == BARE_GPU_MMU_INTEL_GGTT_32)
            mmio_w32(INTEL_GGTT32_OFFSET + pg * 4u, 0u);
        else if (mmu == BARE_GPU_MMU_INTEL_GGTT_64)
            mmio_w64(INTEL_GGTT64_OFFSET + pg * 8u, 0ull);
        else if (mmu == BARE_GPU_MMU_AMD_GART_VM0) {
            amd_gart_pt[pg] = 0ull;
            amd_gart_vram_write_pte(pg, 0ull);
        } else if (mmu == BARE_GPU_MMU_AMD_GCVM0)
            amd_gart_pt[pg] = 0ull;
        else if (mmu == BARE_GPU_MMU_NV_V1_PD_PT || mmu == BARE_GPU_MMU_NV_V2_PD_PT)
            nv_mmu_pt[pg >> 9][pg & 0x1FFu] = 0ull;
        dma_unmap_page_slot(pg);
    }
}

/* ------------------------------------------------------------------------- */
/* Per-Generation AMD VM / GART / GMC / GFXHUB Programming (Linux v6.14)     */
/*   - R600/RV6xx/RS780:   radeon/r600.c:1074-1215, r600d.h                  */
/*   - RV7xx:              radeon/rv770.c:894-968, rv770d.h                  */
/*   - Evergreen/Barts..:  radeon/evergreen.c:2377-2481, evergreend.h        */
/*   - Cayman/Aruba:       radeon/ni.c:1239-1357, nid.h                      */
/*   - GCN 1/2/3/Polaris:  amdgpu/gmc_v{6,7,8}_0.c, gmc_{6_0,7_1,8_1}_d.h   */
/*   - Vega/RDNA 1-4:      amdgpu/gfxhub_v{1,2,3,12}_0.c, gc_*_offset.h      */
/* ------------------------------------------------------------------------- */
typedef enum {
    AMD_VM_NONE = 0,
    AMD_VM_R600,
    AMD_VM_RV770,
    AMD_VM_EVERGREEN_IGP,
    AMD_VM_EVERGREEN,
    AMD_VM_CAYMAN,
    AMD_VM_GMC6,
    AMD_VM_GMC7,
    AMD_VM_GMC8,
    AMD_VM_GFXHUB9,
    AMD_VM_GFXHUB10,
    AMD_VM_GFXHUB11,
    AMD_VM_GFXHUB12
} AmdVmFamily;

typedef struct {
    uint32_t l1_tlb_cntl;
    uint32_t l2_cntl;
    uint32_t l2_cntl2;
    uint32_t l2_cntl3;
    uint32_t l2_cntl4;
    uint32_t l2_cntl5;
    uint32_t fault_def_lo;
    uint32_t fault_def_hi;
    uint32_t ctx0_cntl;
    uint32_t ctx1_cntl;
    uint32_t pt_base_lo;
    uint32_t pt_base_hi;
    uint32_t pt_start_lo;
    uint32_t pt_start_hi;
    uint32_t pt_end_lo;
    uint32_t pt_end_hi;
    uint32_t inv_range_lo;
    uint32_t inv_range_hi;
    uint32_t inv_req;
    uint32_t inv_ack;
} AmdGfxhubRegs;

static AmdVmFamily amd_select_vm_family(const BareGpuProfile *prof)
{
    if (!prof || prof->vendor != BARE_GPU_VENDOR_AMD)
        return AMD_VM_NONE;
    if (prof->submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY) {
        if (prof->fw_chip >= BARE_GPU_FW_CHIP_AMD_R600 && prof->fw_chip <= BARE_GPU_FW_CHIP_AMD_RS780)
            return AMD_VM_R600;
        if (prof->fw_chip == BARE_GPU_FW_CHIP_AMD_RV770 ||
            prof->fw_chip == BARE_GPU_FW_CHIP_AMD_RV730 ||
            prof->fw_chip == BARE_GPU_FW_CHIP_AMD_RV710)
            return AMD_VM_RV770;
        if (prof->fw_chip == BARE_GPU_FW_CHIP_AMD_CAYMAN ||
            prof->fw_chip == BARE_GPU_FW_CHIP_AMD_ARUBA)
            return AMD_VM_CAYMAN;
        if (prof->fw_chip == BARE_GPU_FW_CHIP_AMD_PALM ||
            prof->fw_chip == BARE_GPU_FW_CHIP_AMD_SUMO ||
            prof->fw_chip == BARE_GPU_FW_CHIP_AMD_SUMO2)
            return AMD_VM_EVERGREEN_IGP;
        return AMD_VM_EVERGREEN;
    }
    switch (prof->arch) {
    case BARE_GPU_AMD_GCN1:    return AMD_VM_GMC6;
    case BARE_GPU_AMD_GCN2:    return AMD_VM_GMC7;
    case BARE_GPU_AMD_GCN3:
    case BARE_GPU_AMD_POLARIS: return AMD_VM_GMC8;
    case BARE_GPU_AMD_VEGA:    return AMD_VM_GFXHUB9;
    case BARE_GPU_AMD_RDNA1:
    case BARE_GPU_AMD_RDNA2:   return AMD_VM_GFXHUB10;
    case BARE_GPU_AMD_RDNA3:   return AMD_VM_GFXHUB11;
    case BARE_GPU_AMD_RDNA4:   return AMD_VM_GFXHUB12;
    default:                   return AMD_VM_NONE;
    }
}

static const AmdGfxhubRegs *amd_gfxhub_regs(AmdVmFamily fam)
{
    /* Exact byte offsets derived from Linux v6.14 gc_{9_0,10_1_0,11_0_0,12_0_0}_offset.h + ip_offset.h */
    static const AmdGfxhubRegs r_gc9 = {
        0x0A61Cu, 0x0A100u, 0x0A104u, 0x0A108u, 0x0A15Cu, 0u,
        0x0A138u, 0x0A13Cu, 0x0A200u, 0x0A204u,
        0x0A3ACu, 0x0A3B0u, 0x0A42Cu, 0x0A430u, 0x0A4ACu, 0x0A4B0u,
        0x0A31Cu, 0x0A320u, 0x0A28Cu, 0x0A2D4u
    };
    static const AmdGfxhubRegs r_gc10 = {
        0x0A61Cu, 0x0A100u, 0x0A104u, 0x0A108u, 0x0A160u, 0x0A184u,
        0x0A13Cu, 0x0A140u, 0x0A200u, 0x0A204u,
        0x0A3ACu, 0x0A3B0u, 0x0A42Cu, 0x0A430u, 0x0A4ACu, 0x0A4B0u,
        0x0A31Cu, 0x0A320u, 0x0A28Cu, 0x0A2D4u
    };
    static const AmdGfxhubRegs r_gc11 = {
        0x0A37Cu, 0x0A070u, 0x0A074u, 0x0A078u, 0x0A0D0u, 0x0A0E8u,
        0x0A0ACu, 0x0A0B0u, 0x0A3A0u, 0x0A3A4u,
        0x0A54Cu, 0x0A550u, 0x0A5CCu, 0x0A5D0u, 0x0A64Cu, 0x0A650u,
        0x0A4BCu, 0x0A4C0u, 0x0A42Cu, 0x0A474u
    };
    static const AmdGfxhubRegs r_gc12 = {
        0x0A1ECu, 0x0A090u, 0x0A094u, 0x0A098u, 0x0A0F4u, 0x0A10Cu,
        0x0A0D0u, 0x0A0D4u, 0x0A210u, 0x0A214u,
        0x0A3BCu, 0x0A3C0u, 0x0A43Cu, 0x0A440u, 0x0A4BCu, 0x0A4C0u,
        0x0A32Cu, 0x0A330u, 0x0A29Cu, 0x0A2E4u
    };
    if (fam == AMD_VM_GFXHUB9)  return &r_gc9;
    if (fam == AMD_VM_GFXHUB10) return &r_gc10;
    if (fam == AMD_VM_GFXHUB11) return &r_gc11;
    if (fam == AMD_VM_GFXHUB12) return &r_gc12;
    return NULL;
}

static bool amd_gart_vram_reserve(AmdVmFamily fam, uint32_t lfb_size)
{
    /* Per Linux v6.14 r600.c / rv770.c / evergreen.c / ni.c / gmc_v{6,7,8}_0.c:
     * R600..Polaris VM_CONTEXT0_PAGE_TABLE_BASE_ADDR takes a GPU MC address in VRAM
     * (allocated via radeon_gart_table_vram_alloc / amdgpu_gart_table_vram_alloc), NOT host PCI DMA.
     * Protect existing VBIOS/GOP framebuffer at bottom of VRAM [0 .. protect_low) AND VBIOS/stolen
     * region at top of VRAM [usable_vram - 4 MiB .. usable_vram), and ensure GART [0 .. 154 MiB)
     * is strictly disjoint from [fb_base .. fb_top]. */
    amd_gart_vram_active = false;
    const uint32_t fb_loc_reg = (fam == AMD_VM_R600) ? AMD_R600_MC_VM_FB_LOC : AMD_MC_VM_FB_LOCATION;
    const uint32_t fb_loc = mmio_r32(fb_loc_reg);
    if (fb_loc == 0u || fb_loc == 0xFFFFFFFFu)
        return false;
    const uint64_t fb_base = (uint64_t)(fb_loc & 0xFFFFu) << 24;
    const uint64_t fb_top  = (((uint64_t)((fb_loc >> 16) & 0xFFFFu)) << 24) | 0xFFFFFFull;
    if (fb_top <= fb_base)
        return false;
    const uint64_t gart_ap_bytes = (uint64_t)GPU_VA_TOTAL_PAGES * 4096ull;
    /* GART VM0 aperture [0 .. gart_ap_bytes - 1] must not overlap VRAM MC range [fb_base .. fb_top]. */
    if (fb_base < gart_ap_bytes)
        return false;
    const uint64_t fb_span = fb_top - fb_base + 1ull;
    const uint32_t cfg_mem = mmio_r32(AMD_CONFIG_MEMSIZE);
    if (cfg_mem == 0u || cfg_mem == 0xFFFFFFFFu)
        return false;
    /* Linux v6.14 r600.c:1471, rv770.c:1678, evergreen.c:3750-3760, ni.c:2367, gmc_v[678]_0.c:
     * CONFIG_MEMSIZE is in bytes ONLY on R600..RS880, RV7xx, and Fusion Evergreen IGPs (Palm/Sumo/Sumo2);
     * discrete Evergreen (Cypress..Caicos), NI (Cayman/Aruba), and GCN 1-4 report MiB! */
    const uint64_t mem_bytes = (fam <= AMD_VM_EVERGREEN_IGP) ? (uint64_t)cfg_mem : ((uint64_t)cfg_mem << 20);
    const uint64_t usable_vram = (mem_bytes < fb_span) ? mem_bytes : fb_span;

    const uint64_t min_low = 16ull * 1024ull * 1024ull;
    const uint64_t lfb_aligned = ((uint64_t)lfb_size + 4095ull) & ~4095ull;
    const uint64_t protect_low = (lfb_aligned > min_low) ? lfb_aligned : min_low;
    const uint64_t protect_top = 4ull * 1024ull * 1024ull;
    const uint64_t table_bytes = (sizeof(amd_gart_pt) + 4095ull) & ~4095ull;
    const uint64_t need_bytes  = protect_low + protect_top + table_bytes + 4096ull; /* +4 KiB MC scratch page */
    if (usable_vram < need_bytes)
        return false;

    const uint64_t gart_off = (usable_vram - protect_top - table_bytes) & ~4095ull;
    const uint64_t scratch_off = gart_off - 4096ull;
    if (scratch_off < protect_low || gart_off + table_bytes > usable_vram - protect_top)
        return false;
    const bool use_hi = (fam >= AMD_VM_EVERGREEN_IGP);
    if (!use_hi && (gart_off + table_bytes) > 0x80000000ull)
        return false; /* R600/RV770 MM_INDEX lacks MM_INDEX_HI (31-bit VRAM byte offset limit) */
    const uint64_t gart_mc = fb_base + gart_off;
    if (gart_mc < fb_base || (gart_mc + table_bytes - 1ull) > fb_top ||
        ((gart_mc + table_bytes - 1ull) >> 40) != 0ull)
        return false; /* 40-bit MC address limit on R600..Polaris */

    amd_gart_vram_off     = gart_off;
    amd_gart_vram_mc      = gart_mc;
    amd_gart_vram_fb_base = fb_base;
    amd_gart_vram_fb_top  = fb_top;
    amd_gart_vram_use_hi  = use_hi;
    amd_gart_vram_active  = true;

    /* Zero the ENTIRE 4 KiB MC scratch page (1024 DWORDs) & reserved VRAM GART table via MM_INDEX/MM_DATA. */
    for (uint32_t d = 0u; d < 1024u; ++d)
        amd_vram_w32(use_hi, scratch_off + (uint64_t)d * 4ull, 0u);
    for (uint32_t i = 0u; i < GPU_VA_TOTAL_PAGES; ++i)
        amd_gart_vram_write_pte(i, 0ull);
    return true;
}

static bool amd_vm_flush_tlb(const BareGpuProfile *prof)
{
    const AmdVmFamily fam = amd_select_vm_family(prof);
    if (fam == AMD_VM_NONE)
        return false;
    if (fam >= AMD_VM_GFXHUB9)
        flush_dma_range(amd_gart_pt, sizeof(amd_gart_pt));
    __atomic_thread_fence(__ATOMIC_RELEASE);

    const uint64_t deadline = bare_time_us() + 100000ull;
    if (fam == AMD_VM_R600 || fam == AMD_VM_RV770 || fam == AMD_VM_EVERGREEN_IGP || fam == AMD_VM_EVERGREEN) {
        if (!amd_gart_vram_active)
            return false;
        if (fam == AMD_VM_RV770) {
            /* Linux v6.14 r600.c:1080-1091: RV7xx HW errata requires HDP_DEBUG1=0 + VRAM GART readback! */
            mmio_w32(AMD_HDP_DEBUG1, 0u);
            if (amd_vram_r32(amd_gart_vram_use_hi, amd_gart_vram_off) != (uint32_t)amd_gart_pt[0])
                return false;
        } else {
            mmio_w32(AMD_HDP_MEM_COH_FLUSH, 1u);
            if (mmio_r32(AMD_HDP_MEM_COH_FLUSH) == 0xFFFFFFFFu)
                return false;
            if (amd_vram_r32(amd_gart_vram_use_hi, amd_gart_vram_off) != (uint32_t)amd_gart_pt[0])
                return false;
        }
        if (fam == AMD_VM_R600 || fam == AMD_VM_RV770) {
            mmio_w32(AMD_R600_VM_INV_LO, 0u);
            mmio_w32(AMD_R600_VM_INV_HI, GPU_VA_TOTAL_PAGES - 1u);
        }
        mmio_w32(AMD_VM_CTX0_REQ_RESP, 1u); /* REQUEST_TYPE(1) */
        for (uint32_t poll = 0u; poll < 100000u; ++poll) {
            const uint32_t st = mmio_r32(AMD_VM_CTX0_REQ_RESP);
            if (st == 0xFFFFFFFFu)
                return false;
            const uint32_t resp = (st >> 4) & 0xFu;
            if (resp == 2u)
                return false; /* r600.c:1101 / evergreen.c:2389: TLB flush failed */
            if (resp != 0u)
                return true;
            if (bare_time_us() >= deadline)
                return false;
            cpu_pause();
        }
        return false;
    }

    if (fam == AMD_VM_CAYMAN || fam == AMD_VM_GMC6 || fam == AMD_VM_GMC7 || fam == AMD_VM_GMC8) {
        if (!amd_gart_vram_active)
            return false;
        mmio_w32(AMD_HDP_MEM_COH_FLUSH, 1u);
        if (mmio_r32(AMD_HDP_MEM_COH_FLUSH) == 0xFFFFFFFFu)
            return false;
        if (amd_vram_r32(amd_gart_vram_use_hi, amd_gart_vram_off) != (uint32_t)amd_gart_pt[0])
            return false;
        mmio_w32(AMD_VM0_INVALIDATE_REQ, 1u); /* VMID 0 */
        for (uint32_t poll = 0u; poll < 100000u; ++poll) {
            const uint32_t st = mmio_r32(AMD_VM0_INVALIDATE_RESP);
            if (st == 0xFFFFFFFFu)
                return false;
            if ((st & 1u) != 0u)
                return true;
            if (bare_time_us() >= deadline)
                return false;
            cpu_pause();
        }
        return false;
    }

    const AmdGfxhubRegs *r = amd_gfxhub_regs(fam);
    if (!r)
        return false;
    /* Linux v6.14 gc_{9_0,10_1_0,11_0_0,12_0_0}_sh_mask.h + gfxhub_v{1,2,3,12}_0_get_invalidate_req(vmid=0, flush_type=0):
     *   - GC 9.0 (Vega):    FLUSH_TYPE=[17:16], L2_PTES..L1_PTES=[22:18] -> 0x007C0001u
     *   - GC 10..12 (RDNA): FLUSH_TYPE=[18:16], L2_PTES..L1_PTES=[23:19] -> 0x00F80001u */
    const uint32_t inv_req_val = (fam == AMD_VM_GFXHUB9) ? 0x007C0001u : 0x00F80001u;
    mmio_w32(r->inv_req, inv_req_val);
    for (uint32_t poll = 0u; poll < 100000u; ++poll) {
        const uint32_t st = mmio_r32(r->inv_ack);
        if (st == 0xFFFFFFFFu)
            return false;
        if ((st & 1u) != 0u)
            return true;
        if (bare_time_us() >= deadline)
            return false;
        cpu_pause();
    }
    return false;
}

static void amd_vm_disable(const BareGpuProfile *prof)
{
    const AmdVmFamily fam = amd_select_vm_family(prof);
    if (fam == AMD_VM_NONE || !active_mmio) {
        amd_vm_active = false;
        return;
    }
    if (fam == AMD_VM_R600) {
        /* Linux v6.14 r600.c:1186-1215 r600_pcie_gart_disable */
        for (uint32_t i = 0u; i < 7u; ++i)
            mmio_w32(AMD_VM_CTX0_CNTL + i * 4u, 0u);
        mmio_w32(AMD_VM_L2_CNTL, (1u << 1) | (7u << 13));
        mmio_w32(AMD_VM_L2_CNTL3, (1u << 5));
        const uint32_t l1_off = (5u << 12) | (5u << 15) | (1u << 11);
        static const uint32_t r600_l1_regs[16] = {
            0x219Cu, 0x21A4u, 0x21A0u, 0x21A8u, 0x21FCu, 0x2210u, 0x2208u, 0x221Cu,
            0x220Cu, 0x2220u, 0x2200u, 0x2214u, 0x2204u, 0x2218u, 0x2124u, 0x212Cu
        };
        for (unsigned i = 0u; i < 16u; ++i)
            mmio_w32(r600_l1_regs[i], l1_off);
    } else if (fam == AMD_VM_RV770 || fam == AMD_VM_EVERGREEN_IGP || fam == AMD_VM_EVERGREEN) {
        /* Linux v6.14 rv770.c:944-967 / evergreen.c:2458-2480 */
        const uint32_t nctx = (fam == AMD_VM_RV770) ? 7u : 2u;
        for (uint32_t i = 0u; i < nctx; ++i)
            mmio_w32(AMD_VM_CTX0_CNTL + i * 4u, 0u);
        mmio_w32(AMD_VM_L2_CNTL, (1u << 1) | (7u << 14));
        mmio_w32(AMD_VM_L2_CNTL2, 0u);
        mmio_w32(AMD_VM_L2_CNTL3, (2u << 6));
        const uint32_t l1_off = (5u << 15) | (5u << 18);
        mmio_w32(0x2654u, l1_off); mmio_w32(0x2658u, l1_off); mmio_w32(0x265Cu, l1_off);
        mmio_w32(0x2234u, l1_off); mmio_w32(0x2238u, l1_off); mmio_w32(0x223Cu, l1_off); mmio_w32(0x2240u, l1_off);
    } else if (fam == AMD_VM_CAYMAN || fam == AMD_VM_GMC6 || fam == AMD_VM_GMC7 || fam == AMD_VM_GMC8) {
        /* Linux v6.14 ni.c:1332-1356 / gmc_v6_0.c:578-608 / gmc_v7_0.c:736-755 / gmc_v8_0.c:968-986 */
        mmio_w32(AMD_VM_CTX0_CNTL, 0u);
        mmio_w32(AMD_VM_CTX1_CNTL, 0u);
        mmio_w32(AMD_MC_VM_MX_L1_TLB, (3u << 3)); /* L1 disabled, NOT_IN_SYS */
        if (fam == AMD_VM_CAYMAN) {
            mmio_w32(AMD_VM_L2_CNTL, (1u << 9) | (1u << 10) | (7u << 14) | (1u << 18));
            mmio_w32(AMD_VM_L2_CNTL2, 0u);
            mmio_w32(AMD_VM_L2_CNTL3, (1u << 20) | (6u << 15));
        } else {
            mmio_w32(AMD_VM_L2_CNTL, (1u << 9) | (1u << 10) | (7u << 15) | (1u << 19));
            mmio_w32(AMD_VM_L2_CNTL2, 0u);
            if (fam == AMD_VM_GMC6)
                mmio_w32(AMD_VM_L2_CNTL3, (1u << 20));
        }
    } else {
        /* Linux v6.14 gfxhub_v{1,2,3,12}_0_gart_disable */
        const AmdGfxhubRegs *r = amd_gfxhub_regs(fam);
        if (r) {
            mmio_w32(r->ctx0_cntl, 0u);
            mmio_w32(r->ctx1_cntl, 0u);
            mmio_w32(r->l1_tlb_cntl, (3u << 3)); /* ENABLE_L1_TLB=0, ENABLE_ADVANCED_DRIVER_MODEL=0 */
            mmio_w32(r->l2_cntl, 0u);            /* ENABLE_L2_CACHE=0 */
            mmio_w32(r->l2_cntl3, 0u);
        }
    }
    amd_vm_active = false;
}

static bool amd_vm_enable(const BareGpuProfile *prof, uint64_t pt_dma, uint64_t dummy_dma)
{
    const AmdVmFamily fam = amd_select_vm_family(prof);
    if (fam == AMD_VM_NONE || !pt_dma || !dummy_dma)
        return false;

    if (fam == AMD_VM_R600) {
        /* Linux v6.14 r600.c:1128-1184 r600_pcie_gart_enable: PT base is MC VRAM address >> 12 */
        const uint32_t pt_pfn = (uint32_t)(pt_dma >> 12);
        mmio_w32(AMD_R600_SYS_APER_LO, (uint32_t)(amd_gart_vram_fb_base >> 12));
        mmio_w32(AMD_R600_SYS_APER_HI, (uint32_t)(amd_gart_vram_fb_top >> 12));
        mmio_w32(AMD_R600_SYS_APER_DEF, (uint32_t)((amd_gart_vram_mc - 4096ull) >> 12));
        mmio_w32(AMD_VM_L2_CNTL, (1u << 0) | (1u << 1) | (1u << 9) | (7u << 13));
        mmio_w32(AMD_VM_L2_CNTL2, 0u);
        mmio_w32(AMD_VM_L2_CNTL3, (1u << 5));
        const uint32_t tmp = (1u << 0) | (1u << 1) | (3u << 6) | (5u << 12) | (5u << 15) | (1u << 11);
        mmio_w32(0x2200u, tmp);            /* MCB_RD_SYS */
        mmio_w32(0x2214u, tmp);            /* MCB_WR_SYS */
        mmio_w32(0x2204u, tmp | (1u << 2));/* MCB_RD_HDP | STRICT_ORDERING */
        mmio_w32(0x2218u, tmp);            /* MCB_WR_HDP */
        mmio_w32(0x219Cu, tmp);            /* MCD_RD_A */
        mmio_w32(0x21A4u, tmp);            /* MCD_WR_A */
        mmio_w32(0x21A0u, tmp);            /* MCD_RD_B */
        mmio_w32(0x21A8u, tmp);            /* MCD_WR_B */
        mmio_w32(0x21FCu, tmp);            /* MCB_RD_GFX */
        mmio_w32(0x2210u, tmp);            /* MCB_WR_GFX */
        mmio_w32(0x2208u, tmp);            /* MCB_RD_PDMA */
        mmio_w32(0x221Cu, tmp);            /* MCB_WR_PDMA */
        mmio_w32(0x2124u, tmp);            /* MCB_RD_UVD */
        mmio_w32(0x212Cu, tmp);            /* MCB_WR_UVD */
        mmio_w32(0x220Cu, tmp | (1u << 10)); /* MCB_RD_SEM | SEMAPHORE_MODE */
        mmio_w32(0x2220u, tmp | (1u << 10)); /* MCB_WR_SEM | SEMAPHORE_MODE */
        mmio_w32(AMD_R600_PT_START_ADDR, 0u);
        mmio_w32(AMD_R600_PT_END_ADDR, GPU_VA_TOTAL_PAGES - 1u);
        mmio_w32(AMD_R600_PT_BASE_ADDR, pt_pfn);
        mmio_w32(AMD_R600_FAULT_DEF_ADDR, (uint32_t)(dummy_dma >> 12));
        mmio_w32(AMD_VM_CTX0_CNTL, (1u << 0) | (1u << 4)); /* ENABLE_CONTEXT | DEPTH(0) | RANGE_FAULT_DEFAULT */
        for (uint32_t i = 1u; i < 7u; ++i)
            mmio_w32(AMD_VM_CTX0_CNTL + i * 4u, 0u);
        if (mmio_r32(AMD_R600_PT_BASE_ADDR) != pt_pfn ||
            (mmio_r32(AMD_VM_CTX0_CNTL) & 1u) == 0u ||
            !amd_vm_flush_tlb(prof)) {
            amd_vm_disable(prof);
            return false;
        }
        amd_vm_active = true;
        return true;
    }

    if (fam == AMD_VM_RV770 || fam == AMD_VM_EVERGREEN_IGP || fam == AMD_VM_EVERGREEN) {
        /* Linux v6.14 rv770.c:894-942 & evergreen.c:2400-2456: PT base is MC VRAM address >> 12 */
        const uint32_t pt_pfn = (uint32_t)(pt_dma >> 12);
        mmio_w32(AMD_MC_SYS_APER_LO, (uint32_t)(amd_gart_vram_fb_base >> 12));
        mmio_w32(AMD_MC_SYS_APER_HI, (uint32_t)(amd_gart_vram_fb_top >> 12));
        mmio_w32(AMD_MC_SYS_APER_DEF, (uint32_t)((amd_gart_vram_mc - 4096ull) >> 12));
        mmio_w32(AMD_VM_L2_CNTL, (1u << 0) | (1u << 1) | (1u << 9) | (7u << 14));
        mmio_w32(AMD_VM_L2_CNTL2, 0u);
        mmio_w32(AMD_VM_L2_CNTL3, (2u << 6)); /* BANK_SELECT(0) | CACHE_UPDATE_MODE(2) */
        const uint32_t tmp = (1u << 0) | (1u << 1) | (3u << 3) | (5u << 15) | (5u << 18);
        if (fam == AMD_VM_EVERGREEN_IGP) {
            mmio_w32(0x265Cu, tmp); mmio_w32(0x2660u, tmp); mmio_w32(0x2664u, tmp);
        } else {
            mmio_w32(0x2654u, tmp); mmio_w32(0x2658u, tmp); mmio_w32(0x265Cu, tmp);
            if (prof->fw_chip == BARE_GPU_FW_CHIP_AMD_RV730 ||
                prof->fw_chip == BARE_GPU_FW_CHIP_AMD_JUNIPER ||
                prof->fw_chip == BARE_GPU_FW_CHIP_AMD_CYPRESS ||
                prof->fw_chip == BARE_GPU_FW_CHIP_AMD_BARTS)
                mmio_w32(0x2698u, tmp);
        }
        mmio_w32(0x2234u, tmp); mmio_w32(0x2238u, tmp); mmio_w32(0x223Cu, tmp); mmio_w32(0x2240u, tmp);
        mmio_w32(AMD_VM0_PT_START_ADDR, 0u);
        mmio_w32(AMD_VM0_PT_END_ADDR, GPU_VA_TOTAL_PAGES - 1u);
        mmio_w32(AMD_VM0_PT_BASE_ADDR, pt_pfn);
        mmio_w32(AMD_VM0_FAULT_DEF_ADDR, (uint32_t)(dummy_dma >> 12));
        mmio_w32(AMD_VM_CTX0_CNTL, (1u << 0) | (1u << 4));
        const uint32_t nctx = (fam == AMD_VM_RV770) ? 7u : 2u;
        for (uint32_t i = 1u; i < nctx; ++i)
            mmio_w32(AMD_VM_CTX0_CNTL + i * 4u, 0u);
        if (mmio_r32(AMD_VM0_PT_BASE_ADDR) != pt_pfn ||
            (mmio_r32(AMD_VM_CTX0_CNTL) & 1u) == 0u ||
            !amd_vm_flush_tlb(prof)) {
            amd_vm_disable(prof);
            return false;
        }
        amd_vm_active = true;
        return true;
    }

    if (fam == AMD_VM_CAYMAN || fam == AMD_VM_GMC6 || fam == AMD_VM_GMC7 || fam == AMD_VM_GMC8) {
        /* Linux v6.14 ni.c:1248-1330 / gmc_v6_0.c:469-560 / gmc_v7_0.c:610-710 / gmc_v8_0.c:825-942:
         * System aperture covers VRAM MC range; VM_CONTEXT0_PAGE_TABLE_BASE_ADDR is MC VRAM address >> 12. */
        const uint32_t pt_pfn = (uint32_t)(pt_dma >> 12);
        mmio_w32(AMD_MC_SYS_APER_LO, (uint32_t)(amd_gart_vram_fb_base >> 12));
        mmio_w32(AMD_MC_SYS_APER_HI, (uint32_t)(amd_gart_vram_fb_top >> 12));
        mmio_w32(AMD_MC_SYS_APER_DEF, (uint32_t)((amd_gart_vram_mc - 4096ull) >> 12));
        mmio_w32(AMD_MC_VM_MX_L1_TLB,
                 (0xAu << 7) | (1u << 0) | (1u << 1) | (3u << 3) | (1u << 6));
        if (fam == AMD_VM_CAYMAN) {
            mmio_w32(AMD_VM_L2_CNTL,
                     (1u << 0) | (1u << 1) | (1u << 9) | (1u << 10) | (7u << 14) | (1u << 18));
            mmio_w32(AMD_VM_L2_CNTL2, (1u << 0) | (1u << 1));
            mmio_w32(AMD_VM_L2_CNTL3, (1u << 20) | (6u << 0) | (6u << 15));
        } else {
            uint32_t l2 = (1u << 0) | (1u << 1) | (1u << 9) | (1u << 10) | (7u << 15) | (1u << 19);
            if (fam == AMD_VM_GMC7 || fam == AMD_VM_GMC8)
                l2 |= (1u << 11); /* ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY */
            mmio_w32(AMD_VM_L2_CNTL, l2);
            mmio_w32(AMD_VM_L2_CNTL2, (1u << 0) | (1u << 1));
            mmio_w32(AMD_VM_L2_CNTL3, (1u << 20) | (4u << 0) | (4u << 15));
            if (fam == AMD_VM_GMC8)
                mmio_w32(AMD_VM_L2_CNTL4, 0u);
        }
        mmio_w32(AMD_VM0_PT_START_ADDR, 0u);
        mmio_w32(AMD_VM0_PT_END_ADDR, GPU_VA_TOTAL_PAGES - 1u);
        mmio_w32(AMD_VM0_PT_BASE_ADDR, pt_pfn);
        mmio_w32(AMD_VM0_FAULT_DEF_ADDR, (uint32_t)(dummy_dma >> 12));
        mmio_w32(AMD_VM_CTX0_CNTL2, 0u);
        mmio_w32(AMD_VM_CTX0_CNTL, (1u << 0) | (1u << 4));
        mmio_w32(0x15D4u, 0u); mmio_w32(0x15D8u, 0u); mmio_w32(0x15DCu, 0u);
        mmio_w32(AMD_VM_CTX1_CNTL, 0u);
        if (mmio_r32(AMD_VM0_PT_BASE_ADDR) != pt_pfn ||
            (mmio_r32(AMD_VM_CTX0_CNTL) & 1u) == 0u ||
            !amd_vm_flush_tlb(prof)) {
            amd_vm_disable(prof);
            return false;
        }
        amd_vm_active = true;
        return true;
    }

    /* Vega / RDNA 1-4 (GFXHUB v1.0 / v2.0 / v3.0 / v12.0):
     * Per Linux v6.14 amdgpu_gmc.c:127-142 (amdgpu_gmc_pd_addr) & gfxhub_v{1,2,3,12}_0.c:
     *   - PT_BASE_ADDR_LO32/HI32 holds full 48-bit physical address [47:12] | VALID(0) | SYSTEM(1) | SNOOPED(2)
     *     (NOT shifted right by 12!). Write HI32 BEFORE LO32!
     *   - PT_START_ADDR_LO32/HI32 & PT_END_ADDR_LO32/HI32 hold 4 KiB page indices (>> 12 and >> 44). */
    const AmdGfxhubRegs *r = amd_gfxhub_regs(fam);
    if (!r)
        return false;
    const uint64_t pt_base = (pt_dma & 0x0000FFFFFFFFF000ull) | 1ull | (1ull << 1) | (1ull << 2);
    mmio_w32(r->pt_base_hi, (uint32_t)(pt_base >> 32));
    mmio_w32(r->pt_base_lo, (uint32_t)pt_base);
    mmio_w32(r->pt_start_lo, 0u);
    mmio_w32(r->pt_start_hi, 0u);
    mmio_w32(r->pt_end_lo, GPU_VA_TOTAL_PAGES - 1u);
    mmio_w32(r->pt_end_hi, 0u);
    mmio_w32(r->fault_def_lo, (uint32_t)(dummy_dma >> 12));
    mmio_w32(r->fault_def_hi, (uint32_t)(dummy_dma >> 44));
    mmio_w32(r->l1_tlb_cntl, (1u << 0) | (3u << 3) | (1u << 6));
    const uint32_t l2_val = (fam == AMD_VM_GFXHUB9)
        ? ((1u << 0) | (1u << 1) | (1u << 19))
        : ((1u << 0) | (1u << 11) | (1u << 19));
    mmio_w32(r->l2_cntl, l2_val);
    mmio_w32(r->l2_cntl2, (1u << 0) | (1u << 1));
    mmio_w32(r->l2_cntl3, (9u << 0) | (6u << 15));
    mmio_w32(r->l2_cntl4, 0u);
    if (r->l2_cntl5 != 0u)
        mmio_w32(r->l2_cntl5, 0u);
    mmio_w32(r->ctx0_cntl, 1u); /* ENABLE_CONTEXT | PAGE_TABLE_DEPTH(0) */
    mmio_w32(r->ctx1_cntl, 0u);
    mmio_w32(r->inv_range_lo, 0xFFFFFFFFu);
    mmio_w32(r->inv_range_hi, 0x1Fu);
    if (mmio_r32(r->pt_base_lo) != (uint32_t)pt_base ||
        mmio_r32(r->pt_base_hi) != (uint32_t)(pt_base >> 32) ||
        (mmio_r32(r->ctx0_cntl) & 1u) == 0u ||
        !amd_vm_flush_tlb(prof)) {
        amd_vm_disable(prof);
        return false;
    }
    amd_vm_active = true;
    return true;
}

static bool flush_hw_tlb(BareGpuMmuModel mmu, const BareGpuProfile *prof)
{
    /* P166/P233: Always flush CPU-cached GPU page tables to System RAM BEFORE issuing HW TLB invalidation! */
    if (mmu == BARE_GPU_MMU_AMD_GART_VM0 || mmu == BARE_GPU_MMU_AMD_GCVM0) {
        return amd_vm_flush_tlb(prof);
    }
    if (mmu == BARE_GPU_MMU_NV_V1_PD_PT || mmu == BARE_GPU_MMU_NV_V2_PD_PT) {
        flush_dma_range(nv_mmu_pd, sizeof(nv_mmu_pd));
        flush_dma_range(nv_mmu_pt, sizeof(nv_mmu_pt));
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    if (mmu == BARE_GPU_MMU_INTEL_GGTT_32) {
        (void)mmio_r32(INTEL_GGTT32_OFFSET + GPU_VA_FENCE_PAGE * 4u);
        mmio_w32(intel_flush_reg(prof), 1u);
        return true;
    }
    if (mmu == BARE_GPU_MMU_INTEL_GGTT_64) {
        (void)mmio_r32(INTEL_GGTT64_OFFSET + GPU_VA_FENCE_PAGE * 8u);
        mmio_w32(INTEL_GFX_FLSH_GEN6, 1u);
        return true;
    }
    if (mmu == BARE_GPU_MMU_NV_V1_PD_PT || mmu == BARE_GPU_MMU_NV_V2_PD_PT) {
        uint64_t pd_dma = active_nv_pd_dma;
        if (pd_dma == 0u)
            (void)translate_page_dma(nv_mmu_pd, &pd_dma);
        if (pd_dma != 0u)
            mmio_w32(NV_PFB_PRI_MMU_INVALIDATE_PDB, (uint32_t)(((pd_dma >> 12) << 4) | 2u));
        mmio_w32(NV_PFB_PRI_MMU_INVALIDATE, 0x80000001u); /* TRIGGER | ALL_VA */
        return true;
    }
    return false;
}

/* Map a contiguous CPU buffer page-by-page into [gpu_start_page .. gpu_start_page + pages - 1]. */
static bool map_buffer_pages(BareGpuMmuModel mmu, uint32_t gpu_start_page,
                             const uint8_t *buf, uint32_t pages)
{
    for (uint32_t i = 0; i < pages; ++i) {
        if (!map_page_for_gpu(mmu, gpu_start_page + i, buf + (size_t)i * 4096u, BARE_GPU_DMA_RW)) {
            clear_pte_range(mmu, gpu_start_page, i);
            return false;
        }
    }
    return true;
}

/* Program real hardware GPU page tables for full framebuffer (up to 64 MiB), active guest depth/texture
 * windows, ring_2d, ring_3d, and hw_fence_page using real translated or IOMMU-mapped DMA addresses. */
static uint32_t guest_fb_page(uint16_t vendor)
{
    return vendor == 0x8086u ? GPU_VA_INTEL_FB_PAGE : 0u;
}

static bool intel_scanout_separate(void)
{
    if (!active_boot || !active_boot->framebuffer.span.size)
        return true;
    const BareFramebuffer *fb = &active_boot->framebuffer;
    const uint32_t bar = bare_pci_read(active_pci, 0x18);
    if (!bar || (bar & 1u))
        return false;
    uint64_t base = bar & ~15u;
    if ((bar & 6u) == 4u)
        base |= (uint64_t)bare_pci_read(active_pci, 0x1c) << 32;
    const uint64_t bytes = (uint64_t)fb->stride_bytes * fb->height;
    if (!base || !bytes || bytes > fb->span.size || fb->span.base < base)
        return false;
    const uint64_t start = fb->span.base - base;
    const uint64_t limit = GPU_VA_INTEL_FB_PAGE * 4096ull;
    return start <= limit && bytes <= limit - start;
}

/* Skylake display + VT-d. Keep the CPU command templates read-only to
 * the device. Only these private, page-isolated copies are bidirectional. */
static _Alignas(4096) uint32_t skl_dma[4][1024];
static bool skl_wake;

static bool skl_console(const BareGpuProfile *prof)
{
    const bool supported = prof->arch == BARE_GPU_INTEL_GEN9 ||
        (prof->arch == BARE_GPU_INTEL_GEN9_5 && active_caps.pci_device == 0x3e92u);
    return supported && vtd_attached_auto &&
           active_boot && active_boot->display_ddi_ggtt &&
           active_pci.address == active_boot->display_pci;
}

/* Skylake GT2 mobile. The capability register uses 50 MHz units and
 * the request uses thirds of that. Let the power controller arbitrate
 * the actual frequency. Never change power, thermal or voltage limits. */
enum { SKL_RP_REQUEST = 0xa008u, SKL_RP_CAP = 0x145998u };
static struct {
    uint64_t sampled, busy;
    uint32_t draws, previous, requested;
    bool relinquished;
} skl_rps;

static void skl_rps_release(void)
{
    if (skl_rps.requested && active_mmio && skl_wake) {
        if (mmio_r32(SKL_RP_REQUEST) == skl_rps.requested)
            mmio_w32(SKL_RP_REQUEST, skl_rps.previous);
        else
            skl_rps.relinquished = true;
    }
    skl_rps.requested = 0;
}

void bare_gpu_driver_load_tick(uint64_t now)
{
    if (!skl_wake || !active_mmio || active_caps.pci_device != 0x1916u ||
        !skl_console(&active_caps.profile) || skl_rps.relinquished ||
        now - skl_rps.sampled < 200000u)
        return;
    uint32_t draws = active_caps.hw_submissions_3d;
    bool busy = skl_rps.sampled && now - skl_rps.sampled < 400000u &&
                draws - skl_rps.draws >= 512u;
    skl_rps.draws = draws;
    skl_rps.sampled = now;
    if (!busy || suspended || !active_caps.hw_ring_armed || active_caps.quarantined) {
        if (now - skl_rps.busy >= 500000u) skl_rps_release();
        return;
    }
    skl_rps.busy = now;
    if (skl_rps.requested) return;
    uint32_t caps = mmio_r32(SKL_RP_CAP);
    unsigned maximum = caps & 255u, minimum = (caps >> 16) & 255u;
    if (!minimum || minimum >= maximum || maximum > 20u) return;
    uint32_t old = mmio_r32(SKL_RP_REQUEST);
    if (!(old >> 23) || (old >> 23) > minimum * 3u) return;
    skl_rps.previous = old;
    skl_rps.requested = (old & 0x7fffffu) | ((maximum * 3u) << 23);
    mmio_w32(SKL_RP_REQUEST, skl_rps.requested);
}

static void skl_put_wake(void)
{
    skl_rps_release();
    zero_bytes(&skl_rps, sizeof(skl_rps));
    if (!skl_wake) return;
    mmio_w32(0xa278u, 0x10000u); /* render */
    mmio_w32(0xa188u, 0x10000u); /* GT */
    skl_wake = false;
}

static bool skl_get_wake(void)
{
    mmio_w32(0xa188u, 0x10001u);
    mmio_w32(0xa278u, 0x10001u);
    skl_wake = true;
    for (unsigned i = 0; i < 100000u; ++i) {
        if (mmio_r32(0x130044u) & mmio_r32(0xd84u) & 1u) return true;
        cpu_pause();
    }
    skl_put_wake();
    return false;
}

static bool program_hw_page_tables(BareGpuMmuModel mmu, const BareGpuProfile *prof,
                                   uint8_t *lfb, uint32_t lfb_size)
{
    if (!active_mmio)
        return false;
    if ((mmu == BARE_GPU_MMU_INTEL_GGTT_32 || mmu == BARE_GPU_MMU_INTEL_GGTT_64) &&
        !intel_scanout_separate())
        return false;
    uint32_t fb_pages = 0u;
    if (lfb) {
        if (lfb_size == 0u || ((uintptr_t)lfb & 0xFFFu) != 0u)
            return false;
        fb_pages = (lfb_size + 4095ull) / 4096u;
        if (fb_pages == 0u || fb_pages > GPU_VA_FB_MAX_PAGES - guest_fb_page(active_caps.pci_vendor))
            return false; /* NEVER silently truncate >64 MiB FB */
    } else if (lfb_size != 0u) {
        return false; /* Fail-closed on NULL pointer with non-zero size */
    }

    if (!dma_ensure_handle_table())
        return false;
    dma_unmap_hw_tables();

    if (mmu == BARE_GPU_MMU_AMD_GART_VM0) {
        zero_bytes(amd_gart_pt, sizeof(amd_gart_pt));
        const AmdVmFamily fam = amd_select_vm_family(prof);
        if (fam == AMD_VM_NONE || fam >= AMD_VM_GFXHUB9 || !amd_gart_vram_reserve(fam, lfb_size))
            return false;
    } else if (mmu == BARE_GPU_MMU_AMD_GCVM0) {
        amd_gart_vram_active = false;
        zero_bytes(amd_gart_pt, sizeof(amd_gart_pt));
    } else if (mmu == BARE_GPU_MMU_NV_V1_PD_PT || mmu == BARE_GPU_MMU_NV_V2_PD_PT) {
        zero_bytes(nv_mmu_pd, sizeof(nv_mmu_pd));
        zero_bytes(nv_mmu_pt, sizeof(nv_mmu_pt));
        zero_bytes(nv_inst_block, sizeof(nv_inst_block));
        const bool v2 = (mmu == BARE_GPU_MMU_NV_V2_PD_PT);
        for (uint32_t d = 0; d < GPU_VA_NV_PD_COUNT; ++d) {
            uint64_t pt_dma = 0u;
            if (!dma_map_hw_table_range(mmu, nv_mmu_pt[d], sizeof(nv_mmu_pt[d]), &pt_dma)) {
                dma_unmap_hw_tables();
                return false;
            }
            const uint64_t pt_pfn = pt_dma >> 12;
            /* Per Nouveau vmmgf100.c (MMU v1) & open-gpu-kernel-modules dev_mmu.h (MMU v2):
             *   - MMU v1 (Tesla..Pascal): 64-bit PDE DW0=0 (no large PT), DW1=(pt_pfn << 4) | SYS_COH(2)
             *   - MMU v2 (Volta..Blackwell): IS_PTE=0 (bit 0), APERTURE=SYS_COH(2) in [2:1], pt_pfn in [47:8] */
            /* GP107 uses the second half of a 128-bit directory entry
             * for the small-page table. Leave its large-page half empty. */
            if (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107) {
                nv_mmu_pd[2u * d + 1u] = (pt_pfn << 8) | 12ull;
                continue;
            }
            nv_mmu_pd[d] = v2 ? ((pt_pfn << 8) | (2ull << 1))
                              : ((pt_pfn << 36) | (2ull << 32));
        }
    }

    if (fb_pages > 0u && !map_buffer_pages(mmu, guest_fb_page(active_caps.pci_vendor), lfb, fb_pages))
        goto fail_tables;
    if (fb_pages > 0u && active_depth_pages > 0u &&
        (uint64_t)active_depth_base_off + (uint64_t)active_depth_pages * 4096ull <= lfb_size) {
        if (!map_buffer_pages(mmu, GPU_VA_DEPTH_PAGE, lfb + active_depth_base_off, active_depth_pages))
            goto fail_fb;
    }
    if (fb_pages > 0u && active_tex_pages > 0u &&
        (uint64_t)active_tex_base_off + (uint64_t)active_tex_pages * 4096ull <= lfb_size) {
        if (!map_buffer_pages(mmu, GPU_VA_TEX_PAGE, lfb + active_tex_base_off, active_tex_pages))
            goto fail_depth;
    }
    const bool stage = skl_console(prof);
    const unsigned access = stage ? BARE_GPU_DMA_RW : BARE_GPU_DMA_READ;
    if (stage) {
        zero_bytes(skl_dma, sizeof(skl_dma));
        flush_dma_range(skl_dma, sizeof(skl_dma));
    }
    if (!map_page_for_gpu(mmu, GPU_VA_RING2D_PAGE,       stage ? skl_dma[0] : ring_2d, access) ||
        !map_page_for_gpu(mmu, GPU_VA_RING3D_PAGE,       stage ? skl_dma[1] : ring_3d, access) ||
        !map_page_for_gpu(mmu, GPU_VA_FENCE_PAGE,        hw_fence_page,              BARE_GPU_DMA_RW)   ||
        !map_page_for_gpu(mmu, GPU_VA_STATE_PAGE,        stage ? skl_dma[2] : hw_state_page, access) ||
        !map_page_for_gpu(mmu, GPU_VA_SHADER_PAGE,       stage ? skl_dma[3] : hw_shader_page, access) ||
        !map_page_for_gpu(mmu, GPU_VA_CTX_PAGE,          hw_ctx_page,                BARE_GPU_DMA_RW)   ||
        !map_page_for_gpu(mmu, GPU_VA_CTX_PAGE_REG,      hw_ctx_page + 1024u,        BARE_GPU_DMA_RW)   ||
        !map_page_for_gpu(mmu, GPU_VA_GPFIFO_PAGE,       nv_gpfifo_ring,             BARE_GPU_DMA_READ) ||
        !map_page_for_gpu(mmu, GPU_VA_GUC_CTB_DESC_PAGE, intel_guc_ctb_pages,        BARE_GPU_DMA_RW)   ||
        !map_page_for_gpu(mmu, GPU_VA_GUC_CTB_H2G_PAGE,  intel_guc_ctb_pages + 1024u,BARE_GPU_DMA_RW)   ||
        !map_page_for_gpu(mmu, GPU_VA_GUC_CTB_G2H_PAGE,  intel_guc_ctb_pages + 2048u,BARE_GPU_DMA_RW)   ||
        !map_page_for_gpu(mmu, GPU_VA_GUC_ADS_PAGE + 0u, intel_guc_ads_pages + 0u,   BARE_GPU_DMA_RW)   ||
        !map_page_for_gpu(mmu, GPU_VA_GUC_ADS_PAGE + 1u, intel_guc_ads_pages + 1024u,BARE_GPU_DMA_RW)   ||
        !map_page_for_gpu(mmu, GPU_VA_GUC_ADS_PAGE + 2u, intel_guc_ads_pages + 2048u,BARE_GPU_DMA_RW)   ||
        !map_page_for_gpu(mmu, GPU_VA_GUC_ADS_PAGE + 3u, intel_guc_ads_pages + 3072u,BARE_GPU_DMA_RW)   ||
        !map_page_for_gpu(mmu, GPU_VA_PSP_RING_PAGE,     amd_psp_ring_page,          BARE_GPU_DMA_RW)   ||
        !map_page_for_gpu(mmu, GPU_VA_PSP_CMD_PAGE,      amd_psp_cmd_page,           BARE_GPU_DMA_RW)   ||
        !map_page_for_gpu(mmu, GPU_VA_PSP_FENCE_PAGE,    amd_psp_fence_page,         BARE_GPU_DMA_RW)   ||
        !map_page_for_gpu(mmu, GPU_VA_AMD_WB_PAGE,       amd_wb_page,                BARE_GPU_DMA_RW))
        goto fail_ctrl;

    if (mmu == BARE_GPU_MMU_AMD_GART_VM0 || mmu == BARE_GPU_MMU_AMD_GCVM0) {
        flush_dma_range(amd_gart_pt, sizeof(amd_gart_pt));
    } else if (mmu == BARE_GPU_MMU_NV_V1_PD_PT || mmu == BARE_GPU_MMU_NV_V2_PD_PT) {
        flush_dma_range(nv_mmu_pd, sizeof(nv_mmu_pd));
        flush_dma_range(nv_mmu_pt, sizeof(nv_mmu_pt));
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);

    if (mmu == BARE_GPU_MMU_INTEL_GGTT_32 || mmu == BARE_GPU_MMU_INTEL_GGTT_64) {
        flush_hw_tlb(mmu, prof);
        active_fb_pages = fb_pages;
        active_caps.fb_mapped_bytes = fb_pages * 4096u;
        return true;
    }

    if (mmu == BARE_GPU_MMU_AMD_GART_VM0) {
        uint64_t dummy_dma = 0u;
        zero_bytes(amd_dummy_page, sizeof(amd_dummy_page));
        flush_dma_range(amd_dummy_page, sizeof(amd_dummy_page));
        if (!amd_gart_vram_active ||
            !dma_map_hw_table_range(mmu, amd_dummy_page, sizeof(amd_dummy_page), &dummy_dma))
            goto fail_ctrl;
        if (!amd_vm_enable(prof, amd_gart_vram_mc, dummy_dma))
            goto fail_ctrl;
        active_fb_pages = fb_pages;
        active_caps.fb_mapped_bytes = fb_pages * 4096u;
        return true;
    }

    if (mmu == BARE_GPU_MMU_AMD_GCVM0) {
        uint64_t pt_dma = 0u, dummy_dma = 0u;
        zero_bytes(amd_dummy_page, sizeof(amd_dummy_page));
        flush_dma_range(amd_dummy_page, sizeof(amd_dummy_page));
        if (!dma_map_hw_table_range(mmu, amd_gart_pt, sizeof(amd_gart_pt), &pt_dma) ||
            !dma_map_hw_table_range(mmu, amd_dummy_page, sizeof(amd_dummy_page), &dummy_dma))
            goto fail_ctrl;
        if (!amd_vm_enable(prof, pt_dma, dummy_dma))
            goto fail_ctrl;
        active_fb_pages = fb_pages;
        active_caps.fb_mapped_bytes = fb_pages * 4096u;
        return true;
    }

    if (mmu == BARE_GPU_MMU_NV_V1_PD_PT || mmu == BARE_GPU_MMU_NV_V2_PD_PT) {
        const bool gp107 = prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107;
        if (gp107) {
            if (gp107_storage || gr_mapped || mmu != BARE_GPU_MMU_NV_V2_PD_PT) goto fail_ctrl;
            gp107_storage = malloc(GR_BYTES + 3u * 4096u + 4095u);
            if (!gp107_storage) goto fail_ctrl;
            uintptr_t aligned = ((uintptr_t)gp107_storage + 4095u) & ~(uintptr_t)4095u;
            gr_data = (uint32_t (*)[1024])aligned;
            gp107_upper_pd = (uint64_t (*)[512])(aligned + GR_BYTES);
            zero_bytes(gr_data, GR_BYTES);
            flush_dma_range(gr_data, GR_BYTES);
            if (!map_buffer_pages(mmu, GR_PAGE, (const uint8_t *)gr_data, GR_PAGES)) goto fail_ctrl;
            gr_mapped = true;
            /* The complete PT is flushed before BAR2 is bound below. */
            for (unsigned i = 0; i < GR_PAGES; ++i) {
                const unsigned page = GR_PAGE + i;
                if (i >= 944 && i < 1094)
                    nv_mmu_pt[page >> 9][page & 511] |= 1ull << 56;
                else if ((i >= 640 && i < 940) || i >= GR_TILED_TEX)
                    nv_mmu_pt[page >> 9][page & 511] |= 0xfeull << 56;
            }
        }
        uint64_t pd_dma = 0u, inst_dma = 0u, rl_dma = 0u, ud_dma = 0u;
        if (!dma_map_hw_table_range(mmu, nv_mmu_pd, sizeof(nv_mmu_pd), &pd_dma) ||
            !dma_map_hw_table_range(mmu, nv_inst_block, sizeof(nv_inst_block), &inst_dma) ||
            !dma_map_hw_table_range(mmu, nv_runlist_page, sizeof(nv_runlist_page), &rl_dma) ||
            !dma_map_hw_table_range(mmu, nv_userd_page, sizeof(nv_userd_page), &ud_dma))
            goto fail_ctrl;
        if (gp107) {
            for (unsigned i = 0; i < 3; ++i) {
                uint64_t *parent = gp107_upper_pd[i];
                zero_bytes(parent, 4096);
                parent[0] = (pd_dma >> 4) | 12ull;
                if (!dma_map_hw_table_range(mmu, parent, 4096, &pd_dma)) goto fail_ctrl;
                flush_dma_range(parent, 4096);
            }
        }
        active_nv_pd_dma = pd_dma;
        active_nv_inst_dma = inst_dma;
        active_nv_runlist_dma = rl_dma;
        active_nv_userd_dma = ud_dma;
        const bool v2 = (mmu == BARE_GPU_MMU_NV_V2_PD_PT);
        const uint64_t limit = (uint64_t)GPU_VA_TOTAL_PAGES * 4096ull - 1ull;
        /* Populate Channel Instance Block (RAMIN) at documented offset 0x200 */
        nv_inst_block[NV_RAMIN_PDB_LO_DWORD] = ((uint32_t)pd_dma & ~0xFFFu) |
            (gp107 ? 0xc06u : (v2 ? 10u : 2u));
        nv_inst_block[NV_RAMIN_PDB_HI_DWORD] = (uint32_t)(pd_dma >> 32);
        nv_inst_block[NV_RAMIN_ADR_LIMIT_LO_DWORD] = (uint32_t)limit;
        nv_inst_block[NV_RAMIN_ADR_LIMIT_HI_DWORD] = (uint32_t)(limit >> 32);
        /* P114b: Flush PT, PD, and RAMIN before binding NV_PBUS_BAR2_BLOCK & invalidating MMU TLB! */
        flush_dma_range(nv_mmu_pt, sizeof(nv_mmu_pt));
        flush_dma_range(nv_mmu_pd, sizeof(nv_mmu_pd));
        flush_dma_range(nv_inst_block, sizeof(nv_inst_block));

        /* Bind Instance Block via NV_PBUS_BAR2_BLOCK (0x1714) */
        const uint32_t bar2_val = ((uint32_t)(inst_dma >> 12) & 0x0FFFFFFFu) | (2u << 28) | (1u << 30);
        mmio_w32(NV_PBUS_BAR2_BLOCK, bar2_val);
        flush_hw_tlb(mmu, prof);
        if (mmio_r32(NV_PBUS_BAR2_BLOCK) != bar2_val)
            goto fail_ctrl;
        active_fb_pages = fb_pages;
        active_caps.fb_mapped_bytes = fb_pages * 4096u;
        return true;
    }

fail_ctrl:
    if (gr_mapped) {
        clear_pte_range(mmu, GR_PAGE, GR_PAGES);
        gr_mapped = false;
    }
    clear_pte_range(mmu, GPU_VA_RING2D_PAGE, GPU_VA_CTRL_PAGE_COUNT);
    if (active_tex_pages > 0u)
        clear_pte_range(mmu, GPU_VA_TEX_PAGE, active_tex_pages);
fail_depth:
    if (active_depth_pages > 0u)
        clear_pte_range(mmu, GPU_VA_DEPTH_PAGE, active_depth_pages);
fail_fb:
    if (fb_pages > 0u)
        clear_pte_range(mmu, guest_fb_page(active_caps.pci_vendor), fb_pages);
fail_tables:
    amd_gart_vram_active = false;
    dma_unmap_hw_tables();
    return false;
}

/* A Voodoo2 framebuffer has its own page-aligned lifetime. On Skylake
 * the AMD staging range is unused. Reuse it for precisely the device's
 * 4 MiB plus 128 KiB texture scratch, excluding allocator padding. */
enum { V2_PAGES = 1024u + 32u };
static uint8_t *v2_owner;
static bool v2_mapped;

static void unmap_v2(void)
{
    if (!v2_mapped) return;
    if (active_mmio) {
        clear_pte_range(active_caps.mmu_model, GPU_VA_STAGE_COLOR_PAGE, V2_PAGES);
        flush_hw_tlb(active_caps.mmu_model, &active_caps.profile);
    }
    v2_mapped = false;
}

void bare_gpu_v2_buffer(uint8_t *base, size_t bytes)
{
    if (!bytes) {
        if (v2_owner == base) {
            unmap_v2();
            v2_owner = NULL;
        }
        return;
    }
    if (!v2_owner && base && !((uintptr_t)base & 4095u) && bytes == V2_PAGES * 4096u)
        v2_owner = base;
}

static bool map_v2(const uint8_t *lfb)
{
    if (lfb != v2_owner || !skl_console(&active_caps.profile)) return false;
    if (v2_mapped) return true;
    if (!map_buffer_pages(active_caps.mmu_model, GPU_VA_STAGE_COLOR_PAGE, lfb, V2_PAGES))
        return false;
    v2_mapped = true;
    if (!flush_hw_tlb(active_caps.mmu_model, &active_caps.profile)) {
        unmap_v2();
        return false;
    }
    return true;
}

static void release_amd_scratch(void);

static void unmap_hw_page_tables(BareGpuMmuModel mmu, const BareGpuProfile *prof)
{
    release_amd_scratch();
    unmap_v2();
    skl_put_wake();
    if (gr_mapped) {
        clear_pte_range(BARE_GPU_MMU_NV_V2_PD_PT, GR_PAGE, GR_PAGES);
        gr_mapped = false;
    }
    if (!active_mmio || mmu == BARE_GPU_MMU_NONE) {
        amd_gart_vram_active = false;
        dma_unmap_hw_tables();
        return;
    }
    if (active_fb_pages > 0u)
        clear_pte_range(mmu, guest_fb_page(active_caps.pci_vendor), active_fb_pages);
    if (active_depth_pages > 0u)
        clear_pte_range(mmu, GPU_VA_DEPTH_PAGE, active_depth_pages);
    if (active_tex_pages > 0u)
        clear_pte_range(mmu, GPU_VA_TEX_PAGE, active_tex_pages);
    clear_pte_range(mmu, GPU_VA_RING2D_PAGE, GPU_VA_CTRL_PAGE_COUNT);
    if (mmu == BARE_GPU_MMU_AMD_GART_VM0 || mmu == BARE_GPU_MMU_AMD_GCVM0) {
        if (mmu == BARE_GPU_MMU_AMD_GCVM0)
            flush_dma_range(amd_gart_pt, sizeof(amd_gart_pt));
        if (amd_vm_active) {
            (void)amd_vm_flush_tlb(prof);
            amd_vm_disable(prof);
        }
        amd_gart_vram_active = false;
    } else if (mmu == BARE_GPU_MMU_NV_V1_PD_PT || mmu == BARE_GPU_MMU_NV_V2_PD_PT) {
        zero_bytes(nv_mmu_pd, sizeof(nv_mmu_pd));
        zero_bytes(nv_inst_block, sizeof(nv_inst_block));
        flush_dma_range(nv_mmu_pt, sizeof(nv_mmu_pt));
        flush_dma_range(nv_mmu_pd, sizeof(nv_mmu_pd));
        flush_dma_range(nv_inst_block, sizeof(nv_inst_block));
        (void)flush_hw_tlb(mmu, prof);
    } else {
        (void)flush_hw_tlb(mmu, prof);
    }
    dma_unmap_hw_tables();
    active_fb_pages = 0u;
    active_caps.fb_mapped_bytes = 0u;
    /* P114c: Reset depth/texture PTE cache counters so S3 resume never hits a stale cache entry at offset 0. */
    active_depth_pages = 0u;
    active_depth_base_off = 0u;
    active_caps.depth_mapped_bytes = 0u;
    active_tex_pages = 0u;
    active_tex_base_off = 0u;
    active_caps.tex_mapped_bytes = 0u;
}

/* ------------------------------------------------------------------------- */
/* R570.144 NVIDIA GSP-RM Bi-Directional Coherent Queue Transport & Wire ABI */
/* Matches NVIDIA open-gpu-kernel-modules tag 570.144:                       */
/*   - src/nvidia/inc/kernel/vgpu/rpc_global_enums.h (ALLOC=103, FREE=10)    */
/*   - src/nvidia/generated/g_rpc-structures.h (rpc_gsp_rm_alloc_v03_00)     */
/*   - msgq_priv.h / gsp_fw_wpr_meta.h / NV_PGSP_QUEUE_HEAD(0) = 0x110C00    */
/* ------------------------------------------------------------------------- */

static uint32_t nv_gsp_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void nv_gsp_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void nv_gsp_put64(uint8_t *p, uint64_t v)
{
    nv_gsp_put32(p, (uint32_t)v);
    nv_gsp_put32(p + 4u, (uint32_t)(v >> 32));
}

static uint32_t nv_gsp_xor_csum(const uint8_t *p, size_t len)
{
    uint32_t c = 0u;
    for (size_t i = 0u; i < len; ++i)
        c ^= (uint32_t)p[i] << ((i & 3u) * 8u);
    return c;
}

static void nv_gsp_halt_hardware(void)
{
    if (active_mmio && nv_gsp_dma_armed) {
        /* Assert NV_PGSP_FALCON_ENGINE_RESET (bit 0) and read back so GSP RISC-V/DMA accesses
         * are strictly halted BEFORE freeing any host-coherent shared/log/Radix3 DMA buffer! */
        const uint32_t cur = mmio_r32(NV_PGSP_FALCON_ENGINE_RESET);
        if (cur != 0xFFFFFFFFu) {
            mmio_w32(NV_PGSP_FALCON_ENGINE_RESET, cur | 1u);
            (void)mmio_r32(NV_PGSP_FALCON_ENGINE_RESET);
        }
        nv_gsp_dma_armed = false;
    }
}

static bool nv_gsp_map_dma(const void *ptr, size_t bytes, uint64_t *out_dma)
{
    if (!ptr || !bytes || !out_dma)
        return false;
    if (dma_ops && dma_ops->map_dma && dma_ops->unmap_dma) {
        if (nv_gsp_dma_handle_count >= 512u)
            return false;
        uint64_t iova = 0ull, handle = 0ull;
        if (!dma_ops->map_dma(dma_ops->ctx, active_pci.address, ptr, bytes, BARE_GPU_DMA_RW, &iova, &handle))
            return false;
        if (dma_ops->max_dma_addr != 0ull &&
            (iova > dma_ops->max_dma_addr || (bytes - 1u) > dma_ops->max_dma_addr - iova)) {
            dma_ops->unmap_dma(dma_ops->ctx, handle);
            return false;
        }
        nv_gsp_dma_handles[nv_gsp_dma_handle_count++] = handle;
        active_caps.dma_active_mappings++;
        *out_dma = iova;
        return true;
    }
    return translate_page_dma(ptr, out_dma);
}

static void nv_gsp_unmap_all_dma(void)
{
    if (dma_ops && dma_ops->unmap_dma) {
        while (nv_gsp_dma_handle_count > 0u) {
            nv_gsp_dma_handle_count--;
            dma_ops->unmap_dma(dma_ops->ctx, nv_gsp_dma_handles[nv_gsp_dma_handle_count]);
            if (active_caps.dma_active_mappings > 0u)
                active_caps.dma_active_mappings--;
        }
    } else {
        nv_gsp_dma_handle_count = 0u;
    }
}

static void nv_gsp_shared_release(void)
{
    nv_gsp_halt_hardware();
    nv_gsp_unmap_all_dma();
    if (nv_gsp_shared_raw) {
        free(nv_gsp_shared_raw);
        nv_gsp_shared_raw = NULL;
    }
    if (nv_gsp_radix_raw) {
        free(nv_gsp_radix_raw);
        nv_gsp_radix_raw = NULL;
    }
    if (nv_gsp_elf_raw) {
        free(nv_gsp_elf_raw);
        nv_gsp_elf_raw = NULL;
    }
    if (nv_gsp_boot_raw) {
        free(nv_gsp_boot_raw);
        nv_gsp_boot_raw = NULL;
    }
    nv_gsp_shared = NULL;
    nv_gsp_alloc_mask = 0u;
    nv_gsp_queue_dirty = false;
    nv_gsp_pending_free_valid = false;
    nv_gsp_next_rpc_seq = 0u;
    nv_gsp_next_q_seq = 0u;
}

/* Build real 3-level Radix3 page table for the GSP ELF image (matches work/turing-nvidia-copy-probe/turing-gsp-radix.c). */
static bool nv_gsp_radix_setup(const uint8_t *gsp_img, size_t gsp_bytes, uint64_t *out_radix_dma)
{
    if (!gsp_img || gsp_bytes == 0u)
        return false;
    const uint32_t pages = (uint32_t)((gsp_bytes + NV_GSP_PAGE_BYTES - 1u) / NV_GSP_PAGE_BYTES);
    const uint32_t slots = NV_GSP_PAGE_BYTES / 8u; /* 512 entries per 4 KiB page */
    if (pages == 0u || pages > slots * slots)
        return false;
    const uint32_t leaves = (pages + slots - 1u) / slots;
    const size_t table_pages = 2u + (size_t)leaves;
    const size_t table_bytes = table_pages * NV_GSP_PAGE_BYTES;
    void *raw = malloc(table_bytes + NV_GSP_PAGE_BYTES);
    if (!raw)
        return false;
    uint64_t *tbl = (uint64_t *)(((uintptr_t)raw + (NV_GSP_PAGE_BYTES - 1u)) & ~(uintptr_t)(NV_GSP_PAGE_BYTES - 1u));
    zero_bytes(tbl, table_bytes);

    uint64_t tbl_dma = 0ull;
    if (!nv_gsp_map_dma(tbl, table_bytes, &tbl_dma) || (tbl_dma & 0xFFFull) != 0ull) {
        free(raw);
        return false;
    }
    const uint64_t lvl0_dma = tbl_dma;
    const uint64_t lvl1_dma = tbl_dma + NV_GSP_PAGE_BYTES;
    tbl[0] = lvl1_dma;
    for (uint32_t i = 0u; i < leaves; ++i)
        tbl[slots + i] = tbl_dma + (uint64_t)(2u + i) * NV_GSP_PAGE_BYTES;
    /* Map the GSP ELF image in <=1 MiB (256-page) IOMMU-compliant DMA chunks. */
    for (uint32_t p = 0u; p < pages; ) {
        const uint32_t chunk_pages = (pages - p > 256u) ? 256u : (pages - p);
        const size_t off = (size_t)p * NV_GSP_PAGE_BYTES;
        size_t chunk_bytes = (size_t)chunk_pages * NV_GSP_PAGE_BYTES;
        if (off + chunk_bytes > gsp_bytes)
            chunk_bytes = gsp_bytes - off;
        uint64_t chunk_dma = 0ull;
        if (!nv_gsp_map_dma(gsp_img + off, chunk_bytes, &chunk_dma)) {
            free(raw);
            return false;
        }
        const uint64_t base_dma = chunk_dma & ~0xFFFull;
        for (uint32_t k = 0u; k < chunk_pages; ++k)
            tbl[2u * slots + p + k] = base_dma + (uint64_t)k * NV_GSP_PAGE_BYTES;
        p += chunk_pages;
    }
    flush_dma_range(tbl, table_bytes);
    nv_gsp_radix_raw = raw;
    *out_radix_dma = lvl0_dma;
    return true;
}

static uint64_t nv_u64_down(uint64_t v, uint64_t align)
{
    return v & ~(align - 1ull);
}

static bool nv_reserve_below(uint64_t upper, uint64_t size, uint64_t align, uint64_t *out)
{
    if (upper < size)
        return false;
    *out = nv_u64_down(upper - size, align);
    return true;
}

/* Populate exact 256-byte R570.144 GspFwWprMeta (turing-gsp-wpr.c & open-gpu-kernel-modules 570.144 gsp_fw_wpr_meta.h). */
static bool nv_gsp_build_wpr_meta(uint32_t wpr_rev, uint64_t radix_dma, size_t gsp_bytes,
                                  uint64_t bt_dma, size_t bt_bytes, uint64_t sig_dma, size_t sig_bytes,
                                  uint64_t bl_code_off, uint64_t bl_data_off, uint64_t bl_manifest_off)
{
    const uint32_t range = mmio_r32(NV_PFB_LOCAL_MEMORY_RANGE);
    const uint32_t vga_ws = mmio_r32(NV_PDISP_VGA_WORKSPACE_BASE);
    if (range == 0u || range == 0xFFFFFFFFu || vga_ws == 0xFFFFFFFFu)
        return false;
    const uint32_t mag = (range >> 4) & 63u;
    const uint32_t sh  = (range & 15u) + 20u;
    if (mag == 0u || sh >= 40u)
        return false;
    uint64_t fb_bytes = (uint64_t)mag << sh;
    if (range & (1u << 30))
        fb_bytes = (fb_bytes / 16ull) * 15ull; /* ECC 15/16 usable capacity */
    const uint64_t mib = 1ull << 20;
    const uint64_t gib = 1ull << 30;
    if (fb_bytes < 256ull * mib || fb_bytes > (1ull << 40))
        return false;

    const uint64_t top_rsvd = fb_bytes - mib;
    const uint64_t workspace = (vga_ws & 8u) ? ((uint64_t)(vga_ws >> 8) << 16) : top_rsvd;
    if (workspace < top_rsvd || workspace >= fb_bytes || (workspace & 0xFFFull) != 0ull)
        return false;

    const uint64_t wpr_end = nv_u64_down(workspace, 0x20000ull);
    const uint64_t gib_cnt = (fb_bytes + gib - 1ull) / gib;
    const uint64_t base_heap = (wpr_rev == 1u) ? (104ull * mib) : (128ull * mib);
    const uint64_t heap = base_heap + ((96ull * 1024ull * gib_cnt + mib - 1ull) / mib) * mib;
    const uint64_t boot_sz = (bt_bytes + 4095ull) & ~4095ull;
    const uint64_t elf_sz  = (gsp_bytes + 4095ull) & ~4095ull;
    uint64_t frts = 0ull, boot = 0ull, elf = 0ull, wpr_heap = 0ull, wpr = 0ull, unprotected = 0ull;
    if (!nv_reserve_below(wpr_end, mib, 1ull, &frts) ||
        !nv_reserve_below(frts, boot_sz, 4096ull, &boot) ||
        !nv_reserve_below(boot, elf_sz, 0x10000ull, &elf) ||
        !nv_reserve_below(elf, heap, mib, &wpr_heap) ||
        !nv_reserve_below(wpr_heap, 256ull, mib, &wpr) ||
        !nv_reserve_below(wpr, mib, 1ull, &unprotected) ||
        unprotected < mib)
        return false;

    zero_bytes(nv_gsp_wpr_meta, sizeof(nv_gsp_wpr_meta));
    nv_gsp_wpr_meta[0]  = 0xDC3AAE21371A60B3ull; /* magic */
    nv_gsp_wpr_meta[1]  = (uint64_t)wpr_rev;     /* revision: 1 (LibOS2 Turing) or 2 (LibOS3 Ampere..Blackwell) */
    nv_gsp_wpr_meta[2]  = radix_dma;             /* sysmemAddrOfRadix3Elf */
    nv_gsp_wpr_meta[3]  = (uint64_t)gsp_bytes;   /* sizeOfRadix3Elf */
    nv_gsp_wpr_meta[4]  = bt_dma;                /* sysmemAddrOfBootloader */
    nv_gsp_wpr_meta[5]  = (uint64_t)bt_bytes;    /* sizeOfBootloader */
    nv_gsp_wpr_meta[6]  = bl_code_off;           /* bootloaderCodeOffset */
    nv_gsp_wpr_meta[7]  = bl_data_off;           /* bootloaderDataOffset */
    nv_gsp_wpr_meta[8]  = bl_manifest_off;       /* bootloaderManifestOffset */
    nv_gsp_wpr_meta[9]  = sig_dma;               /* sysmemAddrOfSignature */
    nv_gsp_wpr_meta[10] = (uint64_t)sig_bytes;   /* sizeOfSignature */
    nv_gsp_wpr_meta[11] = unprotected;           /* gspFwRsvdStart */
    nv_gsp_wpr_meta[12] = unprotected;           /* nonWprHeapOffset */
    nv_gsp_wpr_meta[13] = mib;                   /* nonWprHeapSize */
    nv_gsp_wpr_meta[14] = wpr;                   /* gspFwWprStart */
    nv_gsp_wpr_meta[15] = wpr_heap;              /* gspFwHeapOffset */
    nv_gsp_wpr_meta[16] = nv_u64_down(elf - wpr_heap, mib); /* gspFwHeapSize */
    nv_gsp_wpr_meta[17] = elf;                   /* gspFwOffset */
    nv_gsp_wpr_meta[18] = boot;                  /* bootBinOffset */
    nv_gsp_wpr_meta[19] = frts;                  /* frtsOffset */
    nv_gsp_wpr_meta[20] = mib;                   /* frtsSize */
    nv_gsp_wpr_meta[21] = wpr_end;               /* gspFwWprEnd */
    nv_gsp_wpr_meta[22] = fb_bytes;              /* fbSize */
    nv_gsp_wpr_meta[23] = workspace;             /* vgaWorkspaceOffset */
    nv_gsp_wpr_meta[24] = fb_bytes - workspace;  /* vgaWorkspaceSize */
    flush_dma_range(nv_gsp_wpr_meta, sizeof(nv_gsp_wpr_meta));
    return true;
}

/* Stage a possibly-unaligned firmware payload slice into a 4 KiB-aligned DMA buffer. */
static const uint8_t *nv_gsp_stage_aligned(const uint8_t *src, size_t bytes, void **raw_slot)
{
    if (!src || bytes == 0u || !raw_slot)
        return NULL;
    if (((uintptr_t)src & (NV_GSP_PAGE_BYTES - 1u)) == 0u)
        return src;
    const size_t aligned_bytes = (bytes + (NV_GSP_PAGE_BYTES - 1u)) & ~(size_t)(NV_GSP_PAGE_BYTES - 1u);
    void *raw = malloc(aligned_bytes + NV_GSP_PAGE_BYTES);
    if (!raw)
        return NULL;
    uint8_t *dst = (uint8_t *)(((uintptr_t)raw + (NV_GSP_PAGE_BYTES - 1u)) & ~(uintptr_t)(NV_GSP_PAGE_BYTES - 1u));
    for (size_t i = 0u; i < bytes; ++i)
        dst[i] = src[i];
    for (size_t i = bytes; i < aligned_bytes; ++i)
        dst[i] = 0u;
    flush_dma_range(dst, (uint32_t)aligned_bytes);
    *raw_slot = raw;
    return dst;
}

/* Stream signed booter nonsecure IMEM, secure IMEM, and DMEM (with in-line production signature patch)
 * into SEC2 Falcon PIO ports per work/turing-nvidia-copy-probe/sec2-pio-load/secure-booter.c & Nouveau hs.c. */
static void nv_gsp_upload_sec2_hs(const uint8_t *bl_img, const BareGpuNvHsInfo *hs)
{
    const uint8_t *payload = bl_img + hs->payload_offset;
    const uint8_t *sig     = bl_img + hs->sig_prod_offset;
    /* 1. Non-secure IMEM code blocks */
    mmio_w32(NV_PSEC_FALCON_IMEMC, (1u << 24) | hs->nonsec_off);
    for (uint32_t blk = 0u; blk < hs->nonsec_bytes; blk += 256u) {
        mmio_w32(NV_PSEC_FALCON_IMEMT, (hs->nonsec_off + blk) >> 8);
        for (uint32_t w = 0u; w < 256u; w += 4u)
            mmio_w32(NV_PSEC_FALCON_IMEMD, nv_gsp_get32(payload + hs->nonsec_off + blk + w));
    }
    /* 2. Heavy-secure IMEM code blocks (SECURE_TAG bit 28) */
    mmio_w32(NV_PSEC_FALCON_IMEMC, (1u << 24) | (1u << 28) | hs->sec_off);
    for (uint32_t blk = 0u; blk < hs->sec_bytes; blk += 256u) {
        mmio_w32(NV_PSEC_FALCON_IMEMT, (hs->sec_off + blk) >> 8);
        for (uint32_t w = 0u; w < 256u; w += 4u)
            mmio_w32(NV_PSEC_FALCON_IMEMD, nv_gsp_get32(payload + hs->sec_off + blk + w));
    }
    /* 3. DMEM image with in-line production signature patched at hs->patch_dmem_off */
    mmio_w32(NV_PSEC_FALCON_DMEMC, (1u << 24));
    for (uint32_t off = 0u; off < hs->dmem_bytes; off += 4u) {
        const uint8_t *src = (off >= hs->patch_dmem_off && (off - hs->patch_dmem_off) < hs->sig_prod_bytes)
                           ? (sig + (off - hs->patch_dmem_off))
                           : (payload + hs->dmem_off + off);
        mmio_w32(NV_PSEC_FALCON_DMEMD, nv_gsp_get32(src));
    }
}

static bool nv_gsp_shared_setup(uint64_t *out_rmargs_dma, uint64_t *out_libos_dma)
{
    nv_gsp_shared_release();
    const size_t total_alloc = (size_t)NV_GSP_SHARED_BYTES + 3u * (size_t)NV_GSP_LOG_BYTES;
    void *raw = malloc(total_alloc + NV_GSP_PAGE_BYTES);
    if (!raw)
        return false;
    uint8_t *shared = (uint8_t *)(((uintptr_t)raw + (NV_GSP_PAGE_BYTES - 1u)) & ~(uintptr_t)(NV_GSP_PAGE_BYTES - 1u));
    zero_bytes(shared, total_alloc);
    zero_bytes(nv_gsp_rmargs, sizeof(nv_gsp_rmargs));
    zero_bytes(nv_gsp_libos, sizeof(nv_gsp_libos));

    uint64_t shared_dma = 0ull, rmargs_dma = 0ull, libos_dma = 0ull;
    if (!nv_gsp_map_dma(nv_gsp_rmargs, sizeof(nv_gsp_rmargs), &rmargs_dma) ||
        !nv_gsp_map_dma(nv_gsp_libos, sizeof(nv_gsp_libos), &libos_dma) ||
        !nv_gsp_map_dma(shared, total_alloc, &shared_dma) ||
        (shared_dma & 0xFFFull) != 0ull) {
        free(raw);
        return false;
    }
    const uint64_t pte0_dma = shared_dma;
    for (uint32_t i = 0u; i < NV_GSP_PTE_COUNT; ++i)
        nv_gsp_put64(shared + (size_t)i * 8u, shared_dma + (uint64_t)i * NV_GSP_PAGE_BYTES);

    /* Initialize CPU-owned CMDQ header (+0x1000); GSP owns MSGQ header (+0x41000). */
    uint8_t *cmd = shared + NV_GSP_CMDQ_OFFSET;
    nv_gsp_put32(cmd + 0u,  0u);                  /* version = 0 */
    nv_gsp_put32(cmd + 4u,  NV_GSP_QUEUE_BYTES);  /* size = 0x40000 */
    nv_gsp_put32(cmd + 8u,  NV_GSP_PAGE_BYTES);   /* msgSize = 4096 */
    nv_gsp_put32(cmd + 12u, NV_GSP_QUEUE_SLOTS);  /* msgCount = 63 */
    nv_gsp_put32(cmd + 16u, 0u);                  /* writePtr = 0 */
    nv_gsp_put32(cmd + 20u, 1u);                  /* flags = MSGQ_FLAGS_SWAP_RX */
    nv_gsp_put32(cmd + 24u, 32u);                 /* rxHdrOff = 32 */
    nv_gsp_put32(cmd + 28u, NV_GSP_PAGE_BYTES);   /* entryOff = 4096 */
    nv_gsp_put32(cmd + 32u, 0u);                  /* rx.readPtr = 0 (CPU consumer for MSGQ) */

    /* R570.144 MESSAGE_QUEUE_INIT_ARGUMENTS (64-bit ABI on both IA-32 & x64). */
    nv_gsp_put64(nv_gsp_rmargs + 0u,  pte0_dma);
    nv_gsp_put32(nv_gsp_rmargs + 8u,  NV_GSP_PTE_COUNT);
    nv_gsp_put64(nv_gsp_rmargs + 16u, NV_GSP_CMDQ_OFFSET);
    nv_gsp_put64(nv_gsp_rmargs + 24u, NV_GSP_MSGQ_OFFSET);
    nv_gsp_rmargs[48] = 1u; /* bDmemStack */

    /* R570.144 LibosMemoryRegionInitArgument table: LOGINIT, LOGINTR, LOGRM, RMARGS (turing-gsp-shared.c:85-103). */
    static const char region_ids[4][8] = { "LOGINIT", "LOGINTR", "LOGRM", "RMARGS" };
    for (unsigned r = 0u; r < 4u; ++r) {
        uint64_t id_val = 0ull;
        for (unsigned j = 0u; j < 8u && region_ids[r][j]; ++j)
            id_val = (id_val << 8) | (uint8_t)region_ids[r][j];
        uint64_t rdma = 0ull;
        uint64_t rsize = (r < 3u) ? (uint64_t)NV_GSP_LOG_BYTES : (uint64_t)sizeof(nv_gsp_rmargs);
        if (r < 3u) {
            const uint64_t log_base_dma = shared_dma + (uint64_t)NV_GSP_SHARED_BYTES + (uint64_t)r * NV_GSP_LOG_BYTES;
            uint8_t *log_buf = shared + NV_GSP_SHARED_BYTES + (size_t)r * NV_GSP_LOG_BYTES;
            rdma = log_base_dma;
            for (uint32_t p = 0u; p < NV_GSP_LOG_BYTES / NV_GSP_PAGE_BYTES; ++p)
                nv_gsp_put64(log_buf + (size_t)(1u + p) * 8u, log_base_dma + (uint64_t)p * NV_GSP_PAGE_BYTES);
        } else {
            rdma = rmargs_dma;
        }
        uint8_t *entry = nv_gsp_libos + (size_t)r * 32u;
        nv_gsp_put64(entry + 0u,  id_val);
        nv_gsp_put64(entry + 8u,  rdma);
        nv_gsp_put64(entry + 16u, rsize);
        entry[24] = 1u; /* contiguous */
        entry[25] = 1u; /* sysmem */
    }

    flush_dma_range(shared, total_alloc);
    flush_dma_range(nv_gsp_rmargs, sizeof(nv_gsp_rmargs));
    flush_dma_range(nv_gsp_libos, sizeof(nv_gsp_libos));

    nv_gsp_shared_raw = raw;
    nv_gsp_shared = shared;
    nv_gsp_queue_dirty = false;
    nv_gsp_next_rpc_seq = 1u;
    nv_gsp_next_q_seq = 0u;
    *out_rmargs_dma = rmargs_dma;
    *out_libos_dma = libos_dma;
    return true;
}

/* Pre-queue one cold-boot init command (SET_SYSTEM_INFO=72 / SET_REGISTRY=73) before starting GSP RISC-V. */
static bool nv_read_pci_bar64(BarePci dev, unsigned offset, uint64_t *out_base, unsigned *out_next)
{
    if (!out_base || !out_next || offset < 0x10u || offset > 0x24u || (offset & 3u) != 0u)
        return false;
    const uint32_t low = bare_pci_read(dev, offset);
    if (low == 0xFFFFFFFFu || (low & 1u) != 0u)
        return false; /* Missing or I/O BAR */
    const unsigned type = low & 7u;
    if (type != 0u && type != 4u)
        return false;
    if (type == 4u && offset > 0x20u)
        return false;
    uint64_t base = (uint64_t)(low & ~15u);
    if (type == 4u) {
        const uint32_t high = bare_pci_read(dev, offset + 4u);
        if (high == 0xFFFFFFFFu)
            return false;
        base |= ((uint64_t)high << 32);
        *out_next = offset + 8u;
    } else {
        *out_next = offset + 4u;
    }
    if (base < 0x100000ull || (base & 0xFFFull) != 0ull)
        return false;
    *out_base = base;
    return true;
}

static uint8_t nv_gsp_sysinfo_buf[928];

static bool nv_gsp_build_system_info(BarePci dev, uint16_t pci_vendor, uint16_t pci_device, uint8_t out[928])
{
    /* Exact 928-byte R570.144 GspSystemInfo (Linux nvkm/subdev/gsp/rm/r570/nvrm/gsp.h & turing-gsp-config.c):
     *   +0   gpuPhysAddr (BAR0 registers)
     *   +8   gpuPhysFbAddr (BAR1 framebuffer, 64-bit)
     *   +16  gpuPhysInstAddr (BAR2/BAR3 instance memory, 64-bit)
     *   +32  nvDomainBusDeviceFunc
     *   +72  maxUserVa
     *   +80  pciConfigMirrorBase (0x88000 = NV_PBUS_PCI_NV_0)
     *   +84  pciConfigMirrorSize (0x1000)
     *   +88  PCIDeviceID ((device << 16) | vendor)
     *   +92  PCISubDeviceID
     *   +96  PCIRevisionID
     *   +896 bIsPrimary */
    if (!out || pci_vendor != BARE_PCI_VENDOR_NVIDIA || pci_device == 0u || pci_device == 0xFFFFu)
        return false;
    const uint32_t expected_id = ((uint32_t)pci_device << 16) | (uint32_t)pci_vendor;
    if (bare_pci_read(dev, 0x00u) != expected_id)
        return false;
    const uint32_t class_rev = bare_pci_read(dev, 0x08u);
    const uint32_t subsys    = bare_pci_read(dev, 0x2Cu);
    if (class_rev == 0xFFFFFFFFu || subsys == 0xFFFFFFFFu)
        return false;

    uint64_t bar0 = 0ull, bar1 = 0ull, bar2 = 0ull;
    unsigned off1 = 0u, off2 = 0u, off3 = 0u;
    if (!nv_read_pci_bar64(dev, 0x10u, &bar0, &off1) ||
        !nv_read_pci_bar64(dev, off1, &bar1, &off2) ||
        !nv_read_pci_bar64(dev, off2, &bar2, &off3))
        return false;
    /* BAR0 must be 16 MiB-aligned and pairwise non-overlapping with BAR1 & BAR2/3. */
    if ((bar0 & 0xFFFFFFull) != 0ull || bar0 > UINT64_MAX - 0x1000000ull ||
        bar1 > UINT64_MAX - 0x1000000ull || bar2 > UINT64_MAX - 0x1000000ull)
        return false;
    if ((bar0 < bar1 + 0x1000000ull && bar1 < bar0 + 0x1000000ull) ||
        (bar0 < bar2 + 0x1000000ull && bar2 < bar0 + 0x1000000ull) ||
        (bar1 < bar2 + 0x1000000ull && bar2 < bar1 + 0x1000000ull))
        return false;

    const uint32_t bus  = (dev.address >> 16) & 0xFFu;
    const uint32_t slot = (dev.address >> 11) & 0x1Fu;
    const uint32_t func = (dev.address >> 8) & 0x7u;
    const uint64_t bdf  = ((uint64_t)bus << 8) | ((uint64_t)slot << 3) | (uint64_t)func;

    zero_bytes(out, 928u);
    nv_gsp_put64(out + 0u,   bar0);
    nv_gsp_put64(out + 8u,   bar1);
    nv_gsp_put64(out + 16u,  bar2);
    nv_gsp_put64(out + 32u,  bdf);
    nv_gsp_put64(out + 72u,  0x0000800000000000ull); /* maxUserVa */
    nv_gsp_put32(out + 80u,  0x88000u);              /* NV_PBUS_PCI_NV_0 mirror */
    nv_gsp_put32(out + 84u,  0x1000u);               /* 4 KiB config mirror */
    nv_gsp_put32(out + 88u,  expected_id);
    nv_gsp_put32(out + 92u,  subsys);
    nv_gsp_put32(out + 96u,  class_rev & 0xFFu);
    out[896u] = ((class_rev >> 16) == 0x0300u) ? 1u : 0u;
    return true;
}

static size_t nv_gsp_build_registry(uint8_t out[82])
{
    /* Exact 82-byte R570.144 PACKED_REGISTRY_TABLE (turing-gsp-config.c:68-96):
     *   header (8B: size=82, numEntries=2) + 2 x 16B DWORD entries + NUL-terminated names. */
    static const char k0[] = "RMSecBusResetEnable";
    static const char k1[] = "RMForcePcieConfigSave";
    const char *names[2] = { k0, k1 };
    const uint32_t lens[2] = { (uint32_t)sizeof(k0), (uint32_t)sizeof(k1) };
    const uint32_t vals[2] = { 0u, 1u };
    uint32_t name_off = 8u + 2u * 16u; /* 40 */
    zero_bytes(out, 82u);
    nv_gsp_put32(out + 0u, 82u);
    nv_gsp_put32(out + 4u, 2u);
    for (unsigned i = 0u; i < 2u; ++i) {
        uint8_t *e = out + 8u + (size_t)i * 16u;
        nv_gsp_put32(e + 0u,  name_off);
        nv_gsp_put32(e + 4u,  1u); /* PACKED_REGISTRY_TYPE_DWORD */
        nv_gsp_put32(e + 8u,  vals[i]);
        nv_gsp_put32(e + 12u, 4u);
        for (uint32_t b = 0u; b < lens[i]; ++b)
            out[name_off++] = (uint8_t)names[i][b];
    }
    return 82u;
}

static bool nv_gsp_prequeue_cmd(uint32_t function, const uint8_t *payload, uint32_t payload_bytes)
{
    if (!nv_gsp_shared || payload_bytes > NV_GSP_PAGE_BYTES - 80u)
        return false;
    const uint32_t q_seq = nv_gsp_next_q_seq++;
    const uint32_t rpc_len = 32u + payload_bytes;
    zero_bytes(nv_gsp_rpc_buf, NV_GSP_PAGE_BYTES);
    nv_gsp_put32(nv_gsp_rpc_buf + 36u, q_seq);
    nv_gsp_put32(nv_gsp_rpc_buf + 40u, 1u);
    nv_gsp_put32(nv_gsp_rpc_buf + 48u, 0x03000000u);
    nv_gsp_put32(nv_gsp_rpc_buf + 52u, 0x43505256u);
    nv_gsp_put32(nv_gsp_rpc_buf + 56u, rpc_len);
    nv_gsp_put32(nv_gsp_rpc_buf + 60u, function);
    nv_gsp_put32(nv_gsp_rpc_buf + 64u, 0xFFFFFFFFu);
    nv_gsp_put32(nv_gsp_rpc_buf + 68u, 0xFFFFFFFFu);
    nv_gsp_put32(nv_gsp_rpc_buf + 72u, 0u); /* cold-boot rpc_sequence = 0 per turing-gsp-start.c */
    for (uint32_t i = 0u; i < payload_bytes; ++i)
        nv_gsp_rpc_buf[80u + i] = payload[i];
    nv_gsp_put32(nv_gsp_rpc_buf + 32u, nv_gsp_xor_csum(nv_gsp_rpc_buf, NV_GSP_PAGE_BYTES));

    uint32_t *cmd_tx_w = (uint32_t *)(nv_gsp_shared + NV_GSP_CMDQ_OFFSET + 16u);
    const uint32_t w = __atomic_load_n(cmd_tx_w, __ATOMIC_RELAXED);
    if (w >= NV_GSP_QUEUE_SLOTS)
        return false;
    uint8_t *slot = nv_gsp_shared + NV_GSP_CMDQ_OFFSET + (1u + w) * NV_GSP_PAGE_BYTES;
    for (size_t i = 0u; i < NV_GSP_PAGE_BYTES; ++i)
        slot[i] = nv_gsp_rpc_buf[i];
    flush_dma_range(slot, NV_GSP_PAGE_BYTES);
    __atomic_store_n(cmd_tx_w, (w + 1u) % NV_GSP_QUEUE_SLOTS, __ATOMIC_RELEASE);
    flush_dma_range(nv_gsp_shared + NV_GSP_CMDQ_OFFSET, 64u);
    return true;
}

typedef struct {
    uint32_t function;
    uint32_t result;
    uint32_t private_result;
    uint32_t rpc_sequence;
    uint32_t queue_sequence;
    uint32_t payload_bytes;
} NvGspReplyHdr;

/* Receive one 4 KiB GspMsgElement from MSGQ (+0x41000).
 * Returns: 1 = valid message copied into snap, 0 = queue empty (would block), -1 = malformed/corrupt. */
static int nv_gsp_msgq_recv_one(uint8_t snap[4096], NvGspReplyHdr *out)
{
    if (!nv_gsp_shared || nv_gsp_queue_dirty)
        return -1;
    uint32_t *cmd_rx_r = (uint32_t *)(nv_gsp_shared + NV_GSP_CMDQ_OFFSET + 32u);
    uint32_t *msg_tx_w = (uint32_t *)(nv_gsp_shared + NV_GSP_MSGQ_OFFSET + 16u);
    flush_dma_range(nv_gsp_shared + NV_GSP_MSGQ_OFFSET, 64u);
    const uint32_t r = __atomic_load_n(cmd_rx_r, __ATOMIC_RELAXED);
    const uint32_t w = __atomic_load_n(msg_tx_w, __ATOMIC_ACQUIRE);
    if (r >= NV_GSP_QUEUE_SLOTS || w >= NV_GSP_QUEUE_SLOTS) {
        nv_gsp_queue_dirty = true;
        return -1;
    }
    if (r == w)
        return 0;

    const uint8_t *slot = nv_gsp_shared + NV_GSP_MSGQ_OFFSET + (1u + r) * NV_GSP_PAGE_BYTES;
    flush_dma_range(slot, NV_GSP_PAGE_BYTES);
    for (size_t i = 0u; i < NV_GSP_PAGE_BYTES; ++i)
        snap[i] = slot[i];

    const uint32_t q_seq   = nv_gsp_get32(snap + 36u);
    const uint32_t pages   = nv_gsp_get32(snap + 40u);
    const uint32_t ver     = nv_gsp_get32(snap + 48u);
    const uint32_t sig     = nv_gsp_get32(snap + 52u);
    const uint32_t rpc_len = nv_gsp_get32(snap + 56u);
    const uint32_t fn      = nv_gsp_get32(snap + 60u);
    const uint32_t res     = nv_gsp_get32(snap + 64u);
    const uint32_t priv    = nv_gsp_get32(snap + 68u);
    const uint32_t rpc_seq = nv_gsp_get32(snap + 72u);

    if (ver != 0x03000000u || sig != 0x43505256u || pages != 1u ||
        rpc_len < 32u || rpc_len > NV_GSP_PAGE_BYTES - 48u || fn == 0u ||
        nv_gsp_xor_csum(snap, (size_t)48u + rpc_len) != 0u) {
        nv_gsp_queue_dirty = true;
        return -1;
    }

    __atomic_store_n(cmd_rx_r, (r + 1u) % NV_GSP_QUEUE_SLOTS, __ATOMIC_RELEASE);
    flush_dma_range(nv_gsp_shared + NV_GSP_CMDQ_OFFSET, 64u);

    out->function = fn;
    out->result = res;
    out->private_result = priv;
    out->rpc_sequence = rpc_seq;
    out->queue_sequence = q_seq;
    out->payload_bytes = rpc_len - 32u;
    return 1;
}

static bool nv_gsp_wait_init_done(void)
{
    const uint64_t deadline = bare_time_us() + NV_GSP_RPC_TIMEOUT_US;
    for (uint32_t poll = 0u; poll < NV_GSP_RPC_POLL_LIMIT; ++poll) {
        NvGspReplyHdr hdr;
        const int r = nv_gsp_msgq_recv_one(nv_gsp_rpc_buf, &hdr);
        if (r < 0)
            return false;
        if (r > 0) {
            if (hdr.result != 0u) {
                nv_gsp_queue_dirty = true;
                return false;
            }
            if (hdr.function == NV_GSP_EV_INIT_DONE)
                return true;
            if (hdr.function != NV_GSP_EV_LIBOS_PRINT && hdr.function != NV_GSP_EV_LIBOS_DIAG) {
                nv_gsp_queue_dirty = true;
                return false;
            }
            continue;
        }
        if (bare_time_us() >= deadline)
            break;
        cpu_pause();
    }
    nv_gsp_queue_dirty = true;
    return false;
}

static bool nv_gsp_queue_quiescent_raw(void)
{
    if (!nv_gsp_shared)
        return false;
    flush_dma_range(nv_gsp_shared + NV_GSP_CMDQ_OFFSET, 64u);
    flush_dma_range(nv_gsp_shared + NV_GSP_MSGQ_OFFSET, 64u);
    const uint32_t cp = __atomic_load_n((const uint32_t *)(nv_gsp_shared + NV_GSP_CMDQ_OFFSET + 16u), __ATOMIC_ACQUIRE);
    const uint32_t cg = __atomic_load_n((const uint32_t *)(nv_gsp_shared + NV_GSP_CMDQ_OFFSET + 32u), __ATOMIC_ACQUIRE);
    const uint32_t rp = __atomic_load_n((const uint32_t *)(nv_gsp_shared + NV_GSP_MSGQ_OFFSET + 16u), __ATOMIC_ACQUIRE);
    const uint32_t rg = __atomic_load_n((const uint32_t *)(nv_gsp_shared + NV_GSP_MSGQ_OFFSET + 32u), __ATOMIC_ACQUIRE);
    return cp < NV_GSP_QUEUE_SLOTS && cg < NV_GSP_QUEUE_SLOTS &&
           rp < NV_GSP_QUEUE_SLOTS && rg < NV_GSP_QUEUE_SLOTS &&
           cp == rg && rp == cg;
}

static bool nv_gsp_queue_quiescent(void)
{
    if (nv_gsp_queue_dirty)
        return false;
    return nv_gsp_queue_quiescent_raw();
}

/* Submit one R570.144 GspMsgElement over CMDQ (+0x1000), ring NV_PGSP_QUEUE_HEAD(0) (0x110C00),
 * and strictly correlate the fresh reply from MSGQ (+0x41000) within bounded timeout/polls.
 * On correlated non-zero RM status (reply_status_ok=false), queue stays quiescent so caller can FREE root.
 * On timeout, corrupt frame, or wrong function/sequence, marks nv_gsp_queue_dirty=true (fail closed). */
static bool nv_r570_rpc_call(uint32_t function, const uint8_t *payload, uint32_t payload_bytes,
                             uint8_t reply_snap[4096], NvGspReplyHdr *reply_hdr)
{
    if (!nv_gsp_shared || nv_gsp_queue_dirty || !function || payload_bytes > NV_GSP_PAGE_BYTES - 80u ||
        (payload_bytes > 0u && !payload))
        return false;
    if (!nv_gsp_queue_quiescent()) {
        nv_gsp_queue_dirty = true;
        return false;
    }

    const uint32_t rpc_seq = nv_gsp_next_rpc_seq++;
    const uint32_t q_seq   = nv_gsp_next_q_seq++;
    const uint32_t rpc_len = 32u + payload_bytes;

    zero_bytes(nv_gsp_rpc_buf, NV_GSP_PAGE_BYTES);
    nv_gsp_put32(nv_gsp_rpc_buf + 36u, q_seq);
    nv_gsp_put32(nv_gsp_rpc_buf + 40u, 1u);           /* elem_pages = 1 */
    nv_gsp_put32(nv_gsp_rpc_buf + 48u, 0x03000000u);  /* VERSION */
    nv_gsp_put32(nv_gsp_rpc_buf + 52u, 0x43505256u);  /* SIGNATURE = "VRPC" */
    nv_gsp_put32(nv_gsp_rpc_buf + 56u, rpc_len);
    nv_gsp_put32(nv_gsp_rpc_buf + 60u, function);
    nv_gsp_put32(nv_gsp_rpc_buf + 64u, 0xFFFFFFFFu);  /* rpcResult (filled by GSP) */
    nv_gsp_put32(nv_gsp_rpc_buf + 68u, 0xFFFFFFFFu);  /* rpcResultPrivate */
    nv_gsp_put32(nv_gsp_rpc_buf + 72u, rpc_seq);
    for (uint32_t i = 0u; i < payload_bytes; ++i)
        nv_gsp_rpc_buf[80u + i] = payload[i];
    nv_gsp_put32(nv_gsp_rpc_buf + 32u, nv_gsp_xor_csum(nv_gsp_rpc_buf, NV_GSP_PAGE_BYTES));

    uint32_t *cmd_tx_w = (uint32_t *)(nv_gsp_shared + NV_GSP_CMDQ_OFFSET + 16u);
    const uint32_t w = __atomic_load_n(cmd_tx_w, __ATOMIC_RELAXED);
    uint8_t *slot = nv_gsp_shared + NV_GSP_CMDQ_OFFSET + (1u + w) * NV_GSP_PAGE_BYTES;
    for (size_t i = 0u; i < NV_GSP_PAGE_BYTES; ++i)
        slot[i] = nv_gsp_rpc_buf[i];
    flush_dma_range(slot, NV_GSP_PAGE_BYTES);
    __atomic_store_n(cmd_tx_w, (w + 1u) % NV_GSP_QUEUE_SLOTS, __ATOMIC_RELEASE);
    flush_dma_range(nv_gsp_shared + NV_GSP_CMDQ_OFFSET, 64u);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    mmio_w32(NV_PGSP_QUEUE_HEAD0, 0u);

    const uint64_t deadline = bare_time_us() + NV_GSP_RPC_TIMEOUT_US;
    for (uint32_t poll = 0u; poll < NV_GSP_RPC_POLL_LIMIT; ++poll) {
        NvGspReplyHdr hdr;
        const int r = nv_gsp_msgq_recv_one(reply_snap, &hdr);
        if (r < 0)
            return false;
        if (r > 0) {
            if ((hdr.function == NV_GSP_EV_LIBOS_PRINT || hdr.function == NV_GSP_EV_LIBOS_DIAG) &&
                hdr.result == 0u)
                continue;
            if (hdr.function != function || hdr.rpc_sequence != rpc_seq ||
                hdr.payload_bytes != payload_bytes) {
                nv_gsp_queue_dirty = true;
                return false;
            }
            *reply_hdr = hdr;
            return (hdr.result == 0u && hdr.private_result == 0u);
        }
        if (bare_time_us() >= deadline)
            break;
        cpu_pause();
    }
    nv_gsp_queue_dirty = true;
    return false;
}

/* Exact R570.144 NV_VGPU_MSG_FUNCTION_GSP_RM_ALLOC (103) with 32-byte rpc_gsp_rm_alloc_v03_00 header
 * + per-class allocation parameters (NV0000 120B, NV0080 56B, NV2080 4B, NV90F1 32B, NV_CHANNEL_ALLOC_PARAMS 368B, COPY/3D 0B). */
static bool nv_r570_rm_alloc(uint32_t h_client, uint32_t h_parent, uint32_t h_obj, uint32_t h_class,
                             const uint8_t *params, uint32_t params_size)
{
    if (params_size > 512u || (params_size > 0u && !params))
        return false;
    uint8_t payload[32u + 512u];
    const uint32_t payload_bytes = 32u + params_size;
    zero_bytes(payload, payload_bytes);
    nv_gsp_put32(payload + 0u,  h_client);
    nv_gsp_put32(payload + 4u,  h_parent);
    nv_gsp_put32(payload + 8u,  h_obj);
    nv_gsp_put32(payload + 12u, h_class);
    nv_gsp_put32(payload + 16u, 0u);           /* status (filled by GSP) */
    nv_gsp_put32(payload + 20u, params_size);
    nv_gsp_put32(payload + 24u, 0u);           /* flags */
    nv_gsp_put32(payload + 28u, 0u);           /* reserved */
    for (uint32_t i = 0u; i < params_size; ++i)
        payload[32u + i] = params[i];

    uint8_t reply[4096];
    NvGspReplyHdr hdr;
    if (!nv_r570_rpc_call(NV_GSP_FN_RM_ALLOC, payload, payload_bytes, reply, &hdr))
        return false;
    const uint8_t *rp = reply + 80u;
    if (nv_gsp_get32(rp + 0u) != h_client || nv_gsp_get32(rp + 4u) != h_parent ||
        nv_gsp_get32(rp + 8u) != h_obj || nv_gsp_get32(rp + 12u) != h_class ||
        nv_gsp_get32(rp + 20u) != params_size || nv_gsp_get32(rp + 24u) != 0u ||
        nv_gsp_get32(rp + 28u) != 0u) {
        nv_gsp_queue_dirty = true;
        return false;
    }
    return (nv_gsp_get32(rp + 16u) == 0u); /* rpc_gsp_rm_alloc_v03_00.status == NV_OK */
}

/* Exact R570.144 NV_VGPU_MSG_FUNCTION_FREE (10) with 16-byte NVOS00_PARAMETERS payload. */
static bool nv_r570_rm_free(uint32_t h_root, uint32_t h_parent, uint32_t h_obj)
{
    uint8_t payload[16];
    nv_gsp_put32(payload + 0u,  h_root);
    nv_gsp_put32(payload + 4u,  h_parent);
    nv_gsp_put32(payload + 8u,  h_obj);
    nv_gsp_put32(payload + 12u, 0u); /* status */
    uint8_t reply[4096];
    NvGspReplyHdr hdr;
    if (!nv_r570_rpc_call(NV_GSP_FN_FREE, payload, sizeof(payload), reply, &hdr))
        return false;
    const uint8_t *rp = reply + 80u;
    if (nv_gsp_get32(rp + 0u) != h_root || nv_gsp_get32(rp + 4u) != h_parent ||
        nv_gsp_get32(rp + 8u) != h_obj) {
        nv_gsp_queue_dirty = true;
        return false;
    }
    return (nv_gsp_get32(rp + 12u) == 0u); /* NVOS00_PARAMETERS.status == NV_OK */
}

/* Recover an in-flight FREE RPC that previously timed out while CMDQ held the unconsumed slot.
 * Re-rings NV_PGSP_QUEUE_HEAD0 and strictly correlates the exact pending FREE reply before clearing dirty. */
static bool nv_r570_complete_pending_free(void)
{
    if (!nv_gsp_pending_free_valid)
        return true;
    if (!nv_gsp_shared)
        return false;
    const bool was_dirty = nv_gsp_queue_dirty;
    nv_gsp_queue_dirty = false;
    mmio_w32(NV_PGSP_QUEUE_HEAD0, 0u);
    uint8_t reply[4096];
    const uint64_t deadline = bare_time_us() + NV_GSP_RPC_TIMEOUT_US;
    for (uint32_t poll = 0u; poll < NV_GSP_RPC_POLL_LIMIT; ++poll) {
        NvGspReplyHdr hdr;
        const int r = nv_gsp_msgq_recv_one(reply, &hdr);
        if (r < 0) {
            nv_gsp_queue_dirty = true;
            return false;
        }
        if (r > 0) {
            if ((hdr.function == NV_GSP_EV_LIBOS_PRINT || hdr.function == NV_GSP_EV_LIBOS_DIAG) &&
                hdr.result == 0u)
                continue;
            const uint8_t *rp = reply + 80u;
            if (hdr.function != NV_GSP_FN_FREE || hdr.rpc_sequence != nv_gsp_pending_free_seq ||
                hdr.payload_bytes != 16u ||
                nv_gsp_get32(rp + 0u) != (uint32_t)NV_GSP_HANDLE_ROOT ||
                nv_gsp_get32(rp + 4u) != nv_gsp_pending_free_parent ||
                nv_gsp_get32(rp + 8u) != nv_gsp_pending_free_obj) {
                nv_gsp_queue_dirty = true;
                return false;
            }
            if (hdr.result == 0u && hdr.private_result == 0u && nv_gsp_get32(rp + 12u) == 0u) {
                nv_gsp_alloc_mask &= ~nv_gsp_pending_free_bit;
                nv_gsp_pending_free_valid = false;
                if (!nv_gsp_queue_quiescent_raw()) {
                    nv_gsp_queue_dirty = true;
                    return false;
                }
                return true;
            }
            /* Correlated RM status failure on retry: slot was consumed, keep handle bit live for retry! */
            nv_gsp_pending_free_valid = false;
            nv_gsp_queue_dirty = !nv_gsp_queue_quiescent_raw();
            return false;
        }
        if (bare_time_us() >= deadline)
            break;
        cpu_pause();
    }
    nv_gsp_queue_dirty = was_dirty || true;
    return false;
}

/* Reverse-hierarchy RM teardown: FREE 3D -> COPY -> CHANNEL -> VASPACE -> SUBDEVICE -> DEVICE -> ROOT.
 * Preserves any unfreed handle bits in nv_gsp_alloc_mask on failure so subsequent retries can complete cleanly. */
static bool nv_r570_teardown_handles(void)
{
    static const struct { uint32_t bit, parent, obj; } order[7] = {
        { 1u << 6, NV_GSP_HANDLE_CHANNEL, NV_GSP_HANDLE_3D        },
        { 1u << 5, NV_GSP_HANDLE_CHANNEL, NV_GSP_HANDLE_COPY      },
        { 1u << 4, NV_GSP_HANDLE_DEVICE,  NV_GSP_HANDLE_CHANNEL   },
        { 1u << 3, NV_GSP_HANDLE_DEVICE,  NV_GSP_HANDLE_VASPACE   },
        { 1u << 2, NV_GSP_HANDLE_DEVICE,  NV_GSP_HANDLE_SUBDEVICE },
        { 1u << 1, NV_GSP_HANDLE_ROOT,    NV_GSP_HANDLE_DEVICE    },
        { 1u << 0, NV_GSP_HANDLE_ROOT,    NV_GSP_HANDLE_ROOT      },
    };
    if (nv_gsp_pending_free_valid && !nv_r570_complete_pending_free())
        return false;
    for (unsigned i = 0u; i < 7u; ++i) {
        if ((nv_gsp_alloc_mask & order[i].bit) != 0u) {
            if (nv_gsp_queue_dirty)
                return false;
            const uint32_t rpc_seq = nv_gsp_next_rpc_seq;
            if (!nv_r570_rm_free(NV_GSP_HANDLE_ROOT, order[i].parent, order[i].obj)) {
                if (nv_gsp_queue_dirty && !nv_gsp_queue_quiescent_raw()) {
                    nv_gsp_pending_free_valid  = true;
                    nv_gsp_pending_free_bit    = order[i].bit;
                    nv_gsp_pending_free_parent = order[i].parent;
                    nv_gsp_pending_free_obj    = order[i].obj;
                    nv_gsp_pending_free_seq    = rpc_seq;
                }
                return false;
            }
            nv_gsp_alloc_mask &= ~order[i].bit;
        }
    }
    return (nv_gsp_alloc_mask == 0u);
}

/* Evaluate Linux v6.14 GUC_STATUS (0xC000) per xe_guc_regs.h, xe_guc.c:860-896, abi/guc_errors_abi.h:
 *   [31:30] GS_AUTH_STATUS: 1=BAD (0x40000000), 2=GOOD (0x80000000)
 *   [15: 8] GS_UKERNEL:     0xF0=READY; errors 0x02..0x04, 0x07, 0x60, 0x70..0x74
 *   [ 7: 1] GS_BOOTROM:     0x76=JUMP_PASSED; errors 0x13, 0x2B, 0x50, 0x73..0x75, 0x77, 0x79, 0x7A, 0x7E
 *   [    0] GS_MIA_IN_RESET
 * Returns +1 if authenticated & READY, -1 on terminal auth/BootROM/uKernel error, 0 if in progress. */
static int intel_guc_status_eval(uint32_t st)
{
    if (st == 0xFFFFFFFFu)
        return -1;
    const uint32_t auth = (st >> 30) & 3u;
    const uint32_t uk   = (st >> 8) & 0xFFu;
    const uint32_t br   = (st >> 1) & 0x7Fu;
    if (auth == 1u)
        return -1;
    switch (uk) {
    case 0x02u: case 0x03u: case 0x04u: case 0x07u:
    case 0x60u: case 0x70u: case 0x71u: case 0x73u: case 0x74u:
        return -1;
    default: break;
    }
    switch (br) {
    case 0x13u: case 0x2Bu: case 0x50u: case 0x73u: case 0x74u:
    case 0x75u: case 0x77u: case 0x79u: case 0x7Au: case 0x7Eu:
        return -1;
    default: break;
    }
    if (auth == 2u && uk == 0xF0u && (st & 1u) == 0u)
        return 1;
    return 0;
}

static void intel_ggtt_clear_page(BareGpuMmuModel mmu, uint32_t gpu_page)
{
    if (gpu_page >= GPU_VA_TOTAL_PAGES)
        return;
    if (mmu == BARE_GPU_MMU_INTEL_GGTT_32)
        mmio_w32(INTEL_GGTT32_OFFSET + gpu_page * 4u, 0u);
    else if (mmu == BARE_GPU_MMU_INTEL_GGTT_64)
        mmio_w64(INTEL_GGTT64_OFFSET + gpu_page * 8u, 0ull);
    dma_unmap_page_slot(gpu_page);
}

/* Populate 2-page Intel Gen 8..Xe3 Logical Ring Context (LRC) per Intel PRM Vol. 7 & Linux xe_lrc.c:
 *   - Page 0 (GPU_VA_CTX_PAGE, dwords 0..1023): PPHWSP (zeroed)
 *   - Page 1 (GPU_VA_CTX_PAGE_REG, dwords 1024..2047): Register State Context
 *     MI_NOOP + MI_LOAD_REGISTER_IMM (5 pairs: CTX_CONTEXT_CONTROL, RING_HEAD, RING_TAIL,
 *     RING_START, RING_CTL) + MI_BATCH_BUFFER_END. */
static void intel_populate_lrc(uint32_t r3d_gva, uint32_t ctl_val)
{
    zero_bytes(hw_ctx_page, sizeof(hw_ctx_page));
    uint32_t *reg_ctx = hw_ctx_page + 1024u;
    reg_ctx[0]  = 0x00000000u;                    /* MI_NOOP */
    reg_ctx[1]  = (0x22u << 23) | (11u - 2u);     /* MI_LOAD_REGISTER_IMM: 5 reg/val pairs */
    reg_ctx[2]  = INTEL_RCS_CTX_CONTROL; reg_ctx[3]  = 0x00090009u; /* INHIBIT_SYN_CTX_SWITCH | RESTORE_INHIBIT */
    reg_ctx[4]  = INTEL_RCS_RING_HEAD;   reg_ctx[5]  = 0u;
    reg_ctx[6]  = INTEL_RCS_RING_TAIL;   reg_ctx[7]  = 0u;
    reg_ctx[8]  = INTEL_RCS_RING_START;  reg_ctx[9]  = r3d_gva;
    reg_ctx[10] = INTEL_RCS_RING_CTL;    reg_ctx[11] = ctl_val;
    reg_ctx[12] = (0x0Au << 23);                  /* MI_BATCH_BUFFER_END */
    flush_dma_range(hw_ctx_page, sizeof(hw_ctx_page));
}

/* Populate exact Linux v6.14 struct guc_ads (xe_guc_fwif.h:142-196 & guc_capture_abi.h:66) across 4 GGTT pages (16 KiB):
 *   - Page 0 (0x0000..0x0FFF): reg_state_list[16][32] x 8 B = 4096 B
 *   - Page 1 (0x1000..0x11DB): reserved0(+0x1000), scheduler_policies(+0x1004), gt_system_info(+0x1008),
 *     reserved1(+0x100C), control_data(+0x1010), golden_context_lrca[16](+0x1014),
 *     eng_state_size[16](+0x1054), private_data(+0x1094)
 *   - Page 2 (+0x2000): struct guc_policies (dpc_promote_time=DW16, is_valid=DW17, max_num_work_items=DW18)
 *            (+0x2100): struct guc_gt_system_info (mapping_table[16][32]=512B, engine_enabled_masks[16] at +512)
 *            (+0x2400): empty reg_state_list target buffer
 *   - Page 3 (+0x3000): 4 KiB private_data scratch page */
static void intel_populate_guc_ads(const BareGpuProfile *prof)
{
    const uint32_t ads_gva      = (uint32_t)(GPU_VA_GUC_ADS_PAGE * 4096u);
    const uint32_t ctx_gva      = (uint32_t)(GPU_VA_CTX_PAGE * 4096u);
    const uint32_t policies_gva = ads_gva + 0x2000u;
    const uint32_t sysinfo_gva  = ads_gva + 0x2100u;
    const uint32_t regset_gva   = ads_gva + 0x2400u;
    const uint32_t priv_gva     = ads_gva + 0x3000u;

    zero_bytes(intel_guc_ads_pages, sizeof(intel_guc_ads_pages));
    /* struct guc_ads */
    intel_guc_ads_pages[0x0000u / 4u] = regset_gva;   /* reg_state_list[0][0].address (count=0) */
    intel_guc_ads_pages[0x1004u / 4u] = policies_gva; /* scheduler_policies (+0x1004) */
    intel_guc_ads_pages[0x1008u / 4u] = sysinfo_gva;  /* gt_system_info     (+0x1008) */
    intel_guc_ads_pages[0x1014u / 4u] = ctx_gva;      /* golden_context_lrca[GUC_RENDER_CLASS=0] (+0x1014) */
    intel_guc_ads_pages[0x1054u / 4u] = 8192u;        /* eng_state_size[GUC_RENDER_CLASS=0] (+0x1054) */
    intel_guc_ads_pages[0x1094u / 4u] = priv_gva;     /* private_data (+0x1094) */

    /* struct guc_policies at +0x2000 (DWORD 0..15 = submission_queue_depth[16], 16 = dpc, 17 = is_valid, 18 = max_wi) */
    uint32_t *pol = intel_guc_ads_pages + (0x2000u / 4u);
    pol[16u] = 500000u; /* GLOBAL_POLICY_DEFAULT_DPC_PROMOTE_TIME_US */
    pol[17u] = 1u;      /* is_valid = 1 */
    pol[18u] = 15u;     /* GLOBAL_POLICY_MAX_NUM_WI */

    /* struct guc_gt_system_info at +0x2100 (512B mapping_table[16][32], then engine_enabled_masks[16] at byte +512) */
    uint32_t *sys = intel_guc_ads_pages + (0x2100u / 4u);
    sys[(512u / 4u) + 0u] = 1u;                         /* engine_enabled_masks[GUC_RENDER_CLASS=0] = RCS0 */
    sys[(512u / 4u) + 3u] = intel_has_bcs(prof) ? 1u : 0u; /* engine_enabled_masks[GUC_BLITTER_CLASS=3] = BCS0 */
    sys[(512u / 4u) + 16u + 0u] = 1u;                   /* generic_gt_sysinfo[SLICE_ENABLED] = 1 */

    flush_dma_range(intel_guc_ads_pages, sizeof(intel_guc_ads_pages));
}

/* Cold-boot Intel Xe-LP..Xe3 GuC upload per Linux v6.14 xe_guc.c & xe_uc_fw.c:
 *   1. Stage [CSS(128B) + uCode + RSA] into 4 KiB-aligned DMA memory, map into GGTT, flush TLB.
 *   2. Populate & map 2-page golden LRC and 4-page Linux v6.14 GuC ADS (kept mapped across session lifetime!),
 *      writing GUC_CTL_ADS = (ads_ggtt >> 12) << 1 (NO |1!) to SOFT_SCRATCH(5) (0xC194).
 *   3. Upload RSA via UOS_RSA_SCRATCH(0..63) (RSA-2048) or GGTT pointer in UOS_RSA_SCRATCH(0) (RSA-3072).
 *   4. Transfer CSS+uCode (excluding RSA) from GGTT (space=8) to WOPCM offset 0x2000 (space=7)
 *      via masked DMA_CTRL (_MASKED_BIT_ENABLE(UOS_MOVE | START_DMA) = 0x00110011), wait for DMA idle,
 *      disable UOS_MOVE (0x00100000), and verify GUC_STATUS AUTH_GOOD + UKERNEL_READY.
 *   5. Always unmap temporary FW GGTT pages & free staging; keep ADS/LRC mapped on success, unmap on failure. */
static bool intel_guc_cold_boot(BareGpuMmuModel mmu, const BareGpuProfile *prof)
{
    const BareGpuFwParsed *guc = &registered_fw[BARE_GPU_FW_INTEL_GUC];
    if (!guc->valid || !guc->image || guc->rsa_offset < 128u ||
        (guc->rsa_bytes != 256u && guc->rsa_bytes != 384u) ||
        (uint64_t)guc->rsa_offset + (uint64_t)guc->rsa_bytes > (uint64_t)guc->image_bytes)
        return false;
    const size_t total_bytes = (size_t)guc->rsa_offset + (size_t)guc->rsa_bytes;
    const uint32_t pages = (uint32_t)((total_bytes + 4095u) >> 12);
    if (pages == 0u || pages > GPU_VA_GUC_FW_MAX_PAGES)
        return false;

    void *raw = malloc((size_t)pages * 4096u + 4096u);
    if (!raw)
        return false;
    uint8_t *staged = (uint8_t *)(((uintptr_t)raw + 4095u) & ~(uintptr_t)4095u);
    zero_bytes(staged, (size_t)pages * 4096u);
    for (size_t i = 0u; i < total_bytes; ++i)
        staged[i] = guc->image[i];
    flush_dma_range(staged, (size_t)pages * 4096u);

    uint32_t mapped = 0u;
    uint32_t ads_mapped = 0u;
    uint32_t ctx_mapped = 0u;
    bool ok = false;
    for (uint32_t p = 0u; p < pages; ++p) {
        if (!map_page_for_gpu(mmu, GPU_VA_GUC_FW_PAGE + p, staged + (size_t)p * 4096u, BARE_GPU_DMA_READ))
            goto cleanup;
        mapped++;
    }

    /* Populate & map 2-page golden LRC + 4-page GuC ADS BEFORE GuC boot (xe_guc.c:142-148,270-281). */
    const uint32_t r3d_gva = (uint32_t)(GPU_VA_RING3D_PAGE * 4096u);
    const uint32_t ctl_val = ((GPU_CMD_RING_BYTES - 4096u) & 0x001FF000u) | 1u;
    intel_populate_lrc(r3d_gva, ctl_val);
    intel_populate_guc_ads(prof);
    if (!map_page_for_gpu(mmu, GPU_VA_CTX_PAGE, hw_ctx_page, BARE_GPU_DMA_RW))
        goto cleanup;
    ctx_mapped = 1u;
    if (!map_page_for_gpu(mmu, GPU_VA_CTX_PAGE_REG, hw_ctx_page + 1024u, BARE_GPU_DMA_RW))
        goto cleanup;
    ctx_mapped = 2u;
    for (uint32_t p = 0u; p < GPU_VA_GUC_ADS_PAGES; ++p) {
        if (!map_page_for_gpu(mmu, GPU_VA_GUC_ADS_PAGE + p, intel_guc_ads_pages + p * 1024u, BARE_GPU_DMA_RW))
            goto cleanup;
        ads_mapped++;
    }
    mmio_w32(intel_flush_reg(prof), 1u);

    const uint32_t ads_gva = (uint32_t)(GPU_VA_GUC_ADS_PAGE * 4096u);
    mmio_w32(INTEL_GUC_SOFT_SCRATCH0 + 0u * 4u, 0u);
    mmio_w32(INTEL_GUC_SOFT_SCRATCH0 + 4u * 4u, 1u << 6);                     /* GUC_CTL_DEBUG: GUC_LOG_DISABLED */
    mmio_w32(INTEL_GUC_SOFT_SCRATCH0 + 5u * 4u, (ads_gva >> 12) << 1);        /* GUC_CTL_ADS: (ggtt>>12)<<1, NO |1! */
    mmio_w32(INTEL_GUC_SOFT_SCRATCH0 + 6u * 4u, (uint32_t)active_caps.pci_device << 16); /* GUC_CTL_DEVID */

    const uint64_t guc_ggtt = (uint64_t)GPU_VA_GUC_FW_PAGE * 4096ull;
    mmio_w32(INTEL_GUC_SHIM_CONTROL, 0x00008603u);
    mmio_w32(INTEL_GT_PM_CONFIG, 1u);
    mmio_w32(INTEL_GUC_WOPCM_SIZE, 0x00200001u);    /* 2 MiB | GUC_WOPCM_SIZE_LOCKED */
    mmio_w32(INTEL_DMA_GUC_WOPCM_OFF, 0x00080001u); /* 512 KiB | GUC_WOPCM_OFFSET_VALID */

    /* RSA upload per xe_guc.c:830-852 */
    if (guc->rsa_bytes <= 256u) {
        for (uint32_t i = 0u; i < 64u; ++i) {
            const uint8_t *rp = guc->image + guc->rsa_offset + i * 4u;
            const uint32_t dw = (uint32_t)rp[0] | ((uint32_t)rp[1] << 8) |
                                ((uint32_t)rp[2] << 16) | ((uint32_t)rp[3] << 24);
            mmio_w32(INTEL_UOS_RSA_SCRATCH0 + i * 4u, dw);
        }
    } else {
        mmio_w32(INTEL_UOS_RSA_SCRATCH0, (uint32_t)(guc_ggtt + (uint64_t)guc->rsa_offset));
    }

    /* DMA transfer of CSS + uCode (excluding RSA) from GGTT (8) to WOPCM offset 0x2000 (7) */
    mmio_w32(INTEL_DMA_ADDR_0_LOW,  (uint32_t)guc_ggtt);
    mmio_w32(INTEL_DMA_ADDR_0_HIGH, (uint32_t)(guc_ggtt >> 32) | (8u << 16));
    mmio_w32(INTEL_DMA_ADDR_1_LOW,  0x00002000u);
    mmio_w32(INTEL_DMA_ADDR_1_HIGH, (7u << 16));
    mmio_w32(INTEL_DMA_COPY_SIZE,   guc->rsa_offset); /* sizeof(uc_css_header) + ucode_size */
    mmio_w32(INTEL_DMA_CTRL,        0x00110011u);     /* _MASKED_BIT_ENABLE(UOS_MOVE | START_DMA) */

    bool dma_done = false;
    for (unsigned poll = 0u; poll < 100000u; ++poll) {
        const uint32_t ctl = mmio_r32(INTEL_DMA_CTRL);
        if (ctl == 0xFFFFFFFFu)
            goto cleanup;
        if ((ctl & 1u) == 0u) {
            dma_done = true;
            break;
        }
        cpu_pause();
    }
    mmio_w32(INTEL_DMA_CTRL, 0x00100000u); /* _MASKED_BIT_DISABLE(UOS_MOVE) */
    if (!dma_done)
        goto cleanup;

    for (unsigned poll = 0u; poll < 100000u; ++poll) {
        const int st = intel_guc_status_eval(mmio_r32(INTEL_GUC_STATUS));
        if (st > 0) {
            ok = true;
            break;
        }
        if (st < 0)
            break;
        cpu_pause();
    }

cleanup:
    for (uint32_t p = 0u; p < mapped; ++p)
        intel_ggtt_clear_page(mmu, GPU_VA_GUC_FW_PAGE + p);
    if (!ok) {
        for (uint32_t p = 0u; p < ads_mapped; ++p)
            intel_ggtt_clear_page(mmu, GPU_VA_GUC_ADS_PAGE + p);
        for (uint32_t p = 0u; p < ctx_mapped; ++p)
            intel_ggtt_clear_page(mmu, GPU_VA_CTX_PAGE + p);
    }
    if (mapped > 0u || (!ok && (ads_mapped > 0u || ctx_mapped > 0u)))
        mmio_w32(intel_flush_reg(prof), 1u);
    free(raw);
    return ok;
}

/* Exact Linux v6.14 Intel Xe GuC MMIO HXG send/recv per xe_guc.c:1267-1385 & guc_messages_abi.h:
 *   - Request dw0: ORIGIN=HOST(0<<31) | TYPE=REQUEST(0<<28) | ACTION[15:0]
 *   - Uses transport VF_SW_FLAG(0..3) (0x190240..0x19024C) & GUC_HOST_INTERRUPT (0x1901F0) on primary GT,
 *     distinct from boot-parameter SOFT_SCRATCH(0..15) (0xC180..0xC1BC)!
 *   - STRICTLY waits for ORIGIN=GUC(1<<31): NEVER accepts HOST FAST_REQUEST (0x20000000)!
 *   - Handles GUC_HXG_TYPE_NO_RESPONSE_BUSY (3 -> 0xB0000000) -> waits for terminal reply.
 *   - Handles GUC_HXG_TYPE_NO_RESPONSE_RETRY (5 -> 0xD0000000) up to 3 retries.
 *   - Rejects GUC_HXG_TYPE_RESPONSE_FAILURE (6 -> 0xE0000000) and any unexpected type.
 *   - Accepts ONLY GUC_HXG_TYPE_RESPONSE_SUCCESS (7 -> 0xF0000000) and returns DATA0[27:0]. */
static bool intel_guc_mmio_send(const uint32_t *req, uint32_t len, uint32_t *out_data0)
{
    if (!req || len == 0u || len > 4u)
        return false;
    if ((req[0] & 0xF0000000u) != 0u) /* Must be ORIGIN=HOST(0) | TYPE=REQUEST(0) */
        return false;
    for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
        for (uint32_t i = 0u; i < len; ++i)
            mmio_w32(INTEL_GUC_VF_SW_FLAG0 + i * 4u, req[i]);
        (void)mmio_r32(INTEL_GUC_VF_SW_FLAG0 + 3u * 4u); /* Flush posted writes (LAST_INDEX=3) */
        mmio_w32(INTEL_GUC_HOST_INT, 1u);

        uint32_t reply = 0u;
        bool got_guc = false;
        const uint64_t start_us = bare_time_us();
        for (unsigned poll = 0u; poll < 50000u; ++poll) {
            reply = mmio_r32(INTEL_GUC_VF_SW_FLAG0);
            if (reply == 0xFFFFFFFFu)
                return false;
            if ((reply & 0x80000000u) != 0u) { /* ORIGIN == GUC_HXG_ORIGIN_GUC (1) */
                const uint32_t type = (reply >> 28) & 7u;
                if (type == 3u) { /* GUC_HXG_TYPE_NO_RESPONSE_BUSY (0xB0000000): keep waiting! */
                    if ((uint64_t)(bare_time_us() - start_us) >= GPU_FENCE_TIMEOUT_US)
                        return false;
                    cpu_pause();
                    continue;
                }
                got_guc = true;
                break;
            }
            if ((uint64_t)(bare_time_us() - start_us) >= GPU_FENCE_TIMEOUT_US)
                return false;
            cpu_pause();
        }
        if (!got_guc)
            return false;
        const uint32_t type = (reply >> 28) & 7u;
        if (type == 5u) /* GUC_HXG_TYPE_NO_RESPONSE_RETRY */
            continue;
        if (type != 7u) /* Must be GUC_HXG_TYPE_RESPONSE_SUCCESS (0xFxxxxxxx) */
            return false;
        if (out_data0)
            *out_data0 = reply & 0x0FFFFFFFu;
        return true;
    }
    return false;
}

static bool intel_guc_self_cfg(uint16_t key, uint16_t klv_len, uint64_t val)
{
    if (klv_len != 1u && klv_len != 2u)
        return false;
    if (klv_len == 1u && (val >> 32) != 0ull)
        return false;
    const uint32_t req[4] = {
        0x00000508u, /* ORIGIN=HOST | TYPE=REQUEST | GUC_ACTION_HOST2GUC_SELF_CFG */
        ((uint32_t)key << 16) | (uint32_t)klv_len,
        (uint32_t)val,
        (uint32_t)(val >> 32),
    };
    uint32_t num_parsed = 0u;
    if (!intel_guc_mmio_send(req, 4u, &num_parsed))
        return false;
    return num_parsed == 1u; /* Per xe_guc.c:1417-1420: must parse exactly 1 KLV! */
}

static bool intel_guc_control_ctb(bool enable)
{
    const uint32_t req[2] = {
        0x00004509u, /* ORIGIN=HOST | TYPE=REQUEST | GUC_ACTION_HOST2GUC_CONTROL_CTB */
        enable ? 1u : 0u,
    };
    uint32_t data0 = 0u;
    if (!intel_guc_mmio_send(req, 2u, &data0))
        return false;
    return data0 == 0u; /* MBZ per guc_actions_abi.h:92 */
}

/* Wait on G2H CTB for a specific genuine GuC HXG EVENT (ORIGIN=GUC, TYPE=EVENT=1 -> 0x9xxxxxxx)
 * matching expected_action and expected_ctx_id (e.g. XE_GUC_ACTION_SCHED_CONTEXT_MODE_DONE = 0x1002).
 * Strictly enforces circular ring available-dword bounds (rejecting truncated G2H frames),
 * wrong context IDs, non-event / wrong-origin headers, and missing/timed-out events! */
static bool intel_guc_ct_wait_event(uint16_t expected_action, uint32_t expected_ctx_id)
{
    if (!intel_guc_ctb_enabled)
        return false;
    uint32_t *g2h_desc = &intel_guc_ctb_pages[16];
    uint32_t *g2h_buf  = &intel_guc_ctb_pages[2048];

    const uint64_t start_us = bare_time_us();
    for (unsigned poll = 0u; poll < 50000u; ++poll) {
        flush_dma_range(g2h_desc, 64u);
        if (g2h_desc[2] != 0u) /* GUC_CTB_STATUS != NO_ERROR */
            return false;
        uint32_t ghead = __atomic_load_n(&g2h_desc[0], __ATOMIC_RELAXED);
        const uint32_t gtail = __atomic_load_n(&g2h_desc[1], __ATOMIC_ACQUIRE);
        if (ghead >= INTEL_GUC_CTB_DWORDS || gtail >= INTEL_GUC_CTB_DWORDS)
            return false;
        if (ghead == gtail) {
            if ((uint64_t)(bare_time_us() - start_us) >= GPU_FENCE_TIMEOUT_US)
                return false;
            cpu_pause();
            continue;
        }
        const uint32_t avail = (gtail >= ghead)
            ? (gtail - ghead)
            : (INTEL_GUC_CTB_DWORDS - ghead + gtail);
        flush_dma_range(g2h_buf, INTEL_GUC_CTB_DWORDS * 4u);
        const uint32_t ct0 = g2h_buf[ghead];
        if (ct0 == 0u) {
            /* Single-dword NOP wrap padding: advance safely within available dwords */
            __atomic_store_n(&g2h_desc[0], (ghead + 1u) % INTEL_GUC_CTB_DWORDS, __ATOMIC_RELEASE);
            flush_dma_range(g2h_desc, 64u);
            continue;
        }
        const uint32_t fmt = (ct0 >> 12) & 0xFu;
        const uint32_t ndw = ct0 & 0xFFu;
        const uint32_t min_ndw = (expected_action == 0x1002u) ? 3u : 2u; /* MODE_DONE requires HXG + guc_id + runnable_state */
        if (fmt != 0u || ndw < min_ndw || 1u + ndw > avail || 1u + ndw > INTEL_GUC_CTB_DWORDS)
            return false; /* Reject truncated or malformed G2H frame! */
        const uint32_t hxg0 = g2h_buf[(ghead + 1u) % INTEL_GUC_CTB_DWORDS];
        const uint32_t arg1 = g2h_buf[(ghead + 2u) % INTEL_GUC_CTB_DWORDS];
        const uint32_t arg2 = (ndw >= 3u) ? g2h_buf[(ghead + 3u) % INTEL_GUC_CTB_DWORDS] : 0u;
        ghead = (ghead + 1u + ndw) % INTEL_GUC_CTB_DWORDS;
        __atomic_store_n(&g2h_desc[0], ghead, __ATOMIC_RELEASE);
        flush_dma_range(g2h_desc, 64u);
        if ((hxg0 & 0x80000000u) == 0u) /* Must be ORIGIN == GUC */
            return false;
        const uint32_t htype = (hxg0 >> 28) & 7u;
        if (htype != 1u) /* Must be GUC_HXG_TYPE_EVENT (1 -> 0x9xxxxxxx), never invented RESPONSE_SUCCESS! */
            return false;
        if ((hxg0 & 0xFFFFu) == (uint32_t)expected_action) {
            if (arg1 != expected_ctx_id)
                return false;
            if (expected_action == 0x1002u && arg2 != 1u) /* xe_guc_submit.c:1905 runnable_state must == GUC_CONTEXT_ENABLE (1) */
                return false;
            return true;
        }
        return false;
    }
    return false;
}

/* Send one H2G CTB HXG message (CT header + HOST HXG + payload) with backpressure & optional G2H reply wait
 * per Linux v6.14 xe_guc_ct.c:660-733 & guc_communication_ctb_abi.h. */
static bool intel_guc_ct_send(const uint32_t *action, uint32_t action_dwords,
                              bool want_response, uint32_t *out_data0)
{
    if (!intel_guc_ctb_enabled || !action || action_dwords == 0u || action_dwords > 32u)
        return false;
    uint32_t *h2g_desc = &intel_guc_ctb_pages[0];
    uint32_t *g2h_desc = &intel_guc_ctb_pages[16];
    uint32_t *h2g_buf  = &intel_guc_ctb_pages[1024];
    uint32_t *g2h_buf  = &intel_guc_ctb_pages[2048];
    const uint32_t full_len = 1u + action_dwords;

    uint32_t tail = 0u;
    bool have_space = false;
    const uint64_t space_start_us = bare_time_us();
    for (unsigned poll = 0u; poll < 10000u; ++poll) {
        flush_dma_range(h2g_desc, 64u);
        if (h2g_desc[2] != 0u || g2h_desc[2] != 0u) /* GUC_CTB_STATUS != NO_ERROR */
            return false;
        const uint32_t head = __atomic_load_n(&h2g_desc[0], __ATOMIC_ACQUIRE);
        tail = __atomic_load_n(&h2g_desc[1], __ATOMIC_RELAXED);
        if (head >= INTEL_GUC_CTB_DWORDS || tail >= INTEL_GUC_CTB_DWORDS)
            return false;
        if (tail + full_len > INTEL_GUC_CTB_DWORDS) {
            if (head > tail || head == 0u) {
                if ((uint64_t)(bare_time_us() - space_start_us) >= GPU_FENCE_TIMEOUT_US)
                    return false;
                cpu_pause();
                continue;
            }
            for (uint32_t p = tail; p < INTEL_GUC_CTB_DWORDS; ++p)
                h2g_buf[p] = 0u;
            flush_dma_range(h2g_buf + tail, (size_t)(INTEL_GUC_CTB_DWORDS - tail) * 4u);
            __atomic_store_n(&h2g_desc[1], 0u, __ATOMIC_RELEASE);
            flush_dma_range(h2g_desc, 64u);
            tail = 0u;
        }
        const uint32_t used = (tail >= head) ? (tail - head) : (INTEL_GUC_CTB_DWORDS - head + tail);
        const uint32_t free_dw = (INTEL_GUC_CTB_DWORDS - 1u) - used;
        if (free_dw >= full_len) {
            have_space = true;
            break;
        }
        if ((uint64_t)(bare_time_us() - space_start_us) >= GPU_FENCE_TIMEOUT_US)
            return false;
        cpu_pause();
    }
    if (!have_space)
        return false;

    uint16_t fence = ++intel_guc_ct_fence;
    if (fence == 0u)
        fence = ++intel_guc_ct_fence;
    /* dw0: CT header (FENCE[31:16] | FORMAT=HXG(0)[15:12] | NUM_DWORDS[7:0])
     * dw1: HXG header (ORIGIN=HOST(0)[31] | TYPE=REQUEST(0)/FAST_REQUEST(2)[30:28] | DATA0/ACTION[27:0]) */
    h2g_buf[tail + 0u] = ((uint32_t)fence << 16) | (action_dwords & 0xFFu);
    h2g_buf[tail + 1u] = ((want_response ? 0u : 2u) << 28) | (action[0] & 0x0FFFFFFFu);
    for (uint32_t i = 1u; i < action_dwords; ++i)
        h2g_buf[tail + 1u + i] = action[i];

    flush_dma_range(h2g_buf + tail, (size_t)full_len * 4u);
    __atomic_store_n(&h2g_desc[1], (tail + full_len) % INTEL_GUC_CTB_DWORDS, __ATOMIC_RELEASE);
    flush_dma_range(h2g_desc, 64u);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    mmio_w32(INTEL_GUC_HOST_INT, 1u);

    if (!want_response)
        return true;

    const uint64_t resp_start_us = bare_time_us();
    for (unsigned poll = 0u; poll < 50000u; ++poll) {
        flush_dma_range(g2h_desc, 64u);
        if (g2h_desc[2] != 0u)
            return false;
        uint32_t ghead = __atomic_load_n(&g2h_desc[0], __ATOMIC_RELAXED);
        const uint32_t gtail = __atomic_load_n(&g2h_desc[1], __ATOMIC_ACQUIRE);
        if (ghead >= INTEL_GUC_CTB_DWORDS || gtail >= INTEL_GUC_CTB_DWORDS)
            return false;
        if (ghead == gtail) {
            if ((uint64_t)(bare_time_us() - resp_start_us) >= GPU_FENCE_TIMEOUT_US)
                return false;
            cpu_pause();
            continue;
        }
        const uint32_t avail = (gtail >= ghead)
            ? (gtail - ghead)
            : (INTEL_GUC_CTB_DWORDS - ghead + gtail);
        flush_dma_range(g2h_buf, INTEL_GUC_CTB_DWORDS * 4u);
        const uint32_t ct0 = g2h_buf[ghead];
        if (ct0 == 0u) {
            __atomic_store_n(&g2h_desc[0], (ghead + 1u) % INTEL_GUC_CTB_DWORDS, __ATOMIC_RELEASE);
            flush_dma_range(g2h_desc, 64u);
            continue;
        }
        const uint32_t fmt = (ct0 >> 12) & 0xFu;
        const uint32_t ndw = ct0 & 0xFFu;
        const uint16_t rfence = (uint16_t)(ct0 >> 16);
        if (fmt != 0u || ndw == 0u || 1u + ndw > avail || 1u + ndw > INTEL_GUC_CTB_DWORDS)
            return false;
        const uint32_t hxg0 = g2h_buf[(ghead + 1u) % INTEL_GUC_CTB_DWORDS];
        ghead = (ghead + 1u + ndw) % INTEL_GUC_CTB_DWORDS;
        __atomic_store_n(&g2h_desc[0], ghead, __ATOMIC_RELEASE);
        flush_dma_range(g2h_desc, 64u);
        if ((hxg0 & 0x80000000u) == 0u) /* Must be ORIGIN == GUC */
            return false;
        const uint32_t htype = (hxg0 >> 28) & 7u;
        if (htype == 1u) /* GUC_HXG_TYPE_EVENT: consume & continue */
            continue;
        if (rfence != fence)
            return false;
        if (htype == 7u) { /* GUC_HXG_TYPE_RESPONSE_SUCCESS */
            if (out_data0)
                *out_data0 = hxg0 & 0x0FFFFFFFu;
            return true;
        }
        return false;
    }
    return false;
}

/* Bounded wait confirming GuC has drained all pending H2G CTB entries (head == tail, status == NO_ERROR). */
static bool intel_guc_ct_wait_h2g_drain(void)
{
    if (!intel_guc_ctb_enabled)
        return false;
    uint32_t *h2g_desc = &intel_guc_ctb_pages[0];
    uint32_t *g2h_desc = &intel_guc_ctb_pages[16];
    const uint64_t start_us = bare_time_us();
    for (unsigned poll = 0u; poll < 10000u; ++poll) {
        flush_dma_range(h2g_desc, 64u);
        flush_dma_range(g2h_desc, 64u);
        if (h2g_desc[2] != 0u || g2h_desc[2] != 0u)
            return false;
        const uint32_t head = __atomic_load_n(&h2g_desc[0], __ATOMIC_ACQUIRE);
        const uint32_t tail = __atomic_load_n(&h2g_desc[1], __ATOMIC_RELAXED);
        if (head >= INTEL_GUC_CTB_DWORDS || tail >= INTEL_GUC_CTB_DWORDS)
            return false;
        if (head == tail)
            return true;
        if ((uint64_t)(bare_time_us() - start_us) >= GPU_FENCE_TIMEOUT_US)
            return false;
        cpu_pause();
    }
    return false;
}

/* P238i: Verified Intel GuC context deregistration (0x4503 + H2G drain) and CTB disable (0x4509, 0).
 * Never clears intel_guc_ctx_registered until H2G drain is confirmed, never disables CTB while context
 * deregistration is unconfirmed, and supports idempotent bounded retry/recovery once faults clear. */
static bool intel_guc_quiesce(void)
{
    if (intel_guc_ctx_registered) {
        if (!intel_guc_ctb_enabled)
            return false;
        if (!intel_guc_dereg_pending) {
            const uint32_t dereg[2] = { 0x00004503u, INTEL_GUC_CTX_ID };
            if (!intel_guc_ct_send(dereg, 2u, false, NULL))
                return false;
            intel_guc_dereg_pending = true;
        } else {
            uint32_t *h2g_desc = &intel_guc_ctb_pages[0];
            flush_dma_range(h2g_desc, 64u);
            const uint32_t head = __atomic_load_n(&h2g_desc[0], __ATOMIC_ACQUIRE);
            const uint32_t tail = __atomic_load_n(&h2g_desc[1], __ATOMIC_RELAXED);
            if (head < INTEL_GUC_CTB_DWORDS && tail < INTEL_GUC_CTB_DWORDS && head != tail)
                mmio_w32(INTEL_GUC_HOST_INT, 1u);
        }
        if (!intel_guc_ct_wait_h2g_drain())
            return false;
        intel_guc_dereg_pending = false;
        intel_guc_ctx_registered = false;
    }
    if (intel_guc_ctb_enabled) {
        if (!intel_guc_control_ctb(false))
            return false;
        intel_guc_ctb_enabled = false;
    }
    return true;
}

static bool intel_rings_disable_and_verify(const BareGpuProfile *prof)
{
    if (!prof || !active_mmio)
        return false;
    if (intel_has_bcs(prof)) {
        mmio_w32(INTEL_BCS_RING_CTL, 0u);
        const uint32_t bcs = mmio_r32(INTEL_BCS_RING_CTL);
        if (bcs == 0xFFFFFFFFu || (bcs & 1u) != 0u)
            return false;
    }
    mmio_w32(INTEL_RCS_RING_CTL, 0u);
    const uint32_t rcs = mmio_r32(INTEL_RCS_RING_CTL);
    if (rcs == 0xFFFFFFFFu || (rcs & 1u) != 0u)
        return false;
    return true;
}

/* Translate a single intra-page CPU range [cpu_ptr .. cpu_ptr + chunk_len) to a DMA physical address,
 * enforcing non-crossing of 4 KiB page boundaries, 64-bit wrap protection, MMU address-width limit
 * (40-bit V1 / 48-bit V2), and dma_ops->max_dma_addr. Never assumes multi-page physical contiguity! */
static bool translate_dma_chunk(BareGpuMmuModel mmu, const void *cpu_ptr, size_t chunk_len, uint64_t *out_dma)
{
    if (!cpu_ptr || !out_dma || chunk_len == 0u || chunk_len > 4096u)
        return false;
    const uintptr_t page_off = (uintptr_t)cpu_ptr & 0xFFFu;
    if (page_off + chunk_len > 4096u)
        return false;
    uint64_t dma = 0ull;
    if (dma_ops && dma_ops->translate_dma) {
        if (!dma_ops->translate_dma(dma_ops->ctx, cpu_ptr, chunk_len, &dma))
            return false;
    } else if (!translate_page_dma(cpu_ptr, &dma)) {
        return false;
    }
    const uint64_t last = dma + (uint64_t)(chunk_len - 1u);
    if (last < dma)
        return false;
    if (mmu == BARE_GPU_MMU_NV_V1_PD_PT && (last >> 40) != 0ull)
        return false;
    if ((last >> 48) != 0ull)
        return false;
    if (dma_ops && dma_ops->max_dma_addr != 0ull && last > dma_ops->max_dma_addr)
        return false;
    *out_dma = dma;
    return true;
}

/* Complete multi-block 256B-aligned Falcon DMA transfer per Linux Nouveau nvkm/falcon/base.c & ga102.c:
 *   - Generalized over falcon_base (0x409000 FECS, 0x41A000 GPCCS, 0x10A000 PMU, 0x084000 SEC2).
 *   - Uses zero-copy ONLY when !dma_use_mapper(), src is 256B-aligned, inside boot_fw_bundle_span with
 *     verified zero tail padding up to aligned_size; otherwise stages into a 4 KiB-aligned DMA buffer.
 *   - Under IOMMU (dma_use_mapper()), maps the full staging buffer into contiguous IOVA and ALWAYS unmaps
 *     on completion, timeout, or error.
 *   - Without map_dma, translates EVERY 4 KiB page chunk individually via translate_dma_chunk() (supporting
 *     scattered non-contiguous physical pages and mid-page starts) BEFORE issuing any DMATRFCMD write. */
static bool nv_falcon_dma_transfer(BareGpuMmuModel mmu, uint32_t falcon_base,
                                   const uint8_t *src, size_t size,
                                   bool is_imem, uint32_t mem_base)
{
    if (!src || size == 0u || size > 65536u || (mem_base & 0xFFu) != 0u)
        return false;
    const size_t aligned_size = (size + 255u) & ~(size_t)255u;
    if ((uint64_t)mem_base + (uint64_t)aligned_size > 65536ull)
        return false;

    bool direct_ok = false;
    if (!dma_use_mapper() && (((uintptr_t)src & 0xFFu) == 0u) &&
        boot_fw_bundle_span.base != 0u && boot_fw_bundle_span.size != 0u) {
        const uintptr_t bstart = (uintptr_t)boot_fw_bundle_span.base;
        const uintptr_t saddr  = (uintptr_t)src;
        if (saddr >= bstart && (size_t)(saddr - bstart) <= (size_t)boot_fw_bundle_span.size &&
            aligned_size <= (size_t)boot_fw_bundle_span.size - (size_t)(saddr - bstart)) {
            direct_ok = true;
            for (size_t i = size; i < aligned_size; ++i) {
                if (src[i] != 0u) { direct_ok = false; break; }
            }
        }
    }

    void *raw = NULL;
    const uint8_t *buf = src;
    uint64_t iova_dma = 0ull;
    uint64_t iova_handle = 0ull;
    bool ok = false;

    if (!direct_ok) {
        const size_t map_bytes = (aligned_size + 4095u) & ~(size_t)4095u;
        raw = malloc(map_bytes + 4096u);
        if (!raw)
            return false;
        uint8_t *dst = (uint8_t *)(((uintptr_t)raw + 4095u) & ~(uintptr_t)4095u);
        zero_bytes(dst, map_bytes);
        for (size_t i = 0u; i < size; ++i)
            dst[i] = src[i];
        buf = dst;
        flush_dma_range(buf, map_bytes);
        if (dma_use_mapper()) {
            if (!dma_ops->map_dma(dma_ops->ctx, active_pci.address, buf, map_bytes, BARE_GPU_DMA_READ,
                                  &iova_dma, &iova_handle))
                goto out;
            active_caps.dma_active_mappings++;
            const uint64_t last = iova_dma + (uint64_t)(aligned_size - 1u);
            if ((iova_dma & 0xFFull) != 0ull || last < iova_dma ||
                (mmu == BARE_GPU_MMU_NV_V1_PD_PT && (last >> 40) != 0ull) ||
                (last >> 48) != 0ull ||
                (dma_ops->max_dma_addr != 0ull && last > dma_ops->max_dma_addr))
                goto out;
        }
    } else {
        flush_dma_range(buf, aligned_size);
    }

    const uint32_t reg_base   = falcon_base + 0x110u;
    const uint32_t reg_moffs  = falcon_base + 0x114u;
    const uint32_t reg_cmd    = falcon_base + 0x118u;
    const uint32_t reg_fboffs = falcon_base + 0x11Cu;
    const uint32_t reg_base1  = falcon_base + 0x128u;
    const uint32_t cmd = 0x00000600u | (is_imem ? 0x00000010u : 0u); /* 256B block | IMEM/DMEM */
    if (dma_use_mapper()) {
        mmio_w32(reg_base,  (uint32_t)(iova_dma >> 8));
        mmio_w32(reg_base1, (uint32_t)(iova_dma >> 40));
        for (uint32_t off = 0u; off < (uint32_t)aligned_size; off += 256u) {
            mmio_w32(reg_moffs,  mem_base + off);
            mmio_w32(reg_fboffs, off);
            mmio_w32(reg_cmd,    cmd);
            bool idle = false;
            for (unsigned p = 0u; p < 10000u; ++p) {
                const uint32_t st = mmio_r32(reg_cmd);
                if (st == 0xFFFFFFFFu)
                    goto out;
                if ((st & 0x00000002u) != 0u) {
                    idle = true;
                    break;
                }
                cpu_pause();
            }
            if (!idle)
                goto out;
        }
    } else {
        /* Per-4KiB-page physical translation: handles arbitrary scattered pages & mid-page starts!
         * Pre-translate ALL chunks before touching Falcon DMA so any refused page fails atomically. */
        uint64_t chunk_dma[20];
        uint32_t chunk_off[20];
        uint32_t chunk_len[20];
        uint32_t n_chunks = 0u;
        for (uint32_t off = 0u; off < (uint32_t)aligned_size; ) {
            if (n_chunks >= 20u)
                goto out;
            const uint8_t *p = buf + off;
            const uint32_t page_rem = (uint32_t)(4096u - ((uintptr_t)p & 0xFFFu));
            uint32_t clen = (uint32_t)aligned_size - off;
            if (clen > page_rem)
                clen = page_rem;
            if ((clen & 0xFFu) != 0u)
                goto out;
            uint64_t pdma = 0ull;
            if (!translate_dma_chunk(mmu, p, clen, &pdma) || (pdma & 0xFFull) != 0ull)
                goto out;
            chunk_dma[n_chunks] = pdma;
            chunk_off[n_chunks] = off;
            chunk_len[n_chunks] = clen;
            n_chunks++;
            off += clen;
        }
        /* Transfer chunks from last page down to page 0 so DMATRFBASE ends pointing to chunk 0. */
        for (uint32_t ci = n_chunks; ci > 0u; --ci) {
            const uint32_t c = ci - 1u;
            mmio_w32(reg_base,  (uint32_t)(chunk_dma[c] >> 8));
            mmio_w32(reg_base1, (uint32_t)(chunk_dma[c] >> 40));
            for (uint32_t inner = 0u; inner < chunk_len[c]; inner += 256u) {
                mmio_w32(reg_moffs,  mem_base + chunk_off[c] + inner);
                mmio_w32(reg_fboffs, inner);
                mmio_w32(reg_cmd,    cmd);
                bool idle = false;
                for (unsigned p = 0u; p < 10000u; ++p) {
                    const uint32_t st = mmio_r32(reg_cmd);
                    if (st == 0xFFFFFFFFu)
                        goto out;
                    if ((st & 0x00000002u) != 0u) {
                        idle = true;
                        break;
                    }
                    cpu_pause();
                }
                if (!idle)
                    goto out;
            }
        }
    }
    ok = true;

out:
    if (iova_handle != 0ull && dma_ops && dma_ops->unmap_dma) {
        dma_ops->unmap_dma(dma_ops->ctx, iova_handle);
        if (active_caps.dma_active_mappings > 0u)
            active_caps.dma_active_mappings--;
    }
    if (raw)
        free(raw);
    return ok;
}

static bool nv_fecs_dma_transfer(BareGpuMmuModel mmu, const uint8_t *src, size_t size,
                                 bool is_imem, uint32_t mem_base)
{
    return nv_falcon_dma_transfer(mmu, NV_PGRAPH_PRI_FECS_BASE, src, size, is_imem, mem_base);
}

/* Write a sequence of 32-bit words into Falcon DMEM via PIO port 0 (DMEMC=0x1C0 AINCW | DMEMD=0x1C4). */
static void nv_falcon_pio_wr_dmem(uint32_t falcon_base, uint32_t dmem_off,
                                  const uint32_t *words, uint32_t count)
{
    mmio_w32(falcon_base + 0x1C0u, 0x01000000u | (dmem_off & 0xFFFCu));
    for (uint32_t i = 0u; i < count; ++i)
        mmio_w32(falcon_base + 0x1C4u, words[i]);
}

/* Write a 256-byte-aligned code region into Falcon IMEM via PIO port 0 (IMEMC/IMEMT/IMEMD). */
static void nv_falcon_pio_wr_imem(uint32_t falcon_base, uint32_t imem_off, uint32_t start_tag,
                                  const uint8_t *code, uint32_t code_bytes, bool secure)
{
    mmio_w32(falcon_base + 0x180u, 0x01000000u | (secure ? (1u << 28) : 0u) | (imem_off & 0xFFFCu));
    for (uint32_t off = 0u; off < code_bytes; off += 4u) {
        if ((off & 0xFFu) == 0u)
            mmio_w32(falcon_base + 0x188u, start_tag + (off >> 8));
        mmio_w32(falcon_base + 0x184u, nv_gsp_get32(code + off));
    }
}

/* Write a byte buffer into GPU VRAM/INST via NV_PBUS_BAR0_WINDOW (0x1700) + PRAMIN (0x700000). */
static void nv_pramin_write_vram(uint64_t vram_addr, const uint8_t *src, size_t bytes)
{
    const uint32_t saved_win = mmio_r32(NV_PBUS_BAR0_WINDOW);
    size_t done = 0u;
    while (done < bytes) {
        const uint64_t cur = vram_addr + (uint64_t)done;
        const uint64_t win_base = cur & ~0xFFFFull; /* 64 KiB granularity */
        const uint32_t win_off  = (uint32_t)(cur - win_base);
        size_t chunk = bytes - done;
        if (chunk > (size_t)(0x100000u - win_off))
            chunk = (size_t)(0x100000u - win_off);
        mmio_w32(NV_PBUS_BAR0_WINDOW, (uint32_t)(win_base >> 16));
        for (size_t i = 0u; i < chunk; i += 4u)
            mmio_w32(NV_PRAMIN_BASE + win_off + (uint32_t)i, nv_gsp_get32(src + done + i));
        done += chunk;
    }
    mmio_w32(NV_PBUS_BAR0_WINDOW, saved_win);
}

/* Query usable GPU VRAM top for persistent INST/VRAM WPR allocation (gm200_acr_wpr_alloc / gp102_acr_wpr_alloc). */
static bool nv_query_vram_workspace(uint64_t *out_workspace)
{
    uint64_t fb_bytes = 0ull;
    const uint32_t range = mmio_r32(NV_PFB_LOCAL_MEMORY_RANGE);
    if (range != 0u && range != 0xFFFFFFFFu) {
        const uint32_t mag = (range >> 4) & 63u;
        const uint32_t sh  = (range & 15u) + 20u;
        if (mag != 0u && sh < 40u) {
            fb_bytes = (uint64_t)mag << sh;
            if (range & (1u << 30))
                fb_bytes = (fb_bytes / 16ull) * 15ull;
        }
    }
    if (fb_bytes == 0ull) {
        const uint32_t cstatus = mmio_r32(NV_PFB_CSTATUS);
        if (cstatus != 0u && cstatus != 0xFFFFFFFFu)
            fb_bytes = (uint64_t)(cstatus & 0xFFFFu) << 20;
    }
    const uint64_t mib = 1ull << 20;
    if (fb_bytes < 16ull * mib || fb_bytes > (1ull << 40))
        return false;
    const uint32_t vga_ws = mmio_r32(NV_PDISP_VGA_WORKSPACE_BASE);
    if (vga_ws == 0xFFFFFFFFu)
        return false;
    const uint64_t top_rsvd = fb_bytes - mib;
    const uint64_t workspace = (vga_ws & 8u) ? ((uint64_t)(vga_ws >> 8) << 16) : top_rsvd;
    if (workspace < 4ull * mib || workspace > fb_bytes || (workspace & 0xFFFull) != 0ull)
        return false;
    *out_workspace = workspace;
    return true;
}

/* Bind active GPU instance block to a Falcon per Linux v6.14 falcon614-gm200.c:123-138,255-281:
 *   1. Enable context bind interface (0x048 |= 1), clear 0x604[2:0] (DMAIDX_VIRT), write 0x054 (SYS_COH|VALID),
 *      trigger 0x090 |= 0x10000 & 0x0a4 |= 8.
 *   2. Poll bind_stat == 5 (requiring 0x008 & 8 interrupt on SEC2 where bind_intr=true).
 *   3. Clear bind interrupt (0x004 |= 8), commit bind (0x058 |= 2), poll bind_stat == 0, flush TLB. */
static void gpu_delay_us(uint64_t);
static bool gp107_sec2_owned, gp107_copy_owned, gp107_wpr_locked;
static bool gp107_wpr_state(uint32_t expected_low)
{
    mmio_w32(NV_PFB_PRI_MMU_WPR_INFO, 2u);
    const uint32_t low = mmio_r32(NV_PFB_PRI_MMU_WPR_INFO);
    mmio_w32(NV_PFB_PRI_MMU_WPR_INFO, 3u);
    return low == expected_low && mmio_r32(NV_PFB_PRI_MMU_WPR_INFO) == 3u;
}

/* The graphics security controller on GP107 has a distinct aperture.
 * Translate only ACR register accesses, leaving GSP boot untouched. */
static uint32_t nv_acr_reg(uint32_t reg)
{
    return active_caps.profile.fw_chip == BARE_GPU_FW_CHIP_NV_GP107 ? reg - NV_PSEC_FALCON_BASE + 0x87000u
                                                                    : reg;
}

static bool gp107_enable_engines(void)
{
    unsigned type = ~0u, data = 0, enable = 0, sec2 = 0, gr = 0;
    for (unsigned j = 0; j < 64; ++j) {
        uint32_t w = mmio_r32(0x22700 + 4 * j);
        if (!(w & 3)) continue;
        if ((w & 3) == 1) data = w;
        if ((w & 3) == 2) enable = w;
        if ((w & 3) == 3) type = (w & 0x7ffffffc) >> 2;
        if (w >> 31) continue;
        if (type == 0 && (data & 0xfff000) == 0x400000 && (enable & 4) && ((enable >> 9) & 31) == 12) ++gr;
        if (type == 13) {
            if ((data & 0xfff000) != 0x87000 || !(enable & 4) || ((enable >> 9) & 31) != 14) return false;
            ++sec2;
        }
        type = ~0u;
        enable = data = 0;
    }
    const unsigned pmc = mmio_r32(0x200);
    if (sec2 != 1 || gr != 1 || (pmc & 0x5000) || mmio_r32(0x87100) != 0x10 || mmio_r32(0x873c0) ||
        gp107_sec2_owned)
        return false;
    mmio_w32(0x873c0, 1);
    gpu_delay_us(10);
    mmio_w32(0x873c0, 0);
    mmio_w32(0x200, pmc | 0x5000);
    gp107_sec2_owned = true;
    if (mmio_r32(0x200) != (pmc | 0x5000)) return false;
    mmio_w32(0x87040, mmio_r32(0x87040));
    gpu_delay_us(10000);
    if (mmio_r32(0x8710c) & 6) return false;
    mmio_w32(0x87084, mmio_r32(0));
    return true;
}

static bool gp107_disable_engines(void)
{
    if (!gp107_sec2_owned) return false;
    if (gp107_copy_owned) {
        mmio_w32(0x200, mmio_r32(0x200) & ~0xc0u);
        if (mmio_r32(0x200) & 0xc0u) return false;
        gp107_copy_owned = false;
    }
    mmio_w32(0x200, mmio_r32(0x200) & ~0x5000u);
    if (mmio_r32(0x200) & 0x5000u) return false;
    gp107_sec2_owned = false;
    return true;
}

static bool nv_acr_bind_falcon_inst(uint32_t falcon_base)
{
    if (active_nv_inst_dma == 0ull)
        return false;
    const bool bind_intr = (falcon_base == nv_acr_reg(NV_PSEC_FALCON_BASE));
    if (!bind_intr && active_caps.profile.fw_chip == BARE_GPU_FW_CHIP_NV_GP107) {
        static const uint32_t idx[] = {4, 0, 4, 5, 6};
        if (falcon_base != NV_PPWR_FALCON_BASE || (active_nv_inst_dma >> 40)) return false;
        mmio_w32(falcon_base + 0x048u, mmio_r32(falcon_base + 0x048u) | 1u);
        for (unsigned j = 0; j < 5; ++j)
            mmio_w32(falcon_base + 0xe00 + 4 * j, idx[j]);
        mmio_w32(falcon_base + 0x090, mmio_r32(falcon_base + 0x090) | 0x10000);
        mmio_w32(falcon_base + 0x480, (1u << 30) | (2u << 28) | (uint32_t)(active_nv_inst_dma >> 12));
    } else {
        mmio_w32(falcon_base + 0x048u, mmio_r32(falcon_base + 0x048u) | 0x00000001u);
        mmio_w32(falcon_base + 0x604u, mmio_r32(falcon_base + 0x604u) & ~0x00000007u);
        const uint32_t inst_val =
            (1u << 30) | (2u << 28) | ((uint32_t)(active_nv_inst_dma >> 12) & 0x0FFFFFFFu);
        mmio_w32(falcon_base + 0x054u, inst_val);
        mmio_w32(falcon_base + 0x090u, mmio_r32(falcon_base + 0x090u) | 0x00010000u);
        mmio_w32(falcon_base + 0x0A4u, mmio_r32(falcon_base + 0x0A4u) | 0x00000008u);
    }

    bool reached5 = false;
    for (unsigned p = 0u; p < 10000u; ++p) {
        if (bind_intr && (mmio_r32(falcon_base + 0x008u) & 0x00000008u) == 0u) {
            cpu_pause();
            continue;
        }
        if (((mmio_r32(falcon_base + 0x0DCu) >> 12) & 7u) == 5u) {
            reached5 = true;
            break;
        }
        cpu_pause();
    }
    if (!reached5)
        return false;

    mmio_w32(falcon_base + 0x004u, mmio_r32(falcon_base + 0x004u) | 0x00000008u);
    mmio_w32(falcon_base + 0x058u, mmio_r32(falcon_base + 0x058u) | 0x00000002u);

    for (unsigned p = 0u; p < 10000u; ++p) {
        if (((mmio_r32(falcon_base + 0x0DCu) >> 12) & 7u) == 0u) {
            mmio_w32(NV_PFB_PRI_MMU_INVALIDATE, 0x80000001u);
            return true;
        }
        cpu_pause();
    }
    return false;
}

/* Execute one signed HS ACR Falcon binary (load or unload) via real GPU VA mapping (ctx_dma=FALCON_DMAIDX_VIRT=1)
 * in nv_mmu_pd/pt per falcon614-gm200.c:218-304 & falcon614-base.c:273-275:
 *   - Places HS BL in physical IMEM at (code_limit - boot_size) from HWCFG (0x108), tagged at start_tag.
 *   - Writes initial sentinel 0xCAFEBEEF to MAILBOX0, boots at start_tag<<8, waits for CPUCTL HALTED (0x10),
 *     verifies MAILBOX0 == mbox0_ok (0 for load / v0 unload; 0x1D for v1 unload), and clears irqsclr (0x10). */
static bool nv_acr_run_hs_falcon(BareGpuMmuModel mmu, const BareGpuProfile *prof,
                                 uint32_t hs_base,
                                 const BareGpuFwParsed *acr_bl, const BareGpuFwParsed *acr_hs,
                                 bool patch_acr_desc, bool is_v1,
                                 uint64_t wpr_start, uint64_t wpr_end, uint64_t shadow_start,
                                 uint32_t mbox0_ok, bool use_v2_bld)
{
    if (!acr_bl || !acr_bl->valid || !acr_hs || !acr_hs->valid || !active_caps.hw_mmu_programmed)
        return false;
    BareGpuNvFlcnBlInfo acr_bl_info;
    BareGpuNvHsInfo hs_info;
    if (!bare_gpu_fw_parse_nv_flcn_bl(acr_bl->image, acr_bl->image_bytes, &acr_bl_info) ||
        !bare_gpu_fw_parse_nv_acr_hs(acr_hs->image, acr_hs->image_bytes, &hs_info))
        return false;
    if (patch_acr_desc && hs_info.dmem_bytes < (is_v1 ? 0x260u : 0x240u))
        return false;

    const size_t hs_map_bytes = ((size_t)hs_info.payload_bytes + 4095u) & ~(size_t)4095u;
    const uint32_t hs_pages   = (uint32_t)(hs_map_bytes >> 12);
    if (hs_pages == 0u || hs_pages > GPU_VA_ACR_HS_MAX_PAGES)
        return false;

    void *raw_hs = malloc(hs_map_bytes + 4096u);
    if (!raw_hs)
        return false;
    uint8_t *hs_buf = (uint8_t *)(((uintptr_t)raw_hs + 4095u) & ~(uintptr_t)4095u);
    zero_bytes(hs_buf, hs_map_bytes);

    for (uint32_t i = 0u; i < hs_info.payload_bytes; ++i)
        hs_buf[i] = acr_hs->image[hs_info.payload_offset + i];
    uint8_t *hs_dmem = hs_buf + hs_info.dmem_off;
    for (uint32_t i = 0u; i < hs_info.sig_prod_bytes; ++i)
        hs_dmem[hs_info.patch_dmem_off + i] = acr_hs->image[hs_info.sig_prod_offset + i];

    if (patch_acr_desc) {
        if (is_v1) {
            /* struct flcn_acr_desc_v1 (nouveau nvfw/acr.h:208-225) */
            nv_gsp_put32(hs_dmem + 0x210u, 1u); /* wpr_region_id */
            nv_gsp_put32(hs_dmem + 0x21Cu, 2u); /* regions.no_regions */
            nv_gsp_put32(hs_dmem + 0x220u, (uint32_t)(wpr_start >> 8));
            nv_gsp_put32(hs_dmem + 0x224u, (uint32_t)(wpr_end >> 8));
            nv_gsp_put32(hs_dmem + 0x228u, 1u);   /* region_id */
            nv_gsp_put32(hs_dmem + 0x22Cu, 0xFu); /* read_mask */
            nv_gsp_put32(hs_dmem + 0x230u, 0xCu); /* write_mask */
            nv_gsp_put32(hs_dmem + 0x234u, 0x2u); /* client_mask */
            nv_gsp_put32(hs_dmem + 0x238u, (uint32_t)(shadow_start >> 8));
        } else {
            /* struct flcn_acr_desc (nouveau nvfw/acr.h:177-195) */
            nv_gsp_put32(hs_dmem + 0x200u, 1u); /* wpr_region_id */
            nv_gsp_put32(hs_dmem + 0x20Cu, 2u); /* regions.no_regions */
            nv_gsp_put32(hs_dmem + 0x210u, (uint32_t)(wpr_start >> 8));
            nv_gsp_put32(hs_dmem + 0x214u, (uint32_t)(wpr_end >> 8));
            nv_gsp_put32(hs_dmem + 0x218u, 1u);   /* region_id */
            nv_gsp_put32(hs_dmem + 0x21Cu, 0xFu); /* read_mask */
            nv_gsp_put32(hs_dmem + 0x220u, 0xCu); /* write_mask */
            nv_gsp_put32(hs_dmem + 0x224u, 0x2u); /* client_mask */
        }
    }
    flush_dma_range(hs_buf, hs_map_bytes);

    const bool gp107 = prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107;
    const uint32_t hs_pg = GPU_VA_ACR_HS_PAGE + (gp107 && !patch_acr_desc ? GPU_VA_ACR_HS_MAX_PAGES : 0u);
    _Static_assert(GPU_VA_ACR_HS_PAGE + 2 * GPU_VA_ACR_HS_MAX_PAGES <= GPU_VA_RESIDENT0_PAGE,
                   "ACR mapping overlaps resident surface");
    bool running = false;
    bool mapped = false;
    bool ok = false;
    if (!map_buffer_pages(mmu, hs_pg, hs_buf, hs_pages))
        goto out;
    mapped = true;
    flush_hw_tlb(mmu, prof);
    if (gp107 && patch_acr_desc) {
        if (hs_base != 0x87000 || !gp107_enable_engines()) goto out;
    } else if (gp107) {
        const unsigned f = NV_PPWR_FALCON_BASE;
        if (hs_base != f || !gp107_sec2_owned || !nv_sec2_unloaded || mmio_r32(f + 0x480) ||
            (mmio_r32(f + 0x48) & 3) || (mmio_r32(f + 0xdc) & 0x7000) || mmio_r32(f + 0x3c0))
            goto out;
        mmio_w32(f + 0x014, 0xffffffffu);
        mmio_w32(f + 0x3c0, 1);
        gpu_delay_us(10);
        mmio_w32(f + 0x3c0, 0);
        mmio_w32(f + 0x40, mmio_r32(f + 0x40));
        gpu_delay_us(10000);
        if (mmio_r32(f + 0x100) != 0x10 || (mmio_r32(f + 0x10c) & 6)) goto out;
        mmio_w32(f + 0x84, mmio_r32(0));
    }
    if (!nv_acr_bind_falcon_inst(hs_base))
        goto out;

    /* Wait for Falcon IMEM/DMEM memory scrubbing clear (gm200_flcn_reset_wait_mem_scrubbing) */
    bool scrub_done = false;
    for (unsigned p = 0u; p < 10000u; ++p) {
        const uint32_t dc = mmio_r32(hs_base + 0x10Cu);
        if (dc == 0xFFFFFFFFu)
            goto out;
        if ((dc & 0x6u) == 0u) {
            scrub_done = true;
            break;
        }
        cpu_pause();
    }
    if (!scrub_done)
        goto out;

    /* Read physical IMEM limit from Falcon HWCFG (0x108, falcon614-base.c:273-274):
     * HS bootloader loads into physical IMEM at (code_limit - boot_size), tagged at start_tag! */
    const uint32_t hwcfg = mmio_r32(hs_base + 0x108u);
    if (hwcfg == 0xFFFFFFFFu)
        goto out;
    const uint32_t code_limit = (hwcfg & 0x1FFu) << 8;
    if (code_limit < acr_bl_info.code_size || (code_limit - acr_bl_info.code_size) >= 0x10000u)
        goto out;
    const uint32_t imem_phys_off = code_limit - acr_bl_info.code_size;

    const uint64_t hs_gva = (uint64_t)hs_pg * 4096ull;
    const uint8_t *acr_bl_code = acr_bl->image + acr_bl_info.payload_offset + acr_bl_info.code_off;
    nv_falcon_pio_wr_imem(hs_base, imem_phys_off, acr_bl_info.start_tag,
                          acr_bl_code, acr_bl_info.code_size, false);

    uint32_t bld_words[22];
    zero_bytes(bld_words, sizeof(bld_words));
    uint8_t *bp = (uint8_t *)bld_words;
    /* Exact packed flcn_bl_dmem_desc_v1 (76B) / v2 (84B) with REAL GPU VA (ctx_dma=FALCON_DMAIDX_VIRT=1, engine614-falcon.h:10) */
    nv_gsp_put32(bp + 32u, 1u);
    nv_gsp_put64(bp + 36u, hs_gva);
    nv_gsp_put32(bp + 44u, hs_info.nonsec_off);
    nv_gsp_put32(bp + 48u, hs_info.nonsec_bytes);
    nv_gsp_put32(bp + 52u, hs_info.sec_off);
    nv_gsp_put32(bp + 56u, hs_info.sec_bytes);
    nv_gsp_put32(bp + 60u, 0u);
    nv_gsp_put64(bp + 64u, hs_gva + (uint64_t)hs_info.dmem_off);
    nv_gsp_put32(bp + 72u, hs_info.dmem_bytes);
    nv_falcon_pio_wr_dmem(hs_base, 0x0000u, bld_words, use_v2_bld ? 21u : 19u);

    /* Write initial sentinel 0xCAFEBEEF (falcon614-gm200.c:224) Ă˘â‚¬â€ť NEVER mbox0_ok! Ă˘â‚¬â€ť then STARTCPU! */
    mmio_w32(hs_base + 0x040u, 0xCAFEBEEFu);
    mmio_w32(hs_base + 0x104u, acr_bl_info.start_tag << 8);
    running = true;
    mmio_w32(hs_base + 0x100u, 0x00000002u); /* STARTCPU */

    bool hs_halted = false;
    const uint64_t start_us = gp107 ? bare_time_us() : 0;
    for (unsigned p = 0; p < (gp107 ? 40000000u : 100000u); ++p) {
        if (gp107 && bare_time_us() - start_us >= 2000000ull) break;
        const uint32_t ctl = mmio_r32(hs_base + 0x100u);
        if (ctl == 0xFFFFFFFFu)
            goto out;
        if ((ctl & 0x10u) != 0u) { /* CPUCTL_HALTED */
            hs_halted = true;
            break;
        }
        cpu_pause();
    }
    running = !hs_halted;
    if (hs_halted && mmio_r32(hs_base + 0x040u) == mbox0_ok)
        ok = true;
    mmio_w32(hs_base + 0x004u, 0x00000010u); /* irqsclr = 0x10 (gm200_flcn_fw_boot) */

out:
    /* A timed out Falcon may still be reading its image. Retain the DMA
     * mapping and backing storage until the hardware has been reset. */
    if (running && gp107) {
        nv_acr_shutdown_unverified = true;
        return false;
    }
    if (gp107 && gp107_sec2_owned && !ok && patch_acr_desc) {
        mmio_w32(0x87048, mmio_r32(0x87048) & ~3u);
        if (!gp107_disable_engines()) {
            nv_acr_shutdown_unverified = true;
            return false;
        }
    }
    if (mapped) {
        clear_pte_range(mmu, hs_pg, hs_pages);
        flush_hw_tlb(mmu, prof);
    }
    free(raw_hs);
    return ok;
}

static void nv_sec2_emem_read(uint32_t emem_off, uint32_t *dst, uint32_t dwords)
{
    mmio_w32(nv_acr_reg(NV_PSEC_EMEMC0), (1u << 25) | (emem_off & 0xFFFCu)); /* AINCR */
    for (uint32_t i = 0u; i < dwords; ++i)
        dst[i] = mmio_r32(nv_acr_reg(NV_PSEC_EMEMD0));
}

static void nv_sec2_emem_write(uint32_t emem_off, const uint32_t *src, uint32_t dwords)
{
    mmio_w32(nv_acr_reg(NV_PSEC_EMEMC0), (1u << 24) | (emem_off & 0xFFFCu)); /* AINCW */
    for (uint32_t i = 0u; i < dwords; ++i)
        mmio_w32(nv_acr_reg(NV_PSEC_EMEMD0), src[i]);
}

/* Like Nouveau nvkm_falcon_v1_start, use CPUCTL_ALIAS when bit 6
 * selects it after authentication. Never act on an absent register. */
static bool nv_start_authenticated_falcon(uint32_t cpuctl)
{
    const uint32_t state = mmio_r32(cpuctl);
    if (state == 0xffffffffu)
        return false;
    mmio_w32(cpuctl + ((state & 0x40u) ? 0x30u : 0u), 2u);
    return true;
}

/* Receive SEC2 RTOS INIT message (gp102_sec2_initmsg, exact 32-byte struct nv_sec2_init_msg)
 * and bootstrap LS FECS (2) & GPCCS (3) via NV_SEC2_UNIT_ACR / NV_SEC2_ACR_CMD_BOOTSTRAP_FALCON
 * (16B cmd/reply, ctrl_flags = CMD_FLAGS_STATUS|CMD_FLAGS_INTR = 3, sec2614-gp102.c & falcon614-cmdq.c). */
static bool nv_sec2_rtos_init_and_bootstrap(void)
{
    /* 1. Wait for SEC2 RTOS 32-byte INIT message in MSGQ (0x084A30 head != 0x084A34 tail) */
    uint32_t mhead = 0u, mtail = 0u;
    bool got_init = false;
    for (unsigned p = 0u; p < 100000u; ++p) {
        mhead = mmio_r32(nv_acr_reg(NV_PSEC_MSGQ_HEAD));
        mtail = mmio_r32(nv_acr_reg(NV_PSEC_MSGQ_TAIL));
        if (mhead == 0xFFFFFFFFu || mtail == 0xFFFFFFFFu)
            return false;
        /* SEC2 can publish the tail before the head. Neither queue pointer
         * can be zero in the EMEM aperture. Keep the bounded wait. */
        if (mhead && mtail && mhead != mtail) {
            got_init = true;
            break;
        }
        cpu_pause();
    }
    if (!got_init || (mtail & 3u) != 0u || (mhead & 3u) != 0u ||
        mtail < 0x01000000u || mhead > 0x01010000u || mhead < mtail || (mhead - mtail) < 32u)
        return false;

    uint32_t init_dw[8];
    zero_bytes(init_dw, sizeof(init_dw));
    nv_sec2_emem_read(mtail - 0x01000000u, init_dw, 8u); /* exact sizeof(struct nv_sec2_init_msg) == 32 B */
    const uint8_t *im = (const uint8_t *)init_dw;
    const uint8_t unit_id  = im[0];
    const uint8_t msg_size = im[1];
    const uint8_t msg_type = im[4];
    const uint8_t num_q    = im[5];
    if (unit_id != 0x01u /* NV_SEC2_UNIT_INIT */ || msg_size != 32u || (mhead - mtail) < (uint32_t)msg_size ||
        msg_type != 0x00u || num_q < 2u)
        return false;

    uint32_t cmdq_off = 0u, cmdq_sz = 0u, msgq_off = 0u, msgq_sz = 0u;
    uint8_t cmdq_idx = 0xFFu, msgq_idx = 0xFFu;
    for (unsigned q = 0u; q < 2u; ++q) {
        const uint8_t *qi = im + 8u + q * 8u;
        const uint32_t qoff = nv_gsp_get32(qi + 0u);
        const uint16_t qsz  = (uint16_t)((uint32_t)qi[4] | ((uint32_t)qi[5] << 8));
        const uint8_t  qidx = qi[6];
        const uint8_t  qid  = qi[7];
        if (qid == 0u) { cmdq_off = qoff; cmdq_sz = qsz; cmdq_idx = qidx; }
        else if (qid == 1u) { msgq_off = qoff; msgq_sz = qsz; msgq_idx = qidx; }
    }
    if (cmdq_idx > 3u || msgq_idx > 3u ||
        cmdq_off < 0x01000000u || msgq_off < 0x01000000u ||
        cmdq_sz < 32u || msgq_sz < 32u || (cmdq_off & 3u) != 0u || (msgq_off & 3u) != 0u ||
        (cmdq_off - 0x01000000u) + cmdq_sz > 0x10000u ||
        (msgq_off - 0x01000000u) + msgq_sz > 0x10000u ||
        !(cmdq_off + cmdq_sz <= msgq_off || msgq_off + msgq_sz <= cmdq_off))
        return false;
    mmio_w32(nv_acr_reg(NV_PSEC_MSGQ_TAIL) + (uint32_t)msgq_idx * 8u, mtail + 32u);
    mmio_w32(nv_acr_reg(NV_PSEC_FALCON_BASE) + 0x004u, 0x40u); /* consumed INIT */
    nv_sec2_cmdq_off = cmdq_off;
    nv_sec2_cmdq_sz  = (cmdq_sz & 0xFFFFu) | ((uint32_t)cmdq_idx << 16);
    nv_sec2_msgq_off = msgq_off;
    nv_sec2_msgq_sz  = (msgq_sz & 0xFFFFu) | ((uint32_t)msgq_idx << 16);
    nv_sec2_seq      = 0u;

    const uint32_t cmdq_head_reg = nv_acr_reg(NV_PSEC_QUEUE_HEAD0) + (uint32_t)cmdq_idx * 8u;
    const uint32_t cmdq_tail_reg = nv_acr_reg(NV_PSEC_QUEUE_TAIL0) + (uint32_t)cmdq_idx * 8u;
    const uint32_t msgq_head_reg = nv_acr_reg(NV_PSEC_MSGQ_HEAD) + (uint32_t)msgq_idx * 8u;
    const uint32_t msgq_tail_reg = nv_acr_reg(NV_PSEC_MSGQ_TAIL) + (uint32_t)msgq_idx * 8u;

    /* 2. Send NV_SEC2_ACR_CMD_BOOTSTRAP_FALCON for FECS (2) and GPCCS (3) and verify BOTH 16B replies */
    static const uint32_t targets[2] = { 2u, 3u };
    for (unsigned k = 0u; k < 2u; ++k) {
        const uint8_t seq = ++nv_sec2_seq;
        const uint32_t chead = mmio_r32(cmdq_head_reg);
        const uint32_t ctail = mmio_r32(cmdq_tail_reg);
        if (chead == 0xFFFFFFFFu || ctail == 0xFFFFFFFFu || (chead & 3u) != 0u || (ctail & 3u) != 0u ||
            chead < cmdq_off || chead >= cmdq_off + cmdq_sz ||
            ctail < cmdq_off || ctail >= cmdq_off + cmdq_sz)
            return false;
        /* Exact nvkm_falcon_cmdq_has_room() free-space check (falcon614-cmdq.c:34-47) */
        const uint32_t free_bytes = (chead >= ctail)
            ? ((cmdq_off + cmdq_sz > chead + 4u) ? (cmdq_off + cmdq_sz - chead - 4u) : 0u)
            : (ctail - chead - 1u);
        if (free_bytes < 16u || chead + 16u > cmdq_off + cmdq_sz)
            return false;
        uint32_t cmd[4];
        /* nv_sec2_acr_bootstrap_falcon_cmd (16 B): hdr{unit=8,size=16,ctrl_flags=STATUS|INTR(3),seq}, cmd_type=0, flags=0, fid */
        cmd[0] = 0x08u | (16u << 8) | (3u << 16) | ((uint32_t)seq << 24);
        cmd[1] = 0x00u; /* NV_SEC2_ACR_CMD_BOOTSTRAP_FALCON */
        cmd[2] = 0x00u; /* NV_SEC2_ACR_BOOTSTRAP_FALCON_FLAGS_RESET_YES */
        cmd[3] = targets[k];
        nv_sec2_emem_write(chead - 0x01000000u, cmd, 4u);
        uint32_t next_head = chead + 16u;
        if (next_head + 16u > cmdq_off + cmdq_sz)
            next_head = cmdq_off;
        mmio_w32(cmdq_head_reg, next_head);

        bool got_rep = false;
        for (unsigned p = 0u; p < 100000u; ++p) {
            mhead = mmio_r32(msgq_head_reg);
            mtail = mmio_r32(msgq_tail_reg);
            if (mhead == 0xFFFFFFFFu || mtail == 0xFFFFFFFFu)
                return false;
            if (mhead != mtail) {
                got_rep = true;
                break;
            }
            cpu_pause();
        }
        if (!got_rep || (mtail & 3u) != 0u || (mhead & 3u) != 0u ||
            mtail < msgq_off || mhead < mtail || (mhead - mtail) < 16u ||
            mtail + 16u > msgq_off + msgq_sz)
            return false;
        uint32_t rep[4];
        nv_sec2_emem_read(mtail - 0x01000000u, rep, 4u);
        mmio_w32(msgq_tail_reg, mtail + 16u);
        mmio_w32(nv_acr_reg(NV_PSEC_FALCON_BASE) + 0x004u, 0x40u); /* consumed reply */
        const uint8_t rep_unit = (uint8_t)(rep[0] & 0xFFu);
        const uint8_t rep_sz   = (uint8_t)((rep[0] >> 8) & 0xFFu);
        const uint8_t rep_seq  = (uint8_t)((rep[0] >> 24) & 0xFFu);
        const uint8_t rep_type = (uint8_t)(rep[1] & 0xFFu);
        const uint32_t rep_err = rep[2];
        const uint32_t rep_fid = rep[3];
        if (rep_unit != 0x08u || rep_sz != 16u || rep_seq != seq || rep_type != 0x00u ||
            rep_err != 0u || rep_fid != targets[k])
            return false;
    }
    return true;
}

/* Query one external FECS image size via NV_PGRAPH_PRI_FECS_METHOD_DATA/PUSH (gr614-gf100.c:924-970):
 * Clears MB0=0, writes DATA=0, pushes method (0x10=main, 0x16=zcull, 0x25=pm), and waits for fresh valid size! */
static bool nv_fecs_discover_size(uint32_t method, uint32_t *out_size)
{
    mmio_w32(NV_PGRAPH_PRI_FECS_CTXSW_MB0, 0u);
    mmio_w32(NV_PGRAPH_PRI_FECS_METHOD_DATA, 0u);
    mmio_w32(NV_PGRAPH_PRI_FECS_METHOD_PUSH, method);
    for (unsigned p = 0u; p < 100000u; ++p) {
        const uint32_t sz = mmio_r32(NV_PGRAPH_PRI_FECS_CTXSW_MB0);
        if (sz == 0xFFFFFFFFu)
            return false;
        if (sz != 0u) {
            if (sz > 0x04000000u) /* Reject error codes / absurd >64 MiB sizes */
                return false;
            *out_size = sz;
            return true;
        }
        cpu_pause();
    }
    return false;
}

/* Unload active HS ACR & unlock WPR1 on S3 suspend or teardown per acr614-base.c:75-86 & gp102_acr_unload_fwif. */
static bool nv_acr_unload(BareGpuMmuModel mmu, const BareGpuProfile *prof)
{
    if (!nv_acr_active)
        return true;
    const bool is_v1 = nv_acr_is_v1;
    const bool use_v2_bld = nv_acr_use_v2_bld;
    bool ok = true;

    const uint32_t cmdq_sz  = nv_sec2_cmdq_sz & 0xFFFFu;
    const uint32_t cmdq_idx = (nv_sec2_cmdq_sz >> 16) & 3u;
    const uint32_t msgq_sz  = nv_sec2_msgq_sz & 0xFFFFu;
    const uint32_t msgq_idx = (nv_sec2_msgq_sz >> 16) & 3u;
    if (is_v1 && !nv_sec2_unloaded && nv_sec2_cmdq_off >= 0x01000000u && cmdq_sz >= 32u) {
        /* Exact 4-byte nvfw_falcon_cmd UNLOAD using preserved queue indices (sec2614-base.c:46-63) */
        const uint32_t cmdq_head_reg = nv_acr_reg(NV_PSEC_QUEUE_HEAD0) + cmdq_idx * 8u;
        const uint32_t msgq_head_reg = nv_acr_reg(NV_PSEC_MSGQ_HEAD) + msgq_idx * 8u;
        const uint32_t msgq_tail_reg = nv_acr_reg(NV_PSEC_MSGQ_TAIL) + msgq_idx * 8u;
        const uint32_t chead = mmio_r32(cmdq_head_reg);
        if (chead != 0xFFFFFFFFu && chead >= nv_sec2_cmdq_off && chead + 4u <= nv_sec2_cmdq_off + cmdq_sz) {
            const uint8_t seq = ++nv_sec2_seq;
            const uint32_t ucmd = 0x06u | (4u << 8) | (3u << 16) | ((uint32_t)seq << 24);
            nv_sec2_emem_write(chead - 0x01000000u, &ucmd, 1u);
            uint32_t nh = chead + 4u;
            if (nh + 4u > nv_sec2_cmdq_off + cmdq_sz) nh = nv_sec2_cmdq_off;
            mmio_w32(cmdq_head_reg, nh);
            bool unload_acked = false;
            for (unsigned p = 0u; p < 100000u; ++p) {
                const uint32_t mh = mmio_r32(msgq_head_reg);
                const uint32_t mt = mmio_r32(msgq_tail_reg);
                if (mh == 0xFFFFFFFFu || mt == 0xFFFFFFFFu) break;
                if (mh != mt && mt >= nv_sec2_msgq_off && mh >= mt && (mh - mt) >= 4u &&
                    mt + 4u <= nv_sec2_msgq_off + msgq_sz) {
                    uint32_t urep = 0u;
                    nv_sec2_emem_read(mt - 0x01000000u, &urep, 1u);
                    mmio_w32(msgq_tail_reg, mt + 4u);
                    if ((urep & 0xFFu) == 0x06u && ((urep >> 8) & 0xFFu) == 4u && ((urep >> 24) & 0xFFu) == seq)
                        unload_acked = true;
                    break;
                }
                cpu_pause();
            }
            bool sec2_halted = false;
            for (unsigned p = 0u; p < 100000u; ++p) {
                const uint32_t ctl = mmio_r32(nv_acr_reg(NV_PSEC_FALCON_CPUCTL));
                if (ctl == 0xFFFFFFFFu) break;
                if ((ctl & 0x10u) != 0u) { sec2_halted = true; break; }
                cpu_pause();
            }
            if (!unload_acked || !sec2_halted)
                return false; /* Preserve nv_acr_active & SEC2 queue state for safe retry! */
            nv_sec2_unloaded = true;
        } else {
            return false;
        }
    }

    const BareGpuFwParsed *unload_bl = &registered_fw[is_v1 ? BARE_GPU_FW_NV_ACR_UNLOAD_BL : BARE_GPU_FW_NV_ACR_BL];
    const BareGpuFwParsed *unload_hs = &registered_fw[BARE_GPU_FW_NV_ACR_UNLOAD];
    if (!nv_acr_run_hs_falcon(mmu, prof, NV_PPWR_FALCON_BASE, unload_bl, unload_hs,
                              false, is_v1, 0ull, 0ull, 0ull, is_v1 ? 0x1Du : 0u, use_v2_bld))
        ok = false;

    /* Verify WPR1 is actually unlocked after HS ACR unload (NV_PFB_PRI_MMU_WPR_INFO sel 2 == 0) */
    mmio_w32(NV_PFB_PRI_MMU_WPR_INFO, 2u);
    if (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107) {
        if (!gp107_wpr_locked || !nv_sec2_unloaded || !gp107_sec2_owned || !gp107_wpr_state(0x00fffe02u))
            return false;
    } else if ((mmio_r32(NV_PFB_PRI_MMU_WPR_INFO) & 0xFFFFFF00u) != 0u)
        ok = false;

    if (!ok)
        return false; /* Keep nv_acr_active & SEC2 state intact until WPR1 unlock is confirmed! */

    if (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107) {
        if (mmio_r32(0x10a100) != 0x10 || !(mmio_r32(0x87100) & 0x10) || mmio_r32(0x800000) ||
            mmio_r32(0x800004) || mmio_r32(0x10a3c0) || mmio_r32(0x873c0))
            return false;
        for (unsigned j = 0; j < 2; ++j) {
            unsigned f = j ? 0x87000 : 0x10a000;
            mmio_w32(f + 0x48, mmio_r32(f + 0x48) & ~3u);
            mmio_w32(f + 0x14, 0xffffffffu);
            mmio_w32(f + 0x3c0, 1);
            gpu_delay_us(10);
            mmio_w32(f + 0x3c0, 0);
            mmio_w32(f + 0x40, mmio_r32(f + 0x40));
            gpu_delay_us(10000);
            if (mmio_r32(f + 0x10c) & 6) return false;
        }
        if (!gp107_disable_engines()) return false;
        gp107_wpr_locked = false;
    }
    nv_acr_active = false;
    nv_sec2_unloaded = false;
    nv_sec2_cmdq_off = 0u;
    nv_sec2_cmdq_sz = 0u;
    nv_sec2_msgq_off = 0u;
    nv_sec2_msgq_sz = 0u;
    return true;
}

/* Genuine Linux v6.14 HS ACR / LS WPR bootstrap for signed Maxwell2/Pascal/Volta (GM200..GV100)
 * per drivers/gpu/drm/nouveau/nvkm/subdev/acr/{base,gm200,gp102,gp108,gv100}.c,
 * engine/sec2/{gp102,gp108}.c, and engine/gr/{gf100,gm200,gp108}.c:
 *   - Reserves persistent 256 KiB (v0) or 512 KiB shadow+WPR (v1) in GPU VRAM/INST via PRAMIN (0x1700/0x700000).
 *   - Builds exact WPR image: flcn_bl_dmem_desc_v1/v2 for FECS (fid=2) & GPCCS (fid=3, FORCE_PRIV_LOAD=8),
 *     plus LS SEC2 RTOS (fid=7, lazy=0; FECS/GPCCS lazy=1) on GP102..GV100!
 *   - Executes HS ACR load via real mapped GPU VA (GPU_VA_ACR_HS_PAGE, ctx_dma=VIRT) in nv_mmu_pd/pt.
 *   - Strictly verifies exact lock_start == wpr_start AND lock_limit == wpr_end (both bounds!).
 *   - On GP102..GV100, receives SEC2 RTOS INIT + sends/verifies BOOTSTRAP_FALCON(FECS) & BOOTSTRAP_FALCON(GPCCS).
 *   - Starts GPCCS & FECS, verifies bit 0 in 0x409800, sets watchdog 0x21, and discovers main/ZCULL/PM context
 *     sizes via external FECS methods 0x10, 0x16, and 0x25 (gr614-gf100.c:924-970,1786-1814)! */
static bool gr_idle(void)
{
    for (unsigned i = 0; i < 10000; i++) {
        (void)mmio_r32(0x400700);
        if (!(mmio_r32(0x40060c) & 1u)) return true;
        gpu_delay_us(1);
    }
    return false;
}
static bool gr_table(BareGpuFwKind kind)
{
    const BareGpuFwParsed *t = &registered_fw[kind];
    const unsigned step = kind == BARE_GPU_FW_NV_GR_NONCTX ? 2 : 3;
    if (!t->valid || !t->image || !t->image_bytes || t->image_bytes % (step * 4u) ||
        ((uintptr_t)t->image & 3) ||
        !bare_gpu_fw_verify_chip_digest(kind, BARE_GPU_NV_PASCAL, BARE_GPU_FW_CHIP_NV_GP107, t->sha256, true))
        return false;
    const uint32_t *p = (const uint32_t *)t->image;
    for (unsigned i = 0; i < t->image_bytes / 4; i += step)
        if (p[i] < 0x400000 || p[i] >= 0x41c000 || (p[i] & 3) || (step == 3 && p[i + 1])) return false;
    for (unsigned i = 0; i < t->image_bytes / 4; i += step)
        mmio_w32(p[i], p[i + step - 1]);
    return gr_idle();
}
static bool gr_setup(void)
{
    if (!gr_mapped || !gp107_wpr_locked || (mmio_r32(0x409604) & 31) != 2 || (mmio_r32(0x12006c) & 15) != 4 ||
        mmio_r32(0x409b00) || !gr_idle())
        return false;
    unsigned pes = 0;
    for (unsigned i = 0; i < 2; i++) {
        unsigned g = 0x500000 + i * 0x8000;
        if ((mmio_r32(g + 0x2608) & 255) != 3 || mmio_r32(g + 0xc30) != 7) return false;
        pes |= (mmio_r32(g + 0xc50) & 15) << (4 * i);
    }
    const unsigned fifo = mmio_r32(0x400500);
    mmio_w32(0x400500, fifo & ~0x10001u);
    mmio_w32(0x418880, mmio_r32(0x100c80) & 0xf0001fffu);
    mmio_w32(0x418890, 0);
    mmio_w32(0x418894, 0);
    mmio_w32(0x4188b4, mmio_r32(0x100cc8));
    mmio_w32(0x4188b8, mmio_r32(0x100ccc));
    mmio_w32(0x4188b0, mmio_r32(0x100cc4));
    if (!gr_table(BARE_GPU_FW_NV_GR_NONCTX)) {
        mmio_w32(0x400500, fifo);
        return false;
    }
    mmio_w32(0x503018, 1);
    mmio_w32(0x418980, 0x221100);
    for (unsigned i = 0; i < 2; i++) {
        unsigned g = 0x500000 + i * 0x8000;
        mmio_w32(g + 0x914, 0x503);
        mmio_w32(g + 0x910, 0x40006);
        mmio_w32(g + 0x918, 0x155556);
    }
    mmio_w32(0x41bfd4, 0x155556);
    mmio_w32(0x4188ac, mmio_r32(0x100800));
    mmio_w32(0x41833c, mmio_r32(0x100804));
    mmio_w32(0x408850, (mmio_r32(0x408850) & ~15u) | 4);
    mmio_w32(0x408958, (mmio_r32(0x408958) & ~15u) | 4);
    mmio_w32(0x4181d0, pes);
    mmio_w32(0x400500, fifo | 0x10001u);
    return gr_idle();
}

static bool gr_pairs(BareGpuFwKind kind, unsigned count)
{
    const BareGpuFwParsed *f = &registered_fw[kind];
    return f->valid && f->image && !((uintptr_t)f->image & 3) && f->image_bytes == 8 * count &&
           bare_gpu_fw_verify_chip_digest(kind, BARE_GPU_NV_PASCAL, BARE_GPU_FW_CHIP_NV_GP107, f->sha256,
                                          true);
}
_Static_assert(0xb0000 + 6 * (0xc00 + 0xe94) * 32 < 511 * 4096, "attribute bounds");
static void gr_layout(void)
{
    const unsigned pool = (GR_BASE + 0x80000) >> 8, bundle = (GR_BASE + 0xa0000) >> 8,
                   attr = (GR_BASE + 0xb0000) >> 12;
    const unsigned bytes = (6 * (0xc00 + 0xe94) * 32 + 127) & ~127u;
    mmio_w32(0x40800c, pool);
    mmio_w32(0x408010, 0x8007d800);
    mmio_w32(0x419004, pool);
    mmio_w32(0x419008, 0);
    mmio_w32(0x408004, bundle);
    mmio_w32(0x408008, 0x80000030);
    mmio_w32(0x418e24, bundle);
    mmio_w32(0x418e28, 0x80000030);
    mmio_w32(0x4064c8, 0x1800300);
    mmio_w32(0x418810, 0x80000000 | attr);
    mmio_w32(0x419848, 0x10000000 | attr);
    mmio_w32(0x419c2c, 0x10000000 | attr);
    mmio_w32(0x419b00, attr);
    mmio_w32(0x419b04, 0x80000000 | (bytes >> 7));
    mmio_w32(0x405830, 0x540);
    mmio_w32(0x40585c, 0x800);
    mmio_w32(0x4064c4, 0x200ffff);
    for (unsigned i = 0; i < 2; i++) {
        unsigned g = 0x500000 + 0x8000 * i, p = g + 0x3000;
        mmio_w32(p + 0xc0, 3 * 0xe94);
        mmio_w32(g + 0xc44, 3 * 0x540);
        mmio_w32(p + 0xf4, 6 * 0xc00 + 3 * i * 0xe94);
        mmio_w32(p + 0xf0, 3 * 0x540);
        mmio_w32(p + 0xe4, 3 * 0x800);
        mmio_w32(p + 0xf8, 3 * i * 0xc00);
        mmio_w32(0x418ea0 + 4 * i, 3 * 0x540);
    }
    mmio_w32(0x4181e4, 256);
    mmio_w32(0x41befc, 256);
    static const unsigned flags[][2] = {{0x418c6c, 1},          {0x41980c, 16},        {0x41be08, 4},
                                        {0x4064c0, 0x80000000}, {0x405800, 0x8000000}, {0x419c00, 8}};
    for (unsigned i = 0; i < 6; i++)
        mmio_w32(flags[i][0], mmio_r32(flags[i][0]) | flags[i][1]);
    for (unsigned i = 0; i < 6; i++) {
        unsigned g = 0x500000 + 0x8000 * (i & 1), t = g + 0x4000 + 0x800 * (i / 2);
        mmio_w32(t + 0x698, i);
        mmio_w32(g + 0xc10 + 4 * (i / 2), i);
        mmio_w32(t + 0x88, i);
    }
    for (unsigned i = 0; i < 4; i++) {
        mmio_w32(0x405870 + i * 4, i ? 0 : 0x33);
        mmio_w32(0x406028 + i * 4, i ? 0 : 0x33);
    }
    mmio_w32(0x418bb8, 0x605);
    mmio_w32(0x4078bc, 0x605);
    mmio_w32(0x41bfd0, 0x8580605);
    mmio_w32(0x41bfe4, 285491472);
    for (unsigned i = 0; i < 6; i++) {
        unsigned v = i ? 0 : 0x2008020;
        mmio_w32(0x418b08 + 4 * i, v);
        mmio_w32(0x41bf00 + 4 * i, v);
        mmio_w32(0x40780c + 4 * i, v);
    }
    for (unsigned i = 0; i < 8; i++)
        mmio_w32(0x4064d0 + 4 * i, 0);
    mmio_w32(0x406500, 0);
    mmio_w32(0x405b00, 0x602);
    mmio_w32(0x4041c4, 63);
    mmio_w32(0x405b60, 0x11011000);
    mmio_w32(0x405b64, 0x1202);
    for (unsigned i = 0; i < 16; i++)
        mmio_w32(0x405ba0 + 4 * i, i == 0 ? 0x40200 : i == 1 ? 0x50301 : 0);
}
static bool gr_generate(unsigned instance)
{
    unsigned saved_words = 0;
    if (!gr_pairs(BARE_GPU_FW_NV_GR_BUNDLE_INIT, 960) || !gr_pairs(BARE_GPU_FW_NV_GR_METHOD_INIT, 1536))
        return false;
    const unsigned *b = (const unsigned *)registered_fw[BARE_GPU_FW_NV_GR_BUNDLE_INIT].image;
    const unsigned *m = (const unsigned *)registered_fw[BARE_GPU_FW_NV_GR_METHOD_INIT].image;
    gr_data[0][7] = 1;
    flush_dma_range(gr_data, 4096);
    if (!gr_table(BARE_GPU_FW_NV_GR_CTX) || !gr_idle()) return false;
    unsigned timeout = mmio_r32(0x404154);
    bool err = false;
    mmio_w32(0x404154, 0);
    gr_layout();
    if (!gr_idle()) err = true;
    if (!err) {
        mmio_w32(0x400208, 0x80000000);
        for (unsigned i = 0; i < 1920 && !err; i += 2) {
            if (!i || b[i + 1] != b[i - 1]) mmio_w32(0x400204, b[i + 1]);
            mmio_w32(0x400200, b[i]);
            if ((b[i] & 65535) == 0xe100 && !gr_idle()) err = true;
            for (unsigned j = 0; mmio_r32(0x400700) & 4; j++) {
                if (j >= 10000) {
                    err = true;
                    break;
                }
                gpu_delay_us(1);
            }
            if (mmio_r32(0x259c) || mmio_r32(0x400100)) err = true;
        }
        mmio_w32(0x400208, 0);
    }
    mmio_w32(0x404154, timeout);
    if (err) return false;
    for (unsigned i = 0; i < 3072; i += 2) {
        if (!i || m[i + 1] != m[i - 1]) mmio_w32(0x40448c, m[i + 1]);
        mmio_w32(0x404488, 0x80000000 | m[i]);
        if (mmio_r32(0x259c) || mmio_r32(0x400100)) return false;
    }
    mmio_w32(0x419a3c, mmio_r32(0x419a3c) & ~0x14u);
    if (!gr_idle() || mmio_r32(0x259c) || mmio_r32(0x400100)) return false;
    mmio_w32(0x409800, mmio_r32(0x409800) & ~3u);
    mmio_w32(0x409500, instance);
    mmio_w32(0x409504, 9);
    for (unsigned i = 0; i < 200000; i++) {
        unsigned r = mmio_r32(0x409800);
        if (r & 2) return false;
        if (r & 1) {
            mmio_w32(0x409b00, mmio_r32(0x409b00) & 0x7fffffffu);
            flush_dma_range(gr_data, 0x80000);
            for (unsigned j = 0; j < 0x80000 / 4; j++) {
                if (!((volatile unsigned *)gr_data)[j]) continue;
                if (j >= 0x66000 / 4) return false;
                saved_words++;
            }
            return saved_words > 16 && !mmio_r32(0x259c) && !mmio_r32(0x400100);
        }
        gpu_delay_us(5);
    }
    return false;
}
static bool gr_bind(unsigned instance)
{
    if (!gr_mapped || !gr_idle() || mmio_r32(0x409b00) & 0x80000000u || mmio_r32(0x259c) ||
        mmio_r32(0x400100))
        return false;
    nv_inst_block[0x210 / 4] = GR_BASE | 4u;
    nv_inst_block[0x214 / 4] = 0;
    flush_dma_range(nv_inst_block, 4096);
    mmio_w32(0x409800, mmio_r32(0x409800) & ~0x30u);
    mmio_w32(0x409500, instance);
    mmio_w32(0x409504, 3);
    for (unsigned i = 0; i < 20000; i++) {
        unsigned r = mmio_r32(0x409800);
        if (r & 0x20) return false;
        if (r & 0x10) return true;
        gpu_delay_us(5);
    }
    return false;
}
static bool nv_acr_ls_cold_boot(BareGpuMmuModel mmu, const BareGpuProfile *prof)
{
    const bool is_v1 = (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP102 ||
                        prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP104 ||
                        prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP106 ||
                        prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107 ||
                        prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP108 ||
                        prof->fw_chip == BARE_GPU_FW_CHIP_NV_GV100);
    const bool is_v0 = (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GM200 ||
                        prof->fw_chip == BARE_GPU_FW_CHIP_NV_GM206 ||
                        prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP100);
    if (!is_v0 && !is_v1)
        return false;
    const bool use_v2_bld = (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP108 ||
                             prof->fw_chip == BARE_GPU_FW_CHIP_NV_GV100);

    const BareGpuFwParsed *acr_bl    = &registered_fw[BARE_GPU_FW_NV_ACR_BL];
    const BareGpuFwParsed *acr_load  = &registered_fw[BARE_GPU_FW_NV_ACR_LOAD];
    const BareGpuFwParsed *acr_unl   = &registered_fw[BARE_GPU_FW_NV_ACR_UNLOAD];
    const BareGpuFwParsed *acr_unlbl = &registered_fw[is_v1 ? BARE_GPU_FW_NV_ACR_UNLOAD_BL : BARE_GPU_FW_NV_ACR_BL];
    const BareGpuFwParsed *ls_bl[2]   = { &registered_fw[BARE_GPU_FW_NV_FECS_BL],   &registered_fw[BARE_GPU_FW_NV_GPCCS_BL]   };
    const BareGpuFwParsed *ls_inst[2] = { &registered_fw[BARE_GPU_FW_NV_FECS_INST], &registered_fw[BARE_GPU_FW_NV_GPCCS_INST] };
    const BareGpuFwParsed *ls_data[2] = { &registered_fw[BARE_GPU_FW_NV_FECS_DATA], &registered_fw[BARE_GPU_FW_NV_GPCCS_DATA] };
    const BareGpuFwParsed *ls_sig[2]  = { &registered_fw[BARE_GPU_FW_NV_FECS_SIG],  &registered_fw[BARE_GPU_FW_NV_GPCCS_SIG]  };
    const BareGpuFwParsed *sec2_desc  = &registered_fw[BARE_GPU_FW_NV_SEC2_DESC];
    const BareGpuFwParsed *sec2_img   = &registered_fw[BARE_GPU_FW_NV_SEC2_IMAGE];
    const BareGpuFwParsed *sec2_sig   = &registered_fw[BARE_GPU_FW_NV_SEC2_SIG];
    const uint32_t ls_fids[2] = { 2u, 3u }; /* NVKM_ACR_LSF_FECS=2, NVKM_ACR_LSF_GPCCS=3 */
    const uint32_t want_sig_sz = is_v1 ? 192u : 76u;

    if (!acr_bl->valid || !acr_load->valid || !acr_unl->valid || !acr_unlbl->valid)
        return false;
    BareGpuNvFlcnBlInfo ls_bl_info[2];
    BareGpuNvLsDescInfo sec2_info;
    zero_bytes(&sec2_info, sizeof(sec2_info));
    for (unsigned k = 0u; k < 2u; ++k) {
        if (!ls_bl[k]->valid || !ls_inst[k]->valid || !ls_data[k]->valid || !ls_sig[k]->valid ||
            ls_sig[k]->image_bytes != want_sig_sz ||
            !bare_gpu_fw_parse_nv_flcn_bl(ls_bl[k]->image, ls_bl[k]->image_bytes, &ls_bl_info[k]))
            return false;
        /* Verify lsf_signature.b_prd_present != 0 and exact falcon_id (FECS=2, GPCCS=3) */
        if (nv_gsp_get32(ls_sig[k]->image + 64u) == 0u ||
            nv_gsp_get32(ls_sig[k]->image + 72u) != ls_fids[k])
            return false;
    }
    if (is_v1) {
        if (!sec2_desc->valid || !sec2_img->valid || !sec2_sig->valid ||
            sec2_sig->image_bytes != want_sig_sz ||
            !bare_gpu_fw_parse_nv_ls_desc(sec2_desc->image, sec2_desc->image_bytes, &sec2_info) ||
            nv_gsp_get32(sec2_sig->image + 64u) == 0u ||
            nv_gsp_get32(sec2_sig->image + 72u) != 7u /* NVKM_ACR_LSF_SEC2 */)
            return false;
        if ((uint64_t)sec2_info.app_start_offset + (uint64_t)sec2_info.app_resident_data_offset +
            (uint64_t)sec2_info.app_resident_data_size > (uint64_t)sec2_img->image_bytes)
            return false;
    }

    uint64_t workspace = 0ull;
    if (!nv_query_vram_workspace(&workspace))
        return false;
    const size_t wpr_region_bytes = 0x40000u; /* 256 KiB WPR1 region */
    const size_t wpr_alloc_bytes  = is_v1 ? (2u * wpr_region_bytes) : wpr_region_bytes;
    const uint64_t wpr_end      = nv_u64_down(workspace, (uint64_t)wpr_region_bytes);
    if (wpr_end < (uint64_t)wpr_alloc_bytes + 0x100000ull)
        return false;
    const uint64_t wpr_start    = wpr_end - (uint64_t)wpr_region_bytes;
    const uint64_t shadow_start = is_v1 ? (wpr_start - (uint64_t)wpr_region_bytes) : 0ull;
    const uint32_t owner_id     = is_v1 ? 7u : 0u; /* SEC2=7 (v1) or PMU=0 (v0) */

    /* Layout WPR1 exactly per gm200_acr_wpr_layout / gp102_acr_wpr_layout */
    const uint32_t wpr_hdr_sz = is_v1 ? 24u : 20u;
    const uint32_t lsb_hdr_sz = want_sig_sz + 48u;
    uint32_t off = 11u * wpr_hdr_sz;
    if (is_v1)
        off = ((off + 255u) & ~255u) + 0x100u; /* Shared sub-WPR header area */
    uint32_t off_lsb[3], off_img[3], off_bld[3], inst_al[2], data_al[2], img_sz[3];
    for (unsigned k = 0u; k < 2u; ++k) {
        off = (off + 255u) & ~255u;
        off_lsb[k] = off;
        off += lsb_hdr_sz;
        off = (off + 4095u) & ~4095u;
        off_img[k] = off;
        inst_al[k] = ((uint32_t)ls_inst[k]->image_bytes + 255u) & ~255u;
        data_al[k] = ((uint32_t)ls_data[k]->image_bytes + 255u) & ~255u;
        img_sz[k]  = ls_bl_info[k].code_size + inst_al[k] + data_al[k];
        off += img_sz[k];
        off = (off + 255u) & ~255u;
        off_bld[k] = off;
        off += 256u;
    }
    if (is_v1) {
        off = (off + 255u) & ~255u;
        off_lsb[2] = off;
        off += lsb_hdr_sz;
        off = (off + 4095u) & ~4095u;
        off_img[2] = off;
        img_sz[2]  = ((uint32_t)sec2_img->image_bytes + 255u) & ~255u;
        off += img_sz[2];
        off = (off + 255u) & ~255u;
        off_bld[2] = off;
        off += 256u;
    }
    if (off > wpr_region_bytes)
        return false;

    void *raw_wpr = malloc(wpr_alloc_bytes + 4096u);
    if (!raw_wpr)
        return false;
    uint8_t *wpr_buf = (uint8_t *)(((uintptr_t)raw_wpr + 4095u) & ~(uintptr_t)4095u);
    zero_bytes(wpr_buf, wpr_alloc_bytes);

    /* Populate WPR headers, LSB headers (with real signatures), [bl_code+inst+data] images, & flcn_bl_dmem_desc_v1/v2 */
    for (unsigned k = 0u; k < 2u; ++k) {
        uint8_t *wh = wpr_buf + (size_t)k * wpr_hdr_sz;
        nv_gsp_put32(wh + 0u,  ls_fids[k]);
        nv_gsp_put32(wh + 4u,  off_lsb[k]);
        nv_gsp_put32(wh + 8u,  owner_id);
        nv_gsp_put32(wh + 12u, is_v1 ? 1u : 0u); /* lazy_bootstrap = 1 when SEC2 RTOS owns bootstrap */
        if (is_v1) {
            nv_gsp_put32(wh + 16u, nv_gsp_get32(ls_sig[k]->image + 80u)); /* lsf_signature_v1.version */
            nv_gsp_put32(wh + 20u, 1u); /* WPR_HEADER_V1_STATUS_COPY */
        } else {
            nv_gsp_put32(wh + 16u, 1u); /* WPR_HEADER_V0_STATUS_COPY */
        }

        uint8_t *lh = wpr_buf + off_lsb[k];
        for (uint32_t i = 0u; i < want_sig_sz; ++i)
            lh[i] = ls_sig[k]->image[i];
        uint8_t *tl = lh + want_sig_sz;
        const uint32_t bl_csz = ls_bl_info[k].code_size;
        nv_gsp_put32(tl + 0u,  off_img[k]);
        nv_gsp_put32(tl + 4u,  bl_csz + inst_al[k]);
        nv_gsp_put32(tl + 8u,  data_al[k]);
        nv_gsp_put32(tl + 12u, bl_csz);
        nv_gsp_put32(tl + 16u, ls_bl_info[k].start_tag << 8);
        nv_gsp_put32(tl + 20u, off_bld[k]);
        nv_gsp_put32(tl + 24u, 256u);
        nv_gsp_put32(tl + 28u, bl_csz);
        nv_gsp_put32(tl + 32u, inst_al[k]);
        nv_gsp_put32(tl + 36u, bl_csz + inst_al[k]);
        nv_gsp_put32(tl + 40u, data_al[k]);
        nv_gsp_put32(tl + 44u, (ls_fids[k] == 3u) ? 8u : 0u); /* GPCCS: NVKM_ACR_LSF_FORCE_PRIV_LOAD (8) */

        uint8_t *im = wpr_buf + off_img[k];
        const uint8_t *bl_src = ls_bl[k]->image + ls_bl_info[k].payload_offset + ls_bl_info[k].code_off;
        for (uint32_t i = 0u; i < bl_csz; ++i) im[i] = bl_src[i];
        for (size_t i = 0u; i < ls_inst[k]->image_bytes; ++i) im[bl_csz + i] = ls_inst[k]->image[i];
        for (size_t i = 0u; i < ls_data[k]->image_bytes; ++i) im[bl_csz + inst_al[k] + i] = ls_data[k]->image[i];

        /* Exact flcn_bl_dmem_desc_v1 (76B) / v2 (84B) per gr614-gm200.c:57 & gr614-gp108.c:40 */
        uint8_t *bd = wpr_buf + off_bld[k];
        const uint64_t c_base = wpr_start + (uint64_t)off_img[k] + (uint64_t)bl_csz;
        const uint64_t d_base = c_base + (uint64_t)inst_al[k];
        nv_gsp_put32(bd + 32u, 0u); /* ctx_dma = FALCON_DMAIDX_UCODE (0, engine614-falcon.h:9) */
        nv_gsp_put64(bd + 36u, c_base);
        nv_gsp_put32(bd + 44u, 0u);          /* non_sec_code_off */
        nv_gsp_put32(bd + 48u, inst_al[k]);  /* non_sec_code_size */
        nv_gsp_put32(bd + 52u, 0u);          /* sec_code_off */
        nv_gsp_put32(bd + 56u, 0u);          /* sec_code_size */
        nv_gsp_put32(bd + 60u, 0u);          /* code_entry_point */
        nv_gsp_put64(bd + 64u, d_base);
        nv_gsp_put32(bd + 72u, data_al[k]);  /* data_size */
    }
    if (is_v1) {
        /* 3rd LSF: LS SEC2 RTOS (fid=7, lazy_bootstrap=0) per gp102_sec2_acr_bld_write_1 (sec2614-gp102.c:252) */
        uint8_t *wh = wpr_buf + 2u * wpr_hdr_sz;
        nv_gsp_put32(wh + 0u,  7u);          /* NVKM_ACR_LSF_SEC2 */
        nv_gsp_put32(wh + 4u,  off_lsb[2]);
        nv_gsp_put32(wh + 8u,  7u);          /* owner = SEC2 */
        nv_gsp_put32(wh + 12u, 0u);          /* lazy_bootstrap = 0 (booted directly by HS ACR) */
        nv_gsp_put32(wh + 16u, nv_gsp_get32(sec2_sig->image + 80u));
        nv_gsp_put32(wh + 20u, 1u);          /* WPR_HEADER_V1_STATUS_COPY */

        uint8_t *lh = wpr_buf + off_lsb[2];
        for (uint32_t i = 0u; i < want_sig_sz; ++i)
            lh[i] = sec2_sig->image[i];
        uint8_t *tl = lh + want_sig_sz;
        const uint32_t s_bl_sz  = (sec2_info.bootloader_size + 255u) & ~255u;
        const uint32_t s_app_sz = (sec2_info.app_size + 255u) & ~255u;
        const uint32_t s_uc_sz  = ((sec2_info.app_resident_data_offset + 255u) & ~255u) + s_bl_sz;
        const uint32_t s_dt_sz  = (s_app_sz + s_bl_sz >= s_uc_sz) ? (s_app_sz + s_bl_sz - s_uc_sz) : 0u;
        nv_gsp_put32(tl + 0u,  off_img[2]);
        nv_gsp_put32(tl + 4u,  s_uc_sz);
        nv_gsp_put32(tl + 8u,  s_dt_sz);
        nv_gsp_put32(tl + 12u, s_bl_sz);
        nv_gsp_put32(tl + 16u, sec2_info.bootloader_imem_offset);
        nv_gsp_put32(tl + 20u, off_bld[2]);
        nv_gsp_put32(tl + 24u, 256u);
        nv_gsp_put32(tl + 28u, sec2_info.app_start_offset + sec2_info.app_resident_code_offset);
        nv_gsp_put32(tl + 32u, sec2_info.app_resident_code_size);
        nv_gsp_put32(tl + 36u, sec2_info.app_start_offset + sec2_info.app_resident_data_offset);
        nv_gsp_put32(tl + 40u, sec2_info.app_resident_data_size);
        nv_gsp_put32(tl + 44u, 0u);

        uint8_t *im = wpr_buf + off_img[2];
        for (size_t i = 0u; i < sec2_img->image_bytes; ++i)
            im[i] = sec2_img->image[i];

        uint8_t *bd = wpr_buf + off_bld[2];
        const uint64_t s_base = wpr_start + (uint64_t)off_img[2] + (uint64_t)sec2_info.app_start_offset;
        nv_gsp_put32(bd + 32u, 6u); /* ctx_dma = FALCON_SEC2_DMAIDX_UCODE */
        nv_gsp_put64(bd + 36u, s_base);
        nv_gsp_put32(bd + 44u, sec2_info.app_resident_code_offset);
        nv_gsp_put32(bd + 48u, sec2_info.app_resident_code_size);
        nv_gsp_put32(bd + 52u, 0u);
        nv_gsp_put32(bd + 56u, 0u);
        nv_gsp_put32(bd + 60u, sec2_info.app_imem_entry);
        nv_gsp_put64(bd + 64u, s_base + (uint64_t)sec2_info.app_resident_data_offset);
        nv_gsp_put32(bd + 72u, sec2_info.app_resident_data_size);
        nv_gsp_put32(bd + 76u, 1u);           /* argc = 1 */
        nv_gsp_put32(bd + 80u, 0x01000000u);  /* argv = emem_addr (sec2614-gp102.c:211) */
    }
    nv_gsp_put32(wpr_buf + (size_t)(is_v1 ? 3u : 2u) * wpr_hdr_sz, 0xFFFFFFFFu); /* FALCON_ID_INVALID terminator */
    flush_dma_range(wpr_buf, wpr_alloc_bytes);

    /* Admit only the idle WPR layout observed on the supported board. */
    if (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107 && (active_caps.pci_device != 0x1c82 || gp107_sec2_owned ||
                                                       gp107_wpr_locked || !gp107_wpr_state(0x1ffffe02u))) {
        free(raw_wpr);
        return false;
    }
    /* Copy WPR image into persistent GPU VRAM/INST (shadow_start on v1, wpr_start on v0) via PRAMIN! */
    nv_pramin_write_vram(is_v1 ? shadow_start : wpr_start, wpr_buf, wpr_region_bytes);
    free(raw_wpr);

    /* Run signed HS ACR load via real mapped GPU VA (ctx_dma=VIRT) on PMU (v0) or SEC2 (v1) */
    const uint32_t hs_base = is_v1 ? nv_acr_reg(NV_PSEC_FALCON_BASE) : NV_PPWR_FALCON_BASE;
    if (!nv_acr_run_hs_falcon(mmu, prof, hs_base, acr_bl, acr_load,
                              true, is_v1, wpr_start, wpr_end, shadow_start, 0u, use_v2_bld))
        return false;

    /* Strictly verify BOTH WPR region 1 lock bounds via NV_PFB_PRI_MMU_WPR_INFO (acr614-base.c:107) */
    mmio_w32(NV_PFB_PRI_MMU_WPR_INFO, 2u);
    const uint32_t wpr_lo_raw = mmio_r32(NV_PFB_PRI_MMU_WPR_INFO);
    mmio_w32(NV_PFB_PRI_MMU_WPR_INFO, 3u);
    const uint32_t wpr_hi_raw = mmio_r32(NV_PFB_PRI_MMU_WPR_INFO);
    if (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107)
        nv_acr_shutdown_unverified = true;
    if (wpr_lo_raw == 0xFFFFFFFFu || wpr_hi_raw == 0xFFFFFFFFu)
        return false;
    const uint64_t lock_start = (uint64_t)(wpr_lo_raw & 0xFFFFFF00u) << 8;
    const uint64_t lock_limit = ((uint64_t)(wpr_hi_raw & 0xFFFFFF00u) << 8) + 0x20000ull;
    if (lock_start != wpr_start || lock_limit != wpr_end)
        return false;
    gp107_wpr_locked = prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107;

    nv_acr_active = true;
    nv_acr_shutdown_unverified = false;
    nv_acr_is_v1 = is_v1;
    nv_acr_use_v2_bld = use_v2_bld;
    nv_sec2_unloaded = false;

    /* On GP102..GV100 (v1), genuinely start LS SEC2 RTOS (sec2614-base.c:86-91), wait for 32B INIT,
     * and bootstrap LS FECS (2) & GPCCS (3) via SEC2 CMDQ/MSGQ */
    if (is_v1) {
        mmio_w32(nv_acr_reg(NV_PSEC_FALCON_BASE) + 0x014u, 0xFFFFFFFFu); /* IRQMCLR */
        if (!nv_start_authenticated_falcon(nv_acr_reg(NV_PSEC_FALCON_CPUCTL)) ||
            !nv_sec2_rtos_init_and_bootstrap()) {
            (void)nv_acr_unload(mmu, prof);
            return false;
        }
    }

    /* Start authenticated LS GPCCS & FECS Falcons per gr614-gf100.c:1786-1815 */
    mmio_w32(NV_PGRAPH_PRI_FECS_CTXSW_MB0, 0u);
    if (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107 && !gr_setup()) {
        (void)nv_acr_unload(mmu, prof);
        return false;
    }
    mmio_w32(NV_PGRAPH_PRI_GPCCS_BASE + 0x10Cu, 0u);
    mmio_w32(NV_PGRAPH_PRI_FECS_FALCON_DMACTL, 0u);
    if (!nv_start_authenticated_falcon(NV_PGRAPH_PRI_GPCCS_BASE + 0x100u) ||
        !nv_start_authenticated_falcon(NV_PGRAPH_PRI_FECS_FALCON_CPUCTL)) {
        (void)nv_acr_unload(mmu, prof);
        return false;
    }

    bool fecs_ready = false;
    for (unsigned p = 0u; p < 100000u; ++p) {
        const uint32_t mb = mmio_r32(NV_PGRAPH_PRI_FECS_CTXSW_MB0);
        if (mb == 0xFFFFFFFFu) {
            (void)nv_acr_unload(mmu, prof);
            return false;
        }
        if ((mb & 0x00000001u) != 0u) {
            fecs_ready = true;
            break;
        }
        cpu_pause();
    }
    if (!fecs_ready) {
        (void)nv_acr_unload(mmu, prof);
        return false;
    }

    /* Set FECS watchdog timeout (0x21) and query main (0x10), ZCULL (0x16), and PM (0x25) image sizes! */
    mmio_w32(NV_PGRAPH_PRI_FECS_CTXSW_MB0, 0u);
    mmio_w32(NV_PGRAPH_PRI_FECS_METHOD_DATA, 0x7FFFFFFFu);
    mmio_w32(NV_PGRAPH_PRI_FECS_METHOD_PUSH, 0x00000021u);

    uint32_t sz_main = 0u, sz_zcull = 0u, sz_pm = 0u;
    if (!nv_fecs_discover_size(0x10u, &sz_main) ||
        !nv_fecs_discover_size(0x16u, &sz_zcull) ||
        !nv_fecs_discover_size(0x25u, &sz_pm) ||
        sz_main == 0u || sz_zcull == 0u || sz_pm == 0u) {
        (void)nv_acr_unload(mmu, prof);
        return false;
    }
    return true;
}

/* Linux v6.14 gf100_gr_init_csdata(): append packed register-run words to FECS/GPCCS DMEM via PIO
 * and update the list tail dword at DMEM[starstar_off + 4]. */
static bool nv_gr_apply_csdata_part(uint32_t falcon_base, uint32_t *dmem_hdr,
                                    uint32_t *cur_end, uint32_t index,
                                    const uint8_t *runs_bytes, uint32_t run_words)
{
    if (!dmem_hdr || !cur_end || index > 2u || run_words == 0u || !runs_bytes)
        return false;
    const uint32_t start = (dmem_hdr[index] > dmem_hdr[index + 1u]) ? dmem_hdr[index] : dmem_hdr[index + 1u];
    if (start != *cur_end || (start & 3u) != 0u || (uint64_t)start + (uint64_t)run_words * 4ull > 65536ull)
        return false;
    mmio_w32(falcon_base + 0x1C0u, 0x01000000u | (start & 0xFFFCu));
    for (uint32_t i = 0u; i < run_words; ++i)
        mmio_w32(falcon_base + 0x1C4u, nv_gsp_get32(runs_bytes + (size_t)i * 4u));
    const uint32_t new_end = start + run_words * 4u;
    dmem_hdr[index + 1u] = new_end;
    *cur_end = new_end;
    nv_falcon_pio_wr_dmem(falcon_base, (index + 1u) * 4u, &new_end, 1u);
    return true;
}

static void gpu_delay_us(uint64_t delay_us)
{
    const uint64_t start = bare_time_us();
    for (uint32_t guard = 0u; guard < 10000000u; ++guard) {
        const uint64_t now = bare_time_us();
        if (now < start || (now - start) >= delay_us)
            break;
        cpu_pause();
    }
}

static uint32_t amd_cp_me_cntl_reg(const BareGpuProfile *prof)
{
    if (prof && prof->arch >= BARE_GPU_AMD_RDNA3)
        return AMD_GC11_CP_ME_CNTL; /* Linux v6.14 gc_{11,12}_0_0_offset.h: (0xA000 + 0x0803) * 4 */
    return AMD_CP_ME_CNTL;          /* R600..RDNA2: 0x86D8 */
}

static uint32_t amd_cp_halt_mask(const BareGpuProfile *prof)
{
    if (!prof)
        return AMD_CP_ME_HALT_MASK;
    if (prof->submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY)
        return AMD_LEGACY_CP_HALT_MASK; /* 0x14000000: ME_HALT | PFP_HALT */
    return AMD_CP_ME_HALT_MASK;
}

static bool amd_cp_halt_and_verify(const BareGpuProfile *prof)
{
    const uint32_t reg  = amd_cp_me_cntl_reg(prof);
    const uint32_t mask = amd_cp_halt_mask(prof);
    mmio_w32(reg, mask);
    for (unsigned poll = 0u; poll < 10000u; ++poll) {
        const uint32_t st = mmio_r32(reg);
        if (st != 0xFFFFFFFFu && (st & mask) == mask)
            return true;
        cpu_pause();
    }
    return false;
}

/* Per-IP AMD PSP v13.0 (RDNA 3, mp_13_0_0_offset.h) & PSP v14.0 (RDNA 4, mp_14_0_2_offset.h)
 * register descriptors & KM GPCOM ring protocol (Linux v6.14 psp_v13_0.c, psp_v14_0.c,
 * amdgpu_psp.c:666-748, 2719-2753, 3248-3298, psp_gfx_if.h, mes_v11_0.c, mes_v12_0.c). */
typedef struct {
    uint32_t c2pmsg_35;
    uint32_t c2pmsg_36;
    uint32_t c2pmsg_64;
    uint32_t c2pmsg_67;
    uint32_t c2pmsg_68;
    uint32_t c2pmsg_69;
    uint32_t c2pmsg_70;
    uint32_t c2pmsg_71;
    uint32_t c2pmsg_81;
    uint32_t bl_ready_mask;
} AmdPspRegs;

static const AmdPspRegs *amd_psp_regs(const BareGpuProfile *prof)
{
    static const AmdPspRegs r_v13 = {
        AMD_MP0_C2PMSG_35, AMD_MP0_C2PMSG_36, AMD_MP0_C2PMSG_64,
        AMD_MP0_C2PMSG_67, AMD_MP0_C2PMSG_68, AMD_MP0_C2PMSG_69,
        AMD_MP0_C2PMSG_70, AMD_MP0_C2PMSG_71, AMD_MP0_C2PMSG_81,
        0xFFFFFFFFu /* psp_v13_0.c:195: bit 31 set, all other bits cleared */
    };
    static const AmdPspRegs r_v14 = {
        AMD_MP0_C2PMSG_35, AMD_MP0_C2PMSG_36, AMD_MP0_C2PMSG_64,
        AMD_MP0_C2PMSG_67, AMD_MP0_C2PMSG_68, AMD_MP0_C2PMSG_69,
        AMD_MP0_C2PMSG_70, AMD_MP0_C2PMSG_71, AMD_MP0_C2PMSG_81,
        0x8000FFFFu /* psp_v14_0.c:105 + status[15:0]==0 */
    };
    if (!prof || prof->arch < BARE_GPU_AMD_RDNA3)
        return NULL;
    return (prof->arch == BARE_GPU_AMD_RDNA3) ? &r_v13 : &r_v14;
}

typedef enum {
    AMD_PSP_WAIT_OK = 0,
    AMD_PSP_WAIT_ERROR = 1,      /* Explicit PSP reply (bit 31 set, non-zero status): DMA not active */
    AMD_PSP_WAIT_UNVERIFIED = 2  /* Timeout or 0xFFFFFFFF bus fault: DMA state unknown */
} AmdPspWaitResult;

static AmdPspWaitResult amd_psp_wait_c2pmsg_ex(uint32_t reg, uint32_t expected, uint32_t mask)
{
    const uint64_t deadline = bare_time_us() + 200000ull;
    for (unsigned poll = 0u; poll < 100000u; ++poll) {
        const uint32_t st = mmio_r32(reg);
        if (st == 0xFFFFFFFFu)
            return AMD_PSP_WAIT_UNVERIFIED;
        if ((st & 0x80000000u) != 0u) {
            /* Response bit set: immediately verify exact status/error bits (reject e.g. 0x80000001). */
            return ((st & mask) == expected) ? AMD_PSP_WAIT_OK : AMD_PSP_WAIT_ERROR;
        }
        if (bare_time_us() >= deadline)
            return AMD_PSP_WAIT_UNVERIFIED;
        cpu_pause();
    }
    return AMD_PSP_WAIT_UNVERIFIED;
}

static bool amd_psp_wait_c2pmsg(uint32_t reg, uint32_t expected, uint32_t mask)
{
    return amd_psp_wait_c2pmsg_ex(reg, expected, mask) == AMD_PSP_WAIT_OK;
}

static bool amd_psp_ring_destroy(const BareGpuProfile *prof)
{
    const AmdPspRegs *r = amd_psp_regs(prof);
    if (!r || !amd_psp_ring_active || !active_mmio) {
        amd_psp_ring_active = false;
        return true;
    }
    mmio_w32(r->c2pmsg_64, AMD_PSP_CTRL_DESTROY);
    const bool ok = amd_psp_wait_c2pmsg(r->c2pmsg_64, 0x80000000u, 0x8000FFFFu);
    if (ok)
        amd_psp_ring_active = false;
    return ok;
}

static bool amd_mes_set_enable(bool enable, uint64_t uc_start_addr)
{
    const uint32_t cur = mmio_r32(AMD_GC11_CP_MES_CNTL);
    if (cur == 0xFFFFFFFFu)
        return false;
    if (enable) {
        /* Linux v6.14 mes_v11_0.c:936-968 & mes_v12_0.c:1058-1071:
         * reset pipe0, soc21_grbm_select(ME=3, pipe=0, queue=0, vmid=0), program 64-bit start PC >> 2,
         * restore soc21_grbm_select(0, 0, 0, 0), then unhalt & activate pipe0! */
        mmio_w32(AMD_GC11_CP_MES_CNTL, cur | AMD_MES_PIPE0_RESET);
        const uint64_t pc = uc_start_addr >> 2;
        mmio_w32(AMD_GC11_GRBM_GFX_CNTL, (3u << 2) | 0u); /* MEID=3, PIPEID=0, VMID=0, QUEUEID=0 */
        mmio_w32(AMD_GC11_CP_MES_PRGRM_LO, (uint32_t)pc);
        mmio_w32(AMD_GC11_CP_MES_PRGRM_HI, (uint32_t)(pc >> 32));
        mmio_w32(AMD_GC11_GRBM_GFX_CNTL, 0u);             /* restore MEID=0, PIPEID=0 */
        mmio_w32(AMD_GC11_CP_MES_CNTL, AMD_MES_PIPE0_ACTIVE);
        const uint32_t st = mmio_r32(AMD_GC11_CP_MES_CNTL);
        if (st == 0xFFFFFFFFu || (st & AMD_MES_PIPE0_ACTIVE) == 0u || (st & AMD_MES_HALT) != 0u)
            return false;
        amd_mes_active = true;
        return true;
    }
    /* Linux v6.14 mes_v11_0.c:970-980 & mes_v12_0.c: deactivate pipes, invalidate icache, reset & halt */
    const uint32_t halt_val = (cur & ~AMD_MES_PIPE0_ACTIVE) | AMD_MES_INV_ICACHE | AMD_MES_PIPE0_RESET | AMD_MES_HALT;
    mmio_w32(AMD_GC11_CP_MES_CNTL, halt_val);
    for (unsigned poll = 0u; poll < 10000u; ++poll) {
        const uint32_t st = mmio_r32(AMD_GC11_CP_MES_CNTL);
        if (st != 0xFFFFFFFFu && (st & AMD_MES_HALT) != 0u && (st & AMD_MES_PIPE0_ACTIVE) == 0u) {
            amd_mes_active = false;
            return true;
        }
        cpu_pause();
    }
    return false;
}

static bool amd_psp_release_fw_staging(BareGpuMmuModel mmu, const BareGpuProfile *prof)
{
    if (!amd_psp_fw_raw && amd_psp_fw_pages == 0u) {
        amd_psp_fw_tlb_unverified = false;
        return true;
    }
    if (amd_psp_fw_pages > 0u && active_caps.hw_mmu_programmed && active_mmio) {
        clear_pte_range(mmu, GPU_VA_PSP_FW_PAGE, amd_psp_fw_pages);
        if (mmu == BARE_GPU_MMU_AMD_GCVM0)
            flush_dma_range(amd_gart_pt, sizeof(amd_gart_pt));
        if (!flush_hw_tlb(mmu, prof)) {
            /* TLB invalidation failed: GPU/PSP TLB may still cache the mapping.
             * Retain amd_psp_fw_raw & quarantine until invalidation succeeds! */
            amd_psp_fw_tlb_unverified = true;
            return false;
        }
        amd_psp_fw_pages = 0u;
    }
    amd_psp_fw_tlb_unverified = false;
    if (amd_psp_fw_raw) {
        free(amd_psp_fw_raw);
        amd_psp_fw_raw = NULL;
    }
    return true;
}

static bool amd_psp_stage_fw_alloc(BareGpuMmuModel mmu, const BareGpuProfile *prof,
                                   const uint8_t *payload, uint32_t payload_bytes)
{
    if (amd_psp_fw_raw != NULL || amd_psp_fw_pages != 0u || !payload || payload_bytes == 0u)
        return false;
    const uint32_t pages = (payload_bytes + 4095u) / 4096u;
    if (pages == 0u || pages > GPU_VA_PSP_FW_MAX_PAGES)
        return false;

    const size_t stage_bytes = (size_t)pages * 4096u;
    void *raw = malloc(stage_bytes + 4096u);
    if (!raw)
        return false;
    uint8_t *aligned = (uint8_t *)(((uintptr_t)raw + 4095u) & ~(uintptr_t)4095u);
    zero_bytes(aligned, stage_bytes);
    for (uint32_t i = 0u; i < payload_bytes; ++i)
        aligned[i] = payload[i];
    flush_dma_range(aligned, stage_bytes);

    if (!map_buffer_pages(mmu, GPU_VA_PSP_FW_PAGE, aligned, pages)) {
        clear_pte_range(mmu, GPU_VA_PSP_FW_PAGE, pages);
        free(raw);
        return false;
    }
    if (mmu == BARE_GPU_MMU_AMD_GCVM0)
        flush_dma_range(amd_gart_pt, sizeof(amd_gart_pt));
    amd_psp_fw_raw = raw;
    amd_psp_fw_pages = pages;
    if (!flush_hw_tlb(mmu, prof)) {
        if (!amd_psp_release_fw_staging(mmu, prof))
            quarantine_backend("AMD PSP FW staging TLB flush failed");
        return false;
    }
    return true;
}

static void amd_psp_abort_ring_and_release(BareGpuMmuModel mmu, const BareGpuProfile *prof,
                                           const char *reason)
{
    /* Stop PSP KM ring WHILE GPU_VA_PSP_FW_PAGE and GPU_VA_PSP_RING_PAGE stay mapped and live! */
    if (amd_psp_ring_active && !amd_psp_ring_destroy(prof)) {
        amd_psp_destroy_unverified = true;
        quarantine_backend(reason);
        return;
    }
    /* Only AFTER PSP ring shutdown is verified, unmap FW staging and verify TLB flush! */
    if (!amd_psp_release_fw_staging(mmu, prof))
        quarantine_backend("AMD PSP FW staging TLB invalidation failed after ring destroy");
}

static bool amd_psp_load_ip_fw(BareGpuMmuModel mmu, const BareGpuProfile *prof,
                               const AmdPspRegs *r, const uint8_t *payload,
                               uint32_t payload_bytes, uint32_t fw_type)
{
    if (!r || !payload || payload_bytes == 0u || (payload_bytes & 3u) != 0u)
        return false;
    if (!amd_psp_stage_fw_alloc(mmu, prof, payload, payload_bytes))
        return false;

    const uint64_t fw_gva    = (uint64_t)GPU_VA_PSP_FW_PAGE    * 4096ull;
    const uint64_t cmd_gva   = (uint64_t)GPU_VA_PSP_CMD_PAGE   * 4096ull;
    const uint64_t fence_gva = (uint64_t)GPU_VA_PSP_FENCE_PAGE * 4096ull;

    /* Populate 1024-byte struct psp_gfx_cmd_resp (psp_gfx_if.h:436-461) */
    zero_bytes(amd_psp_cmd_page, 1024u);
    nv_gsp_put32(amd_psp_cmd_page + 0u,  1024u);                  /* buf_size */
    nv_gsp_put32(amd_psp_cmd_page + 4u,  1u);                     /* buf_version = PSP_GFX_CMD_BUF_VERSION */
    nv_gsp_put32(amd_psp_cmd_page + 8u,  AMD_PSP_CMD_LOAD_IP_FW); /* cmd_id = GFX_CMD_ID_LOAD_IP_FW (6) */
    nv_gsp_put32(amd_psp_cmd_page + 28u, (uint32_t)fw_gva);       /* cmd_load_ip_fw.fw_phy_addr_lo */
    nv_gsp_put32(amd_psp_cmd_page + 32u, (uint32_t)(fw_gva >> 32));/* cmd_load_ip_fw.fw_phy_addr_hi */
    nv_gsp_put32(amd_psp_cmd_page + 36u, payload_bytes);          /* cmd_load_ip_fw.fw_size */
    nv_gsp_put32(amd_psp_cmd_page + 40u, fw_type);                /* cmd_load_ip_fw.fw_type */
    nv_gsp_put32(amd_psp_cmd_page + 864u, 0xDEADBEEFu);           /* resp.status sentinel */

    const uint32_t wptr = mmio_r32(r->c2pmsg_67);
    const uint32_t ring_dw = 4096u / 4u;  /* 1024 DWORDs */
    const uint32_t frame_dw = 64u / 4u;   /* 16 DWORDs per struct psp_gfx_rb_frame */
    if (wptr == 0xFFFFFFFFu || wptr >= ring_dw || (wptr % frame_dw) != 0u) {
        if (!amd_psp_release_fw_staging(mmu, prof))
            quarantine_backend("AMD PSP FW staging TLB flush failed on invalid WPTR");
        return false;
    }

    uint8_t *frame = amd_psp_ring_page + (size_t)(wptr / frame_dw) * 64u;
    zero_bytes(frame, 64u);
    amd_psp_fence_seq++;
    if (amd_psp_fence_seq == 0u)
        amd_psp_fence_seq = 1u;
    *(volatile uint32_t *)amd_psp_fence_page = 0u;
    nv_gsp_put32(frame + 0u,  (uint32_t)cmd_gva);
    nv_gsp_put32(frame + 4u,  (uint32_t)(cmd_gva >> 32));
    nv_gsp_put32(frame + 8u,  1024u);
    nv_gsp_put32(frame + 12u, (uint32_t)fence_gva);
    nv_gsp_put32(frame + 16u, (uint32_t)(fence_gva >> 32));
    nv_gsp_put32(frame + 20u, amd_psp_fence_seq);
    frame[32] = 0u; /* vmid = 0 */

    flush_dma_range(amd_psp_cmd_page, 1024u);
    flush_dma_range(amd_psp_ring_page, 4096u);
    flush_dma_range(amd_psp_fence_page, 64u);

    /* Commit WPTR in DWORDs to MP0/MPASP C2PMSG_67 (amdgpu_psp.c:3295-3296) */
    const uint32_t next_wptr = (wptr + frame_dw) % ring_dw;
    mmio_w32(r->c2pmsg_67, next_wptr);

    /* Wait for PSP fence completion with bounded timeout (amdgpu_psp.c:691-704) */
    bool fenced = false;
    const uint64_t deadline = bare_time_us() + 200000ull;
    for (unsigned poll = 0u; poll < 100000u; ++poll) {
        if (__atomic_load_n((volatile const uint32_t *)amd_psp_fence_page, __ATOMIC_ACQUIRE) == amd_psp_fence_seq) {
            fenced = true;
            break;
        }
        if (bare_time_us() >= deadline)
            break;
        cpu_pause();
    }

    if (!fenced) {
        /* P235a: Fence timed out without completion proof Ă˘â‚¬â€ť PSP DMA may still read GPU_VA_PSP_FW_PAGE!
         * NEVER unmap PTEs or free(amd_psp_fw_raw) here! Caller MUST invoke DESTROY_RINGS first and
         * keep both the PTEs and heap backing alive/quarantined until DESTROY_RINGS + TLB flush succeed. */
        return false;
    }

    const uint32_t resp_status = nv_gsp_get32(amd_psp_cmd_page + 864u);
    if (!amd_psp_release_fw_staging(mmu, prof)) {
        quarantine_backend("AMD PSP FW staging TLB flush failed after LOAD_IP_FW");
        return false;
    }
    return resp_status == 0u;
}

static bool amd_psp_bl_load_component(BareGpuMmuModel mmu, const BareGpuProfile *prof,
                                      const AmdPspRegs *r, const uint8_t *comp_data,
                                      uint32_t comp_bytes, uint32_t bl_cmd, bool wait_sos_sol)
{
    /* Linux v6.14 psp_v13_0.c:226-348 & psp_v14_0.c:115-226:
     * Wait for bootloader ready (C2PMSG_35), stage ONLY the exact component slice into 1 MiB-aligned
     * GPU VA (PSP_1_MEG buffer), write C2PMSG_36 = gva >> 20 and C2PMSG_35 = bl_cmd, then wait for
     * bootloader completion (or C2PMSG_81 != 0 for SOS). */
    if (!r || !comp_data || comp_bytes == 0u)
        return false;
    if (!amd_psp_wait_c2pmsg(r->c2pmsg_35, 0x80000000u, r->bl_ready_mask))
        return false;
    if (!amd_psp_stage_fw_alloc(mmu, prof, comp_data, comp_bytes))
        return false;
    const uint64_t comp_gva = (uint64_t)GPU_VA_PSP_FW_PAGE * 4096ull;
    mmio_w32(r->c2pmsg_36, (uint32_t)(comp_gva >> 20));
    mmio_w32(r->c2pmsg_35, bl_cmd);

    AmdPspWaitResult wr = AMD_PSP_WAIT_UNVERIFIED;
    if (wait_sos_sol) {
        const uint64_t dl = bare_time_us() + 200000ull;
        for (unsigned poll = 0u; poll < 100000u; ++poll) {
            const uint32_t s81 = mmio_r32(r->c2pmsg_81);
            if (s81 != 0u && s81 != 0xFFFFFFFFu) {
                wr = AMD_PSP_WAIT_OK;
                break;
            }
            const uint32_t s35 = mmio_r32(r->c2pmsg_35);
            if (s35 != 0xFFFFFFFFu && (s35 & 0x80000000u) != 0u &&
                (s35 & r->bl_ready_mask) != 0x80000000u) {
                wr = AMD_PSP_WAIT_ERROR;
                break;
            }
            if (s81 == 0xFFFFFFFFu || bare_time_us() >= dl)
                break;
            cpu_pause();
        }
    } else {
        wr = amd_psp_wait_c2pmsg_ex(r->c2pmsg_35, 0x80000000u, r->bl_ready_mask);
    }

    if (wr == AMD_PSP_WAIT_UNVERIFIED) {
        /* P235a: Bootloader timed out / bus faulted without completion proof -> retain staging, PTEs, VM & IOMMU! */
        amd_psp_bl_unverified = true;
        amd_psp_bl_wait_sos = wait_sos_sol;
        quarantine_backend(wait_sos_sol ? "AMD PSP SOS bootloader load timed out (DMA unverified)"
                                        : "AMD PSP bootloader component load timed out (DMA unverified)");
        return false;
    }
    if (!amd_psp_release_fw_staging(mmu, prof)) {
        quarantine_backend("AMD PSP bootloader staging TLB flush failed");
        return false;
    }
    return wr == AMD_PSP_WAIT_OK;
}

static bool amd_gc11_config_gfx_rs64(const BareGpuProfile *prof,
                                     const BareGpuFwParsed *pfp,
                                     const BareGpuFwParsed *me)
{
    /* Linux v6.14 gfx_v11_0_config_gfx_rs64 (gfx_v11_0.c:2828-2885, 2 pipes) &
     * gfx_v12_0_config_gfx_rs64 (gfx_v12_0.c:2010-2067, 1 pipe):
     * Program 64-bit ucode_start_addr >> 2 for PFP & ME on every active graphics pipe
     * via regGRBM_GFX_CNTL (ME=0, PIPE=pipe_id), restore GRBM to (0,0), and pulse the
     * corresponding PFP_PIPE / ME_PIPE reset bits in regCP_ME_CNTL while keeping CP halted. */
    if (!prof || !pfp || !me)
        return false;
    const uint32_t num_pipes = (prof->arch == BARE_GPU_AMD_RDNA3) ? 2u : 1u;
    const uint32_t pfp_rst = AMD_GC11_PFP_PIPE0_RESET |
                             ((num_pipes > 1u) ? AMD_GC11_PFP_PIPE1_RESET : 0u);
    const uint32_t me_rst  = AMD_GC11_ME_PIPE0_RESET |
                             ((num_pipes > 1u) ? AMD_GC11_ME_PIPE1_RESET : 0u);

    const uint64_t pfp_pc = pfp->cp_uc_start_addr >> 2;
    for (uint32_t pipe_id = 0u; pipe_id < num_pipes; ++pipe_id) {
        mmio_w32(AMD_GC11_GRBM_GFX_CNTL, pipe_id); /* MEID=0, PIPEID=pipe_id, VMID=0, QUEUEID=0 */
        mmio_w32(AMD_GC11_CP_PFP_PRGRM_LO, (uint32_t)pfp_pc);
        mmio_w32(AMD_GC11_CP_PFP_PRGRM_HI, (uint32_t)(pfp_pc >> 32));
    }
    mmio_w32(AMD_GC11_GRBM_GFX_CNTL, 0u);

    uint32_t me_cntl = mmio_r32(AMD_GC11_CP_ME_CNTL);
    if (me_cntl == 0xFFFFFFFFu)
        return false;
    mmio_w32(AMD_GC11_CP_ME_CNTL, me_cntl | pfp_rst);
    mmio_w32(AMD_GC11_CP_ME_CNTL, me_cntl & ~pfp_rst);

    const uint64_t me_pc = me->cp_uc_start_addr >> 2;
    for (uint32_t pipe_id = 0u; pipe_id < num_pipes; ++pipe_id) {
        mmio_w32(AMD_GC11_GRBM_GFX_CNTL, pipe_id);
        mmio_w32(AMD_GC11_CP_ME_PRGRM_LO, (uint32_t)me_pc);
        mmio_w32(AMD_GC11_CP_ME_PRGRM_HI, (uint32_t)(me_pc >> 32));
    }
    mmio_w32(AMD_GC11_GRBM_GFX_CNTL, 0u);

    me_cntl = mmio_r32(AMD_GC11_CP_ME_CNTL);
    if (me_cntl == 0xFFFFFFFFu)
        return false;
    mmio_w32(AMD_GC11_CP_ME_CNTL, me_cntl | me_rst);
    mmio_w32(AMD_GC11_CP_ME_CNTL, me_cntl & ~me_rst);
    return true;
}

static bool amd_rlc_stop(void)
{
    if (!active_mmio)
        return false;
    const uint32_t cur = mmio_r32(AMD_GC11_RLC_CNTL);
    if (cur == 0xFFFFFFFFu)
        return false;
    if ((cur & 1u) != 0u)
        mmio_w32(AMD_GC11_RLC_CNTL, cur & ~1u); /* Clear RLC_ENABLE_F32 (gfx_v11/12_0_rlc_stop) */
    bool stopped = false;
    for (unsigned poll = 0u; poll < 10000u; ++poll) {
        const uint32_t st = mmio_r32(AMD_GC11_RLC_CNTL);
        if (st != 0xFFFFFFFFu && (st & 1u) == 0u) {
            stopped = true;
            break;
        }
        cpu_pause();
    }
    if (!stopped)
        return false;
    mmio_w32(AMD_GC11_RLC_SRM_CNTL, 0u);
    amd_rlc_active = false;
    amd_rlc_stop_unverified = false;
    return true;
}

static bool amd_psp_autoload_rlc(const AmdPspRegs *r)
{
    /* Linux v6.14 amdgpu_psp.c:2913-2920, 3233-3246 (psp_rlc_autoload_start):
     * Submit GFX_CMD_ID_AUTOLOAD_RLC (0x21) over PSP KM GPCOM ring and verify fence + resp.status == 0. */
    if (!r)
        return false;
    const uint64_t cmd_gva   = (uint64_t)GPU_VA_PSP_CMD_PAGE   * 4096ull;
    const uint64_t fence_gva = (uint64_t)GPU_VA_PSP_FENCE_PAGE * 4096ull;

    zero_bytes(amd_psp_cmd_page, 1024u);
    nv_gsp_put32(amd_psp_cmd_page + 0u,   1024u);                    /* buf_size */
    nv_gsp_put32(amd_psp_cmd_page + 4u,   1u);                       /* buf_version */
    nv_gsp_put32(amd_psp_cmd_page + 8u,   AMD_PSP_CMD_AUTOLOAD_RLC); /* cmd_id = GFX_CMD_ID_AUTOLOAD_RLC (0x21) */
    nv_gsp_put32(amd_psp_cmd_page + 864u, 0xDEADBEEFu);              /* resp.status sentinel */

    const uint32_t wptr = mmio_r32(r->c2pmsg_67);
    const uint32_t ring_dw = 4096u / 4u;
    const uint32_t frame_dw = 64u / 4u;
    if (wptr == 0xFFFFFFFFu || wptr >= ring_dw || (wptr % frame_dw) != 0u)
        return false;

    uint8_t *frame = amd_psp_ring_page + (size_t)(wptr / frame_dw) * 64u;
    zero_bytes(frame, 64u);
    amd_psp_fence_seq++;
    if (amd_psp_fence_seq == 0u)
        amd_psp_fence_seq = 1u;
    *(volatile uint32_t *)amd_psp_fence_page = 0u;
    nv_gsp_put32(frame + 0u,  (uint32_t)cmd_gva);
    nv_gsp_put32(frame + 4u,  (uint32_t)(cmd_gva >> 32));
    nv_gsp_put32(frame + 8u,  1024u);
    nv_gsp_put32(frame + 12u, (uint32_t)fence_gva);
    nv_gsp_put32(frame + 16u, (uint32_t)(fence_gva >> 32));
    nv_gsp_put32(frame + 20u, amd_psp_fence_seq);
    frame[32] = 0u;

    flush_dma_range(amd_psp_cmd_page, 1024u);
    flush_dma_range(amd_psp_ring_page, 4096u);
    flush_dma_range(amd_psp_fence_page, 64u);

    mmio_w32(r->c2pmsg_67, (wptr + frame_dw) % ring_dw);

    bool fenced = false;
    const uint64_t deadline = bare_time_us() + 200000ull;
    for (unsigned poll = 0u; poll < 100000u; ++poll) {
        if (__atomic_load_n((volatile const uint32_t *)amd_psp_fence_page, __ATOMIC_ACQUIRE) == amd_psp_fence_seq) {
            fenced = true;
            break;
        }
        if (bare_time_us() >= deadline)
            break;
        cpu_pause();
    }
    if (!fenced)
        return false;
    return nv_gsp_get32(amd_psp_cmd_page + 864u) == 0u;
}

static bool amd_gc11_wait_rlc_autoload(const BareGpuProfile *prof, bool is_rdna_apu)
{
    /* Linux v6.14 gfx_v11_0_wait_for_rlc_autoload_complete (gfx_v11_0.c:2913-2946) &
     * gfx_v12_0_wait_for_rlc_autoload_complete (gfx_v12_0.c:2203-2222):
     * Poll CP_STAT == 0 && RLC_RLCS_BOOTLOAD_STATUS.BOOTLOAD_COMPLETE (bit 31) == 1. */
    if (!prof)
        return false;
    const uint32_t boot_reg = (prof->arch == BARE_GPU_AMD_RDNA4)
        ? AMD_GC12_RLC_BOOT_STAT
        : (is_rdna_apu ? AMD_GC11_APU_RLC_BOOT_STAT : AMD_GC11_RLC_BOOT_STAT);
    const uint64_t deadline = bare_time_us() + 200000ull;
    for (unsigned poll = 0u; poll < 100000u; ++poll) {
        const uint32_t cp_st = mmio_r32(AMD_GC11_CP_STAT);
        const uint32_t bl_st = mmio_r32(boot_reg);
        if (cp_st == 0xFFFFFFFFu || bl_st == 0xFFFFFFFFu)
            return false;
        if (cp_st == 0u && (bl_st & 0x80000000u) != 0u)
            return true;
        if (bare_time_us() >= deadline)
            break;
        cpu_pause();
    }
    return false;
}

static bool amd_psp_mes_cold_boot(BareGpuMmuModel mmu, const BareGpuProfile *prof,
                                  const BareGpuFwParsed *psp, const BareGpuFwParsed *mes,
                                  const BareGpuFwParsed *pfp, const BareGpuFwParsed *me,
                                  const BareGpuFwParsed *rlc, const BareGpuFwParsed *imu,
                                  bool is_rdna_apu)
{
    const AmdPspRegs *r = amd_psp_regs(prof);
    if (!r || !rlc || !imu)
        return false;

    /* 1. Check PSP Secure OS sign-of-life (C2PMSG_81, psp_v13_0.c:144 / psp_v14_0.c:82).
     *    On discrete cold boot (sol == 0), load exact parsed psp_firmware_header_v2_0/v2_1 component
     *    slices in Linux v6.14 amdgpu_psp.c:2322-2403 order (KDB..SPDM -> SYS_DRV -> ... -> SOS). */
    const uint32_t sol = mmio_r32(r->c2pmsg_81);
    if (sol == 0xFFFFFFFFu)
        return false;
    if (sol == 0u) {
        if (is_rdna_apu || !psp || !psp->valid || !psp->image ||
            psp->psp_comp_bytes[1] == 0u || psp->psp_comp_bytes[2] == 0u)
            return false;
        static const struct { uint8_t ftype; uint32_t bl_cmd; } pre_sos_order[9] = {
            {  3u, AMD_PSP_BL_LOAD_KDB     }, /* PSP_FW_TYPE_PSP_KDB */
            {  5u, AMD_PSP_BL_LOAD_SPL     }, /* PSP_FW_TYPE_PSP_SPL */
            {  2u, AMD_PSP_BL_LOAD_SYSDRV  }, /* PSP_FW_TYPE_PSP_SYS_DRV */
            {  7u, AMD_PSP_BL_LOAD_SOCDRV  }, /* PSP_FW_TYPE_PSP_SOC_DRV */
            {  8u, AMD_PSP_BL_LOAD_INTFDRV }, /* PSP_FW_TYPE_PSP_INTF_DRV */
            {  9u, AMD_PSP_BL_LOAD_DBGDRV  }, /* PSP_FW_TYPE_PSP_DBG_DRV / HADDRV */
            { 10u, AMD_PSP_BL_LOAD_RASDRV  }, /* PSP_FW_TYPE_PSP_RAS_DRV */
            { 11u, AMD_PSP_BL_LOAD_KEYMGR  }, /* PSP_FW_TYPE_PSP_IPKEYMGR_DRV */
            { 12u, AMD_PSP_BL_LOAD_SPDMDRV }, /* PSP_FW_TYPE_PSP_SPDM_DRV */
        };
        for (unsigned i = 0u; i < 9u; ++i) {
            const uint8_t ft = pre_sos_order[i].ftype;
            if (psp->psp_comp_bytes[ft] == 0u)
                continue;
            if (!amd_psp_bl_load_component(mmu, prof, r,
                                           psp->image + psp->psp_comp_offset[ft],
                                           psp->psp_comp_bytes[ft],
                                           pre_sos_order[i].bl_cmd, false))
                return false;
        }
        if (!amd_psp_bl_load_component(mmu, prof, r,
                                       psp->image + psp->psp_comp_offset[1],
                                       psp->psp_comp_bytes[1],
                                       AMD_PSP_BL_LOAD_SOSDRV, true))
            return false;
    }

    /* 2. Create PSP KM GPCOM ring (psp_v13_0.c:414-441 / psp_v14_0.c:292-319).
     *    Require C2PMSG_64 == 0x80000000 masked by 0x8000FFFF (rejecting 0x80000001 and 0xFFFFFFFF!). */
    if (!amd_psp_wait_c2pmsg(r->c2pmsg_64, 0x80000000u, 0x8000FFFFu))
        return false;
    zero_bytes(amd_psp_ring_page, sizeof(amd_psp_ring_page));
    zero_bytes(amd_psp_cmd_page, sizeof(amd_psp_cmd_page));
    zero_bytes(amd_psp_fence_page, sizeof(amd_psp_fence_page));
    flush_dma_range(amd_psp_ring_page, sizeof(amd_psp_ring_page));
    flush_dma_range(amd_psp_cmd_page, sizeof(amd_psp_cmd_page));
    flush_dma_range(amd_psp_fence_page, sizeof(amd_psp_fence_page));

    const uint64_t ring_gva = (uint64_t)GPU_VA_PSP_RING_PAGE * 4096ull;
    mmio_w32(r->c2pmsg_69, (uint32_t)ring_gva);
    mmio_w32(r->c2pmsg_70, (uint32_t)(ring_gva >> 32));
    mmio_w32(r->c2pmsg_71, sizeof(amd_psp_ring_page));
    mmio_w32(r->c2pmsg_64, AMD_PSP_CTRL_INIT_KM);
    const AmdPspWaitResult init_wr = amd_psp_wait_c2pmsg_ex(r->c2pmsg_64, 0x80000000u, 0x8000FFFFu);
    if (init_wr != AMD_PSP_WAIT_OK) {
        if (init_wr == AMD_PSP_WAIT_UNVERIFIED) {
            /* P235a: INIT_GPCOM_RING timed out / bus faulted -> PSP may have latched ring_gva!
             * Attempt DESTROY_RINGS before allowing VM/ring unmap; quarantine & retain on failure. */
            amd_psp_ring_active = true;
            if (!amd_psp_ring_destroy(prof)) {
                amd_psp_destroy_unverified = true;
                quarantine_backend("AMD PSP INIT_GPCOM_RING unverified and DESTROY_RINGS failed");
            }
        }
        return false;
    }
    amd_psp_ring_active = true;
    amd_psp_fence_seq = 0u;

    /* 3. Submit SEPARATE GFX_CMD_ID_LOAD_IP_FW frames over PSP KM ring per Linux v6.14
     *    amdgpu_psp.c:2482-2623, imu_v11/12_0.c, amdgpu_rlc.c, gfx_v11_0.c, gfx_v12_0.c:
     *    - IMU: GFX_FW_TYPE_IMU_I (68) IRAM + GFX_FW_TYPE_IMU_D (69) DRAM
     *    - MES: GFX_FW_TYPE_CP_MES (33) code + GFX_FW_TYPE_MES_STACK (34) data
     *    - CP PFP/ME (direct graphics CP_RB0 mode; compute-only MEC 89/94..97 intentionally omitted):
     *        v2.0 RS64 (discrete GC11/GC12): 87, 90 [, 91], 88, 92 [, 93]
     *        v1.0 F32  (APU GC11):           CP_PFP (2) + CP_ME (1)
     *    - RLC: non-zero slices in order CNTL(22), GPM(20), SRM(21), IRAM(26), DRAM(48), RLCP(25), RLCV(7), RLC_G(8)
     *    - Trigger GFX_CMD_ID_AUTOLOAD_RLC (0x21) & verify CP_STAT==0 && RLC_RLCS_BOOTLOAD_STATUS.BOOTLOAD_COMPLETE==1! */
    if (!amd_psp_load_ip_fw(mmu, prof, r,
                            imu->image + imu->imu_iram_offset, imu->imu_iram_bytes,
                            AMD_PSP_FW_IMU_I) ||
        !amd_psp_load_ip_fw(mmu, prof, r,
                            imu->image + imu->imu_dram_offset, imu->imu_dram_bytes,
                            AMD_PSP_FW_IMU_D)) {
        amd_psp_abort_ring_and_release(mmu, prof, "AMD PSP ring destroy failed after IMU FW load failure");
        return false;
    }

    if (!amd_psp_load_ip_fw(mmu, prof, r,
                            mes->image + mes->mes_code_offset, mes->mes_code_bytes,
                            AMD_PSP_FW_CP_MES) ||
        !amd_psp_load_ip_fw(mmu, prof, r,
                            mes->image + mes->mes_data_offset, mes->mes_data_bytes,
                            AMD_PSP_FW_MES_STACK)) {
        amd_psp_abort_ring_and_release(mmu, prof, "AMD PSP ring destroy failed after MES FW load failure");
        return false;
    }

    const bool rs64_cp = (pfp->hdr_version_major == 2u);
    if (rs64_cp) {
        const bool has_pipe1 = (prof->arch == BARE_GPU_AMD_RDNA3);
        const bool pfp_ok =
            amd_psp_load_ip_fw(mmu, prof, r,
                               pfp->image + pfp->cp_code_offset, pfp->cp_code_bytes,
                               AMD_PSP_FW_RS64_PFP) &&
            amd_psp_load_ip_fw(mmu, prof, r,
                               pfp->image + pfp->cp_data_offset, pfp->cp_data_bytes,
                               AMD_PSP_FW_RS64_PFP_P0_STACK) &&
            (!has_pipe1 || amd_psp_load_ip_fw(mmu, prof, r,
                                              pfp->image + pfp->cp_data_offset, pfp->cp_data_bytes,
                                              AMD_PSP_FW_RS64_PFP_P1_STACK));
        const bool me_ok = pfp_ok &&
            amd_psp_load_ip_fw(mmu, prof, r,
                               me->image + me->cp_code_offset, me->cp_code_bytes,
                               AMD_PSP_FW_RS64_ME) &&
            amd_psp_load_ip_fw(mmu, prof, r,
                               me->image + me->cp_data_offset, me->cp_data_bytes,
                               AMD_PSP_FW_RS64_ME_P0_STACK) &&
            (!has_pipe1 || amd_psp_load_ip_fw(mmu, prof, r,
                                              me->image + me->cp_data_offset, me->cp_data_bytes,
                                              AMD_PSP_FW_RS64_ME_P1_STACK));
        if (!me_ok) {
            amd_psp_abort_ring_and_release(mmu, prof, "AMD PSP ring destroy failed after RS64 CP PFP/ME load failure");
            return false;
        }
    } else {
        if (!amd_psp_load_ip_fw(mmu, prof, r,
                                pfp->image + pfp->payload_offset, pfp->payload_bytes,
                                AMD_PSP_FW_CP_PFP) ||
            !amd_psp_load_ip_fw(mmu, prof, r,
                                me->image + me->payload_offset, me->payload_bytes,
                                AMD_PSP_FW_CP_ME)) {
            amd_psp_abort_ring_and_release(mmu, prof, "AMD PSP ring destroy failed after v1 CP PFP/ME load failure");
            return false;
        }
    }

    static const uint32_t rlc_fw_types[8] = {
        AMD_PSP_FW_RLC_CNTL,      /* 22 */
        AMD_PSP_FW_RLC_GPM,       /* 20 */
        AMD_PSP_FW_RLC_SRM,       /* 21 */
        AMD_PSP_FW_RLC_IRAM,      /* 26 */
        AMD_PSP_FW_RLC_DRAM_BOOT, /* 48 */
        AMD_PSP_FW_RLC_P,         /* 25 */
        AMD_PSP_FW_RLC_V,         /*  7 */
        AMD_PSP_FW_RLC_G,         /*  8 (loaded LAST before AUTOLOAD_RLC!) */
    };
    for (unsigned s = 0u; s < 8u; ++s) {
        if (rlc->rlc_slice_bytes[s] == 0u)
            continue;
        if (!amd_psp_load_ip_fw(mmu, prof, r,
                                rlc->image + rlc->rlc_slice_offset[s], rlc->rlc_slice_bytes[s],
                                rlc_fw_types[s])) {
            amd_psp_abort_ring_and_release(mmu, prof, "AMD PSP ring destroy failed after RLC FW load failure");
            return false;
        }
    }

    amd_rlc_active = true;
    if (!amd_psp_autoload_rlc(r) || !amd_gc11_wait_rlc_autoload(prof, is_rdna_apu)) {
        if (!amd_rlc_stop()) {
            amd_rlc_stop_unverified = true;
            quarantine_backend("AMD RLC failed to stop after autoload failure");
            return false;
        }
        amd_psp_abort_ring_and_release(mmu, prof, "AMD PSP ring destroy failed after RLC autoload failure");
        return false;
    }

    /* Configure RS64 PFP/ME 64-bit start PCs & pipe resets AFTER RLC autoload completes! */
    if (rs64_cp && !amd_gc11_config_gfx_rs64(prof, pfp, me)) {
        if (!amd_rlc_stop()) {
            amd_rlc_stop_unverified = true;
            quarantine_backend("AMD RLC failed to stop after RS64 CP start-PC config failure");
            return false;
        }
        amd_psp_abort_ring_and_release(mmu, prof, "AMD PSP ring destroy failed after RS64 CP start-PC config failure");
        return false;
    }

    /* Enable RLC SRM (gfx_v11_0_rlc_enable_srm / gfx_v12_0_rlc_enable_srm) */
    const uint32_t srm_cur = mmio_r32(AMD_GC11_RLC_SRM_CNTL);
    if (srm_cur == 0xFFFFFFFFu) {
        if (!amd_rlc_stop()) {
            amd_rlc_stop_unverified = true;
            quarantine_backend("AMD RLC failed to stop on RLC_SRM_CNTL fault");
            return false;
        }
        amd_psp_abort_ring_and_release(mmu, prof, "AMD PSP ring destroy failed on RLC_SRM_CNTL fault");
        return false;
    }
    mmio_w32(AMD_GC11_RLC_SRM_CNTL, (srm_cur & ~3u) | 3u); /* AUTO_INCR_ADDR | SRM_ENABLE */

    /* 4. Only AFTER IMU, MES, CP PFP+ME, RLC + AUTOLOAD_RLC readiness (and RS64 start-PC/reset on v2) succeed:
     *    program exact 64-bit mes_uc_start_addr (+0x38/+0x3C) shifted right by 2 and enable MES pipe 0! */
    if (!amd_mes_set_enable(true, mes->mes_uc_start_addr)) {
        if (!amd_mes_set_enable(false, 0ull)) {
            amd_cp_halt_unverified = true;
            quarantine_backend("AMD MES halt unverified after MES enable failure");
            return false;
        }
        if (!amd_rlc_stop()) {
            amd_rlc_stop_unverified = true;
            quarantine_backend("AMD RLC failed to stop after MES enable failure");
            return false;
        }
        amd_psp_abort_ring_and_release(mmu, prof, "AMD PSP ring destroy failed after MES enable failure");
        return false;
    }
    return true;
}

static void amd_clear_rb0_policy(const BareGpuProfile *prof)
{
    if (!prof || !active_mmio || prof->vendor != BARE_GPU_VENDOR_AMD)
        return;
    if (prof->arch >= BARE_GPU_AMD_RDNA3)
        mmio_w32(AMD_GC11_CP_RB_ACTIVE, 0u);
    if (prof->submit_model != BARE_GPU_SUBMIT_AMD_PM4_LEGACY) {
        mmio_w32(AMD_CP_RB_WPTR_POLL_CNTL, 0u);
        if (prof->arch >= BARE_GPU_AMD_RDNA1) {
            mmio_w32(AMD_GC10_DOORBELL_CNTL, 0u);
            mmio_w32(AMD_GFX9_DOORBELL_LOWER, 0u);
            mmio_w32(AMD_GFX9_DOORBELL_UPPER, 0u);
            mmio_w32(AMD_GC10_WPTR_POLL_LO, 0u);
            mmio_w32(AMD_GC10_WPTR_POLL_HI, 0u);
        } else {
            mmio_w32(AMD_GFX6_WPTR_POLL_LO, 0u);
            mmio_w32(AMD_GFX6_WPTR_POLL_HI, 0u);
            if (prof->arch >= BARE_GPU_AMD_GCN3)
                mmio_w32(AMD_GFX8_DOORBELL_CNTL, 0u);
            if (prof->arch == BARE_GPU_AMD_VEGA) {
                mmio_w32(AMD_GFX9_DOORBELL_LOWER, 0u);
                mmio_w32(AMD_GFX9_DOORBELL_UPPER, 0u);
            }
        }
        mmio_w32(AMD_CP_RB0_RPTR_ADDR, 0u);
        mmio_w32(AMD_CP_RB0_RPTR_ADDR_HI, 0u);
    } else {
        mmio_w32(AMD_CP_RB0_RPTR_ADDR, 0u);
        mmio_w32(AMD_CP_RB0_RPTR_ADDR_HI, 0u);
    }
    mmio_w32(AMD_CP_RB0_CNTL, 0u);
    amd_rb0_wptr64 = 0ull;
    ring_2d_write_idx = 0u;
    zero_bytes(amd_wb_page, 128u);
    flush_dma_range(amd_wb_page, 128u);
}

static bool verify_registered_fw_identity(const BareGpuProfile *prof)
{
    if (!prof)
        return false;
    for (unsigned k = 1u; k < (unsigned)BARE_GPU_FW_KIND_COUNT; ++k) {
        const BareGpuFwParsed *fw = &registered_fw[k];
        if (!fw->valid)
            continue;
        if (!fw->image || fw->image_bytes == 0u)
            return false;
        uint8_t live_sha[32];
        bare_gpu_fw_sha256(fw->image, fw->image_bytes, live_sha);
        uint8_t diff = 0u;
        for (unsigned b = 0u; b < 32u; ++b)
            diff |= (uint8_t)(live_sha[b] ^ fw->sha256[b]);
        if (diff != 0u)
            return false;
        if (!bare_gpu_fw_verify_chip_digest((BareGpuFwKind)k, (uint16_t)prof->arch, prof->fw_chip,
                                            live_sha, false))
            return false;
    }
    return true;
}

#include "gpu_universal/gp107_queue.h"
#include "gpu_universal/gp107_clear.h"
#include "gpu_universal/gp107_shader.h"
#include "gpu_universal/gp107_transfer.h"
#include "gpu_universal/gp107_sampler.h"
#include "gpu_universal/gp107_draw.h"
#include "gpu_universal/gp107_guest.h"
#include "gpu_universal/gp107_submit.h"

/* Verify independent clears of both halves of a 64x32 surface, including
 * both guard pages, before advertising a working graphics channel. */
static bool gp107_channel_check(uint32_t binding)
{
    uint32_t *ctx = gr_data[0];
    ctx[4] = ctx[5] = ctx[6] = ctx[8] = ctx[10] = ctx[11] = 0;
    ctx[7] = 1;
    flush_dma_range(ctx, 4096);
    if (mmio_r32(NV_PCCSR_CHANNEL_INST0) || !gp107_wait_idle(GP107_LIST_STATUS)) return false;
    mmio_w32(NV_PCCSR_CHANNEL_INST0, binding);
    if (mmio_r32(NV_PCCSR_CHANNEL_INST0) != binding) return false;
    mmio_w32(GP107_CH_CONTROL, 0x400);
    mmio_w32(NV_PFIFO_RUNLIST_SUBMIT, 2);
    if (!gp107_wait_idle(GP107_LIST_STATUS)) return false;
    gpu_delay_us(500);
    for (unsigned side = 0; side < 2; ++side) {
        const unsigned x = side * 32, seq = 0x4abc7000 + side;
        if (!gp107_encode_clear(ring_2d, GPU_CMD_RING_DWORDS, GR_BASE + 0x200000,
                                GPU_VA_FENCE_PAGE * 4096u + 12, seq, x, 0, x + 32, 32, 0,
                                side ? 0x3f800000 : 0, 0x3f800000) ||
            !gp107_submit_sync(binding, GP107_CLEAR_WORDS, seq))
            return false;
        flush_dma_range(gr_data[511], 16384);
        for (unsigned j = 0; j < 4096; ++j) {
            uint32_t expected = 0;
            if (j >= 1024 && j < 3072) expected = (j & 32) ? (side ? 0xff00ffffu : 0u) : 0xff0000ffu;
            if (((volatile uint32_t *)gr_data)[511 * 1024 + j] != expected) return false;
        }
    }
    if (!gp107_texture_programs(gr_data[528], 1024) || !gp107_color_programs(gr_data[530], 1024))
        return false;
    flush_dma_range(gr_data[528], 12288);
    return true;
}
static uint32_t gp107_saved_fifo;

static bool arm_native_hw_ring(BarePci dev, const BareGpuProfile *prof)
{
    if (prof && prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107 &&
        (active_caps.pci_device != 0x1c82 || gp107_sec2_owned || gp107_wpr_locked || gr_mapped))
        return false;
    kabini_needs_context = prof && prof->vendor == BARE_GPU_VENDOR_AMD &&
        prof->arch == BARE_GPU_AMD_GCN2 && prof->fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI;
    active_mmio = 0u;
    /* The isolated Cherryview renderer owns the shared render ring.
     * Keep the existing reservation across boot and resume. */
    if (active_boot && (active_boot->framebuffer.span.size ||
                        (active_boot->flags & BARE_EXPERIMENTAL_GEN8)) &&
        prof->arch == BARE_GPU_INTEL_GEN8 &&
        (bare_pci_read(dev, 0) & 0xfffcffffu) == 0x22b08086u) {
        bare_serial("Fenix86: reserving Cherryview scanout and render ring\n");
        return false;
    }
    if (uefi_mmio_map_failed)
        return false;
    /* Refuse incomplete GR inputs before enabling any engines or DMA. */
    if (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107) {
        for (unsigned k = BARE_GPU_FW_NV_GR_NONCTX; k <= BARE_GPU_FW_NV_GR_METHOD_INIT; ++k)
            if (!registered_fw[k].valid) return false;
    }
    if (!verify_registered_fw_identity(prof))
        return false;
    const BareGpuMmuModel mmu = select_mmu_model(prof);
    if (mmu == BARE_GPU_MMU_NONE)
        return false;

    /* 0. Production Intel VT-d (DMAR) & AMD-Vi (IVRS) attach & IOMMU safety check BEFORE touching device DMA */
    bool acpi_checked_by_iommu = false;
    if (!dma_ops && active_boot && active_boot->rsdp) {
        const BareGpuDmaOps *auto_vtd_ops = NULL;
        const BareGpuDmaOps *auto_amdvi_ops = NULL;
        if (!bare_iommu_vtd_attach(active_boot, dev.address, &auto_vtd_ops)) {
            active_caps.iommu_blocked = true;
            active_caps.iommu_mapped = false;
            return false;
        }
        if (!bare_iommu_amdvi_attach(active_boot, dev.address, &auto_amdvi_ops)) {
            if (auto_vtd_ops)
                bare_iommu_vtd_detach();
            active_caps.iommu_blocked = true;
            active_caps.iommu_mapped = false;
            return false;
        }
        if (auto_vtd_ops && auto_amdvi_ops) {
            /* Ambiguous dual IOMMU claiming same GPU -> fail-closed */
            bare_iommu_vtd_detach();
            bare_iommu_amdvi_detach();
            active_caps.iommu_blocked = true;
            active_caps.iommu_mapped = false;
            return false;
        }
        acpi_checked_by_iommu = true;
        if (auto_vtd_ops) {
            dma_ops = auto_vtd_ops;
            vtd_attached_auto = true;
        } else if (auto_amdvi_ops) {
            dma_ops = auto_amdvi_ops;
            amdvi_attached_auto = true;
        }
    }
    if (!check_iommu_safe(acpi_checked_by_iommu)) {
        if (vtd_attached_auto) {
            bare_iommu_vtd_detach();
            dma_ops = NULL;
            vtd_attached_auto = false;
        }
        if (amdvi_attached_auto) {
            bare_iommu_amdvi_detach();
            dma_ops = NULL;
            amdvi_attached_auto = false;
        }
        return false;
    }

    if (prof->vendor == BARE_GPU_VENDOR_AMD) {
        const uint32_t win = (prof->arch >= BARE_GPU_AMD_VEGA) ? GPU_MMIO_AMD_SOC15_BYTES : GPU_MMIO_AMD_BYTES;
        uintptr_t base = bare_pci_mmio(dev, 0x24u, win, true);
        active_mmio = base ? base : bare_pci_mmio(dev, 0x18u, win, true);
    } else if (prof->vendor == BARE_GPU_VENDOR_INTEL) {
        const uint32_t win = (mmu == BARE_GPU_MMU_INTEL_GGTT_64) ? GPU_MMIO_INTEL_64_BYTES : GPU_MMIO_INTEL_32_BYTES;
        active_mmio = bare_pci_mmio(dev, 0x10u, win, true);
    } else {
        active_mmio = bare_pci_mmio(dev, 0x10u, GPU_MMIO_NV_BYTES, true);
    }
    if (!active_mmio)
        goto fail_detach;

    bare_pci_enable_dma(dev);
    const uint16_t pci_cmd = (uint16_t)(bare_pci_read(dev, 4u) & 0xFFFFu);
    if (pci_cmd == 0xFFFFu || (pci_cmd & 0x06u) != 0x06u)
        goto fail_detach;

    bool amd_legacy_cold_loaded = false;

    /* 1. Verify hardware liveness & documented firmware/context readiness gates */
    if (prof->vendor == BARE_GPU_VENDOR_INTEL) {
        if (mmio_r32(INTEL_RCS_RING_HEAD) == 0xFFFFFFFFu)
            goto fail_detach;
        if (intel_has_bcs(prof) && mmio_r32(INTEL_BCS_RING_HEAD) == 0xFFFFFFFFu)
            goto fail_detach;
        /* Intel Xe-LP..Xe3 require GuC firmware authenticated & READY in GUC_STATUS (0xC000).
         * Per Linux v6.14 xe_guc_regs.h / xe_guc.c / guc_errors_abi.h:
         *   AUTH_GOOD (2<<30) && UKERNEL_READY (0xF0<<8) && !MIA_IN_RESET && no BootROM/uKernel errors. */
        if (prof->caps & BARE_GPU_CAP_REQUIRES_GUC) {
            const int guc_eval = intel_guc_status_eval(mmio_r32(INTEL_GUC_STATUS));
            if (guc_eval < 0)
                goto fail_detach;
            if (guc_eval == 0) {
                if (!intel_guc_cold_boot(mmu, prof))
                    goto fail_detach;
            }
            active_caps.fw_verified = true;
        }
    } else if (prof->vendor == BARE_GPU_VENDOR_AMD) {
        if (mmio_r32(AMD_GRBM_STATUS) == 0xFFFFFFFFu)
            goto fail_detach;
        /* P232: AMD TeraScale 1-3 (R600/RV6xx/RS780/RV7xx/Evergreen/Northern Islands) CP cold-boot per
         * Linux v6.14 drivers/gpu/drm/radeon/{r600.c:2644, rv770.c:1089, evergreen.c:2964, ni.c:1497}.
         * NEVER trust an unverified CP_ME_CNTL==0 at probe/resume time: always halt CP, load chip-exact
         * big-endian (be32_to_cpup) PFP + ME microcode (R600/RV6xx/RS780: ME before PFP, 3x ME words!),
         * then program ring + PACKET3_ME_INITIALIZE + unhalt + verify RPTR==7! */
        if (prof->submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY) {
            uint32_t me_cntl = mmio_r32(AMD_CP_ME_CNTL);
            if (me_cntl == 0xFFFFFFFFu)
                goto fail_detach;
            const BareGpuFwParsed *pfp = &registered_fw[BARE_GPU_FW_AMD_PFP];
            const BareGpuFwParsed *me  = &registered_fw[BARE_GPU_FW_AMD_ME];
            uint32_t exp_pfp = 0u, exp_me = 0u;
            bool is_cayman = false, is_r600 = false;
            switch (prof->fw_chip) {
            case BARE_GPU_FW_CHIP_AMD_R600:
            case BARE_GPU_FW_CHIP_AMD_RV610:
            case BARE_GPU_FW_CHIP_AMD_RV620:
            case BARE_GPU_FW_CHIP_AMD_RV630:
            case BARE_GPU_FW_CHIP_AMD_RV635:
            case BARE_GPU_FW_CHIP_AMD_RV670:
            case BARE_GPU_FW_CHIP_AMD_RS780:
                exp_pfp = 576u * 4u;        /* R600_PFP_UCODE_SIZE = 576 DW (2304 B) */
                exp_me  = 1792u * 3u * 4u;  /* R600_PM4_UCODE_SIZE * 3 = 5376 DW (21504 B) */
                is_r600 = true;
                break;
            case BARE_GPU_FW_CHIP_AMD_RV770:
            case BARE_GPU_FW_CHIP_AMD_RV730:
            case BARE_GPU_FW_CHIP_AMD_RV710:
                exp_pfp = 848u * 4u;  /* R700_PFP_UCODE_SIZE = 848 DW */
                exp_me  = 1360u * 4u; /* R700_PM4_UCODE_SIZE = 1360 DW */
                break;
            case BARE_GPU_FW_CHIP_AMD_CYPRESS:
            case BARE_GPU_FW_CHIP_AMD_JUNIPER:
            case BARE_GPU_FW_CHIP_AMD_REDWOOD:
            case BARE_GPU_FW_CHIP_AMD_CEDAR:
            case BARE_GPU_FW_CHIP_AMD_PALM:
            case BARE_GPU_FW_CHIP_AMD_SUMO:
            case BARE_GPU_FW_CHIP_AMD_SUMO2:
            case BARE_GPU_FW_CHIP_AMD_BARTS:
            case BARE_GPU_FW_CHIP_AMD_TURKS:
            case BARE_GPU_FW_CHIP_AMD_CAICOS:
                exp_pfp = 1120u * 4u; /* EVERGREEN_PFP_UCODE_SIZE = 1120 DW */
                exp_me  = 1376u * 4u; /* EVERGREEN_PM4_UCODE_SIZE = 1376 DW */
                break;
            case BARE_GPU_FW_CHIP_AMD_CAYMAN:
            case BARE_GPU_FW_CHIP_AMD_ARUBA:
                exp_pfp = 2176u * 4u; /* CAYMAN_PFP_UCODE_SIZE = 2176 DW */
                exp_me  = 2176u * 4u; /* CAYMAN_PM4_UCODE_SIZE = 2176 DW */
                is_cayman = true;
                break;
            default:
                goto fail_detach;
            }
            if (!pfp->valid || !me->valid ||
                pfp->payload_offset != 0u || pfp->ip_version != 0x52414445u || pfp->payload_bytes != exp_pfp ||
                me->payload_offset != 0u  || me->ip_version != 0x52414445u  || me->payload_bytes != exp_me)
                goto fail_detach;
            if (!amd_cp_halt_and_verify(prof)) {
                amd_cp_halt_unverified = true;
                hw_owned = true;
                quarantine_backend("AMD legacy CP failed to halt before microcode upload");
                return false;
            }
            if (!is_cayman)
                mmio_w32(AMD_CP_RB0_CNTL, (1u << 27) | (15u << 8) | 3u); /* RB_NO_UPDATE | RB_BLKSZ(15) | RB_BUFSZ(3) */
            if (prof->arch == BARE_GPU_AMD_TERASCALE1) {
                mmio_w32(AMD_GRBM_SOFT_RESET, AMD_GRBM_RESET_CP_ONLY); /* SOFT_RESET_CP (r600.c:2661 / rv770.c:1105) */
                (void)mmio_r32(AMD_GRBM_SOFT_RESET);
                gpu_delay_us(15000ull);
                mmio_w32(AMD_GRBM_SOFT_RESET, 0u);
            }
            if (is_r600) {
                /* Linux v6.14 r600.c:2666-2679: R600/RV6xx/RS780 loads ME BEFORE PFP! */
                mmio_w32(AMD_LEGACY_CP_ME_WADDR, 0u);
                for (uint32_t off = 0u; off < exp_me; off += 4u) {
                    const uint8_t *p = me->image + off;
                    mmio_w32(AMD_LEGACY_CP_ME_DATA,
                             ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                             ((uint32_t)p[2] << 8)  | (uint32_t)p[3]);
                }
                mmio_w32(AMD_CP_PFP_UCODE_ADDR, 0u);
                for (uint32_t off = 0u; off < exp_pfp; off += 4u) {
                    const uint8_t *p = pfp->image + off;
                    mmio_w32(AMD_CP_PFP_UCODE_DATA,
                             ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                             ((uint32_t)p[2] << 8)  | (uint32_t)p[3]);
                }
            } else {
                mmio_w32(AMD_CP_PFP_UCODE_ADDR, 0u);
                for (uint32_t off = 0u; off < exp_pfp; off += 4u) {
                    const uint8_t *p = pfp->image + off;
                    mmio_w32(AMD_CP_PFP_UCODE_DATA,
                             ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                             ((uint32_t)p[2] << 8)  | (uint32_t)p[3]);
                }
                mmio_w32(AMD_CP_PFP_UCODE_ADDR, 0u);
                mmio_w32(AMD_LEGACY_CP_ME_WADDR, 0u);
                for (uint32_t off = 0u; off < exp_me; off += 4u) {
                    const uint8_t *p = me->image + off;
                    mmio_w32(AMD_LEGACY_CP_ME_DATA,
                             ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                             ((uint32_t)p[2] << 8)  | (uint32_t)p[3]);
                }
            }
            mmio_w32(AMD_CP_PFP_UCODE_ADDR, 0u);
            mmio_w32(AMD_LEGACY_CP_ME_WADDR, 0u);
            mmio_w32(AMD_LEGACY_CP_ME_RADDR, 0u);
            /* Defer CP unhalt until after GPU page tables + ring base/RPTR + PACKET3_ME_INITIALIZE!
             * (Linux v6.14 r600.c:2686-2766, evergreen.c:2996-3120, ni.c:1524-1701) */
            amd_legacy_cold_loaded = true;
        } else {
            /* P233a/b: Strict CP ownership & full-halt gate BEFORE ANY VM or RB0 writes on ALL AMD GCN1..RDNA4!
             * NEVER trust a warm CP_ME_CNTL==0 or partial halt (e.g. 0x10000000), and NEVER allow missing FW.
             * Defer CP unhalt (CP_ME_CNTL=0) until AFTER VM, firmware load, AND RB0 ring setup! */
            const uint32_t cp_reg = amd_cp_me_cntl_reg(prof);
            const uint32_t cp_halt_mask = amd_cp_halt_mask(prof);
            const uint32_t me_cntl = mmio_r32(cp_reg);
            if (me_cntl == 0xFFFFFFFFu)
                goto fail_detach;

            const bool is_rdna34 = (prof->arch >= BARE_GPU_AMD_RDNA3);
            const bool is_rdna_apu =
                (prof->fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_0_1 ||
                 prof->fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_0_4 ||
                 prof->fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_0 ||
                 prof->fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_1 ||
                 prof->fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_2);
            const BareGpuFwParsed *psp = &registered_fw[BARE_GPU_FW_AMD_PSP_SOS];
            const BareGpuFwParsed *mes = &registered_fw[BARE_GPU_FW_AMD_MES];
            const BareGpuFwParsed *pfp = &registered_fw[BARE_GPU_FW_AMD_PFP];
            const BareGpuFwParsed *me  = &registered_fw[BARE_GPU_FW_AMD_ME];
            const BareGpuFwParsed *ce  = &registered_fw[BARE_GPU_FW_AMD_CE];
            const BareGpuFwParsed *rlc = &registered_fw[BARE_GPU_FW_AMD_RLC];
            const BareGpuFwParsed *imu = &registered_fw[BARE_GPU_FW_AMD_IMU];

            /* Validate required chip-exact firmware & IP compatibility BEFORE halting or mutating GPU state. */
            if (is_rdna34) {
                const uint16_t exp_gc_ip_major  = (prof->arch == BARE_GPU_AMD_RDNA3) ? 11u : 12u;
                const uint16_t exp_psp_ip_major = (prof->arch == BARE_GPU_AMD_RDNA3) ? 13u : 14u;
                const uint16_t exp_cp_hdr_maj   = is_rdna_apu ? 1u : 2u;
                const uint16_t exp_rlc_hdr_min  = (prof->arch == BARE_GPU_AMD_RDNA3) ? 3u : 2u;
                if (!mes->valid || !rlc->valid || !imu->valid ||
                    (mes->ip_version & 0xFFFFu) != exp_gc_ip_major ||
                    (rlc->ip_version & 0xFFFFu) != exp_gc_ip_major ||
                    (imu->ip_version & 0xFFFFu) != exp_gc_ip_major ||
                    rlc->hdr_version_major != 2u || rlc->hdr_version_minor != exp_rlc_hdr_min ||
                    rlc->rlc_slice_bytes[7] == 0u || rlc->rlc_slice_bytes[3] == 0u || rlc->rlc_slice_bytes[4] == 0u ||
                    imu->hdr_version_major != 1u || imu->imu_iram_bytes == 0u || imu->imu_dram_bytes == 0u ||
                    mes->mes_code_bytes == 0u || mes->mes_data_bytes == 0u ||
                    mes->mes_code_offset < 0x100u || mes->mes_data_offset < 0x100u ||
                    (uint64_t)mes->mes_code_offset + (uint64_t)mes->mes_code_bytes > (uint64_t)mes->image_bytes ||
                    (uint64_t)mes->mes_data_offset + (uint64_t)mes->mes_data_bytes > (uint64_t)mes->image_bytes ||
                    (!is_rdna_apu && (!psp->valid ||
                                      (psp->ip_version & 0xFFFFu) != exp_psp_ip_major ||
                                      psp->psp_comp_bytes[1] == 0u || psp->psp_comp_bytes[2] == 0u)) ||
                    !pfp->valid || !me->valid ||
                    (pfp->ip_version & 0xFFFFu) != exp_gc_ip_major ||
                    (me->ip_version & 0xFFFFu) != exp_gc_ip_major ||
                    pfp->hdr_version_major != exp_cp_hdr_maj ||
                    me->hdr_version_major != exp_cp_hdr_maj ||
                    pfp->payload_offset < 0x100u || me->payload_offset < 0x100u ||
                    (exp_cp_hdr_maj == 2u &&
                     (pfp->cp_code_bytes == 0u || pfp->cp_data_bytes == 0u ||
                      pfp->cp_code_offset < 0x100u || pfp->cp_data_offset < 0x100u ||
                      pfp->cp_uc_start_addr == 0ull || (pfp->cp_uc_start_addr & 3ull) != 0ull ||
                      (uint64_t)pfp->cp_code_offset + (uint64_t)pfp->cp_code_bytes > (uint64_t)pfp->image_bytes ||
                      (uint64_t)pfp->cp_data_offset + (uint64_t)pfp->cp_data_bytes > (uint64_t)pfp->image_bytes ||
                      me->cp_code_bytes == 0u || me->cp_data_bytes == 0u ||
                      me->cp_code_offset < 0x100u || me->cp_data_offset < 0x100u ||
                      me->cp_uc_start_addr == 0ull || (me->cp_uc_start_addr & 3ull) != 0ull ||
                      (uint64_t)me->cp_code_offset + (uint64_t)me->cp_code_bytes > (uint64_t)me->image_bytes ||
                      (uint64_t)me->cp_data_offset + (uint64_t)me->cp_data_bytes > (uint64_t)me->image_bytes)))
                    goto fail_detach;
            } else {
                if (!pfp->valid || !me->valid || !ce->valid ||
                    pfp->payload_offset < 0x100u || me->payload_offset < 0x100u || ce->payload_offset < 0x100u)
                    goto fail_detach;
            }

            /* Require verified full CP halt (all halt bits set) BEFORE programming VM/GART or ring! */
            if ((me_cntl & cp_halt_mask) != cp_halt_mask) {
                if (!amd_cp_halt_and_verify(prof)) {
                    amd_cp_halt_unverified = true;
                    hw_owned = true;
                    quarantine_backend("AMD CP failed to verify full halt before VM/ring setup");
                    return false;
                }
            }
            if (is_rdna34) {
                const uint32_t mes_cntl = mmio_r32(AMD_GC11_CP_MES_CNTL);
                if (mes_cntl == 0xFFFFFFFFu)
                    goto fail_detach;
                if ((mes_cntl & AMD_MES_HALT) == 0u || (mes_cntl & AMD_MES_PIPE0_ACTIVE) != 0u) {
                    if (!amd_mes_set_enable(false, 0ull)) {
                        amd_cp_halt_unverified = true;
                        hw_owned = true;
                        quarantine_backend("AMD MES failed to halt before VM/PSP setup");
                        return false;
                    }
                }
            }

            /* Enable generation-exact VM/GART/GMC/GFXHUB while CP (and MES) is verified halted! */
            if (!program_hw_page_tables(mmu, prof, active_lfb, active_lfb_size))
                goto fail_detach;
            active_caps.mmu_model = mmu;
            active_caps.hw_mmu_programmed = true;

            if (is_rdna34) {
                if (!amd_psp_mes_cold_boot(mmu, prof, psp, mes, pfp, me, rlc, imu, is_rdna_apu)) {
                    if (amd_shutdown_unverified()) {
                        hw_owned = true;
                        return false;
                    }
                    goto fail_unmap;
                }
            } else {
                /* Linux v6.14 gfx_6_0_d.h / gfx_7_2_d.h vs gfx_8_0_d.h / gc_{9_0,10_1_0}_offset.h:
                 * GCN 1-2 use 0xC150..0xC16C; GCN 3/Polaris/Vega/RDNA 1-2 use 0x3E050..0x3E064. */
                const bool use_gfx8_ports = (prof->arch >= BARE_GPU_AMD_GCN3);
                const uint32_t reg_pfp_addr = use_gfx8_ports ? AMD_GFX8_CP_PFP_ADDR : AMD_CP_PFP_UCODE_ADDR;
                const uint32_t reg_pfp_data = use_gfx8_ports ? AMD_GFX8_CP_PFP_DATA : AMD_CP_PFP_UCODE_DATA;
                const uint32_t reg_me_waddr = use_gfx8_ports ? AMD_GFX8_CP_ME_WADDR : AMD_LEGACY_CP_ME_WADDR;
                const uint32_t reg_me_data  = use_gfx8_ports ? AMD_GFX8_CP_ME_DATA  : AMD_LEGACY_CP_ME_DATA;
                const uint32_t reg_ce_addr  = use_gfx8_ports ? AMD_GFX8_CP_CE_ADDR  : AMD_GFX6_CP_CE_ADDR;
                const uint32_t reg_ce_data  = use_gfx8_ports ? AMD_GFX8_CP_CE_DATA  : AMD_GFX6_CP_CE_DATA;
                mmio_w32(reg_pfp_addr, 0u);
                for (uint32_t off = 0u; off < pfp->payload_bytes; off += 4u) {
                    const uint8_t *p = pfp->image + pfp->payload_offset + off;
                    mmio_w32(reg_pfp_data, (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                                           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
                }
                mmio_w32(reg_me_waddr, 0u);
                for (uint32_t off = 0u; off < me->payload_bytes; off += 4u) {
                    const uint8_t *p = me->image + me->payload_offset + off;
                    mmio_w32(reg_me_data, (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                                          ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
                }
                mmio_w32(reg_ce_addr, 0u);
                for (uint32_t off = 0u; off < ce->payload_bytes; off += 4u) {
                    const uint8_t *p = ce->image + ce->payload_offset + off;
                    mmio_w32(reg_ce_data, (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                                          ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
                }
            }
        }
    } else if (prof->vendor == BARE_GPU_VENDOR_NVIDIA) {
        const uint32_t boot0 = mmio_r32(NV_PMC_BOOT_0);
        if (boot0 == 0u || boot0 == 0xFFFFFFFFu)
            goto fail_detach;
        if (prof->caps & BARE_GPU_CAP_REQUIRES_GSP) {
            /* P226: Strict ownership gate (check_nv_warm.py): NEVER assume ownership of a pre-existing
             * or foreign warm GSP state (MAILBOX0 != 0, RISCV_ACTIVE != 0, or WPR2 already programmed).
             * Only a fresh cold boot from clean state with all 3 validated R570.144 blobs, real Radix3 +
             * 256B GspFwWprMeta + LibOS/RMARGS + GSP_INIT_DONE + 7 hierarchical RM allocations may arm! */
            uint32_t gsp_mb = mmio_r32(NV_PGSP_FALCON_MAILBOX0);
            const uint32_t riscv_st = mmio_r32(NV_PGSP_RISCV_ACTIVE);
            const uint32_t wpr2_hi = mmio_r32(NV_PFB_WPR2_HIGH);
            if (gsp_mb != 0u || riscv_st == 0xFFFFFFFFu || (riscv_st & 1u) != 0u ||
                wpr2_hi == 0xFFFFFFFFu || (wpr2_hi >> 4) != 0u)
                goto fail_detach;

            uint32_t wpr_rev = 0u, cls_gpfifo = 0u, cls_copy = 0u, cls_3d = 0u;
            if (prof->arch == BARE_GPU_NV_TURING) {
                wpr_rev = 1u; cls_gpfifo = 0xC46Fu; cls_copy = 0xC5B5u; cls_3d = 0xC597u;
            } else if (prof->arch == BARE_GPU_NV_AMPERE) {
                /* GA100 uses LibOS2 (wpr_rev=1, desc_ver=4, .fwsignature_ga100 in tu102 gsp-570.144.bin);
                 * GA102..GA107 use LibOS3 (wpr_rev=2, desc_ver=5, .fwsignature_ga10x in ga102 gsp-570.144.bin). */
                wpr_rev = (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GA100) ? 1u : 2u;
                cls_gpfifo = 0xC56Fu; cls_copy = 0xC6B5u; cls_3d = 0xC697u;
            } else if (prof->arch == BARE_GPU_NV_ADA) {
                wpr_rev = 2u; cls_gpfifo = 0xC86Fu; cls_copy = 0xC8B5u; cls_3d = 0xC797u;
            } else if (prof->arch == BARE_GPU_NV_BLACKWELL) {
                wpr_rev = 2u; cls_gpfifo = 0xC96Fu; cls_copy = 0xC9B5u; cls_3d = 0xC997u;
            } else {
                goto fail_detach;
            }
            const BareGpuFwParsed *bl  = &registered_fw[BARE_GPU_FW_NV_BOOTER_LOAD];
            const BareGpuFwParsed *bt  = &registered_fw[BARE_GPU_FW_NV_BOOTLOADER];
            const BareGpuFwParsed *gsp = &registered_fw[BARE_GPU_FW_NV_GSP];
            if (!bl->valid || !bt->valid || !gsp->valid)
                goto fail_detach;

            /* Strictly parse real R570+ ELF64 .fwimage + GPU-family .fwsignature_<arch>, bootloader descriptor,
             * and booter_load HS (or Blackwell ELF32 FMC) sections Ă˘â‚¬â€ť never map raw containers or copy ELF header as sig! */
            const char *sig_sec = bare_gpu_fw_nv_gsp_sig_section(active_caps.pci_device);
            uint32_t fw_off = 0u, fw_sz = 0u, sig_off = 0u, sig_sz = 0u;
            if (!sig_sec ||
                !bare_gpu_fw_find_elf64_section(gsp->image, gsp->image_bytes, ".fwimage", &fw_off, &fw_sz) ||
                !bare_gpu_fw_find_elf64_section(gsp->image, gsp->image_bytes, sig_sec, &sig_off, &sig_sz) ||
                sig_sz == 0u || sig_sz > sizeof(nv_gsp_sig_page) ||
                ((uint64_t)fw_off < (uint64_t)sig_off + sig_sz && (uint64_t)sig_off < (uint64_t)fw_off + fw_sz))
                goto fail_detach;

            BareGpuNvBlInfo bl_info;
            if (!bare_gpu_fw_parse_nv_bl(bt->image, bt->image_bytes, &bl_info) ||
                bl_info.desc_version != ((wpr_rev == 1u) ? 4u : 5u))
                goto fail_detach;

            const bool bl_is_elf32_fmc = (bl->ip_version == 0x464C4532u);
            BareGpuNvHsInfo hs_info;
            zero_bytes(&hs_info, sizeof(hs_info));
            if (bl_is_elf32_fmc) {
                if (prof->arch != BARE_GPU_NV_BLACKWELL)
                    goto fail_detach;
            } else {
                if (!bare_gpu_fw_parse_nv_hs(bl->image, bl->image_bytes, &hs_info))
                    goto fail_detach;
            }

            uint64_t bl_dma = 0u, bt_dma = 0u, wpr_dma = 0u, sig_dma = 0u;
            uint64_t radix_dma = 0u, rmargs_dma = 0u, libos_dma = 0u;
            if (!nv_gsp_shared_setup(&rmargs_dma, &libos_dma))
                goto fail_detach;

            const uint8_t *fw_aligned = nv_gsp_stage_aligned(gsp->image + fw_off, fw_sz, &nv_gsp_elf_raw);
            const uint8_t *bt_aligned = nv_gsp_stage_aligned(bt->image + bl_info.payload_offset,
                                                             bl_info.payload_bytes, &nv_gsp_boot_raw);
            if (!fw_aligned || !bt_aligned ||
                !nv_gsp_map_dma(bl->image + bl->payload_offset, bl->payload_bytes, &bl_dma) ||
                !nv_gsp_map_dma(bt_aligned, bl_info.payload_bytes, &bt_dma) || (bt_dma & 0xFFFull) != 0ull ||
                !nv_gsp_map_dma(nv_gsp_wpr_meta, sizeof(nv_gsp_wpr_meta), &wpr_dma) ||
                !nv_gsp_map_dma(nv_gsp_sig_page, sizeof(nv_gsp_sig_page), &sig_dma))
                goto fail_detach;

            /* Copy exact GPU-family .fwsignature_<arch> section bytes into 4 KiB DMA signature buffer. */
            zero_bytes(nv_gsp_sig_page, sizeof(nv_gsp_sig_page));
            for (uint32_t i = 0u; i < sig_sz; ++i)
                nv_gsp_sig_page[i] = gsp->image[sig_off + i];
            flush_dma_range(nv_gsp_sig_page, sizeof(nv_gsp_sig_page));

            if (!nv_gsp_radix_setup(fw_aligned, fw_sz, &radix_dma) ||
                !nv_gsp_build_wpr_meta(wpr_rev, radix_dma, fw_sz, bt_dma, bl_info.payload_bytes,
                                       sig_dma, sig_sz,
                                       (wpr_rev == 1u) ? 0ull : (uint64_t)bl_info.code_offset,
                                       (wpr_rev == 1u) ? 0ull : (uint64_t)bl_info.data_offset,
                                       (wpr_rev == 1u) ? 0ull : (uint64_t)bl_info.manifest_offset))
                goto fail_detach;

            /* Pre-queue exact R570.144 cold-boot init RPCs in order before starting GSP:
             *   1. SET_SYSTEM_INFO (fn=72): 928-byte GspSystemInfo with real 64-bit PCI BAR0/1/2, BDF & PCI IDs
             *   2. SET_REGISTRY    (fn=73): 82-byte PACKED_REGISTRY_TABLE (RMSecBusResetEnable, RMForcePcieConfigSave) */
            uint8_t reg_payload[82];
            if (!nv_gsp_build_system_info(dev, active_caps.pci_vendor, active_caps.pci_device, nv_gsp_sysinfo_buf) ||
                nv_gsp_build_registry(reg_payload) != sizeof(reg_payload) ||
                !nv_gsp_prequeue_cmd(NV_GSP_FN_SET_SYSTEM_INFO, nv_gsp_sysinfo_buf, sizeof(nv_gsp_sysinfo_buf)) ||
                !nv_gsp_prequeue_cmd(NV_GSP_FN_SET_REGISTRY, reg_payload, sizeof(reg_payload)))
                goto fail_detach;

            flush_dma_range(bl->image + bl->payload_offset, bl->payload_bytes);
            flush_dma_range(bt_aligned, bl_info.payload_bytes);
            flush_dma_range(fw_aligned, fw_sz);

            /* Reset GSP Falcon/RISC-V & wait for IMEM/DMEM scrubbing clear (turing-gsp-pri.c:40-81). */
            uint32_t rst = mmio_r32(NV_PGSP_FALCON_ENGINE_RESET);
            if (rst == 0xFFFFFFFFu)
                goto fail_detach;
            mmio_w32(NV_PGSP_FALCON_ENGINE_RESET, rst | 1u);
            if ((mmio_r32(NV_PGSP_FALCON_ENGINE_RESET) & 1u) == 0u)
                goto fail_detach;
            mmio_w32(NV_PGSP_FALCON_ENGINE_RESET, rst & ~1u);
            if ((mmio_r32(NV_PGSP_FALCON_ENGINE_RESET) & 1u) != 0u)
                goto fail_detach;
            for (unsigned poll = 0u; poll < 10000u; ++poll) {
                if ((mmio_r32(NV_PGSP_FALCON_DMACTL) & 6u) == 0u)
                    break;
                cpu_pause();
            }
            if ((mmio_r32(NV_PGSP_FALCON_DMACTL) & 6u) != 0u)
                goto fail_detach;

            /* Real R570.144 boot handoff (turing-gsp-start.c & sec2-pio-load/secure-booter.c):
             *   - Pass LibOS init args DMA in NV_PGSP_FALCON_MAILBOX0/1 (0x110040/0x110044)
             *   - Upload booter_load nonsecure IMEM + secure IMEM + DMEM (with patched sig_prod) to SEC2
             *   - Pass GspFwWprMeta DMA to SEC2 MAILBOX0/1 (0x084040/0x084044), set BOOTVEC, start CPUCTL
             *   - Write bootloader app_version to NV_PGSP_FALCON_OS (0x110080)
             *   - Verify RISCV_ACTIVE (0x111240) bit 0 + GSP_INIT_DONE (0x1001) on MSGQ! */
            nv_gsp_dma_armed = true;
            mmio_w32(NV_PGSP_FALCON_MAILBOX0, (uint32_t)libos_dma);
            mmio_w32(NV_PGSP_FALCON_MAILBOX1, (uint32_t)(libos_dma >> 32));
            if (!bl_is_elf32_fmc)
                nv_gsp_upload_sec2_hs(bl->image, &hs_info);
            mmio_w32(NV_PSEC_FALCON_MAILBOX0, (uint32_t)wpr_dma);
            mmio_w32(NV_PSEC_FALCON_MAILBOX1, (uint32_t)(wpr_dma >> 32));
            mmio_w32(NV_PSEC_FALCON_DMATRFBASE, (uint32_t)(bl_dma >> 8));
            mmio_w32(NV_PSEC_FALCON_DMATRFBASE1, (uint32_t)(bl_dma >> 40));
            mmio_w32(NV_PSEC_FALCON_BOOTVEC, bl_is_elf32_fmc ? 0u : hs_info.nonsec_off);
            mmio_w32(NV_PSEC_FALCON_CPUCTL, 0x00000002u); /* STARTCPU on SEC2 signed booter */
            mmio_w32(NV_PGSP_FALCON_OS, bl_info.app_version);

            bool riscv_up = false;
            for (unsigned poll = 0u; poll < 100000u; ++poll) {
                if ((mmio_r32(NV_PGSP_RISCV_ACTIVE) & 1u) != 0u) {
                    gsp_mb = mmio_r32(NV_PGSP_FALCON_MAILBOX0);
                    if (gsp_mb != 0u && gsp_mb != 0xFFFFFFFFu) {
                        riscv_up = true;
                        break;
                    }
                }
                cpu_pause();
            }
            if (!riscv_up || !nv_gsp_wait_init_done())
                goto fail_detach;

            /* R570.144 7-object hierarchical GSP_RM_ALLOC (fn=103) over CMDQ/MSGQ:
             * NV0000 root -> NV0080 device -> NV2080 subdevice -> NV90F1 VASpace -> 368B GPFIFO -> COPY -> 3D. */
            uint8_t root_params[120];
            zero_bytes(root_params, sizeof(root_params));
            nv_gsp_put32(root_params + 0u, NV_GSP_HANDLE_ROOT);
            nv_gsp_put32(root_params + 4u, 0xFFFFFFFFu); /* processID */
            if (!nv_r570_rm_alloc(NV_GSP_HANDLE_ROOT, NV_GSP_HANDLE_ROOT, NV_GSP_HANDLE_ROOT,
                                  0x0000u, root_params, sizeof(root_params)))
                goto fail_detach;
            nv_gsp_alloc_mask |= (1u << 0);
            nv_gsp_channel_active = true;

            uint8_t dev_params[56];
            zero_bytes(dev_params, sizeof(dev_params));
            nv_gsp_put32(dev_params + 0u, 0u);                 /* deviceId */
            nv_gsp_put32(dev_params + 4u, NV_GSP_HANDLE_ROOT); /* hClientShare */
            if (!nv_r570_rm_alloc(NV_GSP_HANDLE_ROOT, NV_GSP_HANDLE_ROOT, NV_GSP_HANDLE_DEVICE,
                                  0x0080u, dev_params, sizeof(dev_params)))
                goto fail_detach;
            nv_gsp_alloc_mask |= (1u << 1);

            uint8_t subdev_params[4];
            zero_bytes(subdev_params, sizeof(subdev_params));  /* subDeviceId = 0 */
            if (!nv_r570_rm_alloc(NV_GSP_HANDLE_ROOT, NV_GSP_HANDLE_DEVICE, NV_GSP_HANDLE_SUBDEVICE,
                                  0x2080u, subdev_params, sizeof(subdev_params)))
                goto fail_detach;
            nv_gsp_alloc_mask |= (1u << 2);

            /* Allocate real FERMI_VASPACE_A (0x90F1) with exact 48-byte NV_VASPACE_ALLOCATION_PARAMETERS
             * (R570.144 nvos.h & Linux nouveau/nvkm/subdev/gsp/rm/r535/vmm.c:52-68: bigPageSize +32, vaBase +40)! */
            uint8_t vas_params[48];
            zero_bytes(vas_params, sizeof(vas_params));
            nv_gsp_put32(vas_params + 0u,  0u);             /* index */
            nv_gsp_put32(vas_params + 4u,  0u);             /* flags */
            nv_gsp_put64(vas_params + 8u,  0x100000000ull); /* vaSize = 4 GiB */
            nv_gsp_put64(vas_params + 16u, 0ull);           /* vaStartInternal */
            nv_gsp_put64(vas_params + 24u, 0ull);           /* vaLimitInternal */
            nv_gsp_put32(vas_params + 32u, 0x10000u);       /* bigPageSize = 64 KiB (+32) */
            nv_gsp_put64(vas_params + 40u, 0ull);           /* vaBase (+40) */
            if (!nv_r570_rm_alloc(NV_GSP_HANDLE_ROOT, NV_GSP_HANDLE_DEVICE, NV_GSP_HANDLE_VASPACE,
                                  NV_GSP_CLASS_VASPACE, vas_params, sizeof(vas_params)))
                goto fail_detach;
            nv_gsp_alloc_mask |= (1u << 3);

            /* Exact 368-byte R570.144 NV_CHANNEL_ALLOC_PARAMS (alloc_channel.h / g_mem_desc_nvoc.h:104-105).
             * All 4 channel backing buffers live in host system RAM (PCIe DMA), so addressSpace = ADDR_SYSMEM (1)
             * and cacheAttrib = NV_MEMORY_CACHED (0) Ă˘â‚¬â€ť NEVER ADDR_FBMEM (2) for host DMA addresses! */
            uint8_t chan_params[368];
            zero_bytes(chan_params, sizeof(chan_params));
            const uint64_t gpfifo_gva = (uint64_t)GPU_VA_GPFIFO_PAGE * 4096ull;
            uint64_t inst_dma = 0ull, userd_dma = 0ull, mthdbuf_dma = 0ull;
            flush_dma_range(nv_inst_block, sizeof(nv_inst_block));
            flush_dma_range(nv_userd_page, sizeof(nv_userd_page));
            flush_dma_range(nv_mthdbuf_page, sizeof(nv_mthdbuf_page));
            if (!nv_gsp_map_dma(nv_inst_block, sizeof(nv_inst_block), &inst_dma) ||
                !nv_gsp_map_dma(nv_userd_page, sizeof(nv_userd_page), &userd_dma) ||
                !nv_gsp_map_dma(nv_mthdbuf_page, sizeof(nv_mthdbuf_page), &mthdbuf_dma))
                goto fail_detach;
            nv_gsp_put64(chan_params + 8u,   gpfifo_gva);      /* gpFifoOffset */
            nv_gsp_put32(chan_params + 16u,  512u);            /* gpFifoEntries */
            nv_gsp_put32(chan_params + 20u,  (1u << 21));      /* NVOS04_FLAGS: USERD_INDEX_PAGE_FIXED_TRUE */
            nv_gsp_put32(chan_params + 28u,  NV_GSP_HANDLE_VASPACE);
            nv_gsp_put32(chan_params + 128u, 1u);              /* NV2080_ENGINE_TYPE_GR0 (1) */
            nv_gsp_put64(chan_params + 144u, inst_dma);        /* instanceMem.base (host DMA) */
            nv_gsp_put64(chan_params + 152u, 4096ull);         /* instanceMem.size */
            nv_gsp_put32(chan_params + 160u, 1u);              /* ADDR_SYSMEM (1, g_mem_desc_nvoc.h:104) */
            nv_gsp_put32(chan_params + 164u, 0u);              /* NV_MEMORY_CACHED (0, nv_memory_type.h) */
            nv_gsp_put64(chan_params + 168u, userd_dma);       /* userdMem.base (host DMA) */
            nv_gsp_put64(chan_params + 176u, 512ull);          /* userdMem.size */
            nv_gsp_put32(chan_params + 184u, 1u);              /* ADDR_SYSMEM (1) */
            nv_gsp_put32(chan_params + 188u, 0u);              /* NV_MEMORY_CACHED (0) */
            nv_gsp_put64(chan_params + 192u, inst_dma);        /* ramfcMem.base (host DMA) */
            nv_gsp_put64(chan_params + 200u, 0x200ull);        /* ramfcMem.size */
            nv_gsp_put32(chan_params + 208u, 1u);              /* ADDR_SYSMEM (1) */
            nv_gsp_put32(chan_params + 212u, 0u);              /* NV_MEMORY_CACHED (0) */
            nv_gsp_put64(chan_params + 216u, mthdbuf_dma);     /* mthdbufMem.base (+216, host DMA) */
            nv_gsp_put64(chan_params + 224u, 4096ull);         /* mthdbufMem.size */
            nv_gsp_put32(chan_params + 232u, 1u);              /* ADDR_SYSMEM (1) */
            nv_gsp_put32(chan_params + 236u, 0u);              /* NV_MEMORY_CACHED (0) */
            nv_gsp_put32(chan_params + 244u, (1u << 2) | (1u << 4)); /* ERROR_NOTIFIER_NONE | ECC_NONE */
            if (!nv_r570_rm_alloc(NV_GSP_HANDLE_ROOT, NV_GSP_HANDLE_DEVICE, NV_GSP_HANDLE_CHANNEL,
                                  cls_gpfifo, chan_params, sizeof(chan_params)))
                goto fail_detach;
            nv_gsp_alloc_mask |= (1u << 4);

            if (!nv_r570_rm_alloc(NV_GSP_HANDLE_ROOT, NV_GSP_HANDLE_CHANNEL, NV_GSP_HANDLE_COPY,
                                  cls_copy, NULL, 0u))
                goto fail_detach;
            nv_gsp_alloc_mask |= (1u << 5);

            if (!nv_r570_rm_alloc(NV_GSP_HANDLE_ROOT, NV_GSP_HANDLE_CHANNEL, NV_GSP_HANDLE_3D,
                                  cls_3d, NULL, 0u))
                goto fail_detach;
            nv_gsp_alloc_mask |= (1u << 6);

            active_caps.fw_verified = true;
        }
        if (prof->arch >= BARE_GPU_NV_FERMI && prof->arch <= BARE_GPU_NV_VOLTA) {
            /* Strict ownership gate (P230c/d, P232): NEVER trust a foreign/stale 0x409800 mailbox bit!
             * Always perform full supported initialization (gf100_gr_init_ctxctl_int on Fermi/Kepler/GM107,
             * genuine HS ACR/LS WPR authentication on GM200..GV100) and verify bit31/bit0 + non-zero 0x409804! */
            const bool is_unsigned_fuc =
                (prof->arch == BARE_GPU_NV_FERMI || prof->arch == BARE_GPU_NV_KEPLER ||
                 prof->fw_chip == BARE_GPU_FW_CHIP_NV_GM107);
            uint32_t fecs_mb = mmio_r32(NV_PGRAPH_PRI_FECS_CTXSW_MB0);
            if (fecs_mb == 0xFFFFFFFFu)
                goto fail_detach;
            if (!is_unsigned_fuc) {
                /* P230c: Program hardware GPU page tables FIRST so HS ACR runs with real GPU VA (ctx_dma=VIRT)
                 * mapped in nv_mmu_pd/pt, then execute genuine HS ACR/LS WPR + SEC2 RTOS + FECS ext discovery! */
                if (!program_hw_page_tables(mmu, prof, active_lfb, active_lfb_size))
                    goto fail_detach;
                active_caps.mmu_model = mmu;
                active_caps.hw_mmu_programmed = true;
                if (!nv_acr_ls_cold_boot(mmu, prof))
                    goto fail_unmap;
            } else {
                /* P230d: Full Linux v6.14 gf100_gr_init_ctxctl_int() for Kepler (GK104/110/208) & GM107:
                 *   1. Load FECS (0x409000) DMEM + IMEM via per-page Falcon DMA.
                 *   2. Load GPCCS (0x41A000) DMEM + IMEM via per-page Falcon DMA.
                 *   3. Append all 5 packed grctx register lists (hub -> FECS; gpc_0/gpc_1/tpc/ppc -> GPCCS)
                 *      via Falcon DMEM PIO (0x1C0/0x1C4) updating DMEM tail pointers.
                 *   4. Clear 0x409800, start FECS (0x40910C=0, 0x409100=2), wait strictly for 0x409800 bit 31
                 *      (0x80000000 Ă˘â‚¬â€ť NEVER accept bit 0 alone!), and verify non-zero context size in 0x409804! */
                const BareGpuFwParsed *fdata = &registered_fw[BARE_GPU_FW_NV_FECS_DATA];
                const BareGpuFwParsed *finst = &registered_fw[BARE_GPU_FW_NV_FECS_INST];
                const BareGpuFwParsed *gdata = &registered_fw[BARE_GPU_FW_NV_GPCCS_DATA];
                const BareGpuFwParsed *ginst = &registered_fw[BARE_GPU_FW_NV_GPCCS_INST];
                const BareGpuFwParsed *csdat = &registered_fw[BARE_GPU_FW_NV_GRCTX_CSDATA];
                if (!finst->valid || !fdata->valid || !ginst->valid || !gdata->valid || !csdat->valid ||
                    fdata->image_bytes < 16u || gdata->image_bytes < 16u || csdat->image_bytes < 28u)
                    goto fail_detach;
                const uint32_t c_hub  = nv_gsp_get32(csdat->image + 8u);
                const uint32_t c_gpc0 = nv_gsp_get32(csdat->image + 12u);
                const uint32_t c_gpc1 = nv_gsp_get32(csdat->image + 16u);
                const uint32_t c_tpc  = nv_gsp_get32(csdat->image + 20u);
                const uint32_t c_ppc  = nv_gsp_get32(csdat->image + 24u);
                const uint64_t need_cs = 28ull + ((uint64_t)c_hub + c_gpc0 + c_gpc1 + c_tpc + c_ppc) * 4ull;
                if (need_cs != (uint64_t)csdat->image_bytes || !c_hub || !c_gpc0 || !c_gpc1 || !c_tpc || !c_ppc)
                    goto fail_detach;

                mmio_w32(NV_PGRAPH_PRI_FECS_CTXSW_MB0, 0u);
                mmio_w32(NV_PGRAPH_PRI_FECS_FALCON_DMACTL, 0u);
                mmio_w32(NV_PGRAPH_PRI_GPCCS_BASE + 0x10Cu, 0u);
                if (!nv_fecs_dma_transfer(mmu, fdata->image, fdata->image_bytes, false, 0x0000u) ||
                    !nv_fecs_dma_transfer(mmu, finst->image, finst->image_bytes, true, 0x0000u) ||
                    !nv_falcon_dma_transfer(mmu, NV_PGRAPH_PRI_GPCCS_BASE, gdata->image, gdata->image_bytes, false, 0x0000u) ||
                    !nv_falcon_dma_transfer(mmu, NV_PGRAPH_PRI_GPCCS_BASE, ginst->image, ginst->image_bytes, true, 0x0000u))
                    goto fail_detach;

                uint32_t hub_hdr[4], gpc_hdr[4];
                for (unsigned j = 0u; j < 4u; ++j) {
                    hub_hdr[j] = nv_gsp_get32(fdata->image + (size_t)j * 4u);
                    gpc_hdr[j] = nv_gsp_get32(gdata->image + (size_t)j * 4u);
                }
                uint32_t hub_end = (uint32_t)fdata->image_bytes;
                uint32_t gpc_end = (uint32_t)gdata->image_bytes;
                const uint8_t *rp = csdat->image + 28u;
                if (!nv_gr_apply_csdata_part(NV_PGRAPH_PRI_FECS_BASE,  hub_hdr, &hub_end, 0u, rp, c_hub))
                    goto fail_detach;
                rp += (size_t)c_hub * 4u;
                if (!nv_gr_apply_csdata_part(NV_PGRAPH_PRI_GPCCS_BASE, gpc_hdr, &gpc_end, 0u, rp, c_gpc0))
                    goto fail_detach;
                rp += (size_t)c_gpc0 * 4u;
                if (!nv_gr_apply_csdata_part(NV_PGRAPH_PRI_GPCCS_BASE, gpc_hdr, &gpc_end, 0u, rp, c_gpc1))
                    goto fail_detach;
                rp += (size_t)c_gpc1 * 4u;
                if (!nv_gr_apply_csdata_part(NV_PGRAPH_PRI_GPCCS_BASE, gpc_hdr, &gpc_end, 1u, rp, c_tpc))
                    goto fail_detach;
                rp += (size_t)c_tpc * 4u;
                if (!nv_gr_apply_csdata_part(NV_PGRAPH_PRI_GPCCS_BASE, gpc_hdr, &gpc_end, 2u, rp, c_ppc))
                    goto fail_detach;

                mmio_w32(NV_PGRAPH_PRI_FECS_FALCON_DMACTL, 0u);
                mmio_w32(NV_PGRAPH_PRI_FECS_FALCON_BOOTVEC, 0u);
                mmio_w32(NV_PGRAPH_PRI_FECS_FALCON_CPUCTL, 0x00000002u); /* STARTCPU */
                for (unsigned p = 0u; p < 10000u; ++p) {
                    fecs_mb = mmio_r32(NV_PGRAPH_PRI_FECS_CTXSW_MB0);
                    if (fecs_mb == 0xFFFFFFFFu)
                        goto fail_detach;
                    if ((fecs_mb & 0x80000000u) != 0u) /* Bit 31 ONLY for internal fuc (gf100.c:1871)! */
                        break;
                    cpu_pause();
                }
                if ((fecs_mb & 0x80000000u) == 0u)
                    goto fail_detach;
                const uint32_t gr_ctx_sz = mmio_r32(NV_PGRAPH_PRI_FECS_CTXSW_MB1);
                if (gr_ctx_sz == 0u || gr_ctx_sz == 0xFFFFFFFFu)
                    goto fail_detach;
            }
            active_caps.fw_verified = true;
        }
    }

    /* 2. Program REAL hardware GPU page tables + TLB flush (skip if already programmed for HS ACR VIRT) */
    if (!active_caps.hw_mmu_programmed) {
        if (!program_hw_page_tables(mmu, prof, active_lfb, active_lfb_size))
            goto fail_detach;
        active_caps.mmu_model = mmu;
        active_caps.hw_mmu_programmed = true;
    }

    if (skl_console(prof) && !skl_get_wake()) goto fail_unmap;
    /* 3. Program engine rings with the REAL GPU virtual addresses mapped above */
    const uint64_t r2d_gva = (uint64_t)GPU_VA_RING2D_PAGE * 4096ull;
    const uint64_t r3d_gva = (uint64_t)GPU_VA_RING3D_PAGE * 4096ull;
    ring_2d_write_idx = 0u;
    ring_3d_write_idx = 0u;
    amd_rb0_wptr64 = 0ull;
    zero_bytes(amd_wb_page, sizeof(amd_wb_page));
    flush_dma_range(amd_wb_page, 128u);
    __atomic_store_n(&hw_fence_page[0], 0u, __ATOMIC_RELEASE);
    flush_dma_range(hw_fence_page, 64u);

    if (prof->vendor == BARE_GPU_VENDOR_INTEL) {
        const uint32_t ctl_val = ((GPU_CMD_RING_BYTES - 4096u) & 0x001FF000u) | 1u;
        mmio_w32(INTEL_RCS_RING_CTL, 0u);
        mmio_w32(INTEL_RCS_RING_HEAD, 0u);
        mmio_w32(INTEL_RCS_RING_TAIL, 0u);
        mmio_w32(INTEL_RCS_RING_START, (uint32_t)r3d_gva);
        mmio_w32(INTEL_RCS_RING_CTL, ctl_val);
        if (mmio_r32(INTEL_RCS_RING_START) != (uint32_t)r3d_gva) {
            mmio_w32(INTEL_RCS_RING_CTL, 0u);
            goto fail_unmap;
        }

        if (prof->arch >= BARE_GPU_INTEL_GEN8)
            intel_populate_lrc((uint32_t)r3d_gva, ctl_val);
        if (prof->caps & BARE_GPU_CAP_REQUIRES_GUC) {
            /* P231: Real Linux v6.14 Intel Xe GuC CTB & Context submission protocol:
             *   1. Populate 4-page Linux v6.14 GuC ADS & zero H2G/G2H CTBs.
             *   2. Configure BOTH H2G and G2H CTBs via 6 HOST2GUC_SELF_CFG (0x0508) VF_SW_FLAG HXG KLVs (0x0902..0x0907).
             *   3. Enable CTB via HOST2GUC_CONTROL_CTB (0x4509, ENABLE=1).
             *   4. Register RCS LRC via H2G CTB FAST_REQUEST XE_GUC_ACTION_REGISTER_CONTEXT (0x4502).
             *   5. Enable context scheduling via H2G CTB FAST_REQUEST XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET (0x1001, ENABLE=1)
             *      and wait on G2H CTB for genuine EVENT XE_GUC_ACTION_SCHED_CONTEXT_MODE_DONE (0x1002) with matching ctx_id! */
            const uint64_t ctb_desc_gva = (uint64_t)GPU_VA_GUC_CTB_DESC_PAGE * 4096ull;
            const uint64_t h2g_buf_gva  = (uint64_t)GPU_VA_GUC_CTB_H2G_PAGE  * 4096ull;
            const uint64_t g2h_buf_gva  = (uint64_t)GPU_VA_GUC_CTB_G2H_PAGE  * 4096ull;
            const uint32_t ctx_gva      = (uint32_t)(GPU_VA_CTX_PAGE * 4096u);

            intel_guc_ctb_enabled = false;
            intel_guc_ctx_registered = false;
            intel_guc_dereg_pending = false;
            intel_guc_shutdown_unverified = false;
            intel_ring_stop_unverified = false;
            intel_guc_ct_fence = 0u;
            zero_bytes(intel_guc_ctb_pages, sizeof(intel_guc_ctb_pages));
            intel_populate_guc_ads(prof);
            flush_dma_range(intel_guc_ctb_pages, sizeof(intel_guc_ctb_pages));

            if (!intel_guc_self_cfg(0x0903u, 2u, ctb_desc_gva) ||          /* H2G_CTB_DESCRIPTOR_ADDR */
                !intel_guc_self_cfg(0x0902u, 2u, h2g_buf_gva)  ||          /* H2G_CTB_ADDR */
                !intel_guc_self_cfg(0x0904u, 1u, INTEL_GUC_CTB_DWORDS * 4u) || /* H2G_CTB_SIZE */
                !intel_guc_self_cfg(0x0906u, 2u, ctb_desc_gva + 64ull) ||  /* G2H_CTB_DESCRIPTOR_ADDR */
                !intel_guc_self_cfg(0x0905u, 2u, g2h_buf_gva)  ||          /* G2H_CTB_ADDR */
                !intel_guc_self_cfg(0x0907u, 1u, INTEL_GUC_CTB_DWORDS * 4u) || /* G2H_CTB_SIZE */
                !intel_guc_control_ctb(true)) {
                mmio_w32(INTEL_RCS_RING_CTL, 0u);
                goto fail_unmap;
            }
            intel_guc_ctb_enabled = true;

            const uint32_t reg_ctx_action[12] = {
                0x00004502u,           /* XE_GUC_ACTION_REGISTER_CONTEXT (FAST_REQUEST per xe_guc_submit.c:490) */
                1u,                    /* CONTEXT_REGISTRATION_FLAG_KMD */
                INTEL_GUC_CTX_ID,      /* context_idx */
                0u,                    /* engine_class = GUC_RENDER_CLASS (0) */
                1u,                    /* engine_submit_mask = RCS0 */
                0u, 0u, 0u, 0u, 0u,    /* non-parallel wq fields */
                ctx_gva | 0x19u,       /* hwlrca_lo */
                0u,                    /* hwlrca_hi */
            };
            const uint32_t enable_ctx_action[3] = {
                0x00001001u,           /* XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET (FAST_REQUEST per xe_guc_submit.c:680) */
                INTEL_GUC_CTX_ID,      /* context_idx */
                1u,                    /* GUC_CONTEXT_ENABLE */
            };
            const bool reg_sent = intel_guc_ct_send(reg_ctx_action, 12u, false, NULL);
            if (reg_sent)
                intel_guc_ctx_registered = true;
            if (!reg_sent ||
                !intel_guc_ct_send(enable_ctx_action, 3u, false, NULL) ||
                !intel_guc_ct_wait_event(0x1002u, INTEL_GUC_CTX_ID)) {
                if (!intel_guc_quiesce()) {
                    intel_guc_shutdown_unverified = true;
                    hw_owned = true;
                    quarantine_backend("Intel GuC shutdown unverified during probe rollback");
                    return false;
                }
                mmio_w32(INTEL_RCS_RING_CTL, 0u);
                goto fail_unmap;
            }
        }

        if (intel_has_bcs(prof)) {
            mmio_w32(INTEL_BCS_RING_CTL, 0u);
            mmio_w32(INTEL_BCS_RING_HEAD, 0u);
            mmio_w32(INTEL_BCS_RING_TAIL, 0u);
            mmio_w32(INTEL_BCS_RING_START, (uint32_t)r2d_gva);
            mmio_w32(INTEL_BCS_RING_CTL, ctl_val);
            if (mmio_r32(INTEL_BCS_RING_START) != (uint32_t)r2d_gva) {
                if ((intel_guc_ctx_registered || intel_guc_ctb_enabled) && !intel_guc_quiesce()) {
                    intel_guc_shutdown_unverified = true;
                    hw_owned = true;
                    quarantine_backend("Intel GuC shutdown unverified after BCS ring start mismatch");
                    return false;
                }
                if (!intel_rings_disable_and_verify(prof)) {
                    intel_ring_stop_unverified = true;
                    hw_owned = true;
                    quarantine_backend("Intel ring disable unverified after BCS ring start mismatch");
                    return false;
                }
                goto fail_unmap;
            }
        }
        hw_owned = true;
        return true;
    }

    if (prof->vendor == BARE_GPU_VENDOR_AMD) {
        /* RB_BUFSZ = log2(GPU_CMD_RING_DWORDS / 2) = log2(512) = 9 (2^(9+1) = 1024 dwords = 4096 bytes).
         * Using 10 (2048 dwords = 8 KiB) would overread 4 KiB past ring_2d! */
        const uint64_t rb_shifted = r2d_gva >> 8;
        if (prof->submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY) {
            const bool is_cayman =
                (prof->fw_chip == BARE_GPU_FW_CHIP_AMD_CAYMAN || prof->fw_chip == BARE_GPU_FW_CHIP_AMD_ARUBA);
            const uint32_t rb_cntl_base = (9u << 8) | 9u | (1u << 27); /* RB_BLKSZ(9) | RB_BUFSZ(9) | RB_NO_UPDATE */
            const uint32_t rb_rptr_wr_ena = 0x80000000u; /* RB_RPTR_WR_ENA */
            const uint32_t reset_mask = (prof->arch == BARE_GPU_AMD_TERASCALE1)
                ? AMD_GRBM_RESET_CP_ONLY : AMD_GRBM_RESET_EG_NI;
            if (!is_cayman) {
                /* Linux v6.14 r600.c:2723-2765 & evergreen.c:3069-3118 */
                if (amd_legacy_cold_loaded) {
                    mmio_w32(AMD_GRBM_SOFT_RESET, reset_mask);
                    (void)mmio_r32(AMD_GRBM_SOFT_RESET);
                    gpu_delay_us(15000ull);
                    mmio_w32(AMD_GRBM_SOFT_RESET, 0u);
                    (void)mmio_r32(AMD_GRBM_SOFT_RESET);
                }
                mmio_w32(AMD_CP_RB0_CNTL, rb_cntl_base);
                mmio_w32(AMD_CP_RB0_RPTR_ADDR, 0u);
                mmio_w32(AMD_CP_RB0_RPTR_ADDR_HI, 0u);
                mmio_w32(AMD_CP_RB0_CNTL, rb_cntl_base | rb_rptr_wr_ena);
                mmio_w32(AMD_LEGACY_CP_RB_RPTR_WR, 0u); /* 0xC108 is CP_RB_RPTR_WR on R600/RV7xx/Evergreen! */
                mmio_w32(AMD_CP_RB0_WPTR, 0u);
                gpu_delay_us(1000ull);
                mmio_w32(AMD_CP_RB0_CNTL, rb_cntl_base);
                mmio_w32(AMD_CP_RB0_RPTR_ADDR, 0u);
                mmio_w32(AMD_CP_RB0_RPTR_ADDR_HI, 0u);
                mmio_w32(AMD_CP_RB0_BASE, (uint32_t)rb_shifted);
            } else {
                /* Linux v6.14 ni.c:1638-1698 (Cayman/Aruba: GRBM_SOFT_RESET 0x4721 + 15ms, then CP_RB0_BASE + RPTR + 1ms) */
                if (amd_legacy_cold_loaded) {
                    mmio_w32(AMD_GRBM_SOFT_RESET, reset_mask);
                    (void)mmio_r32(AMD_GRBM_SOFT_RESET);
                    gpu_delay_us(15000ull);
                    mmio_w32(AMD_GRBM_SOFT_RESET, 0u);
                    (void)mmio_r32(AMD_GRBM_SOFT_RESET);
                }
                mmio_w32(AMD_CP_RB0_CNTL, rb_cntl_base);
                mmio_w32(AMD_CP_RB0_RPTR_ADDR, 0u);
                mmio_w32(AMD_CP_RB0_RPTR_ADDR_HI, 0u);
                mmio_w32(AMD_CP_RB0_BASE, (uint32_t)rb_shifted);
                mmio_w32(AMD_CP_RB0_CNTL, rb_cntl_base | rb_rptr_wr_ena);
                mmio_w32(AMD_CP_RB0_RPTR, 0u);
                mmio_w32(AMD_CP_RB0_WPTR, 0u);
                gpu_delay_us(1000ull);
                mmio_w32(AMD_CP_RB0_CNTL, rb_cntl_base);
            }
            if (mmio_r32(AMD_CP_RB0_BASE) != (uint32_t)rb_shifted) {
                amd_clear_rb0_policy(prof);
                goto fail_unmap;
            }
            if (amd_legacy_cold_loaded) {
                /* Linux v6.14 r600_cp_start / evergreen_cp_start / cayman_cp_start + radeon_ring_commit():
                 * Queue PACKET3_ME_INITIALIZE (7 DW) + 9 PACKET2 NOPs (0x80000000) to align WPTR to 16 DW,
                 * commit WPTR=16, unhalt CP (0xFF on R600..Caicos, 0 on Cayman/Aruba),
                 * then verify CP unhalt AND RPTR==16 consumption! */
                const bool is_r600 =
                    (prof->fw_chip >= BARE_GPU_FW_CHIP_AMD_R600 && prof->fw_chip <= BARE_GPU_FW_CHIP_AMD_RS780);
                uint32_t max_ctx = 8u;
                if (prof->fw_chip == BARE_GPU_FW_CHIP_AMD_RV610 ||
                    prof->fw_chip == BARE_GPU_FW_CHIP_AMD_RV620 ||
                    prof->fw_chip == BARE_GPU_FW_CHIP_AMD_RS780 ||
                    prof->fw_chip == BARE_GPU_FW_CHIP_AMD_RV710 ||
                    prof->fw_chip == BARE_GPU_FW_CHIP_AMD_CEDAR ||
                    prof->fw_chip == BARE_GPU_FW_CHIP_AMD_PALM  ||
                    prof->fw_chip == BARE_GPU_FW_CHIP_AMD_SUMO2 ||
                    prof->fw_chip == BARE_GPU_FW_CHIP_AMD_CAICOS) {
                    max_ctx = 4u;
                } else if (prof->fw_chip == BARE_GPU_FW_CHIP_AMD_ARUBA) {
                    const uint16_t d = (uint16_t)(bare_pci_read(dev, 0u) >> 16);
                    const bool aruba_8ctx =
                        (d == 0x9900u || d == 0x9901u || d == 0x9903u || d == 0x9904u ||
                         d == 0x9905u || d == 0x9906u || d == 0x9907u || d == 0x9908u ||
                         d == 0x9909u || d == 0x990Au || d == 0x990Bu || d == 0x990Cu ||
                         d == 0x990Du || d == 0x990Eu || d == 0x990Fu || d == 0x9910u ||
                         d == 0x9913u || d == 0x9917u || d == 0x9918u || d == 0x9999u ||
                         d == 0x999Cu || d == 0x999Du);
                    max_ctx = aruba_8ctx ? 8u : 4u;
                }
                ring_2d[0] = 0xC0054400u; /* PACKET3(PACKET3_ME_INITIALIZE, 5) */
                ring_2d[1] = 0x00000001u;
                ring_2d[2] = is_r600 ? 0x00000003u : 0x00000000u; /* r600.c:2703: 0x3 for R600..RS880, 0x0 for RV770+ */
                ring_2d[3] = max_ctx - 1u;
                ring_2d[4] = 0x00010000u; /* PACKET3_ME_INITIALIZE_DEVICE_ID(1) */
                ring_2d[5] = 0x00000000u;
                ring_2d[6] = 0x00000000u;
                for (unsigned pad = 7u; pad < 16u; ++pad)
                    ring_2d[pad] = 0x80000000u; /* RADEON_PACKET2_NOP (16-DW fetch alignment, radeon_ring.c:178) */
                ring_2d_write_idx = 16u;
                flush_dma_range(ring_2d, 16u * 4u);
                mmio_w32(AMD_CP_RB0_WPTR, 16u);
                (void)mmio_r32(AMD_CP_RB0_WPTR);
                mmio_w32(AMD_CP_ME_CNTL, is_cayman ? 0u : 0x000000FFu);
                uint32_t me_cntl = AMD_LEGACY_CP_HALT_MASK;
                for (unsigned poll = 0u; poll < 100000u; ++poll) {
                    me_cntl = mmio_r32(AMD_CP_ME_CNTL);
                    if (me_cntl == 0xFFFFFFFFu)
                        break;
                    if ((me_cntl & AMD_LEGACY_CP_HALT_MASK) == 0u)
                        break;
                    cpu_pause();
                }
                bool start_ok = (me_cntl != 0xFFFFFFFFu && (me_cntl & AMD_LEGACY_CP_HALT_MASK) == 0u);
                if (start_ok) {
                    uint32_t rptr = 0u;
                    for (unsigned poll = 0u; poll < 100000u; ++poll) {
                        rptr = mmio_r32(AMD_CP_RB0_RPTR);
                        if (rptr == 0xFFFFFFFFu)
                            break;
                        if (rptr == 16u)
                            break;
                        cpu_pause();
                    }
                    start_ok = (rptr == 16u);
                }
                if (!start_ok) {
                    /* Safe teardown (P232b/P233): require BOTH ME_HALT & PFP_HALT verified before disabling VM/unmap!
                     * If halt cannot be verified, quarantine and keep VM + page tables + IOMMU isolation intact! */
                    const bool halted_ok = amd_cp_halt_and_verify(prof);
                    ring_2d_write_idx = 0u;
                    if (!halted_ok) {
                        amd_cp_halt_unverified = true;
                        hw_owned = true;
                        quarantine_backend("AMD legacy CP failed to halt after ME_INITIALIZE timeout");
                        return false;
                    }
                    amd_clear_rb0_policy(prof);
                    goto fail_unmap;
                }
                active_caps.fw_verified = true;
            }
            hw_owned = true;
            return true;
        }
        /* P237b: Linux v6.14 gfx_v{6,7,8,9,10,11,12}_0_cp_gfx_resume:
         * Clear prior-owner RB_ACTIVE / WPTR polling / doorbell residue, program an owned, GPU-mapped,
         * 4 KiB-aligned writeback page (GPU_VA_AMD_WB_PAGE: RPTR at +0x00, WPTR poll at +0x40),
         * wait 1 ms before enabling RB0 writeback, verify readbacks, and disable doorbell cleanly! */
        const uint64_t wb_gva = (uint64_t)GPU_VA_AMD_WB_PAGE * 4096ull;
        const uint64_t wptr_poll_gva = wb_gva + 0x40ull;
        const uint32_t rptr_wb_lo = (uint32_t)wb_gva;
        const uint32_t rptr_wb_hi = (uint32_t)(wb_gva >> 32) & 0xFFFFu;
        const uint32_t rb_cntl_val = (prof->arch >= BARE_GPU_AMD_RDNA3) ? 0x00000709u : 0x00000009u;
        zero_bytes(amd_wb_page, 128u);
        flush_dma_range(amd_wb_page, 128u);
        amd_rb0_wptr64 = 0ull;
        ring_2d_write_idx = 0u;

        if (prof->arch >= BARE_GPU_AMD_RDNA3) {
            mmio_w32(AMD_GC11_CP_RB_ACTIVE, 0u);
            mmio_w32(AMD_GC11_CP_RB_WPTR_DELAY, 0u);
            mmio_w32(AMD_GC11_CP_RB_VMID, 0u);
            mmio_w32(AMD_GC11_GRBM_GFX_CNTL, 0u);
        }
        /* Disable WPTR polling and doorbells (clearing any prior-owner residue) */
        mmio_w32(AMD_CP_RB_WPTR_POLL_CNTL, 0u);
        if (prof->arch >= BARE_GPU_AMD_RDNA1) {
            mmio_w32(AMD_GC10_DOORBELL_CNTL, 0u);
            mmio_w32(AMD_GFX9_DOORBELL_LOWER, 0u);
            mmio_w32(AMD_GFX9_DOORBELL_UPPER, 0u);
        } else {
            if (prof->arch >= BARE_GPU_AMD_GCN3)
                mmio_w32(AMD_GFX8_DOORBELL_CNTL, 0u);
            if (prof->arch == BARE_GPU_AMD_VEGA) {
                mmio_w32(AMD_GFX9_DOORBELL_LOWER, 0u);
                mmio_w32(AMD_GFX9_DOORBELL_UPPER, 0u);
            }
        }
        /* Keep RB_NO_UPDATE asserted while resetting pointers & programming writeback addresses */
        mmio_w32(AMD_CP_RB0_CNTL, rb_cntl_val | AMD_CP_RB0_CNTL_NO_UPDATE);
        mmio_w32(AMD_CP_RB0_RPTR, 0u);
        if (prof->arch >= BARE_GPU_AMD_VEGA) {
            mmio_w32(AMD_GFX9_CP_RB0_WPTR, 0u);
            mmio_w32(AMD_GFX9_CP_RB0_WPTR_HI, 0u);
        } else {
            mmio_w32(AMD_CP_RB0_WPTR, 0u);
        }
        mmio_w32(AMD_CP_RB0_RPTR_ADDR, rptr_wb_lo);
        mmio_w32(AMD_CP_RB0_RPTR_ADDR_HI, rptr_wb_hi);
        if (prof->arch >= BARE_GPU_AMD_RDNA1) {
            mmio_w32(AMD_GC10_WPTR_POLL_LO, (uint32_t)wptr_poll_gva);
            mmio_w32(AMD_GC10_WPTR_POLL_HI, (uint32_t)(wptr_poll_gva >> 32));
        } else {
            mmio_w32(AMD_GFX6_WPTR_POLL_LO, (uint32_t)wptr_poll_gva);
            mmio_w32(AMD_GFX6_WPTR_POLL_HI, (uint32_t)(wptr_poll_gva >> 32));
        }
        gpu_delay_us(1000ull);
        mmio_w32(AMD_CP_RB0_CNTL, rb_cntl_val);
        mmio_w32(AMD_CP_RB0_BASE, (uint32_t)rb_shifted);
        if (prof->arch >= BARE_GPU_AMD_GCN2)
            mmio_w32(AMD_CP_RB0_BASE_HI, (uint32_t)(rb_shifted >> 32));

        if (mmio_r32(AMD_CP_RB0_BASE) != (uint32_t)rb_shifted ||
            mmio_r32(AMD_CP_RB0_RPTR_ADDR) != rptr_wb_lo ||
            mmio_r32(AMD_CP_RB0_RPTR_ADDR_HI) != rptr_wb_hi) {
            amd_clear_rb0_policy(prof);
            if (prof->arch >= BARE_GPU_AMD_RDNA3) {
                if (amd_mes_active && !amd_mes_set_enable(false, 0ull))
                    amd_cp_halt_unverified = true;
                if (!amd_cp_halt_unverified && amd_rlc_active && !amd_rlc_stop())
                    amd_rlc_stop_unverified = true;
                if (!amd_cp_halt_unverified && !amd_rlc_stop_unverified)
                    amd_psp_abort_ring_and_release(mmu, prof, "AMD PSP shutdown failed after RB0 base/RPTR mismatch");
                if (amd_shutdown_unverified()) {
                    hw_owned = true;
                    quarantine_backend("AMD MES/RLC/PSP shutdown failed after RB0 base/RPTR mismatch");
                    return false;
                }
            }
            goto fail_unmap;
        }
        if (prof->arch >= BARE_GPU_AMD_RDNA3) {
            mmio_w32(AMD_GC11_CP_RB_ACTIVE, 1u);
            mmio_w32(AMD_GC10_DOORBELL_CNTL, 0u);
            mmio_w32(AMD_GC11_CP_MAX_CONTEXT, 7u);
            mmio_w32(AMD_GC11_CP_DEVICE_ID, 1u);
        }
        if (prof->fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI) {
            /* gfx_v7_0.c: GB_TILE_MODE8, ARRAY_LINEAR_ALIGNED, P2.
             * The boot firmware can leave the texture tile table unset. */
            mmio_w32(0x264cu * 4u, 1u << 2);
        }
        /* Unhalt CP ONLY AFTER VM, firmware authentication, AND RB0/writeback programming are complete! */
        const uint32_t cp_reg = amd_cp_me_cntl_reg(prof);
        const uint32_t cp_halt_mask = amd_cp_halt_mask(prof);
        mmio_w32(cp_reg, 0u);
        uint32_t post_me = cp_halt_mask;
        for (unsigned poll = 0u; poll < 100000u; ++poll) {
            post_me = mmio_r32(cp_reg);
            if (post_me == 0xFFFFFFFFu || (post_me & cp_halt_mask) == 0u)
                break;
            cpu_pause();
        }
        if (post_me == 0xFFFFFFFFu || (post_me & cp_halt_mask) != 0u) {
            const bool halted_ok = amd_cp_halt_and_verify(prof);
            if (prof->arch >= BARE_GPU_AMD_RDNA3) {
                if (halted_ok)
                    amd_clear_rb0_policy(prof);
                if (halted_ok && amd_mes_active && !amd_mes_set_enable(false, 0ull))
                    amd_cp_halt_unverified = true;
                if (halted_ok && !amd_cp_halt_unverified && amd_rlc_active && !amd_rlc_stop())
                    amd_rlc_stop_unverified = true;
                if (halted_ok && !amd_cp_halt_unverified && !amd_rlc_stop_unverified)
                    amd_psp_abort_ring_and_release(mmu, prof, "AMD PSP shutdown failed after unhalt verification failure");
            }
            if (!halted_ok || amd_shutdown_unverified()) {
                if (!halted_ok)
                    amd_cp_halt_unverified = true;
                hw_owned = true;
                quarantine_backend("AMD CP/MES/RLC/PSP shutdown failed after unhalt verification failure");
                return false;
            }
            amd_clear_rb0_policy(prof);
            goto fail_unmap;
        }
        active_caps.fw_verified = true;
        hw_owned = true;
        return true;
    }

    if (prof->vendor == BARE_GPU_VENDOR_NVIDIA) {
        /* Per NVIDIA open-gpu-kernel-modules & Linux Nouveau (nv50.c/g84.c/gf100.c/gk104.c):
         * Populate real channel RAMFC, RAMHT + GPU objects (Tesla), runlist entry, and channel bind! */
        const uint64_t gpfifo_gva = (uint64_t)GPU_VA_GPFIFO_PAGE * 4096ull;
        zero_bytes(nv_gpfifo_ring, sizeof(nv_gpfifo_ring));
        zero_bytes(nv_runlist_page, sizeof(nv_runlist_page));
        nv_gp_put_idx = 0u;
        nv_userd_page[NV_RAMUSERD_GP_GET_DWORD] = 0u;
        nv_userd_page[NV_RAMUSERD_GP_PUT_DWORD] = 0u;
        flush_dma_range(nv_gpfifo_ring, sizeof(nv_gpfifo_ring));
        flush_dma_range(nv_userd_page, 256u);

        if (prof->arch == BARE_GPU_NV_TESLA) {
            /* Generation-exact Tesla PFIFO RAMFC, objects (+0x1000), 4 KiB RAMHT (+0x2000), and 0x2600 bind:
             *   - G80 / NV50 (0x0190..0x019F, nv50.c): 0x2600 = 0x80000000 | (inst >> 12), RAMHT at +0x40
             *   - G84 / G92 / G98 / GT200 / GT21x (0x0400..0x0AFF, g84.c:36,65-77 & g98.c):
             *     0x2600 = 0x80000000 | (inst >> 8), push handle at +0x48, RAMHT at +0x80 ((4<<24)|(0x2000>>4)),
             *     cache at +0x88, inst>>12 at +0x98. Never mix G84 RAMFC with Fermi USERD! */
            const bool is_nv50_g80 = (prof->fw_chip == BARE_GPU_FW_CHIP_NV_G80);
            nv_inst_block[0x08u / 4u] = 0u; /* PUT */
            nv_inst_block[0x10u / 4u] = 0u; /* GET */
            nv_inst_block[0x3Cu / 4u] = 0x403F6078u; /* CACHE1_DMA_PUSH */
            nv_inst_block[0x44u / 4u] = 0x2101FFFFu; /* DMA_STATE */
            nv_inst_block[0x50u / 4u] = (uint32_t)gpfifo_gva;
            nv_inst_block[0x54u / 4u] = ((uint32_t)(gpfifo_gva >> 32) & 0xFFu) | (9u << 16);
            nv_inst_block[0x58u / 4u] = 0u; /* IB_GET */
            nv_inst_block[0x5Cu / 4u] = 0u; /* IB_PUT */
            nv_inst_block[0x60u / 4u] = 0x7FFFFFFFu; /* ACQUIRE_TIMEOUT */
            nv_inst_block[0x7Cu / 4u] = 0x30000001u; /* USERD enable */
            nv_inst_block[0x40u / 4u] = 0u;
            nv_inst_block[0x48u / 4u] = 0x1040u >> 4;                 /* chan->push->node->offset >> 4 (g84.c:68 & nv50.c:98) */
            nv_inst_block[0x80u / 4u] = (4u << 24) | (0x2000u >> 4);  /* RAMHT 4KiB + SEARCH_FULL (g84.c:73 & nv50.c:104) */
            if (!is_nv50_g80) {
                nv_inst_block[0x88u / 4u] = (uint32_t)((active_nv_inst_dma + 0x0C00ull) >> 10); /* G84 cache (g84.c:75) */
                nv_inst_block[0x98u / 4u] = (uint32_t)(active_nv_inst_dma >> 12); /* G84/G98 inst>>12 (g84.c:77) */
            }

            /* Instantiate real Tesla GPU engine & DMA objects inside channel instance memory (+0x1000..+0x109F):
             *   +0x1000: NV5039 (0x5039 M2MF) engine object
             *   +0x1020: NV5097 (0x5097 3D)   engine object
             *   +0x1040: 0xFEED0000 linear VM DMA object (40-bit VA)
             *   +0x1060: 0xFEED0001 notify DMA object (fence page)
             *   +0x1080: NV502D (0x502D TWOD) engine object (G80..GT215 HW 2D solid fill) */
            uint32_t *objs = &nv_inst_block[0x1000u / 4u];
            objs[0]  = 0x5039u; objs[1]  = 1u; /* M2MF class 0x5039, engine=GR/M2MF */
            objs[8]  = 0x5097u; objs[9]  = 1u; /* 3D   class 0x5097, engine=GR */
            objs[16] = 0x0001003Du; objs[17] = 0xFFFFFFFFu; objs[18] = 0x000000FFu; objs[19] = 0u; /* DMA VM linear */
            objs[24] = 0x0001003Du; objs[25] = 0x00000FFFu; objs[26] = 0u; objs[27] = (uint32_t)(GPU_VA_FENCE_PAGE * 4096u);
            objs[32] = 0x502Du; objs[33] = 1u; /* TWOD class 0x502D, engine=GR */

            /* Insert all 5 handles into 4 KiB RAMHT (+0x2000, 512 x 8B slots) using exact Nouveau nv50_ramht_hash! */
            uint32_t *ramht = &nv_inst_block[0x2000u / 4u];
            static const struct { uint32_t handle, inst_off, eng; } ht_entries[5] = {
                { 0x5039u,     0x1000u, 1u },
                { 0x5097u,     0x1020u, 1u },
                { 0xFEED0000u, 0x1040u, 0u },
                { 0xFEED0001u, 0x1060u, 0u },
                { 0x502Du,     0x1080u, 1u },
            };
            for (unsigned e = 0u; e < 5u; ++e) {
                uint32_t h = ht_entries[e].handle, hash = 0u;
                while (h) { hash ^= (h & 0x1FFu); h >>= 9; }
                hash &= 0x1FFu; /* chid = 0 */
                while (ramht[hash * 2u + 1u] != 0u)
                    hash = (hash + 1u) & 0x1FFu;
                ramht[hash * 2u + 0u] = ht_entries[e].handle;
                ramht[hash * 2u + 1u] = (1u << 31) | (ht_entries[e].eng << 20) | (ht_entries[e].inst_off >> 4);
            }
            flush_dma_range(nv_inst_block, sizeof(nv_inst_block));

            /* Populate NV50/G84 runlist (chid=0) & publish via 0x2600 (channel bind), 0x32F4 (base), 0x32EC (submit). */
            nv_runlist_page[0] = 0u; /* chid 0 */
            flush_dma_range(nv_runlist_page, 64u);
            const uint32_t chan_val = is_nv50_g80
                ? (0x80000000u | ((uint32_t)(active_nv_inst_dma >> 12) & 0x0FFFFFFFu))
                : (0x80000000u | ((uint32_t)(active_nv_inst_dma >> 8)  & 0x7FFFFFFFu));
            const uint32_t rl_base  = (uint32_t)(active_nv_runlist_dma >> 12);
            mmio_w32(NV_NV50_PFIFO_CHAN_TABLE0, chan_val);
            mmio_w32(NV_NV50_PFIFO_RUNLIST_BASE, rl_base);
            mmio_w32(NV_NV50_PFIFO_RUNLIST_SUBMIT, 1u);
            mmio_w32(NV_PFIFO_GP_BASE, (uint32_t)gpfifo_gva);
            mmio_w32(NV_PFIFO_GP_BASE_HI, (uint32_t)(gpfifo_gva >> 32));
            mmio_w32(NV_PFIFO_GP_GET, 0u);
            mmio_w32(NV_PFIFO_GP_PUT, 0u);
            if (mmio_r32(NV_NV50_PFIFO_CHAN_TABLE0) != chan_val ||
                mmio_r32(NV_NV50_PFIFO_RUNLIST_BASE) != rl_base ||
                mmio_r32(NV_PFIFO_GP_BASE) != (uint32_t)gpfifo_gva) {
                mmio_w32(NV_NV50_PFIFO_RUNLIST_SUBMIT, 0u);
                mmio_w32(NV_NV50_PFIFO_CHAN_TABLE0, 0u);
                goto fail_unmap;
            }
            hw_owned = true;
            return true;
        }

        /* Fermi..Blackwell RAMFC (+0x000..+0x0FF inside nv_inst_block, preserving PDB at +0x200). */
        if (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107) {
            zero_bytes(nv_inst_block, 256);
            nv_inst_block[0x08 / 4] = (uint32_t)active_nv_userd_dma | 2u;
            nv_inst_block[0x0c / 4] = (uint32_t)(active_nv_userd_dma >> 32);
            nv_inst_block[0x10 / 4] = 0xface;
            nv_inst_block[0x30 / 4] = 0xfffff902;
            nv_inst_block[0x48 / 4] = (uint32_t)gpfifo_gva;
            nv_inst_block[0x4c / 4] = (uint32_t)(gpfifo_gva >> 32) | (9u << 16);
            nv_inst_block[0x84 / 4] = 0x20400000;
            nv_inst_block[0x94 / 4] = 0x30000001;
            nv_inst_block[0x9c / 4] = 0x100;
            nv_inst_block[0xac / 4] = 0x1f;
            nv_inst_block[0xb8 / 4] = 0xf8000000;
            nv_inst_block[0xf8 / 4] = 0x10003080;
            nv_inst_block[0xfc / 4] = 0x10000010;
        } else {
            nv_inst_block[0x08u / 4u] = 0u;          /* GP_PUT */
            nv_inst_block[0x10u / 4u] = 0u;          /* GP_GET */
            nv_inst_block[0x3Cu / 4u] = 0x403F6078u; /* DMA_PUSH / PULLER enable */
            nv_inst_block[0x50u / 4u] = (uint32_t)gpfifo_gva;
            nv_inst_block[0x54u / 4u] = ((uint32_t)(gpfifo_gva >> 32) & 0xFFu) | (9u << 16);
            nv_inst_block[0x58u / 4u] = 0u;          /* GP_GET */
            nv_inst_block[0x5Cu / 4u] = 0u;          /* GP_PUT */
            nv_inst_block[0x60u / 4u] = 0x7FFFFFFFu; /* ACQUIRE_TIMEOUT */
            nv_inst_block[0x7Cu / 4u] = 0x30000001u; /* USERD enable */
            nv_inst_block[0x80u / 4u] = (uint32_t)(active_nv_userd_dma >> 8);
            nv_inst_block[0x88u / 4u] = (uint32_t)(active_nv_inst_dma >> 12);
        }
        flush_dma_range(nv_inst_block, sizeof(nv_inst_block));
        if (!(prof->caps & BARE_GPU_CAP_REQUIRES_GSP)) {
            /* Fermi..Volta (gf100.c / gk104.c): bind channel 0 & publish 8-byte runlist entry via 0x2270/0x2274! */
            nv_runlist_page[0] = (1u << 31) | 0u; /* valid | chid=0 */
            nv_runlist_page[1] = (uint32_t)(active_nv_inst_dma >> 12);
            flush_dma_range(nv_runlist_page, 64u);
            const uint32_t ch_reg = (prof->arch == BARE_GPU_NV_FERMI)
                                  ? NV_GF100_PFIFO_CHAN_TABLE0
                                  : NV_PCCSR_CHANNEL_INST0;
            const uint32_t ch_val = (1u << 31) | (2u << 28) | ((uint32_t)(active_nv_inst_dma >> 12) & 0x0FFFFFFFu);
            const uint32_t rl_val = (uint32_t)(active_nv_runlist_dma >> 12);
            if (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107) {
                if (!gp107_wpr_locked || !nv_acr_active || !gp107_sec2_owned || (active_nv_inst_dma >> 40) ||
                    (active_nv_runlist_dma >> 40))
                    goto fail_unmap;
                unsigned old = mmio_r32(NV_PFIFO_RUNLIST_BASE);
                if (mmio_r32(ch_reg) || mmio_r32(ch_reg + 4) || old || mmio_r32(0x2284) & 0x100000) {
                    goto fail_unmap;
                }
                unsigned ce = 0, etype = ~0u, ev = 0;
                for (unsigned j = 0; j < 64; j++) {
                    unsigned w = mmio_r32(0x22700 + 4 * j);
                    if (!(w & 3)) continue;
                    if ((w & 3) == 2) ev = w;
                    if ((w & 3) == 3) etype = (w & 0x7ffffffc) >> 2;
                    if (w >> 31) continue;
                    if (etype == 0x13 && (ev & 0x1e00014) == 0x14) ce |= 1u << ((ev >> 9) & 31);
                    etype = ~0u;
                    ev = 0;
                }
                unsigned prior_pmc = mmio_r32(0x200);
                if (ce != 0xc0u || (prior_pmc & ce)) {
                    goto fail_unmap;
                }
                mmio_w32(0x200, prior_pmc | ce);
                gp107_copy_owned = true;
                gpu_delay_us(1000);
                if (mmio_r32(0x200) != (prior_pmc | ce)) {
                    goto fail_unmap;
                }
                gp107_saved_fifo = mmio_r32(0x2254);
                if (mmio_r32(0x2100) & 1 || (gp107_saved_fifo & 0x10000000u)) {
                    goto fail_unmap;
                }
                if (mmio_r32(0x40108) == 0x1000000u) mmio_w32(0x40108, 0x1000000u);
                if (mmio_r32(0x40108)) goto fail_unmap;
                mmio_w32(0x2254, 0x10004000);
                if (mmio_r32(0x2254) != 0x10004000) {
                    mmio_w32(0x2254, gp107_saved_fifo);
                    if (mmio_r32(0x2254) != gp107_saved_fifo) nv_acr_shutdown_unverified = true;
                    goto fail_unmap;
                }

                mmio_w32(ch_reg, ch_val);
                gpu_delay_us(100);
                mmio_w32(NV_PFIFO_RUNLIST_BASE, rl_val | 0x20000000u);
                if (mmio_r32(ch_reg) == ch_val && mmio_r32(NV_PFIFO_RUNLIST_BASE) == (rl_val | 0x20000000u) &&
                    !mmio_r32(0x2100)) {
                    /* Exercise the copy engine on private fence-page data
                     * before binding GR. Verify all three reports, both
                     * pixel sizes, row padding and the copy guards. */
                    nv_runlist_page[0] = (1u << 26) | (128u << 18) | (3u << 14) | 0x2000u;
                    nv_runlist_page[1] = 0;
                    nv_runlist_page[2] = 0;
                    nv_runlist_page[3] = (uint32_t)(active_nv_inst_dma >> 12);
                    flush_dma_range(nv_runlist_page, 64);
                    const uint32_t scratch = GPU_VA_FENCE_PAGE * 4096u;
                    for (unsigned i = 0; i < 16; i++) {
                        hw_fence_page[32 + i] = 0xc0491234u + i * 0x1234u;
                        hw_fence_page[64 + i] = 0;
                    }
                    hw_fence_page[63] = 0x1234beef;
                    hw_fence_page[80] = 0x1234beef;
                    flush_dma_range(hw_fence_page, 384);
                    for (unsigned i = 96; i < 152; i++)
                        hw_fence_page[i] = 0x1234beef;
                    hw_fence_page[0] = 0;
                    hw_fence_page[1] = 0;
                    hw_fence_page[2] = 0;
                    flush_dma_range(hw_fence_page, 640);
                    ring_2d[0] = 0x20018000;
                    ring_2d[1] = 0xc0b5;
                    BareGpuRectOp rect = {4,       4,          4,    16, 16, 0, scratch + 128, scratch + 256,
                                          scratch, 0x4abc0050, false};
                    unsigned words = 2;
                    words += bare_gpu_nvidia_encode_rect(prof, &rect, ring_2d + words, 128 - words);
                    rect.is_fill = true;
                    rect.dst_gpu = scratch + 384;
                    rect.dst_pitch = 32;
                    rect.fill_color = 0x5ca7beef;
                    rect.fence_gpu += 4;
                    rect.fence_value++;
                    words += bare_gpu_nvidia_encode_rect(prof, &rect, ring_2d + words, 128 - words);
                    rect.bpp = 2;
                    rect.dst_gpu = scratch + 512;
                    rect.dst_pitch = 16;
                    rect.fill_color = 0xbb11;
                    rect.fence_gpu += 4;
                    rect.fence_value++;
                    words += bare_gpu_nvidia_encode_rect(prof, &rect, ring_2d + words, 128 - words);
                    if (words != 55) goto gp107_restore;
                    flush_dma_range(ring_2d, 1024);
                    nv_gpfifo_ring[0] = GPU_VA_RING2D_PAGE * 4096u;
                    nv_gpfifo_ring[1] = (words << 10) | (1u << 31);
                    flush_dma_range(nv_gpfifo_ring, 64);
                    nv_userd_page[NV_RAMUSERD_GP_PUT_DWORD] = 1;
                    flush_dma_range(nv_userd_page, 256);
                    mmio_w32(ch_reg + 4, 0x400);
                    mmio_w32(NV_PFIFO_RUNLIST_SUBMIT, 2);
                    hw_owned = true;
                    nv_gp_put_idx = 1;
                    volatile uint32_t *fp = hw_fence_page;
                    for (unsigned retry = 0; retry < 30000; ++retry) {
                        flush_dma_range(hw_fence_page, 64);
                        if (fp[2] == 0x4abc0052 || mmio_r32(0x2100) || mmio_r32(0x259c)) break;
                        gpu_delay_us(5);
                    }
                    flush_dma_range(hw_fence_page, 640);
                    bool valid = fp[0] == 0x4abc0050 && fp[1] == 0x4abc0051 && fp[2] == 0x4abc0052 &&
                                 fp[63] == 0x1234beef && fp[80] == 0x1234beef && mmio_r32(0x40014) == 1 &&
                                 !mmio_r32(0x40108) && !mmio_r32(0x40148) && !mmio_r32(0x259c) &&
                                 !mmio_r32(0x2100);
                    for (unsigned i = 0; i < 16; ++i)
                        if (fp[64 + i] != 0xc0491234u + i * 0x1234u ||
                            fp[128 + i] != ((i % 4 < 2) ? 0xbb11bb11u : 0x1234beefu))
                            valid = false;
                    for (unsigned i = 0; i < 32; ++i)
                        if (fp[96 + i] != ((i % 8 < 4) ? 0x5ca7beefu : 0x1234beefu)) valid = false;
                    if (!gp107_detach(ch_val, nv_gp_put_idx)) {
                        nv_acr_shutdown_unverified = true;
                        quarantine_backend("GP107 copy channel busy");
                        return false;
                    }
                    if (!valid) goto gp107_restore;
                    active_caps.can_3d_triangle = active_caps.can_3d_texture = false;
                    if (!gr_bind(ch_val) || !gr_generate(ch_val) || !gp107_channel_check(ch_val)) {
                        nv_acr_shutdown_unverified = true;
                        quarantine_backend("GP107 graphics channel check failed");
                        return false;
                    }
                    active_caps.can_2d_fill = active_caps.can_2d_copy = false;
                    active_caps.can_3d_triangle = active_caps.can_3d_texture = true;
                    active_caps.uses_cpu_fallback = false;
                    return true;
                }
            gp107_restore:
                mmio_w32(NV_PFIFO_RUNLIST_BASE, old);
                mmio_w32(ch_reg, 0);
                mmio_w32(0x2254, gp107_saved_fifo);
                if (mmio_r32(0x2254) != gp107_saved_fifo) {
                    nv_acr_shutdown_unverified = true;
                    goto fail_unmap;
                }
                if (mmio_r32(ch_reg) || mmio_r32(NV_PFIFO_RUNLIST_BASE) != old) {
                    nv_acr_shutdown_unverified = true;
                }
                goto fail_unmap;
            }
            mmio_w32(ch_reg, ch_val);
            mmio_w32(NV_PFIFO_RUNLIST_BASE, rl_val);
            mmio_w32(NV_PFIFO_RUNLIST_SUBMIT, 1u);
            if (mmio_r32(ch_reg) != ch_val || mmio_r32(NV_PFIFO_RUNLIST_BASE) != rl_val) {
                mmio_w32(NV_PFIFO_RUNLIST_SUBMIT, 0u);
                mmio_w32(ch_reg, 0u);
                goto fail_unmap;
            }
        }
        mmio_w32(NV_PFIFO_GP_BASE, (uint32_t)gpfifo_gva);
        mmio_w32(NV_PFIFO_GP_BASE_HI, (uint32_t)(gpfifo_gva >> 32));
        mmio_w32(NV_PFIFO_GP_GET, 0u);
        mmio_w32(NV_PFIFO_GP_PUT, 0u);
        if (mmio_r32(NV_PFIFO_GP_BASE) != (uint32_t)gpfifo_gva)
            goto fail_unmap;
        hw_owned = true;
        return true;
    }

fail_unmap:
    if (nv_acr_shutdown_unverified) {
        hw_owned = true;
        quarantine_backend("SEC2 stop unconfirmed");
        return false;
    }
    if (nv_acr_active) {
        if (!nv_acr_unload(mmu, prof)) {
            nv_acr_shutdown_unverified = true;
            hw_owned = true;
            quarantine_backend("NVIDIA HS ACR init cleanup unload failed");
            return false;
        }
        nv_acr_shutdown_unverified = false;
    }
    unmap_hw_page_tables(mmu, prof);
    if (prof->fw_chip == BARE_GPU_FW_CHIP_NV_GP107 && !nv_acr_active && !nv_acr_shutdown_unverified)
        hw_owned = false;
fail_detach:
    if (nv_gsp_channel_active || nv_gsp_alloc_mask != 0u) {
        if (!nv_r570_teardown_handles()) {
            nv_gsp_shutdown_unverified = true;
            hw_owned = true;
            quarantine_backend("NVIDIA GSP-RM init cleanup FREE failed");
            return false;
        }
        nv_gsp_shutdown_unverified = false;
        nv_gsp_channel_active = false;
    }
    nv_gsp_shared_release();
    if (vtd_attached_auto) {
        bare_iommu_vtd_detach();
        dma_ops = NULL;
        vtd_attached_auto = false;
    }
    if (amdvi_attached_auto) {
        bare_iommu_amdvi_detach();
        dma_ops = NULL;
        amdvi_attached_auto = false;
    }
    active_caps.hw_mmu_programmed = false;
    active_mmio = 0u;
    return false;
}

static uint32_t next_valid_fence(void)
{
    if (universal_bridge.next_fence == 0u)
        universal_bridge.next_fence = 1u;
    return universal_bridge.next_fence;
}

/* GFX7 starts with undefined graphics context after a cold BIOS boot.
 * Define the context register blocks before the first DRAW_INDEX_AUTO.
 * Leave reserved gaps untouched. Indices are relative to 0xA000. */
static uint32_t kabini_context_default(unsigned r)
{
    if (r >= 0x94 && r <= 0xb3) return (r & 1) ? 0x40004000u : 0x80000000u;
    if (r >= 0xb4 && r <= 0xd3) return (r & 1) ? 0x3f800000u : 0;
    switch (r) {
    case 0x0d: case 0x82: case 0x85: case 0x87: case 0x89:
    case 0x8b: case 0x91: return 0x40004000u;
    case 0x81: case 0x90: return 0x80000000u;
    case 0x83: return 0xffff;
    case 0x8c: return 0xaa99aaaau;
    case 0x8e: case 0x8f: case 0x100: case 0x30e: case 0x30f: return 0xffffffffu;
    case 0x1b6: case 0x297: return 2;
    case 0x204: return 0x90000;
    case 0x205: return 4;
    case 0x295: return 0x100;
    case 0x296: return 0x80;
    case 0x2aa: return 0xff;
    case 0x2f7: return 0x1000;
    case 0x2f9: return 5;
    case 0x2fa: case 0x2fb: case 0x2fc: case 0x2fd: return 0x3f800000u;
    case 0x316: return 0xe;
    case 0x317: return 0x10;
    default: return 0;
    }
}

static bool kabini_begin_context(uint32_t *ring, uint32_t *write)
{
    static const uint16_t blocks[][2] = {
        {0, 0xd4}, {0xd6, 0x112}, {0x1f5, 6}, {0x200, 0x9d},
        {0x2a0, 2}, {0x2a3, 1}, {0x2a5, 0xe9}, {0xd4, 2}
    };
    static const uint32_t begin[] = {
        0xc0021100, 3, 0x8000, 0x8000, /* SET_BASE */
        0xc0004a00, 0x20000000,        /* PREAMBLE_BEGIN_CLEAR_STATE */
        0xc0012800, 0x80000000, 0x80000000
    };
    static const uint32_t end[] = {
        0xc0004a00, 0x30000000, 0xc0001200, 0, /* end preamble, CLEAR_STATE */
        0xc0026900, 0x316, 0xe, 0x10
    };
    unsigned p = *write;
    unsigned words = (sizeof(begin) + sizeof(end)) / sizeof(uint32_t);
    for (unsigned i = 0; i < sizeof(blocks)/sizeof(blocks[0]); ++i)
        words += 2u + blocks[i][1];
    if (words >= GPU_CMD_RING_DWORDS) return false;
    for (unsigned i = 0; i < sizeof(begin)/sizeof(begin[0]); ++i)
        ring[p++ % GPU_CMD_RING_DWORDS] = begin[i];
    for (unsigned i = 0; i < sizeof(blocks)/sizeof(blocks[0]); ++i) {
        unsigned base = blocks[i][0], count = blocks[i][1];
        ring[p++ % GPU_CMD_RING_DWORDS] = 0xc0006900u | (count << 16);
        ring[p++ % GPU_CMD_RING_DWORDS] = base;
        for (unsigned j = 0; j < count; ++j)
            ring[p++ % GPU_CMD_RING_DWORDS] = kabini_context_default(base + j);
    }
    for (unsigned i = 0; i < sizeof(end)/sizeof(end[0]); ++i)
        ring[p++ % GPU_CMD_RING_DWORDS] = end[i];
    *write = p % GPU_CMD_RING_DWORDS;
    flush_dma_range(ring, GPU_CMD_RING_BYTES);
    mmio_w32(AMD_CP_RB0_WPTR, *write);
    uint64_t deadline = bare_time_us() + 40000u;
    while (mmio_r32(AMD_CP_RB0_RPTR) != *write) {
        if (bare_time_us() >= deadline) return false;
        cpu_pause();
    }
    return true;
}

static bool submit_native_engine_and_wait(BareGpuEngineKind engine, const uint32_t *dwords,
                                          size_t count, uint32_t expected_fence)
{
    if (!active_caps.hw_ring_armed || !active_caps.hw_mmu_programmed ||
        active_caps.quarantined || suspended || !active_mmio || expected_fence == 0u)
        return false;
    const bool is_intel = (active_caps.profile.vendor == BARE_GPU_VENDOR_INTEL);
    const bool is_amd_legacy = (active_caps.profile.submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY);
    const bool is_amd_rdna34 = (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD &&
                                active_caps.profile.arch >= BARE_GPU_AMD_RDNA3);
    const size_t pad_reserve = is_intel ? 1u : (is_amd_legacy ? 15u : (is_amd_rdna34 ? 255u : 0u));
    if (!dwords || count == 0u || count + pad_reserve >= GPU_CMD_RING_DWORDS)
        return false;

    const bool use_intel_rcs = is_intel &&
                               (engine == BARE_GPU_ENGINE_3D_RENDER || !intel_has_bcs(&active_caps.profile));
    /* Our Skylake upload pages are reused at the same virtual addresses.
     * Drain before invalidating cached shader, texture, vertex and state
     * fetches. The previous draw's fence flushed the render target. */
    const bool invalidate = use_intel_rcs && skl_console(&active_caps.profile);
    static const uint32_t invalidate_packets[] = {
        0x7a000004u, (1u << 20) | (1u << 1), 0, 0, 0, 0,
        0x7a000004u, (1u << 11) | (1u << 10) | (1u << 4) |
                     (1u << 3) | (1u << 2), 0, 0, 0, 0
    };
    const size_t prefix = invalidate ? sizeof(invalidate_packets) / sizeof(uint32_t) : 0u;
    if (prefix && count + prefix + pad_reserve >= GPU_CMD_RING_DWORDS) return false;
    uint32_t *target_ring = use_intel_rcs ? ring_3d : ring_2d;
    uint32_t *widx = use_intel_rcs ? &ring_3d_write_idx : &ring_2d_write_idx;

    if (kabini_needs_context && engine == BARE_GPU_ENGINE_3D_RENDER) {
        if (!kabini_begin_context(target_ring, widx)) {
            quarantine_backend("GFX7 context timeout");
            return false;
        }
        kabini_needs_context = false;
    }
    const uint32_t start_widx = *widx;
    uint64_t written = (uint64_t)count + prefix;
    for (size_t j = 0; j < prefix; ++j) {
        target_ring[*widx] = invalidate_packets[j];
        *widx = (*widx + 1u) % GPU_CMD_RING_DWORDS;
    }
    for (size_t i = 0; i < count; ++i) {
        target_ring[*widx] = dwords[i];
        *widx = (*widx + 1u) % GPU_CMD_RING_DWORDS;
    }
    /* P113a: Intel PRM Vol. 2c RING_BUFFER_TAIL bits [2:0] are MBZ (QWORD-aligned).
     * Pad odd-dword submissions with MI_NOOP (0x00000000) so byte_tail & 7 == 0 always. */
    if (is_intel && ((*widx) & 1u) != 0u) {
        target_ring[*widx] = 0x00000000u; /* MI_NOOP */
        *widx = (*widx + 1u) % GPU_CMD_RING_DWORDS;
        written++;
    }
    /* P232b: Linux v6.14 radeon_ring.c:177-181 & r600.c:2789:
     * TeraScale 1-3 CP graphics ring requires 16-DW fetch alignment padded with PACKET2 NOP (0x80000000). */
    if (is_amd_legacy) {
        while (((*widx) & 15u) != 0u) {
            target_ring[*widx] = 0x80000000u; /* RADEON_PACKET2_NOP */
            *widx = (*widx + 1u) % GPU_CMD_RING_DWORDS;
            written++;
        }
    }
    /* P237b: Linux v6.14 gfx_v11_0.c:6853 & gfx_v12_0.c:5304:
     * GC 11/12 (RB_BLKSZ=7) aligns graphics WPTR to 256 DW (align_mask=0xFF) via PACKET3(PACKET3_NOP, 0x3FFF). */
    if (is_amd_rdna34) {
        while (((*widx) & 255u) != 0u) {
            target_ring[*widx] = 0xFFFF1000u; /* PACKET3(PACKET3_NOP, 0x3FFF) single-dword NOP */
            *widx = (*widx + 1u) % GPU_CMD_RING_DWORDS;
            written++;
        }
    }
    const bool stage = skl_console(&active_caps.profile);
    if (stage) {
        /* Submit directly into a legacy ring. MI_BATCH_BUFFER_END is
         * valid in a secondary batch, not at the ring tail. */
        if (dwords[count - 1u] == (0x0au << 23))
            target_ring[(start_widx + prefix + count - 1u) % GPU_CMD_RING_DWORDS] = 0u;
        uint32_t *dma = skl_dma[use_intel_rcs ? 1 : 0];
        for (size_t j = 0; j < written; ++j) {
            unsigned k = (start_widx + j) % GPU_CMD_RING_DWORDS;
            dma[k] = target_ring[k];
        }
        if (use_intel_rcs) {
            for (unsigned j = 0; j < 1024u; ++j) {
                skl_dma[2][j] = hw_state_page[j];
                skl_dma[3][j] = hw_shader_page[j];
            }
            flush_dma_range(skl_dma[2], 8192u);
        }
        target_ring = dma;
    }
    flush_dma_range(target_ring, GPU_CMD_RING_BYTES);

    /* P238b: Clear the completion fence slot to invalid sentinel 0 before ringing the GPU doorbell
     * so neither a 32-bit rollover (0xFFFFFFFF -> 1) nor a stale high value can ever masquerade
     * as a genuine completion for this synchronous submission. */
    __atomic_store_n(&hw_fence_page[0], 0u, __ATOMIC_RELEASE);
    flush_dma_range(hw_fence_page, 64u);

    if (engine == BARE_GPU_ENGINE_3D_RENDER)
        active_caps.hw_submissions_3d++;
    else
        active_caps.hw_submissions_2d++;

    if (active_caps.profile.vendor == BARE_GPU_VENDOR_INTEL) {
        const uint32_t byte_tail = (*widx) * 4u;
        mmio_w32(use_intel_rcs ? INTEL_RCS_RING_TAIL : INTEL_BCS_RING_TAIL, byte_tail);
        if (use_intel_rcs && !stage && active_caps.profile.arch >= BARE_GPU_INTEL_GEN8 &&
            active_caps.profile.arch <= BARE_GPU_INTEL_GEN11) {
            /* Update LRC Page 1 Register State RING_TAIL (hw_ctx_page[1024 + 7]) and submit 64-bit Execlist CD.
             * Gen 8-9.5: ELSP (0x2230, hi then lo); Gen 11 Ice Lake: ELSQ0 (0x2510/0x2514) + EL_CTRL (0x2550=1). */
            const uint32_t ctx_gva = (uint32_t)(GPU_VA_CTX_PAGE * 4096u);
            hw_ctx_page[1024u + 7u] = byte_tail;
            flush_dma_range(hw_ctx_page + 1024u, 64u);
            if (active_caps.profile.arch == BARE_GPU_INTEL_GEN11) {
                mmio_w32(INTEL_RCS_ELSQ0_LO, ctx_gva | 0x19u);
                mmio_w32(INTEL_RCS_ELSQ0_HI, 0u);
                mmio_w32(INTEL_RCS_EL_CTRL, 1u); /* EL_CTRL_LOAD */
            } else {
                mmio_w32(INTEL_RCS_ELSP, 0u);              /* Upper 32 bits of Context Descriptor (Context ID = 0) */
                mmio_w32(INTEL_RCS_ELSP, ctx_gva | 0x19u); /* Lower 32 bits: Valid | Legacy64 | Privilege | LRCA */
            }
        } else if (use_intel_rcs && (active_caps.profile.caps & BARE_GPU_CAP_REQUIRES_GUC)) {
            /* P231: Intel Xe-LP..Xe3 per xe_guc_submit.c:693 & xe_guc_ct.c:694:
             *   1. Update LRC Page 1 RING_TAIL (hw_ctx_page[1024 + 7] = byte_tail) and flush LRC.
             *   2. Send CT header + HOST FAST_REQUEST HXG XE_GUC_ACTION_SCHED_CONTEXT (0x1000) with
             *      registered context ID (INTEL_GUC_CTX_ID) over H2G CTB with backpressure check! */
            hw_ctx_page[1024u + 7u] = byte_tail;
            flush_dma_range(hw_ctx_page + 1024u, 64u);
            const uint32_t sched_action[2] = { 0x00001000u, INTEL_GUC_CTX_ID };
            if (!intel_guc_ct_send(sched_action, 2u, false, NULL)) {
                quarantine_backend("Intel GuC SCHED_CONTEXT send failed after RING_TAIL write");
                return false;
            }
        }
    } else if (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD) {
        if (active_caps.profile.arch >= BARE_GPU_AMD_VEGA) {
            /* Vega..RDNA 4 (.support_64bit_ptrs = true): monotonic 64-bit DWORD WPTR across ring wraparound. */
            amd_rb0_wptr64 += written;
            amd_wb_page[16] = (uint32_t)amd_rb0_wptr64;
            amd_wb_page[17] = (uint32_t)(amd_rb0_wptr64 >> 32);
            flush_dma_range(amd_wb_page + 16u, 64u);
            mmio_w32(AMD_GFX9_CP_RB0_WPTR_HI, (uint32_t)(amd_rb0_wptr64 >> 32));
            mmio_w32(AMD_GFX9_CP_RB0_WPTR, (uint32_t)amd_rb0_wptr64);
        } else {
            mmio_w32(AMD_CP_RB0_WPTR, *widx);
        }
    } else if (active_caps.profile.vendor == BARE_GPU_VENDOR_NVIDIA) {
        /* Emit 1 or 2 spec-compliant 64-bit NV506F/C96F GPFIFO entries pointing to the contiguous
         * pushbuffer segment(s) in ring_2d (GPU_VA_RING2D_PAGE), flush GPFIFO + RAMUSERD, and ring doorbell. */
        const uint64_t pb_base_gva = (uint64_t)GPU_VA_RING2D_PAGE * 4096ull;
        const uint32_t first_len = ((uint32_t)count <= (GPU_CMD_RING_DWORDS - start_widx))
                                   ? (uint32_t)count
                                   : (GPU_CMD_RING_DWORDS - start_widx);
        const uint32_t second_len = (uint32_t)count - first_len;
        const uint64_t seg0_gva = pb_base_gva + (uint64_t)start_widx * 4ull;
        nv_gpfifo_ring[nv_gp_put_idx * 2u + 0u] = (uint32_t)(seg0_gva & 0xFFFFFFFCull);
        nv_gpfifo_ring[nv_gp_put_idx * 2u + 1u] = (uint32_t)((seg0_gva >> 32) & 0xFFu) |
                                                  ((first_len & 0x1FFFFFu) << 10) | (1u << 31);
        nv_gp_put_idx = (nv_gp_put_idx + 1u) & 511u;
        if (second_len > 0u) {
            nv_gpfifo_ring[nv_gp_put_idx * 2u + 0u] = (uint32_t)(pb_base_gva & 0xFFFFFFFCull);
            nv_gpfifo_ring[nv_gp_put_idx * 2u + 1u] = (uint32_t)((pb_base_gva >> 32) & 0xFFu) |
                                                      ((second_len & 0x1FFFFFu) << 10) | (1u << 31);
            nv_gp_put_idx = (nv_gp_put_idx + 1u) & 511u;
        }
        flush_dma_range(nv_gpfifo_ring, sizeof(nv_gpfifo_ring));
        nv_userd_page[NV_RAMUSERD_GP_PUT_DWORD] = nv_gp_put_idx;
        flush_dma_range(nv_userd_page, 256u);
        mmio_w32(NV_PFIFO_GP_PUT, nv_gp_put_idx);
        if (active_caps.profile.arch >= BARE_GPU_NV_VOLTA) {
            mmio_w32(NV_USERMODE_NOTIFY_CH_PENDING, 0u); /* Channel handle 0 */
        }
    } else {
        return false;
    }

    const uint64_t start_us = bare_time_us();
    for (unsigned poll = 0u; poll < GPU_FENCE_MAX_POLLS; ++poll) {
        /* Invalidate fence cache line before each read so non-snooped PCIe GPU DMA writes are visible. */
        flush_dma_range(hw_fence_page, 64u);
        const uint32_t observed = __atomic_load_n(&hw_fence_page[0], __ATOMIC_ACQUIRE);
        if (observed == expected_fence) {
            active_caps.hw_completions++;
            return true;
        }
        if ((uint64_t)(bare_time_us() - start_us) >= GPU_FENCE_TIMEOUT_US)
            break;
        cpu_pause();
    }
    quarantine_backend("fence timeout");
    return false;
}

/* Automatically map the exact guest VGA RAM pages backing a 3D depth or texture surface
 * into its dedicated hardware GPU VA aperture (0x04000000 for depth, 0x05000000 for texture),
 * preserving sub-page byte offsets and caching consecutive draws on the same surface. */
static bool ensure_guest_aperture_mapped(uint32_t offset, uint32_t span_bytes,
                                         uint32_t gpu_start_page, uint32_t max_pages,
                                         uint32_t *cached_base_off, uint32_t *cached_pages,
                                         uint32_t *caps_mapped_bytes, uint64_t *out_gva)
{
    if (!active_lfb || !active_caps.hw_mmu_programmed || span_bytes == 0u)
        return false;
    const uint64_t end_byte = (uint64_t)offset + (uint64_t)span_bytes;
    if (end_byte > active_lfb_size)
        return false;

    const uint32_t base_off = offset & ~4095u;
    const uint64_t end_aligned = (end_byte + 4095ull) & ~4095ull;
    if (end_aligned > active_lfb_size)
        return false;
    const uint32_t pages = (uint32_t)((end_aligned - base_off) / 4096ull);
    if (pages == 0u || pages > max_pages)
        return false;

    /* The Gen9 display path already mapped the full guest framebuffer.
     * Reuse that translation for depth/texture reads and writes, including
     * the sub-page offset. Keep the existing size and aperture checks. */
    if (((skl_console(&active_caps.profile) &&
          active_caps.mmu_model == BARE_GPU_MMU_INTEL_GGTT_64 && active_caps.pci_vendor == 0x8086u) ||
         (active_caps.profile.fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI &&
          active_caps.mmu_model == BARE_GPU_MMU_AMD_GART_VM0 && active_caps.pci_vendor == 0x1002u)) &&
        end_aligned <= active_caps.fb_mapped_bytes &&
        end_aligned / 4096u <= active_fb_pages) {
        *out_gva = (uint64_t)guest_fb_page(active_caps.pci_vendor) * 4096ull + offset;
        return true;
    }

    if (*cached_pages != pages || *cached_base_off != base_off) {
        if (*cached_pages > 0u)
            clear_pte_range(active_caps.mmu_model, gpu_start_page, *cached_pages);
        if (!map_buffer_pages(active_caps.mmu_model, gpu_start_page, active_lfb + base_off, pages) ||
            !flush_hw_tlb(active_caps.mmu_model, &active_caps.profile)) {
            clear_pte_range(active_caps.mmu_model, gpu_start_page, pages);
            (void)flush_hw_tlb(active_caps.mmu_model, &active_caps.profile);
            *cached_base_off = 0u;
            *cached_pages = 0u;
            *caps_mapped_bytes = 0u;
            return false;
        }
        *cached_base_off = base_off;
        *cached_pages = pages;
        *caps_mapped_bytes = pages * 4096u;
    }
    *out_gva = (uint64_t)gpu_start_page * 4096ull + (uint64_t)(offset & 4095u);
    return true;
}

static bool rect_in_bounds(const WgpuRectLocation *loc, uint32_t width, uint32_t height,
                           uint32_t bpp, uint32_t buf_size)
{
    if (!loc || width == 0u || height == 0u || (bpp != 2u && bpp != 4u))
        return false;
    const uint64_t row_bytes = (uint64_t)width * bpp;
    if (loc->pitch < row_bytes)
        return false;
    const uint64_t start = (uint64_t)loc->offset + (uint64_t)loc->y * loc->pitch + (uint64_t)loc->x * bpp;
    const uint64_t span = (uint64_t)(height - 1u) * loc->pitch + row_bytes;
    return start <= buf_size && span <= buf_size - start;
}

static bool surface_in_bounds(uint32_t offset, uint32_t pitch, uint32_t width, uint32_t height,
                              uint32_t bpp, uint32_t buf_size)
{
    if (width == 0u || height == 0u || (bpp != 2u && bpp != 4u))
        return false;
    const uint64_t row_bytes = (uint64_t)width * bpp;
    if (pitch < row_bytes)
        return false;
    const uint64_t span = (uint64_t)(height - 1u) * pitch + row_bytes;
    return (uint64_t)offset <= buf_size && span <= (uint64_t)buf_size - offset;
}

static bool classify_pci_display(uint16_t pci_class)
{
    BarePci dev;
    unsigned cursor = 0;
    while (bare_pci_next(pci_class, &cursor, &dev)) {
        if (uefi_render_pci && dev.address != uefi_render_pci)
            continue;
        const uint32_t id = bare_pci_read(dev, 0);
        const uint16_t vendor = (uint16_t)(id & 0xFFFFu);
        const uint16_t device = (uint16_t)((id >> 16) & 0xFFFFu);
        if (vendor == 0xFFFFu || vendor == 0u)
            continue;

        if (vendor == PCI_VID_VIRTIO && device == PCI_DID_VIRTIO_GPU) {
            active_pci = dev;
            active_caps.backend = BARE_GPU_BACKEND_VIRGL;
            active_caps.pci_vendor = vendor;
            active_caps.pci_device = device;
            active_caps.name = "VirtIO-GPU VirGL";
            active_caps.is_emulated = true;
            active_caps.can_2d_fill = true;
            active_caps.can_2d_copy = true;
            active_caps.can_3d_triangle = true;
            active_caps.can_3d_texture = true;
            active_caps.uses_cpu_fallback = false;
            return true;
        }

        const uint64_t fb_gva    = (uint64_t)guest_fb_page(vendor) * 4096ull;
        const uint64_t fence_gva = (uint64_t)GPU_VA_FENCE_PAGE * 4096ull;
        if (bare_velocity_bridge_init(&universal_bridge, vendor, device,
                                      fb_gva, fb_gva, fb_gva, fence_gva)) {
            active_pci = dev;
            active_caps.pci_vendor = vendor;
            active_caps.pci_device = device;
            active_caps.profile = universal_bridge.profile;
            active_caps.name = universal_bridge.profile.name;
            active_caps.has_35arch_bridge = true;
            active_caps.can_2d_fill = (universal_bridge.profile.caps & BARE_GPU_CAP_RECT_FILL) != 0u;
            active_caps.can_2d_copy = (universal_bridge.profile.caps & BARE_GPU_CAP_RECT_COPY) != 0u;
            active_caps.can_3d_triangle = ((universal_bridge.profile.caps & BARE_GPU_CAP_TRIANGLE_3D) != 0u) &&
                                          universal_bridge.shaders_ready;
            active_caps.can_3d_texture = active_caps.can_3d_triangle;
            active_caps.can_native_modeset = true;
            bare_velocity_bridge_set_state_buffers(&universal_bridge,
                                                   (uint64_t)GPU_VA_STATE_PAGE * 4096ull,
                                                   hw_state_page,
                                                   (uint64_t)GPU_VA_SHADER_PAGE * 4096ull);

            /* If a boot-media GPUFW.PAK bundle is attached, select ONLY entries matching
             * the detected GPU architecture AND exact silicon firmware family (atomic fail-closed!). */
            if (boot_fw_bundle_span.base && boot_fw_bundle_span.size) {
                zero_bytes(registered_fw, sizeof(registered_fw));
                registered_fw_from_bundle = false;
                if (bare_gpu_fw_load_bundle_for_chip(
                        (const uint8_t *)(uintptr_t)boot_fw_bundle_span.base,
                        (size_t)boot_fw_bundle_span.size,
                        (uint32_t)universal_bridge.profile.arch,
                        universal_bridge.profile.fw_chip,
                        bare_gpu_driver_register_fw) == 0u) {
                    zero_bytes(registered_fw, sizeof(registered_fw));
                } else {
                    registered_fw_from_bundle = true;
                }
            }

            const bool armed = arm_native_hw_ring(dev, &universal_bridge.profile);
            active_caps.hw_ring_armed = armed;
            active_caps.gen9_resident_fog = armed && skl_console(&active_caps.profile);

            if (universal_bridge.profile.arch == BARE_GPU_INTEL_GEN8) {
                active_caps.backend = BARE_GPU_BACKEND_GEN8_HW;
                active_caps.uses_cpu_fallback = !armed;
            } else if (universal_bridge.profile.vendor == BARE_GPU_VENDOR_INTEL) {
                active_caps.backend = BARE_GPU_BACKEND_INTEL_NATIVE;
                active_caps.uses_cpu_fallback = !armed;
            } else if (universal_bridge.profile.vendor == BARE_GPU_VENDOR_AMD) {
                active_caps.backend = BARE_GPU_BACKEND_AMD_NATIVE;
                active_caps.uses_cpu_fallback = !armed;
            } else {
                active_caps.backend = BARE_GPU_BACKEND_NVIDIA_NATIVE;
                active_caps.uses_cpu_fallback = !armed;
            }
            return true;
        }

        if (active_caps.pci_vendor == 0u) {
            active_pci = dev;
            active_caps.pci_vendor = vendor;
            active_caps.pci_device = device;
            if (vendor == PCI_VID_BOCHS && device == PCI_DID_BOCHS_VGA) {
                active_caps.name = "Bochs/QEMU VGA (CPU fallback)";
                active_caps.is_emulated = true;
            } else if (vendor == PCI_VID_CIRRUS || vendor == PCI_VID_VMWARE) {
                active_caps.name = "Emulated Legacy VGA (CPU fallback)";
                active_caps.is_emulated = true;
            } else {
                active_caps.name = "Unknown PCI GPU (safe CPU fallback)";
            }
        }
    }
    return false;
}

bool bare_gpu_driver_prepare_uefi(bool (*map_mmio)(BareSpan))
{
    return bare_gpu_driver_prepare_uefi_for(map_mmio, 0);
}

bool bare_gpu_driver_prepare_uefi_for(bool (*map_mmio)(BareSpan), uint32_t owner)
{
    /* Keep PCI selection identical across ExitBootServices. A display
     * owner does not grant DMA ownership or replace the VT-d checks. */
    uefi_render_pci = owner;
    uefi_mmio_map_failed = false;
    if (!map_mmio)
        return false;
    static const uint16_t classes[3] = { 0x0380u, 0x0300u, 0x0302u };
    for (unsigned c = 0u; c < 3u; ++c) {
        BarePci dev;
        unsigned cursor = 0u;
        while (bare_pci_next(classes[c], &cursor, &dev)) {
            if (uefi_render_pci && dev.address != uefi_render_pci)
                continue;
            const uint32_t id = bare_pci_read(dev, 0u);
            const uint16_t vid = (uint16_t)(id & 0xFFFFu);
            const uint16_t did = (uint16_t)(id >> 16);
            if (vid == 0xFFFFu || vid == 0u)
                continue;
            BareGpuProfile prof;
            if (!bare_gpu_classify(vid, did, &prof))
                continue;
            const BareGpuMmuModel mmu = select_mmu_model(&prof);
            if (mmu == BARE_GPU_MMU_NONE)
                continue;
            uintptr_t base = 0u;
            uint32_t win = 0u;
            if (prof.vendor == BARE_GPU_VENDOR_AMD) {
                win = (prof.arch >= BARE_GPU_AMD_VEGA) ? GPU_MMIO_AMD_SOC15_BYTES : GPU_MMIO_AMD_BYTES;
                base = bare_pci_mmio(dev, 0x24u, win, true);
                if (!base)
                    base = bare_pci_mmio(dev, 0x18u, win, true);
            } else if (prof.vendor == BARE_GPU_VENDOR_INTEL) {
                win = (mmu == BARE_GPU_MMU_INTEL_GGTT_64) ? GPU_MMIO_INTEL_64_BYTES : GPU_MMIO_INTEL_32_BYTES;
                base = bare_pci_mmio(dev, 0x10u, win, true);
            } else {
                win = GPU_MMIO_NV_BYTES;
                base = bare_pci_mmio(dev, 0x10u, win, true);
            }
            if (!base || !win)
                continue;
            if (!map_mmio((BareSpan){ (uint64_t)base, (uint64_t)win })) {
                uefi_mmio_map_failed = true;
                return false;
            }
            return true;
        }
    }
    return false;
}

const BareGpuDriverCaps *bare_gpu_driver_probe(uint8_t *lfb, uint32_t lfb_size)
{
    if (hw_shutdown_unverified())
        return &active_caps;
    if (torn_down) {
        if (hw_owned)
            return &active_caps;
        probed = false;
        torn_down = false;
    }
    if (probed) {
        /* Late-bind WGPU LFB if an earlier headless probe (e.g. Voodoo2 in guest.c) ran with (NULL, 0). */
        if (active_lfb == NULL && lfb != NULL && lfb_size > 0u && ((uintptr_t)lfb & 0xFFFu) == 0u) {
            const uint32_t fb_pages = (lfb_size + 4095ull) / 4096u;
            if (fb_pages > 0u && fb_pages <= GPU_VA_FB_MAX_PAGES - guest_fb_page(active_caps.pci_vendor)) {
                if (active_caps.hw_ring_armed && active_caps.hw_mmu_programmed &&
                    !active_caps.quarantined && !suspended && active_caps.has_35arch_bridge) {
                    if (map_buffer_pages(active_caps.mmu_model, guest_fb_page(active_caps.pci_vendor), lfb, fb_pages)) {
                        if (active_caps.mmu_model == BARE_GPU_MMU_AMD_GART_VM0 ||
                            active_caps.mmu_model == BARE_GPU_MMU_AMD_GCVM0) {
                            flush_dma_range(amd_gart_pt, sizeof(amd_gart_pt));
                        } else if (active_caps.mmu_model == BARE_GPU_MMU_NV_V1_PD_PT ||
                                   active_caps.mmu_model == BARE_GPU_MMU_NV_V2_PD_PT) {
                            flush_dma_range(nv_mmu_pt, sizeof(nv_mmu_pt));
                        }
                        if (!flush_hw_tlb(active_caps.mmu_model, &active_caps.profile)) {
                            clear_pte_range(active_caps.mmu_model, guest_fb_page(active_caps.pci_vendor), fb_pages);
                            (void)flush_hw_tlb(active_caps.mmu_model, &active_caps.profile);
                            return &active_caps;
                        }
                        active_lfb = lfb;
                        active_lfb_size = lfb_size;
                        active_fb_pages = fb_pages;
                        active_caps.fb_mapped_bytes = fb_pages * 4096u;
                    }
                } else if (!active_caps.has_35arch_bridge) {
                    active_lfb = lfb;
                    active_lfb_size = lfb_size;
                }
            }
        }
        return &active_caps;
    }
    probed = true;
    zero_caps();
    active_caps.is_probed = true;
    active_lfb = lfb;
    active_lfb_size = lfb_size;

    (void)(classify_pci_display(0x0380u) ||
           classify_pci_display(0x0300u) ||
           classify_pci_display(0x0302u));

    bare_serial("Fenix86: unified GPU driver selected ");
    bare_serial(active_caps.name);
    if (active_caps.hw_ring_armed)
        bare_serial(" [HW MMU + ring armed]");
    else if (active_caps.iommu_blocked)
        bare_serial(" [IOMMU active -> CPU fallback]");
    else if (active_caps.uses_cpu_fallback)
        bare_serial(" [CPU fallback]");
    bare_serial("\n");
    return &active_caps;
}

const BareGpuDriverCaps *bare_gpu_driver_caps(void)
{
    if (!probed)
        zero_caps();
    return &active_caps;
}

bool bare_gpu_driver_copy(uint8_t *lfb, const WgpuRectCommand *cmd)
{
    if (active_caps.profile.fw_chip==BARE_GPU_FW_CHIP_NV_GP107 && !active_caps.can_2d_copy) return false;
    if (!cmd || !active_caps.hw_ring_armed || active_caps.quarantined || suspended ||
        !active_caps.has_35arch_bridge || !active_lfb || active_lfb_size == 0u)
        return false;
    if (lfb && active_lfb && lfb != active_lfb)
        return false;
    const uint32_t bpp = cmd->pixel_bytes ? cmd->pixel_bytes : 4u;
    if (!rect_in_bounds(&cmd->dst, cmd->width, cmd->height, bpp, active_lfb_size) ||
        !rect_in_bounds(&cmd->src, cmd->width, cmd->height, bpp, active_lfb_size))
        return false;
    const uint32_t src_span = (cmd->height - 1u) * cmd->src.pitch + cmd->width * bpp;
    const uint32_t dst_span = (cmd->height - 1u) * cmd->dst.pitch + cmd->width * bpp;
    const uint64_t src_start = (uint64_t)cmd->src.offset + (uint64_t)cmd->src.y * cmd->src.pitch + (uint64_t)cmd->src.x * bpp;
    const uint64_t dst_start = (uint64_t)cmd->dst.offset + (uint64_t)cmd->dst.y * cmd->dst.pitch + (uint64_t)cmd->dst.x * bpp;
    /* P110b: Fail closed to memmove-safe CPU fallback when src and dst byte ranges overlap,
     * preventing downward/rightward scroll corruption on hardware BLT engines with folded base addresses. */
    if (src_start < dst_start + dst_span && dst_start < src_start + src_span)
        return false;
    flush_dma_range(active_lfb + src_start, src_span);
    flush_dma_range(active_lfb + dst_start, dst_span);
    /* P110a/P225b: Strip-chunk tall or long-row non-contiguous AMD copies so they stay HW-accelerated
     * within pkt[512] and real per-gen CP_DMA/DMA_DATA BYTE_COUNT limits. */
    const uint32_t amd_chunk_max = (active_caps.profile.arch <= BARE_GPU_AMD_POLARIS) ? 0x1ffffcu : 0x3fffffcu;
    const uint32_t row_bytes = cmd->width * bpp;
    const uint32_t row_chunks = (row_bytes + amd_chunk_max - 1u) / amd_chunk_max;
    const bool amd_non_contig = (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD) &&
                                !(cmd->dst.pitch == row_bytes && cmd->src.pitch == row_bytes);
    const uint32_t strip_h = (amd_non_contig && row_chunks > 0u && (uint64_t)cmd->height * row_chunks > 64ull)
                           ? ((64u / row_chunks) ? (64u / row_chunks) : 1u)
                           : cmd->height;
    for (uint32_t y_done = 0u; y_done < cmd->height;) {
        const uint32_t chunk = (cmd->height - y_done > strip_h) ? strip_h : (cmd->height - y_done);
        WgpuRectCommand sub = *cmd;
        sub.src.y += y_done;
        sub.dst.y += y_done;
        sub.height = chunk;
        uint32_t pkt[512];
        const uint32_t expected_fence = next_valid_fence();
        const size_t n = bare_velocity_bridge_encode_wgpu_rect(&universal_bridge, &sub, pkt, 512u);
        if (n == 0u)
            return false;
        if (!submit_native_engine_and_wait(BARE_GPU_ENGINE_2D_BLT, pkt, n, expected_fence))
            return false;
        y_done += chunk;
    }
    flush_dma_range(active_lfb + dst_start, dst_span);
    return true;
}

bool bare_gpu_driver_fill(uint8_t *dst, uint32_t pitch, unsigned width, unsigned height,
                          uint32_t pixel_bytes, uint32_t color)
{
    if (active_caps.backend == BARE_GPU_BACKEND_GEN8_HW) {
        if (bare_gen8_fill(dst, pitch, width, height, pixel_bytes, color))
            return true;
    }
    if (active_caps.backend == BARE_GPU_BACKEND_VIRGL && pixel_bytes == 4u) {
        return bare_virgl_fill(dst, pitch, width, height, color);
    }
    if (active_caps.hw_ring_armed && !active_caps.quarantined && !suspended && active_caps.can_2d_fill) {
        if (!active_lfb || !dst || dst < active_lfb)
            return false;
        const uint64_t diff = (uint64_t)(uintptr_t)(dst - active_lfb);
        if (diff >= active_lfb_size)
            return false;
        const uint32_t bpp = pixel_bytes ? pixel_bytes : 4u;
        WgpuRectCommand cmd;
        zero_bytes(&cmd, sizeof(cmd));
        cmd.op = WGPU_RECT_FILL;
        cmd.pixel_bytes = pixel_bytes;
        cmd.width = width;
        cmd.height = height;
        cmd.dst.offset = (uint32_t)diff;
        cmd.dst.pitch = pitch;
        cmd.color = color;
        if (!rect_in_bounds(&cmd.dst, width, height, bpp, active_lfb_size))
            return false;
        const uint32_t dst_span = (height - 1u) * pitch + width * bpp;
        flush_dma_range(dst, dst_span);
        /* P110a/P225b: Strip-chunk tall or long-row non-contiguous AMD fills within pkt[512] & per-gen limits. */
        const uint32_t amd_chunk_max = (active_caps.profile.arch <= BARE_GPU_AMD_POLARIS) ? 0x1ffffcu : 0x3fffffcu;
        const uint32_t row_bytes = width * bpp;
        const uint32_t row_chunks = (row_bytes + amd_chunk_max - 1u) / amd_chunk_max;
        const bool amd_non_contig = (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD) && (pitch != row_bytes);
        const uint32_t strip_h = (amd_non_contig && row_chunks > 0u && (uint64_t)height * row_chunks > 64ull)
                               ? ((64u / row_chunks) ? (64u / row_chunks) : 1u)
                               : height;
        for (uint32_t y_done = 0u; y_done < height;) {
            const uint32_t chunk = (height - y_done > strip_h) ? strip_h : (height - y_done);
            WgpuRectCommand sub = cmd;
            sub.dst.y = y_done;
            sub.height = chunk;
            uint32_t pkt[512];
            const uint32_t expected_fence = next_valid_fence();
            const size_t n = bare_velocity_bridge_encode_wgpu_rect(&universal_bridge, &sub, pkt, 512u);
            if (n == 0u)
                return false;
            if (!submit_native_engine_and_wait(BARE_GPU_ENGINE_2D_BLT, pkt, n, expected_fence))
                return false;
            y_done += chunk;
        }
        flush_dma_range(dst, dst_span);
        return true;
    }
    return false;
}

typedef struct {
    bool active;
    void *raw_alloc;
    uint8_t *buf;
    uint32_t pitch;
    uint32_t bytes;
    uint32_t pages;
    uint32_t va_page;
    unsigned x0, y0, x1, y1;
    bool borrowed;
} AmdAlignStage;

/* Reuse the GPU mapping, never guest depth data. Only one synchronous
 * draw owns the staging address at a time. */
static AmdAlignStage z_scratch, texture_scratch;
static void amd_stage_end(AmdAlignStage *st);
static void release_amd_scratch(void)
{
    amd_stage_end(&z_scratch);
    amd_stage_end(&texture_scratch);
}

static void z_bounds(AmdAlignStage *st, unsigned width, unsigned height,
                     const WgpuTriangleCommand *first,
                     const WgpuTextureTriangleCommand *list, unsigned count)
{
    unsigned x0 = width, x1 = 0, y0 = height, y1 = 0;
    for (unsigned i = 0; i < count; ++i) {
        const WgpuTriangleCommand *c = list ? &list[i].triangle : first;
        for (unsigned j = 0; j < 3; ++j) {
            unsigned x = c->vertices[j].x / WGPU_TRIANGLE_SUBPIXEL;
            unsigned y = c->vertices[j].y / WGPU_TRIANGLE_SUBPIXEL;
            if (x > width || y > height) {
                x0 = y0 = 0; x1 = width; y1 = height;
                break;
            }
            if (x < x0) x0 = x;
            if (y < y0) y0 = y;
            if (x > x1) x1 = x;
            if (y > y1) y1 = y;
        }
    }
    st->x0 = x0 ? (x0 - 1u) & ~7u : 0;
    st->y0 = y0 ? (y0 - 1u) & ~7u : 0;
    st->x1 = (x1 + 9u) & ~7u;
    st->y1 = (y1 + 9u) & ~7u;
    if (st->x1 > width) st->x1 = width;
    if (st->y1 > height) st->y1 = height;
}

static void z_flush(const AmdAlignStage *st)
{
    for (unsigned y = st->y0; y < st->y1; y += 8u)
        flush_dma_part(st->buf + y * st->pitch + st->x0 * 16u,
                       ((st->x1 + 7u) & ~7u) * 16u - st->x0 * 16u, y + 8u >= st->y1);
}

/* Kabini linear-aligned textures need a 64-byte row boundary and a
 * whole number of 256-byte groups per slice, even for small mip levels. */
static uint32_t kabini_texture_alignment(uint32_t height)
{
    return (height & 1u) ? 256u : (height & 2u) ? 128u : 64u;
}

static bool amd_tex_needs_stage(uint64_t tex_addr, uint32_t pitch, uint32_t bpp, uint32_t height)
{
    if (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD) {
        if ((tex_addr & 0xFFull) != 0ull) return true;
        if (active_caps.profile.fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI &&
            (!pitch || (pitch & (kabini_texture_alignment(height) - 1u)))) return true;
        /* P149: TeraScale SQ_TEX_RESOURCE_WORD0.PITCH (evergreend.h) is strictly in 8-texel tiles (min 8 texels). */
        if (active_caps.profile.submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY) {
            const uint32_t tile_bytes = 8u * (bpp ? bpp : 2u);
            if (pitch < tile_bytes || (pitch % tile_bytes) != 0u) return true;
        }
        return false;
    }
    /* P154: NVIDIA Maxwell..Blackwell TIC v2 (NVB097_TEXHEAD_PITCH) requires 32B-aligned address & pitch. */
    if (active_caps.profile.vendor == BARE_GPU_VENDOR_NVIDIA &&
        active_caps.profile.arch >= BARE_GPU_NV_MAXWELL) {
        if ((tex_addr & 31ull) != 0ull || pitch < 32u || (pitch & 31u) != 0u) return true;
    }
    return false;
}

static bool kabini_depth(void)
{
    return active_caps.profile.fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI;
}

/* The guest can have arbitrary row padding and unaligned depth offsets. */
static void gfx7_copy_depth(uint8_t *dst, const uint8_t *src, uint32_t linear_pitch,
                            uint32_t tiled_pitch, const AmdAlignStage *st, bool pack)
{
    for (uint32_t y = st->y0; y < st->y1; ++y) {
        for (uint32_t x = st->x0; x < st->x1; ++x) {
            const uint32_t linear = y * linear_pitch + 2u * x;
            const uint32_t tiled = gfx7_z16_offset(x, y, tiled_pitch);
            const uint32_t from = pack ? linear : tiled;
            const uint32_t to = pack ? tiled : linear;
            dst[to] = src[from];
            dst[to + 1u] = src[from + 1u];
        }
    }
}

static bool amd_stage_begin(AmdAlignStage *st, uint32_t va_page, uint32_t max_pages,
                            const uint8_t *src, uint32_t src_pitch,
                            uint32_t width, uint32_t height, uint32_t bpp, uint64_t *out_gva,
                            const WgpuTriangleCommand *first,
                            const WgpuTextureTriangleCommand *list, unsigned count)
{
    zero_bytes(st, sizeof(*st));
    if (!src || width == 0u || height == 0u ||
        width > WGPU_TRIANGLE_MAX_DIMENSION || height > WGPU_TRIANGLE_MAX_DIMENSION ||
        (bpp != 2u && bpp != 4u))
        return false;
    uint32_t tile_bytes = 8u * bpp; /* 16B for RGB565/Z16, 32B for XRGB8888 (exact AMD 8-px tile) */
    if (active_caps.profile.vendor == BARE_GPU_VENDOR_NVIDIA && tile_bytes < 32u)
        tile_bytes = 32u; /* NVIDIA Maxwell+ TIC v2 PITCH_BITS20TO5 requires 32-byte pitch alignment */
    if (va_page == GPU_VA_STAGE_TEX_PAGE &&
        active_caps.profile.fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI)
        tile_bytes = kabini_texture_alignment(height);
    const uint32_t pitch = (width * bpp + tile_bytes - 1u) & ~(tile_bytes - 1u);
    const bool tiled_z = va_page == GPU_VA_STAGE_DEPTH_PAGE && kabini_depth();
    if (tiled_z && (bpp != 2u || src_pitch < width * 2u)) return false;
    const uint32_t rows = tiled_z ? (height + 7u) & ~7u : height;
    const uint64_t bytes64 = (uint64_t)pitch * rows;
    const uint64_t max_bytes = (uint64_t)max_pages * 4096ull;
    if (bytes64 == 0u || bytes64 > max_bytes)
        return false;
    const uint32_t bytes = (uint32_t)bytes64;
    const uint32_t pages = (bytes + 4095u) >> 12;
    AmdAlignStage *scratch = tiled_z ? &z_scratch :
        (kabini_depth() && va_page == GPU_VA_STAGE_TEX_PAGE ? &texture_scratch : NULL);
    if (scratch && scratch->active && scratch->pages < pages)
        amd_stage_end(scratch);
    const bool reuse = scratch && scratch->active;
    void *raw = reuse ? scratch->raw_alloc : malloc((size_t)pages * 4096u + 4095u);
    if (!raw) return false;
    uint8_t *aligned = (uint8_t *)(((uintptr_t)raw + 4095u) & ~(uintptr_t)4095u);
    const uint32_t row_bytes = width * bpp;
    if (tiled_z) {
        if (!reuse) zero_bytes(aligned, pages * 4096u);
        st->pitch = pitch;
        st->buf = aligned;
        z_bounds(st, width, height, first, list, count);
        gfx7_copy_depth(aligned, src, src_pitch, pitch, st, true);
    } else for (uint32_t y = 0u; y < height; ++y) {
        for (uint32_t x = 0u; x < row_bytes; ++x)
            aligned[y * pitch + x] = src[y * src_pitch + x];
        for (uint32_t x = row_bytes; x < pitch; ++x)
            aligned[y * pitch + x] = 0u;
    }
    if (reuse) {
        st->pitch = pitch;
        st->buf = aligned;
        st->bytes = bytes;
        st->va_page = va_page;
        if (tiled_z) z_flush(st);
        else flush_dma_range(aligned, bytes);
        st->active = st->borrowed = true;
        *out_gva = (uint64_t)va_page * 4096ull;
        return true;
    }
    flush_dma_range(aligned, bytes);
    if (!map_buffer_pages(active_caps.mmu_model, va_page, aligned, pages)) {
        free(raw);
        return false;
    }
    if (active_caps.mmu_model == BARE_GPU_MMU_AMD_GART_VM0 || active_caps.mmu_model == BARE_GPU_MMU_AMD_GCVM0)
        flush_dma_range(amd_gart_pt, sizeof(amd_gart_pt));
    else if (active_caps.mmu_model == BARE_GPU_MMU_NV_V1_PD_PT || active_caps.mmu_model == BARE_GPU_MMU_NV_V2_PD_PT)
        flush_dma_range(nv_mmu_pt, sizeof(nv_mmu_pt));
    if (!flush_hw_tlb(active_caps.mmu_model, &active_caps.profile)) {
        clear_pte_range(active_caps.mmu_model, va_page, pages);
        (void)flush_hw_tlb(active_caps.mmu_model, &active_caps.profile);
        free(raw);
        return false;
    }
    st->active = true;
    st->raw_alloc = raw;
    st->buf = aligned;
    st->pitch = pitch;
    st->bytes = bytes;
    st->pages = pages;
    st->va_page = va_page;
    if (scratch) {
        *scratch = *st;
        st->borrowed = true;
    }
    *out_gva = (uint64_t)va_page * 4096ull;
    return true;
}

static void amd_stage_commit_back(const AmdAlignStage *st, uint8_t *dst, uint32_t dst_pitch,
                                  uint32_t width, uint32_t height, uint32_t bpp)
{
    if (!st || !st->active || !dst)
        return;
    if (st->va_page == GPU_VA_STAGE_DEPTH_PAGE && kabini_depth()) {
        z_flush(st);
        gfx7_copy_depth(dst, st->buf, dst_pitch, st->pitch, st, false);
        return;
    }
    flush_dma_range(st->buf, st->bytes);
    const uint32_t row_bytes = width * bpp;
    for (uint32_t y = 0u; y < height; ++y) {
        for (uint32_t x = 0u; x < row_bytes; ++x)
            dst[y * dst_pitch + x] = st->buf[y * st->pitch + x];
    }
}

static void amd_stage_end(AmdAlignStage *st)
{
    if (st && st->borrowed) { zero_bytes(st, sizeof(*st)); return; }
    if (!st || !st->active)
        return;
    if (active_caps.hw_mmu_programmed && st->pages > 0u) {
        clear_pte_range(active_caps.mmu_model, st->va_page, st->pages);
        if (active_caps.mmu_model == BARE_GPU_MMU_AMD_GART_VM0 || active_caps.mmu_model == BARE_GPU_MMU_AMD_GCVM0)
            flush_dma_range(amd_gart_pt, sizeof(amd_gart_pt));
        flush_hw_tlb(active_caps.mmu_model, &active_caps.profile);
    }
    if (st->raw_alloc)
        free(st->raw_alloc);
    zero_bytes(st, sizeof(*st));
}

static void upload_active_vs(void);

/* A single unfiltered render target write cannot reach outside the
 * triangle bounds. Include a pixel of rounding margin on all four sides.
 * Unclipped or invalid coordinates keep the full conservative flush. */
static void flush_triangle_surface(const WgpuTriangleCommand *cmd, bool bounded,
                                   const uint8_t *base, unsigned pitch,
                                   unsigned bpp, size_t span)
{
    unsigned x0 = cmd->width, x1 = 0, y0 = cmd->height, y1 = 0;
    for (unsigned i = 0; bounded && i < 3; ++i) {
        unsigned x = cmd->vertices[i].x / WGPU_TRIANGLE_SUBPIXEL;
        unsigned y = cmd->vertices[i].y / WGPU_TRIANGLE_SUBPIXEL;
        if (x > cmd->width || y > cmd->height) {
            bounded = false;
            break;
        }
        if (x < x0) x0 = x;
        if (y < y0) y0 = y;
        if (x > x1) x1 = x;
        if (y > y1) y1 = y;
    }
    if (!bounded || !pitch || !bpp) {
        flush_dma_range(base, span);
        return;
    }
    if (x0) --x0;
    if (y0) --y0;
    x1 = x1 + 2u < cmd->width ? x1 + 2u : cmd->width;
    y1 = y1 + 2u < cmd->height ? y1 + 2u : cmd->height;
    for (unsigned y = y0; y < y1; ++y)
        flush_dma_part(base + (size_t)y * pitch + x0 * bpp, (x1 - x0) * bpp, y + 1 == y1);
}

#include "gpu_universal/gp107_runtime.h"

bool bare_gpu_driver_triangle(uint8_t *lfb, const WgpuTriangleCommand *cmd,
                              const WgpuTriangleTexture *texture)
{
    if (active_caps.backend == BARE_GPU_BACKEND_GEN8_HW) {
        if (bare_gen8_triangle(lfb, cmd, texture))
            return true;
    }
    if (active_caps.backend == BARE_GPU_BACKEND_VIRGL) {
        return bare_virgl_triangle(lfb, cmd, texture);
    }
    if (active_caps.hw_ring_armed && !active_caps.quarantined && !suspended && active_caps.can_3d_triangle && cmd) {
        const bool is_ext = (lfb != NULL && lfb != active_lfb);
        const uint8_t *target_lfb = is_ext ? lfb : active_lfb;
        const uint32_t target_size = is_ext ? (4u * 1024u * 1024u + 128u * 1024u) : active_lfb_size;
        if (!target_lfb)
            return false;
        const uint32_t bpp = cmd->pixel_bytes ? cmd->pixel_bytes : 2u;
        if (!surface_in_bounds(cmd->color_offset, cmd->color_pitch, cmd->width, cmd->height, bpp, target_size))
            return false;

        if (active_caps.profile.fw_chip==BARE_GPU_FW_CHIP_NV_GP107)
            return gp107_render(is_ext ? lfb : active_lfb,target_size,cmd,texture);
        const uint32_t color_span = (cmd->height - 1u) * cmd->color_pitch + cmd->width * bpp;
        uint64_t color_gva = (uint64_t)guest_fb_page(active_caps.pci_vendor) * 4096ull + (uint64_t)cmd->color_offset;
        uint32_t ext_color_pages = 0u, ext_depth_pages = 0u, ext_tex_pages = 0u;
        const uint32_t ext_color_start = GPU_VA_TEX_PAGE + 3072u; /* Dedicated upper 4 MiB ephemeral window */
        AmdAlignStage st_color, st_depth, st_tex;
        zero_bytes(&st_color, sizeof(st_color));
        zero_bytes(&st_depth, sizeof(st_depth));
        zero_bytes(&st_tex, sizeof(st_tex));
        const bool pinned = is_ext && map_v2(lfb);
        const uint64_t v2_base = (uint64_t)GPU_VA_STAGE_COLOR_PAGE * 4096ull;
        if (pinned) {
            color_gva = v2_base + cmd->color_offset;
        } else if (is_ext) {
            const uintptr_t cptr = (uintptr_t)(target_lfb + cmd->color_offset);
            const uintptr_t cbase = cptr & ~(uintptr_t)4095u;
            const uint32_t csub = (uint32_t)(cptr & 4095u);
            ext_color_pages = (uint32_t)(((uint64_t)csub + color_span + 4095ull) / 4096ull);
            if (ext_color_pages == 0u || ext_color_pages > 1024u)
                return false;
            if (active_tex_pages > 3072u) {
                clear_pte_range(active_caps.mmu_model, GPU_VA_TEX_PAGE, active_tex_pages);
                active_tex_pages = 0u; active_tex_base_off = 0u; active_caps.tex_mapped_bytes = 0u;
            }
            if (!map_buffer_pages(active_caps.mmu_model, ext_color_start, (const uint8_t *)cbase, ext_color_pages))
                return false;
            color_gva = (uint64_t)ext_color_start * 4096ull + csub;
        }
        const bool has_depth = (cmd->flags & WGPU_TRIANGLE_DEPTH_TEST) != 0u;
        const uint32_t depth_pitch = cmd->depth_pitch ? cmd->depth_pitch : (cmd->width * 2u);
        uint64_t depth_gva = 0u;
        if (has_depth) {
            if (!surface_in_bounds(cmd->depth_offset, depth_pitch, cmd->width, cmd->height, 2u, target_size) ||
                !wgpu_triangle_surfaces_disjoint(cmd->color_offset, cmd->color_pitch, cmd->width * bpp, cmd->height,
                                                 cmd->depth_offset, depth_pitch, cmd->width * 2u, cmd->height)) {
                if (is_ext && !pinned) { clear_pte_range(active_caps.mmu_model, ext_color_start, ext_color_pages); flush_hw_tlb(active_caps.mmu_model, &active_caps.profile); }
                return false;
            }
            const uint32_t depth_span = (cmd->height - 1u) * depth_pitch + cmd->width * 2u;
            if (pinned) {
                depth_gva = v2_base + cmd->depth_offset;
            } else if (is_ext) {
                if (active_depth_pages > 0u) {
                    clear_pte_range(active_caps.mmu_model, GPU_VA_DEPTH_PAGE, active_depth_pages);
                    active_depth_pages = 0u; active_depth_base_off = 0u; active_caps.depth_mapped_bytes = 0u;
                }
                const uintptr_t dptr = (uintptr_t)(target_lfb + cmd->depth_offset);
                const uintptr_t dbase = dptr & ~(uintptr_t)4095u;
                const uint32_t dsub = (uint32_t)(dptr & 4095u);
                ext_depth_pages = (uint32_t)(((uint64_t)dsub + depth_span + 4095ull) / 4096ull);
                if (ext_depth_pages == 0u || ext_depth_pages > 1024u ||
                    !map_buffer_pages(active_caps.mmu_model, GPU_VA_DEPTH_PAGE, (const uint8_t *)dbase, ext_depth_pages)) {
                    clear_pte_range(active_caps.mmu_model, ext_color_start, ext_color_pages);
                    flush_hw_tlb(active_caps.mmu_model, &active_caps.profile);
                    return false;
                }
                depth_gva = (uint64_t)GPU_VA_DEPTH_PAGE * 4096ull + dsub;
            } else if (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD && (cmd->depth_offset & 0xFFu) != 0u) {
                /* Sub-256B AMD depth will be staged directly into 4 KiB-aligned GPU_VA_STAGE_DEPTH_PAGE below */
                depth_gva = (uint64_t)cmd->depth_offset;
            } else if (!ensure_guest_aperture_mapped(cmd->depth_offset, depth_span,
                                                     GPU_VA_DEPTH_PAGE, GPU_VA_DEPTH_MAX_PAGES,
                                                     &active_depth_base_off, &active_depth_pages,
                                                     &active_caps.depth_mapped_bytes, &depth_gva)) {
                return false;
            }
        }
        uint64_t tex_gva = 0u;
        if (texture) {
            const uint32_t tbpp = texture->pixel_bytes ? texture->pixel_bytes : 2u;
            if (!surface_in_bounds(texture->offset, texture->pitch, texture->width, texture->height, tbpp, target_size) ||
                !wgpu_triangle_surfaces_disjoint(cmd->color_offset, cmd->color_pitch, cmd->width * bpp, cmd->height,
                                                 texture->offset, texture->pitch, texture->width * tbpp, texture->height) ||
                (has_depth &&
                 !wgpu_triangle_surfaces_disjoint(cmd->depth_offset, depth_pitch, cmd->width * 2u, cmd->height,
                                                  texture->offset, texture->pitch, texture->width * tbpp, texture->height))) {
                goto tri_cleanup_fail;
            }
            const uint32_t tex_span = (texture->height - 1u) * texture->pitch + texture->width * tbpp;
            if (pinned) {
                tex_gva = v2_base + texture->offset;
            } else if (is_ext) {
                if (active_tex_pages > 0u) {
                    clear_pte_range(active_caps.mmu_model, GPU_VA_TEX_PAGE, active_tex_pages);
                    active_tex_pages = 0u; active_tex_base_off = 0u; active_caps.tex_mapped_bytes = 0u;
                }
                const uintptr_t tptr = (uintptr_t)(target_lfb + texture->offset);
                const uintptr_t tbase = tptr & ~(uintptr_t)4095u;
                const uint32_t tsub = (uint32_t)(tptr & 4095u);
                ext_tex_pages = (uint32_t)(((uint64_t)tsub + tex_span + 4095ull) / 4096ull);
                if (ext_tex_pages == 0u || ext_tex_pages > 1024u ||
                    !map_buffer_pages(active_caps.mmu_model, GPU_VA_TEX_PAGE, (const uint8_t *)tbase, ext_tex_pages)) {
                    ext_tex_pages = 0u;
                    goto tri_cleanup_fail;
                }
                tex_gva = (uint64_t)GPU_VA_TEX_PAGE * 4096ull + tsub;
            } else if (amd_tex_needs_stage((uint64_t)texture->offset, texture->pitch, texture->pixel_bytes, texture->height)) {
                /* Sub-256B or non-8-texel-pitch TeraScale AMD texture will be staged directly into GPU_VA_STAGE_TEX_PAGE below */
                tex_gva = (uint64_t)texture->offset;
            } else if (!ensure_guest_aperture_mapped(texture->offset, tex_span,
                                              GPU_VA_TEX_PAGE, GPU_VA_TEX_MAX_PAGES,
                                              &active_tex_base_off, &active_tex_pages,
                                              &active_caps.tex_mapped_bytes, &tex_gva)) {
                goto tri_cleanup_fail;
            }
        }
        if (is_ext && !pinned) {
            if (active_caps.mmu_model == BARE_GPU_MMU_AMD_GART_VM0 || active_caps.mmu_model == BARE_GPU_MMU_AMD_GCVM0)
                flush_dma_range(amd_gart_pt, sizeof(amd_gart_pt));
            else if (active_caps.mmu_model == BARE_GPU_MMU_NV_V1_PD_PT || active_caps.mmu_model == BARE_GPU_MMU_NV_V2_PD_PT)
                flush_dma_range(nv_mmu_pt, sizeof(nv_mmu_pt));
            if (!flush_hw_tlb(active_caps.mmu_model, &active_caps.profile))
                goto tri_cleanup_fail;
        }

        WgpuTriangleCommand eff_cmd = *cmd;
        WgpuTriangleTexture eff_tex;
        const WgpuTriangleTexture *eff_tex_ptr = texture;
        if (texture) {
            eff_tex = *texture;
            eff_tex_ptr = &eff_tex;
        }
        uint8_t *target_mut = is_ext ? lfb : active_lfb;
        if (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD) {
            if ((color_gva & 0xFFull) != 0ull) {
                if (!amd_stage_begin(&st_color, GPU_VA_STAGE_COLOR_PAGE, GPU_VA_STAGE_COLOR_MAX_PAGES,
                                     target_lfb + cmd->color_offset, cmd->color_pitch,
                                     cmd->width, cmd->height, bpp, &color_gva, NULL, NULL, 0u))
                    goto tri_cleanup_fail;
                eff_cmd.color_offset = 0u;
                eff_cmd.color_pitch = st_color.pitch;
            }
            if (has_depth && (kabini_depth() || (depth_gva & 0xFFull) != 0ull)) {
                if (!amd_stage_begin(&st_depth, GPU_VA_STAGE_DEPTH_PAGE, GPU_VA_STAGE_DEPTH_MAX_PAGES,
                                     target_lfb + cmd->depth_offset, depth_pitch,
                                     cmd->width, cmd->height, 2u, &depth_gva, cmd, NULL, 1u))
                    goto tri_cleanup_fail;
                eff_cmd.depth_pitch = st_depth.pitch;
            }
        }
        if (texture && amd_tex_needs_stage(tex_gva, texture->pitch, texture->pixel_bytes, texture->height)) {
            const uint32_t tbpp = texture->pixel_bytes ? texture->pixel_bytes : 2u;
            if (!amd_stage_begin(&st_tex, GPU_VA_STAGE_TEX_PAGE, GPU_VA_STAGE_TEX_MAX_PAGES,
                                 target_lfb + texture->offset, texture->pitch,
                                 texture->width, texture->height, tbpp, &tex_gva, NULL, NULL, 0u))
                goto tri_cleanup_fail;
            eff_tex.pitch = st_tex.pitch;
        }

        uint32_t pkt[512];
        BareGpuShaderKind sk = BARE_SHADER_FLAT_COLOR;
        const uint32_t expected_fence = next_valid_fence();
        const size_t n = bare_velocity_bridge_encode_wgpu_tri_addrs(&universal_bridge, &eff_cmd, eff_tex_ptr,
                                                                    color_gva, depth_gva, tex_gva,
                                                                    &sk, pkt, 512u);
        if (n > 0u && universal_bridge.shaders_ready) {
            /* Upload ISA-verified native Pixel Shader at hw_shader_page[0..511] (+0x000)
             * AND dedicated generation-accurate Vertex Shader at hw_shader_page[512..] (+0x800). */
            const BareGpuShaderProgram *prog = &universal_bridge.shaders[sk];
            if (!bare_gpu_shader_verify(prog) || prog->dword_count > 512u) goto tri_cleanup_fail;
            for (size_t i = 0; i < prog->dword_count; ++i)
                hw_shader_page[i] = prog->code[i];
            upload_active_vs();
            const bool bounded = pinned || (!is_ext && (skl_console(&active_caps.profile) || kabini_depth()));
            /* Pre-DMA CPU cache flush for GPU-read surfaces (texture, depth, color) */
            flush_triangle_surface(cmd, bounded, target_lfb + cmd->color_offset, cmd->color_pitch, bpp, color_span);
            if (has_depth) {
                const uint32_t d_span = (cmd->height - 1u) * depth_pitch + cmd->width * 2u;
                flush_triangle_surface(cmd, bounded, target_lfb + cmd->depth_offset, depth_pitch, 2u, d_span);
            }
            if (texture) {
                const uint32_t tbpp = texture->pixel_bytes ? texture->pixel_bytes : 2u;
                const uint32_t t_span = (texture->height - 1u) * texture->pitch + texture->width * tbpp;
                flush_dma_range(target_lfb + texture->offset, t_span);
            }
            if (!skl_console(&active_caps.profile))
                flush_dma_range(hw_state_page, sizeof(hw_state_page));
            if (!skl_console(&active_caps.profile))
                flush_dma_range(hw_shader_page, sizeof(hw_shader_page));
            const bool ok = submit_native_engine_and_wait(BARE_GPU_ENGINE_3D_RENDER, pkt, n, expected_fence);
            if (is_ext && !pinned) {
                if (ext_color_pages > 0u)
                    clear_pte_range(active_caps.mmu_model, ext_color_start, ext_color_pages);
                if (ext_depth_pages > 0u)
                    clear_pte_range(active_caps.mmu_model, GPU_VA_DEPTH_PAGE, ext_depth_pages);
                if (ext_tex_pages > 0u)
                    clear_pte_range(active_caps.mmu_model, GPU_VA_TEX_PAGE, ext_tex_pages);
                if (active_caps.mmu_model == BARE_GPU_MMU_AMD_GART_VM0 || active_caps.mmu_model == BARE_GPU_MMU_AMD_GCVM0)
                    flush_dma_range(amd_gart_pt, sizeof(amd_gart_pt));
                else if (active_caps.mmu_model == BARE_GPU_MMU_NV_V1_PD_PT || active_caps.mmu_model == BARE_GPU_MMU_NV_V2_PD_PT)
                    flush_dma_range(nv_mmu_pt, sizeof(nv_mmu_pt));
                flush_hw_tlb(active_caps.mmu_model, &active_caps.profile);
            }
            if (!ok) {
                amd_stage_end(&st_color);
                amd_stage_end(&st_depth);
                amd_stage_end(&st_tex);
                return false;
            }
            /* Commit AMD 256B-aligned staging buffers back ONLY on clean GPU completion (zero partial commit on error!) */
            if (st_color.active)
                amd_stage_commit_back(&st_color, target_mut + cmd->color_offset, cmd->color_pitch,
                                      cmd->width, cmd->height, bpp);
            if (st_depth.active && !(cmd->flags & WGPU_TRIANGLE_DEPTH_READ_ONLY))
                amd_stage_commit_back(&st_depth, target_mut + cmd->depth_offset, depth_pitch,
                                      cmd->width, cmd->height, 2u);
            amd_stage_end(&st_color);
            amd_stage_end(&st_depth);
            amd_stage_end(&st_tex);
            /* Post-DMA CPU cache invalidation so scanout / CPU fallback reads fresh GPU pixels & Z16! */
            if (!st_color.active)
                flush_triangle_surface(cmd, bounded, target_lfb + cmd->color_offset, cmd->color_pitch, bpp, color_span);
            if (has_depth && !st_depth.active) {
                const uint32_t d_span = (cmd->height - 1u) * depth_pitch + cmd->width * 2u;
                flush_triangle_surface(cmd, bounded, target_lfb + cmd->depth_offset, depth_pitch, 2u, d_span);
            }
            return true;
        }
tri_cleanup_fail:
        amd_stage_end(&st_color);
        amd_stage_end(&st_depth);
        amd_stage_end(&st_tex);
        if (is_ext) {
            if (ext_color_pages > 0u)
                clear_pte_range(active_caps.mmu_model, ext_color_start, ext_color_pages);
            if (ext_depth_pages > 0u)
                clear_pte_range(active_caps.mmu_model, GPU_VA_DEPTH_PAGE, ext_depth_pages);
            if (ext_tex_pages > 0u)
                clear_pte_range(active_caps.mmu_model, GPU_VA_TEX_PAGE, ext_tex_pages);
            flush_hw_tlb(active_caps.mmu_model, &active_caps.profile);
        }
    }
    return false;
}

bool bare_gpu_driver_direct_triangle(uint8_t *lfb, const WgpuTriangleCommand *cmd,
                                     const WgpuTriangleTexture *texture)
{
    if (active_caps.backend == BARE_GPU_BACKEND_GEN8_HW) {
        return bare_gen8_triangle(lfb, cmd, texture);
    }
    return false;
}

static void flush_batch_surface(const WgpuTextureTriangleCommand *commands, unsigned count,
                                const uint8_t *base, unsigned pitch, unsigned bpp, size_t span)
{
    if (!skl_console(&active_caps.profile) && !kabini_depth()) {
        flush_dma_range(base, span);
        return;
    }
    for (unsigned i = 0; i < count; ++i)
        flush_triangle_surface(&commands[i].triangle, true, base, pitch, bpp, span);
}

int bare_gpu_driver_texture_prefix(uint8_t *lfb, const WgpuTextureTriangleCommand *commands,
                                   unsigned count)
{
    if (active_caps.profile.fw_chip == BARE_GPU_FW_CHIP_NV_GP107) return 0;
    if (active_caps.backend == BARE_GPU_BACKEND_VIRGL) {
        return bare_virgl_texture_prefix(lfb, commands, count);
    }
    if (active_caps.backend == BARE_GPU_BACKEND_GEN8_HW) {
        if (active_caps.quarantined || suspended || !active_lfb_size || lfb != active_lfb)
            return 0;
        return bare_gen8_texture_prefix(lfb, commands, count);
    }
    if (!active_caps.hw_ring_armed || active_caps.quarantined || suspended ||
        !active_caps.can_3d_triangle || !active_caps.has_35arch_bridge ||
        !universal_bridge.shaders_ready || !lfb || lfb != active_lfb || !active_lfb ||
        !commands || count < 2u) {
        return 0;
    }

    const WgpuTriangleCommand *c0 = &commands[0].triangle;
    const WgpuTriangleTexture *t0 = &commands[0].texture;
    const uint32_t bpp = c0->pixel_bytes ? c0->pixel_bytes : 2u;
    const uint32_t tbpp = t0->pixel_bytes ? t0->pixel_bytes : 2u;
    if (!surface_in_bounds(c0->color_offset, c0->color_pitch, c0->width, c0->height, bpp, active_lfb_size) ||
        !surface_in_bounds(t0->offset, t0->pitch, t0->width, t0->height, tbpp, active_lfb_size))
        return 0;

    const bool has_depth = (c0->flags & WGPU_TRIANGLE_DEPTH_TEST) != 0u;
    const uint32_t depth_pitch = c0->depth_pitch ? c0->depth_pitch : (c0->width * 2u);
    if (has_depth && !surface_in_bounds(c0->depth_offset, depth_pitch, c0->width, c0->height, 2u, active_lfb_size))
        return 0;

    const uint32_t color_span = (c0->height - 1u) * c0->color_pitch + c0->width * bpp;
    const uint32_t depth_span = has_depth ? ((c0->height - 1u) * depth_pitch + c0->width * 2u) : 0u;
    const uint32_t tex_span   = (t0->height - 1u) * t0->pitch + t0->width * tbpp;
    if (has_depth && !wgpu_triangle_surfaces_disjoint(c0->color_offset, c0->color_pitch, c0->width * bpp, c0->height,
                                                      c0->depth_offset, depth_pitch, c0->width * 2u, c0->height))
        return 0;
    if (!wgpu_triangle_surfaces_disjoint(c0->color_offset, c0->color_pitch, c0->width * bpp, c0->height,
                                         t0->offset, t0->pitch, t0->width * tbpp, t0->height))
        return 0;
    if (has_depth && !wgpu_triangle_surfaces_disjoint(c0->depth_offset, depth_pitch, c0->width * 2u, c0->height,
                                                      t0->offset, t0->pitch, t0->width * tbpp, t0->height))
        return 0;

    const unsigned max_batch = (count > 64u) ? 64u : count;
    unsigned batch_len = 1u;
    bool any_depth_write = has_depth && !(c0->flags & WGPU_TRIANGLE_DEPTH_READ_ONLY);
    for (; batch_len < max_batch; ++batch_len) {
        const WgpuTriangleCommand *ck = &commands[batch_len].triangle;
        const WgpuTriangleTexture *tk = &commands[batch_len].texture;
        const bool k_depth = (ck->flags & WGPU_TRIANGLE_DEPTH_TEST) != 0u;
        const uint32_t k_dpitch = ck->depth_pitch ? ck->depth_pitch : (ck->width * 2u);
        if (ck->color_offset != c0->color_offset || ck->color_pitch != c0->color_pitch ||
            ck->width != c0->width || ck->height != c0->height || ck->pixel_bytes != c0->pixel_bytes ||
            k_depth != has_depth ||
            (has_depth && (ck->depth_offset != c0->depth_offset || k_dpitch != depth_pitch)) ||
            tk->offset != t0->offset || tk->pitch != t0->pitch ||
            tk->width != t0->width || tk->height != t0->height || tk->pixel_bytes != t0->pixel_bytes) {
            break;
        }
        if (k_depth && !(ck->flags & WGPU_TRIANGLE_DEPTH_READ_ONLY))
            any_depth_write = true;
    }
    if (batch_len < 2u)
        return 0;

    uint64_t color_gva = (uint64_t)guest_fb_page(active_caps.pci_vendor) * 4096ull + (uint64_t)c0->color_offset;
    uint64_t depth_gva = 0ull;
    uint64_t tex_gva = 0ull;
    const bool amd_misalign_color = (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD) && ((color_gva & 0xFFull) != 0ull);
    const bool amd_misalign_depth = has_depth && (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD) && (kabini_depth() || (c0->depth_offset & 0xFFu) != 0u);
    const bool amd_misalign_tex   = amd_tex_needs_stage((uint64_t)t0->offset, t0->pitch, tbpp, t0->height);

    if (has_depth && !amd_misalign_depth) {
        if (!ensure_guest_aperture_mapped(c0->depth_offset, depth_span,
                                          GPU_VA_DEPTH_PAGE, GPU_VA_DEPTH_MAX_PAGES,
                                          &active_depth_base_off, &active_depth_pages,
                                          &active_caps.depth_mapped_bytes, &depth_gva))
            return 0;
    }
    if (!amd_misalign_tex) {
        if (!ensure_guest_aperture_mapped(t0->offset, tex_span,
                                          GPU_VA_TEX_PAGE, GPU_VA_TEX_MAX_PAGES,
                                          &active_tex_base_off, &active_tex_pages,
                                          &active_caps.tex_mapped_bytes, &tex_gva))
            return 0;
    }

    /* P109a: For AMD sub-256B misaligned surfaces, stage ONCE for the entire batch (up to 64 triangles)
     * instead of bailing out to 64x per-triangle staging/TLB flushes. */
    AmdAlignStage st_color, st_depth, st_tex;
    zero_bytes(&st_color, sizeof(st_color));
    zero_bytes(&st_depth, sizeof(st_depth));
    zero_bytes(&st_tex, sizeof(st_tex));
    if (amd_misalign_color) {
        if (!amd_stage_begin(&st_color, GPU_VA_STAGE_COLOR_PAGE, GPU_VA_STAGE_COLOR_MAX_PAGES,
                             active_lfb + c0->color_offset, c0->color_pitch,
                             c0->width, c0->height, bpp, &color_gva, NULL, NULL, 0u))
            return 0;
    }
    if (amd_misalign_depth) {
        if (!amd_stage_begin(&st_depth, GPU_VA_STAGE_DEPTH_PAGE, GPU_VA_STAGE_DEPTH_MAX_PAGES,
                             active_lfb + c0->depth_offset, depth_pitch,
                             c0->width, c0->height, 2u, &depth_gva, NULL, commands, batch_len)) {
            amd_stage_end(&st_color);
            return 0;
        }
    }
    if (amd_misalign_tex) {
        if (!amd_stage_begin(&st_tex, GPU_VA_STAGE_TEX_PAGE, GPU_VA_STAGE_TEX_MAX_PAGES,
                             active_lfb + t0->offset, t0->pitch,
                             t0->width, t0->height, tbpp, &tex_gva, NULL, NULL, 0u)) {
            amd_stage_end(&st_depth);
            amd_stage_end(&st_color);
            return 0;
        }
    }

    /* Single pre-batch CPU cache flush for un-staged shared surfaces + VS upload. */
    if (!st_color.active)
        flush_batch_surface(commands, batch_len, active_lfb + c0->color_offset, c0->color_pitch, bpp, color_span);
    if (has_depth && !st_depth.active)
        flush_batch_surface(commands, batch_len, active_lfb + c0->depth_offset, depth_pitch, 2u, depth_span);
    if (!st_tex.active)
        flush_dma_range(active_lfb + t0->offset, tex_span);
    upload_active_vs();

    unsigned done = 0u;
    BareGpuShaderKind last_sk = BARE_SHADER_KIND_COUNT;
    for (unsigned k = 0u; k < batch_len; ++k) {
        WgpuTriangleCommand eff_tri = commands[k].triangle;
        WgpuTriangleTexture eff_tex = commands[k].texture;
        if (st_color.active) {
            eff_tri.color_offset = 0u;
            eff_tri.color_pitch = st_color.pitch;
        }
        if (st_depth.active)
            eff_tri.depth_pitch = st_depth.pitch;
        if (st_tex.active)
            eff_tex.pitch = st_tex.pitch;
        uint32_t pkt[512];
        BareGpuShaderKind sk = BARE_SHADER_FLAT_COLOR;
        const uint32_t expected_fence = next_valid_fence();
        /* Same surface/texture layout was checked when choosing batch_len.
         * Keep draw order and split on any change in sampler or pipeline state. */
        unsigned group = 1;
        if (skl_console(&active_caps.profile) || kabini_depth()) {
            while (group < BARE_GEN9_TRI_LIMIT && k + group < batch_len &&
                   commands[k + group].triangle.flags == eff_tri.flags &&
                   commands[k + group].triangle.depth_offset == eff_tri.depth_offset &&
                   commands[k + group].triangle.depth_pitch == commands[k].triangle.depth_pitch &&
                   commands[k + group].texture.flags == eff_tex.flags)
                ++group;
        }
        const WgpuTextureTriangleCommand *list = &commands[k];
        if (group > 1 && (st_color.active || st_depth.active || st_tex.active)) {
            /* The bridge validates the final pitches. Apply staging to every
             * member without modifying guest commands or changing order. */
            static WgpuTextureTriangleCommand adjusted[BARE_GEN9_TRI_LIMIT];
            for (unsigned j = 0; j < group; ++j) {
                adjusted[j] = list[j];
                adjusted[j].triangle.color_offset = eff_tri.color_offset;
                adjusted[j].triangle.color_pitch = eff_tri.color_pitch;
                adjusted[j].triangle.depth_pitch = eff_tri.depth_pitch;
                adjusted[j].texture.pitch = eff_tex.pitch;
            }
            list = adjusted;
        }
        const size_t n = group > 1 ?
            bare_velocity_bridge_encode_wgpu_tri_list(&universal_bridge, list, group,
                color_gva, depth_gva, tex_gva,
                &sk, pkt, 512u) :
            bare_velocity_bridge_encode_wgpu_tri_addrs(&universal_bridge, &eff_tri, &eff_tex,
                color_gva, depth_gva, tex_gva, &sk, pkt, 512u);
        if (n == 0u)
            break;
        if (sk != last_sk) {
            const BareGpuShaderProgram *prog = &universal_bridge.shaders[sk];
            if (!bare_gpu_shader_verify(prog) || prog->dword_count > 512u)
                break;
            for (size_t i = 0u; i < prog->dword_count; ++i)
                hw_shader_page[i] = prog->code[i];
            if (!skl_console(&active_caps.profile))
                flush_dma_range(hw_shader_page, sizeof(hw_shader_page));
            last_sk = sk;
        }
        if (!skl_console(&active_caps.profile))
            flush_dma_range(hw_state_page, sizeof(hw_state_page));
        if (!submit_native_engine_and_wait(BARE_GPU_ENGINE_3D_RENDER, pkt, n, expected_fence))
            break;
        done += group;
        k += group - 1u;
    }

    if (done > 0u) {
        if (st_color.active)
            amd_stage_commit_back(&st_color, active_lfb + c0->color_offset, c0->color_pitch,
                                  c0->width, c0->height, bpp);
        else
            flush_batch_surface(commands, batch_len, active_lfb + c0->color_offset, c0->color_pitch, bpp, color_span);
        if (has_depth) {
            if (st_depth.active && any_depth_write)
                amd_stage_commit_back(&st_depth, active_lfb + c0->depth_offset, depth_pitch,
                                      c0->width, c0->height, 2u);
            else if (!st_depth.active)
                flush_batch_surface(commands, batch_len, active_lfb + c0->depth_offset, depth_pitch, 2u, depth_span);
        }
    }
    amd_stage_end(&st_tex);
    amd_stage_end(&st_depth);
    amd_stage_end(&st_color);
    return (int)done;
}

void bare_gpu_driver_sync(const void *memory, uint32_t bytes)
{
    if (memory && bytes > 0u && (active_caps.hw_ring_armed || hw_owned))
        flush_dma_range(memory, bytes);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

bool bare_gpu_driver_register_fw(BareGpuFwKind kind, const uint8_t *data, size_t size)
{
    if (kind <= BARE_GPU_FW_NONE || kind >= BARE_GPU_FW_KIND_COUNT || !data || size == 0u)
        return false;
    BareGpuFwParsed parsed;
    zero_bytes(&parsed, sizeof(parsed));
    bool ok = false;
    if ((kind >= BARE_GPU_FW_AMD_PFP && kind <= BARE_GPU_FW_AMD_MES) ||
        kind == BARE_GPU_FW_AMD_RLC || kind == BARE_GPU_FW_AMD_IMU)
        ok = bare_gpu_fw_parse_amd(kind, data, size, &parsed);
    else if ((kind >= BARE_GPU_FW_NV_BOOTER_LOAD && kind <= BARE_GPU_FW_NV_GSP) ||
             (kind >= BARE_GPU_FW_NV_FECS_BL && kind <= BARE_GPU_FW_NV_ACR_UNLOAD) ||
             (kind >= BARE_GPU_FW_NV_GR_NONCTX && kind <= BARE_GPU_FW_NV_GR_METHOD_INIT))
        ok = bare_gpu_fw_parse_nvidia(kind, data, size, &parsed);
    else if (kind == BARE_GPU_FW_INTEL_GUC)
        ok = bare_gpu_fw_parse_intel_guc(data, size, &parsed);
    if (!ok)
        return false;
    registered_fw[kind] = parsed;
    registered_fw_from_bundle = false;
    return true;
}

void bare_gpu_driver_set_fw_bundle(BareSpan span)
{
    boot_fw_bundle_span = span;
    if (span.base == 0u && span.size == 0u && registered_fw_from_bundle) {
        zero_bytes(registered_fw, sizeof(registered_fw));
        registered_fw_from_bundle = false;
    }
}

bool bare_gpu_driver_has_fw_bundle(void)
{
    return boot_fw_bundle_span.base != 0u && boot_fw_bundle_span.size != 0u;
}

unsigned bare_gpu_driver_load_fw_bundle(const uint8_t *bundle, size_t bundle_bytes)
{
    zero_bytes(registered_fw, sizeof(registered_fw));
    registered_fw_from_bundle = false;
    const unsigned n = bare_gpu_fw_load_bundle(bundle, bundle_bytes, bare_gpu_driver_register_fw);
    if (n == 0u)
        zero_bytes(registered_fw, sizeof(registered_fw));
    else
        registered_fw_from_bundle = true;
    return n;
}

unsigned bare_gpu_driver_load_boot_fw_bundle(void)
{
    if (!boot_fw_bundle_span.base || !boot_fw_bundle_span.size)
        return 0u;
    return bare_gpu_driver_load_fw_bundle((const uint8_t *)(uintptr_t)boot_fw_bundle_span.base,
                                          (size_t)boot_fw_bundle_span.size);
}

static void upload_active_vs(void)
{
    if (active_caps.profile.vendor == BARE_GPU_VENDOR_INTEL) {
        /* P66 + P67: Official Intel EU Vertex Shaders at hw_shader_page[512..] (+0x800):
         *   - Gen 4.5, Gen 5, Gen 6: MRF-based URB write (MOV m2<-g0, m3..m5<-g1..3, SEND m2 urb_write {EOT})
         *     verified with 0 warnings by official igt-gpu-tools gen4disasm.exe (4/5/6).
         *   - Gen 7..Xe3: GRF-based URB write (MOV r112<-r0, r113..115<-r1..3, send.urb 0x08080007 {EOT})
         *     assembled & disassembled by official Intel iga64.exe (7p5/8/11/12p1/12p5/2). */
        uint32_t *vs = &hw_shader_page[512u];
        static const uint32_t intel_vs_gen45[20] = {
            0x00600201u, 0x20400022u, 0x008D0000u, 0x00000000u,
            0x00600001u, 0x206003BEu, 0x008D0020u, 0x00000000u,
            0x00600001u, 0x208003BEu, 0x008D0040u, 0x00000000u,
            0x00600001u, 0x20A003BEu, 0x008D0060u, 0x00000000u,
            0x02600031u, 0x20003820u, 0x008D0000u, 0x8640C000u,
        };
        static const uint32_t intel_vs_gen5[20] = {
            0x00600201u, 0x20400022u, 0x008D0000u, 0x00000000u,
            0x00600001u, 0x206003BEu, 0x008D0020u, 0x00000000u,
            0x00600001u, 0x208003BEu, 0x008D0040u, 0x00000000u,
            0x00600001u, 0x20A003BEu, 0x008D0060u, 0x00000000u,
            0x02600031u, 0x20003820u, 0x648D0000u, 0x8808C000u,
        };
        static const uint32_t intel_vs_gen6[20] = {
            0x00600201u, 0x20400022u, 0x008D0000u, 0x00000000u,
            0x00600001u, 0x206003BEu, 0x008D0020u, 0x00000000u,
            0x00600001u, 0x208003BEu, 0x008D0040u, 0x00000000u,
            0x00600001u, 0x20A003BEu, 0x008D0060u, 0x00000000u,
            0x06600031u, 0x20003840u, 0x008D0040u, 0x8808C000u,
        };
        static const uint32_t intel_vs_gen75[20] = {
            0x00600001u, 0x2E000021u, 0x008D0000u, 0x00000000u,
            0x00600001u, 0x2E2003BDu, 0x008D0020u, 0x00000000u,
            0x00600001u, 0x2E4003BDu, 0x008D0040u, 0x00000000u,
            0x00600001u, 0x2E6003BDu, 0x008D0060u, 0x00000000u,
            0x06600031u, 0x20000C20u, 0x00000E00u, 0x88080007u,
        };
        static const uint32_t intel_vs_gen8[20] = {
            0x00600001u, 0x2E000208u, 0x008D0000u, 0x00000000u,
            0x00600001u, 0x2E203AE8u, 0x008D0020u, 0x00000000u,
            0x00600001u, 0x2E403AE8u, 0x008D0040u, 0x00000000u,
            0x00600001u, 0x2E603AE8u, 0x008D0060u, 0x00000000u,
            0x06600031u, 0x20000200u, 0x06000E00u, 0x88080007u,
        };
        static const uint32_t intel_vs_gen11[20] = {
            0x00600001u, 0x2E000208u, 0x008D0000u, 0x00000000u,
            0x00600001u, 0x2E204B28u, 0x008D0020u, 0x00000000u,
            0x00600001u, 0x2E404B28u, 0x008D0040u, 0x00000000u,
            0x00600001u, 0x2E604B28u, 0x008D0060u, 0x00000000u,
            0x06600031u, 0x20000200u, 0x06000E00u, 0x88080007u,
        };
        static const uint32_t intel_vs_xe1[20] = {
            0x00030061u, 0x70050220u, 0x00460005u, 0x00000000u,
            0x00030061u, 0x71050AA0u, 0x00460105u, 0x00000000u,
            0x00030061u, 0x72050AA0u, 0x00460205u, 0x00000000u,
            0x00030061u, 0x73050AA0u, 0x00460305u, 0x00000000u,
            0x00039031u, 0x00000004u, 0x600E7024u, 0x02000000u,
        };
        static const uint32_t intel_vs_xe2[20] = {
            0x000C0061u, 0x70050220u, 0x00460005u, 0x00000000u,
            0x000C0061u, 0x71050AA0u, 0x00460105u, 0x00000000u,
            0x000C0061u, 0x72050AA0u, 0x00460205u, 0x00000000u,
            0x000C0061u, 0x73050AA0u, 0x00460305u, 0x00000000u,
            0x000D2031u, 0x00000004u, 0x600E7024u, 0x02000000u,
        };
        const uint32_t *src =
            (active_caps.profile.arch >= BARE_GPU_INTEL_XE2)   ? intel_vs_xe2 :
            (active_caps.profile.arch >= BARE_GPU_INTEL_XE_LP) ? intel_vs_xe1 :
            (active_caps.profile.arch == BARE_GPU_INTEL_GEN11) ? intel_vs_gen11 :
            (active_caps.profile.arch >= BARE_GPU_INTEL_GEN8)  ? intel_vs_gen8 :
            (active_caps.profile.arch >= BARE_GPU_INTEL_GEN7)  ? intel_vs_gen75 :
            (active_caps.profile.arch == BARE_GPU_INTEL_GEN6)  ? intel_vs_gen6 :
            (active_caps.profile.arch == BARE_GPU_INTEL_GEN5)  ? intel_vs_gen5 :
                                                                 intel_vs_gen45;
        for (unsigned i = 0u; i < 20u; ++i)
            vs[i] = src[i];
    } else if (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD) {
        uint32_t *vs = &hw_shader_page[512u];
        if (active_caps.profile.arch <= BARE_GPU_AMD_TERASCALE3) {
            if (active_caps.profile.arch == BARE_GPU_AMD_TERASCALE1) {
                vs[0] = 0x00000000u; vs[1] = 0x89800000u;
                vs[2] = 0xC000C000u; vs[3] = 0x93800688u;
                vs[4] = 0xC0014001u; vs[5] = 0x94000688u;
                vs[6] = 0xC000203Cu; vs[7] = 0x94200688u;
                vs[8] = 0x00000000u; vs[9] = 0x80200000u;
            } else {
                vs[0] = 0x00000000u; vs[1] = 0x84C00000u;
                vs[2] = 0xC000C000u; vs[3] = 0x94C00688u;
                vs[4] = 0xC0014001u; vs[5] = 0x95000688u;
                vs[6] = 0xC000203Cu; vs[7] = 0x95200688u;
                vs[8] = 0x00000000u;
                vs[9] = (active_caps.profile.arch == BARE_GPU_AMD_TERASCALE2)
                            ? 0x80200000u : 0x88000000u;
            }
        } else {
            const bool is_gfx89 = (active_caps.profile.arch >= BARE_GPU_AMD_GCN3 &&
                                   active_caps.profile.arch <= BARE_GPU_AMD_VEGA);
            const uint32_t exp_hi = is_gfx89 ? 0xC4000000u : 0xF8000000u;
            if (active_caps.profile.arch == BARE_GPU_AMD_GCN2) {
                /* GFX7 supplies a vertex index in v0 and a descriptor pointer in s[0:1].
                 * Load color and UV before overwriting v0 with clip-space position. */
                static const uint32_t gfx7_vs[] = {
                    0xc0820100u,               /* s_load_dwordx4 s[4:7], s[0:1], 0x0 */
                    0xbf8c007fu,               /* s_waitcnt lgkmcnt(0) */
                    0xe0382010u, 0x80010400u,  /* buffer_load_dwordx4 v[4:7], v0, s[4:7], 0 idxen offset:16 */
                    0xe0342020u, 0x80010800u,  /* buffer_load_dwordx2 v[8:9], v0, s[4:7], 0 idxen offset:32 */
                    0xe0382000u, 0x80010000u,  /* buffer_load_dwordx4 v[0:3], v0, s[4:7], 0 idxen */
                    0xbf8c0f70u,               /* s_waitcnt vmcnt(0) */
                    0xf800020fu, 0x07060504u,  /* exp param0, v4, v5, v6, v7 */
                    0xf8000213u, 0x00000908u,  /* exp param1, v8, v9, off, off */
                    0xf80008cfu, 0x03020100u,  /* exp pos0, v0, v1, v2, v3 done */
                    0xbf810000u,               /* s_endpgm */
                };
                for (unsigned j = 0; j < sizeof(gfx7_vs) / sizeof(gfx7_vs[0]); ++j)
                    vs[j] = gfx7_vs[j];
            } else if (active_caps.profile.arch < BARE_GPU_AMD_RDNA3) {
                vs[0] = exp_hi | 0x020Fu; vs[1] = 0x07060504u;
                vs[2] = exp_hi | 0x021Fu; vs[3] = 0x0B0A0908u;
                vs[4] = exp_hi | 0x08CFu; vs[5] = 0x03020100u;
                vs[6] = 0xBF810000u;
            } else if (active_caps.profile.arch == BARE_GPU_AMD_RDNA3) {
                vs[0] = 0xE0740000u; vs[1] = 0x8040040Cu;
                vs[2] = 0xE0740010u; vs[3] = 0x8040080Cu;
                vs[4] = 0xF80008CFu; vs[5] = 0x03020100u;
                vs[6] = 0xBFB00000u;
            } else {
                vs[0] = 0xEE07407Cu; vs[1] = 0x02000000u; vs[2] = 0x0000000Cu;
                vs[3] = 0xEE07407Cu; vs[4] = 0x04000000u; vs[5] = 0x0000100Cu;
                vs[6] = 0xF80008CFu; vs[7] = 0x03020100u;
                vs[8] = 0xBFB00000u;
            }
        }
    } else if (active_caps.profile.vendor == BARE_GPU_VENDOR_NVIDIA) {
        uint32_t *vs = &hw_shader_page[512u];
        zero_bytes(vs, 256u);
        if (active_caps.profile.arch >= BARE_GPU_NV_VOLTA) {
            vs[0] = 1u | (5u << 5) | (1u << 10);
            vs[5] = 0x000000FFu; vs[11] = 0x000000FFu;
            uint32_t *c = &vs[20];
            c[0]=0xFF047321u; c[1]=0x00008000u; c[2]=0x00000EFFu; c[3]=0x000FE200u;
            c[4]=0xFF007322u; c[5]=0x00007004u; c[6]=0x00000EFFu; c[7]=0x000FE200u;
            c[8]=0xFF087321u; c[9]=0x00009000u; c[10]=0x00000EFFu; c[11]=0x000FE200u;
            c[12]=0xFF007322u; c[13]=0x00008008u; c[14]=0x00000EFFu; c[15]=0x000FE200u;
            c[16]=0xFF0C7321u; c[17]=0x0000A000u; c[18]=0x00000EFFu; c[19]=0x000FE200u;
            c[20]=0xFF007322u; c[21]=0x0000900Cu; c[22]=0x00000EFFu; c[23]=0x000FE200u;
            c[24]=0x0000794Du; c[25]=0x00000000u; c[26]=0x03800000u; c[27]=0x000FEA00u;
        } else if (active_caps.profile.arch >= BARE_GPU_NV_MAXWELL) {
            vs[0] = 1u | (3u << 5) | (1u << 10);
            vs[5] = 0x000000FFu; vs[11] = 0x000000FFu;
            const uint64_t b[12] = {
                0x001F8000FC0007E0ull,
                0xEFD8000000070000ull | (3ull<<47) | (0xFFull<<39) | (0xFFull<<8) | (0x80ull<<20) | 4ull,
                0xEFF0000000070000ull | (3ull<<47) | (0xFFull<<39) | (0xFFull<<8) | (0x70ull<<20) | 4ull,
                0xEFD8000000070000ull | (3ull<<47) | (0xFFull<<39) | (0xFFull<<8) | (0x90ull<<20) | 8ull,
                0x001F8000FC0007E0ull,
                0xEFF0000000070000ull | (3ull<<47) | (0xFFull<<39) | (0xFFull<<8) | (0x80ull<<20) | 8ull,
                0xEFD8000000070000ull | (3ull<<47) | (0xFFull<<39) | (0xFFull<<8) | (0xA0ull<<20) | 12ull,
                0xEFF0000000070000ull | (3ull<<47) | (0xFFull<<39) | (0xFFull<<8) | (0x90ull<<20) | 12ull,
                0x001F8000FC0007E0ull,
                0xE30000000007000Full, 0x50B0000000070F00ull, 0x50B0000000070F00ull,
            };
            for (unsigned i = 0u; i < 12u; ++i) {
                vs[20u + i * 2u] = (uint32_t)b[i];
                vs[20u + i * 2u + 1u] = (uint32_t)(b[i] >> 32);
            }
        } else if (active_caps.profile.arch == BARE_GPU_NV_KEPLER) {
            vs[0] = 1u | (3u << 5) | (1u << 10);
            vs[5] = 0x000000FFu; vs[11] = 0x000000FFu;
            const uint64_t b[8] = {
                0x0820100408201004ull,
                (0x7ECull << 52) | (0xFFull << 42) | (0x80ull << 23) | (7ull << 18) | (0xFFull << 10) | (4ull << 2) | 2ull,
                (0x7F0ull << 52) | (0xFFull << 42) | (0x70ull << 23) | (7ull << 18) | (0xFFull << 10) | (4ull << 2) | 2ull,
                (0x7ECull << 52) | (0xFFull << 42) | (0x90ull << 23) | (7ull << 18) | (0xFFull << 10) | (8ull << 2) | 2ull,
                (0x7F0ull << 52) | (0xFFull << 42) | (0x80ull << 23) | (7ull << 18) | (0xFFull << 10) | (8ull << 2) | 2ull,
                (0x7ECull << 52) | (0xFFull << 42) | (0xA0ull << 23) | (7ull << 18) | (0xFFull << 10) | (12ull << 2) | 2ull,
                (0x7F0ull << 52) | (0xFFull << 42) | (0x90ull << 23) | (7ull << 18) | (0xFFull << 10) | (12ull << 2) | 2ull,
                0x18000000001C003Cull,
            };
            for (unsigned i = 0u; i < 8u; ++i) {
                vs[20u + i * 2u] = (uint32_t)b[i];
                vs[20u + i * 2u + 1u] = (uint32_t)(b[i] >> 32);
            }
        } else if (active_caps.profile.arch == BARE_GPU_NV_FERMI) {
            vs[0] = 1u | (3u << 5) | (1u << 10);
            vs[5] = 0x000000FFu; vs[11] = 0x000000FFu;
            const uint64_t b[7] = {
                (1ull << 58) | (0x3Full << 20) | (0x80ull << 32) | (7ull << 10) | (4ull << 14) | (3ull << 5) | 6ull,
                (2ull << 58) | (0x3Full << 20) | (0x70ull << 32) | (7ull << 10) | (4ull << 26) | (3ull << 5) | 6ull,
                (1ull << 58) | (0x3Full << 20) | (0x90ull << 32) | (7ull << 10) | (8ull << 14) | (3ull << 5) | 6ull,
                (2ull << 58) | (0x3Full << 20) | (0x80ull << 32) | (7ull << 10) | (8ull << 26) | (3ull << 5) | 6ull,
                (1ull << 58) | (0x3Full << 20) | (0xA0ull << 32) | (7ull << 10) | (12ull << 14) | (3ull << 5) | 6ull,
                (2ull << 58) | (0x3Full << 20) | (0x90ull << 32) | (7ull << 10) | (12ull << 26) | (3ull << 5) | 6ull,
                0x8000000000001DE7ull,
            };
            for (unsigned i = 0u; i < 7u; ++i) {
                vs[20u + i * 2u] = (uint32_t)b[i];
                vs[20u + i * 2u + 1u] = (uint32_t)(b[i] >> 32);
            }
        } else {
            for (unsigned r = 0u; r < 12u; ++r)
                vs[r] = 0x10008000u | (r << 2) | (r << 9);
            vs[12] = 0xF0000001u; vs[13] = 0xE0000781u;
        }
    }
}

static bool resident_window_equal(const WgpuColorWindow *a, const WgpuColorWindow *b)
{
    return a && b &&
           a->color_offset == b->color_offset && a->color_pitch == b->color_pitch &&
           a->x == b->x && a->y == b->y &&
           a->width == b->width && a->height == b->height;
}

static void resident_unmap_slot(int idx)
{
    if (idx < 0 || idx > 1 || (!native_resident_slots[idx].active && !native_resident_slots[idx].raw_alloc))
        return;
    const NativeResidentSlot *s = &native_resident_slots[idx];
    if (active_caps.hw_mmu_programmed && s->pages > 0u) {
        clear_pte_range(active_caps.mmu_model, s->va_page, s->pages);
        if (active_caps.mmu_model == BARE_GPU_MMU_AMD_GART_VM0 || active_caps.mmu_model == BARE_GPU_MMU_AMD_GCVM0)
            flush_dma_range(amd_gart_pt, sizeof(amd_gart_pt));
        else if (active_caps.mmu_model == BARE_GPU_MMU_NV_V1_PD_PT || active_caps.mmu_model == BARE_GPU_MMU_NV_V2_PD_PT)
            flush_dma_range(nv_mmu_pt, sizeof(nv_mmu_pt));
        flush_hw_tlb(active_caps.mmu_model, &active_caps.profile);
    }
    if (s->raw_alloc)
        free(s->raw_alloc);
    zero_bytes(&native_resident_slots[idx], sizeof(native_resident_slots[idx]));
}

static void resident_abort_all(void)
{
    resident_unmap_slot(0);
    resident_unmap_slot(1);
    native_resident_active_slot = -1;
    native_resident_failed = false;
}

static void resident_copy_from_lfb(const uint8_t *lfb, int idx)
{
    const NativeResidentSlot *s = &native_resident_slots[idx];
    const uint32_t row_bytes = s->window.width * 2u;
    const uint8_t *src = lfb + s->window.color_offset +
                         (uint64_t)s->window.y * s->window.color_pitch +
                         (uint64_t)s->window.x * 2u;
    uint8_t *dst = s->buf;
    for (uint32_t y = 0u; y < s->window.height; ++y) {
        __builtin_memcpy(dst + y * s->pitch, src + y * s->window.color_pitch, row_bytes);
        for (uint32_t x = row_bytes; x < s->pitch; ++x)
            dst[y * s->pitch + x] = 0u;
    }
}

static void resident_copy_to_lfb(uint8_t *lfb, int idx)
{
    const NativeResidentSlot *s = &native_resident_slots[idx];
    const uint32_t row_bytes = s->window.width * 2u;
    flush_dma_range(s->buf, s->bytes);
    const uint8_t *src = s->buf;
    uint8_t *dst = lfb + s->window.color_offset +
                   (uint64_t)s->window.y * s->window.color_pitch +
                   (uint64_t)s->window.x * 2u;
    for (uint32_t y = 0u; y < s->window.height; ++y) {
        __builtin_memcpy(dst + y * s->window.color_pitch, src + y * s->pitch, row_bytes);
    }
}

static bool resident_setup_slot(int idx, const uint8_t *lfb, const WgpuColorWindow *window)
{
    if (idx < 0 || idx > 1 || !lfb || !window)
        return false;
    if (window->width == 0u || window->height == 0u ||
        window->width > WGPU_TRIANGLE_MAX_DIMENSION ||
        window->height > WGPU_TRIANGLE_MAX_DIMENSION ||
        (uint64_t)window->x + window->width > window->color_pitch / 2u ||
        window->color_pitch < window->width * 2u)
        return false;
    if (lfb == active_lfb && active_lfb_size > 0u) {
        const uint64_t need = (uint64_t)window->color_offset +
                              (uint64_t)(window->y + window->height - 1u) * window->color_pitch +
                              (uint64_t)(window->x + window->width) * 2u;
        if (need > (uint64_t)active_lfb_size)
            return false;
    }
    const uint32_t pitch = (window->width * 2u + 15u) & ~15u;
    const uint64_t bytes64 = (uint64_t)pitch * (uint64_t)window->height;
    const uint64_t max_slot_bytes = (uint64_t)GPU_VA_RESIDENT_PAGES * 4096ull;
    if (bytes64 == 0u || bytes64 > max_slot_bytes)
        return false;
    const uint32_t bytes = (uint32_t)bytes64;
    const uint32_t pages = (bytes + 4095u) >> 12;
    const uint32_t va_page = (idx == 0) ? GPU_VA_RESIDENT0_PAGE : GPU_VA_RESIDENT1_PAGE;

    /* Keep at most two private scratch mappings for the current display
     * session. A new draw never inherits pixels from an earlier window. */
    NativeResidentSlot *cached = &native_resident_slots[idx];
    if (cached->raw_alloc) {
        if (cached->active) return false;
        if ((skl_console(&active_caps.profile) || kabini_depth()) && active_caps.hw_mmu_programmed &&
            cached->bytes == bytes && cached->pitch == pitch && cached->va_page == va_page) {
            cached->window = *window;
            resident_copy_from_lfb(lfb, idx);
            flush_dma_range(cached->buf, bytes);
            cached->active = true;
            return true;
        }
        resident_unmap_slot(idx);
    }
    void *raw = malloc((size_t)bytes + 4096u);
    if (!raw)
        return false;
    uint8_t *aligned = (uint8_t *)(((uintptr_t)raw + 4095u) & ~(uintptr_t)4095u);

    NativeResidentSlot *s = &native_resident_slots[idx];
    s->active = true;
    s->window = *window;
    s->raw_alloc = raw;
    s->buf = aligned;
    s->pitch = pitch;
    s->bytes = bytes;
    s->pages = pages;
    s->va_page = va_page;

    resident_copy_from_lfb(lfb, idx);
    flush_dma_range(s->buf, bytes);
    if (!map_buffer_pages(active_caps.mmu_model, va_page, s->buf, pages)) {
        free(raw);
        zero_bytes(s, sizeof(*s));
        return false;
    }
    if (active_caps.mmu_model == BARE_GPU_MMU_AMD_GART_VM0 || active_caps.mmu_model == BARE_GPU_MMU_AMD_GCVM0)
        flush_dma_range(amd_gart_pt, sizeof(amd_gart_pt));
    else if (active_caps.mmu_model == BARE_GPU_MMU_NV_V1_PD_PT || active_caps.mmu_model == BARE_GPU_MMU_NV_V2_PD_PT)
        flush_dma_range(nv_mmu_pt, sizeof(nv_mmu_pt));
    if (!flush_hw_tlb(active_caps.mmu_model, &active_caps.profile)) {
        clear_pte_range(active_caps.mmu_model, va_page, pages);
        (void)flush_hw_tlb(active_caps.mmu_model, &active_caps.profile);
        free(raw);
        zero_bytes(s, sizeof(*s));
        return false;
    }
    return true;
}

static bool resident_submit_tri_into_slot(uint8_t *lfb, int idx, const WgpuTriangleCommand *cmd,
                                          const WgpuTriangleTexture *texture,
                                          const WgpuTextureTriangleCommand *list, unsigned count)
{
    if (!lfb || idx < 0 || idx > 1 || !native_resident_slots[idx].active || !cmd)
        return false;
    if (native_resident_failed || !active_caps.hw_ring_armed || active_caps.quarantined || suspended ||
        !active_caps.has_35arch_bridge || !universal_bridge.shaders_ready)
        return false;
    const NativeResidentSlot *s = &native_resident_slots[idx];
    if (cmd->pixel_bytes != 2u || cmd->color_offset != s->window.color_offset ||
        cmd->color_pitch != s->window.color_pitch ||
        (uint64_t)s->window.x + s->window.width > cmd->width ||
        (uint64_t)s->window.y + s->window.height > cmd->height)
        return false;
    /* Degenerate (zero-area) triangle is a clean no-op in WGPU resident mode */
    const int64_t area = (int64_t)((int32_t)cmd->vertices[1].x - (int32_t)cmd->vertices[0].x) *
                             ((int32_t)cmd->vertices[2].y - (int32_t)cmd->vertices[0].y) -
                         (int64_t)((int32_t)cmd->vertices[1].y - (int32_t)cmd->vertices[0].y) *
                             ((int32_t)cmd->vertices[2].x - (int32_t)cmd->vertices[0].x);
    if (area == 0 && count <= 1u)
        return true;

    /* Enforce that all 3 triangle vertices lie inside the resident sub-window [x..x+w, y..y+h] */
    const uint32_t win_x0 = s->window.x * WGPU_TRIANGLE_SUBPIXEL;
    const uint32_t win_y0 = s->window.y * WGPU_TRIANGLE_SUBPIXEL;
    const uint32_t win_x1 = (s->window.x + s->window.width) * WGPU_TRIANGLE_SUBPIXEL;
    const uint32_t win_y1 = (s->window.y + s->window.height) * WGPU_TRIANGLE_SUBPIXEL;
    for (unsigned v = 0u; v < 3u; ++v) {
        if (cmd->vertices[v].x < win_x0 || cmd->vertices[v].x > win_x1 ||
            cmd->vertices[v].y < win_y0 || cmd->vertices[v].y > win_y1)
            return false;
    }

    const bool has_depth = (cmd->flags & WGPU_TRIANGLE_DEPTH_TEST) != 0u;
    const uint32_t depth_pitch = cmd->depth_pitch ? cmd->depth_pitch : (cmd->width * 2u);
    const uint32_t depth_sub_off = has_depth
        ? (cmd->depth_offset + s->window.y * depth_pitch + s->window.x * 2u)
        : 0u;
    const uint32_t depth_sub_span = has_depth
        ? ((s->window.height - 1u) * depth_pitch + s->window.width * 2u)
        : 0u;
    uint64_t depth_gva = (uint64_t)GPU_VA_DEPTH_PAGE * 4096ull;
    if (has_depth) {
        if (!surface_in_bounds(depth_sub_off, depth_pitch, s->window.width, s->window.height, 2u, active_lfb_size))
            return false;
        if (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD && (depth_sub_off & 0xFFu) != 0u) {
            depth_gva = (uint64_t)depth_sub_off;
        } else if (!ensure_guest_aperture_mapped(depth_sub_off, depth_sub_span,
                                                 GPU_VA_DEPTH_PAGE, GPU_VA_DEPTH_MAX_PAGES,
                                                 &active_depth_base_off, &active_depth_pages,
                                                 &active_caps.depth_mapped_bytes, &depth_gva)) {
            return false;
        }
    }
    uint64_t tex_gva = (uint64_t)GPU_VA_TEX_PAGE * 4096ull;
    if (texture) {
        const uint32_t tbpp = texture->pixel_bytes ? texture->pixel_bytes : 2u;
        if (texture->width == 0u || texture->height == 0u || texture->pitch < texture->width * tbpp)
            return false;
        const uint32_t t_span = (texture->height - 1u) * texture->pitch + texture->width * tbpp;
        if (!surface_in_bounds(texture->offset, texture->pitch, texture->width, texture->height, tbpp, active_lfb_size))
            return false;
        if (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD && (texture->offset & 0xFFu) != 0u) {
            tex_gva = (uint64_t)texture->offset;
        } else if (!ensure_guest_aperture_mapped(texture->offset, t_span,
                                                 GPU_VA_TEX_PAGE, GPU_VA_TEX_MAX_PAGES,
                                                 &active_tex_base_off, &active_tex_pages,
                                                 &active_caps.tex_mapped_bytes, &tex_gva)) {
            return false;
        }
    }

    WgpuTriangleCommand local = *cmd;
    local.color_offset = 0u;
    local.color_pitch = s->pitch;
    local.width = s->window.width;
    local.height = s->window.height;
    for (unsigned v = 0u; v < 3u; ++v) {
        local.vertices[v].x = cmd->vertices[v].x - win_x0;
        local.vertices[v].y = cmd->vertices[v].y - win_y0;
    }

    WgpuTriangleTexture local_tex;
    const WgpuTriangleTexture *local_tex_ptr = texture;
    if (texture) {
        local_tex = *texture;
        local_tex_ptr = &local_tex;
    }
    AmdAlignStage st_depth, st_tex;
    zero_bytes(&st_depth, sizeof(st_depth));
    zero_bytes(&st_tex, sizeof(st_tex));
    if (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD) {
        if (has_depth && (kabini_depth() || (depth_gva & 0xFFull) != 0ull)) {
            if (!amd_stage_begin(&st_depth, GPU_VA_STAGE_DEPTH_PAGE, GPU_VA_STAGE_DEPTH_MAX_PAGES,
                                 lfb + depth_sub_off, depth_pitch,
                                 s->window.width, s->window.height, 2u, &depth_gva, &local, count > 1u ? list : NULL, count))
                return false;
            local.depth_pitch = st_depth.pitch;
        }
    }
    if (texture && amd_tex_needs_stage(tex_gva, texture->pitch, texture->pixel_bytes, texture->height)) {
        const uint32_t tbpp = texture->pixel_bytes ? texture->pixel_bytes : 2u;
        if (!amd_stage_begin(&st_tex, GPU_VA_STAGE_TEX_PAGE, GPU_VA_STAGE_TEX_MAX_PAGES,
                             lfb + texture->offset, texture->pitch,
                             texture->width, texture->height, tbpp, &tex_gva, NULL, NULL, 0u)) {
            amd_stage_end(&st_depth);
            return false;
        }
        local_tex.pitch = st_tex.pitch;
    }

    uint32_t pkt[512];
    BareGpuShaderKind sk = BARE_SHADER_FLAT_COLOR;
    const uint32_t expected_fence = next_valid_fence();
    const uint64_t color_gva = (uint64_t)s->va_page * 4096ull;
    const bool fog = texture && (texture->flags & WGPU_TEXTURE_FOG);
    WgpuTextureTriangleCommand single;
    if (fog) {
        if (!active_caps.gen9_resident_fog || !list || !count) return false;
        if (count == 1u) {
            single.triangle = local;
            single.texture = *local_tex_ptr;
            list = &single;
        }
    }
    const size_t n = (count > 1u || fog) ?
        bare_velocity_bridge_encode_wgpu_tri_list(&universal_bridge, list, count,
            color_gva, depth_gva, tex_gva, &sk, pkt, 512u) :
        bare_velocity_bridge_encode_wgpu_tri_addrs(&universal_bridge, &local, local_tex_ptr,
                                                                color_gva, depth_gva, tex_gva,
                                                                &sk, pkt, 512u);
    if (n == 0u) {
        amd_stage_end(&st_depth);
        amd_stage_end(&st_tex);
        return false;
    }
    const BareGpuShaderProgram *prog = &universal_bridge.shaders[sk];
    if (fog) {
        uint8_t rgb[3];
        for (unsigned c = 0; c < 3u; ++c) rgb[c] = texture->vertices[c].q >> 24;
        if (!bare_gpu_gen9_fog_kernel(prog, hw_shader_page, 512u, rgb)) return false;
    } else if (!bare_gpu_shader_verify(prog) || prog->dword_count > 512u) {
        amd_stage_end(&st_depth);
        amd_stage_end(&st_tex);
        return false;
    } else {
        for (size_t i = 0; i < prog->dword_count; ++i)
            hw_shader_page[i] = prog->code[i];
    }
    upload_active_vs();

    if (has_depth && count > 1u && !st_depth.active)
        flush_batch_surface(list, count, lfb + depth_sub_off, depth_pitch, 2u, depth_sub_span);
    else if (has_depth && !st_depth.active)
        flush_triangle_surface(&local, skl_console(&active_caps.profile), lfb + depth_sub_off, depth_pitch, 2u, depth_sub_span);
    if (texture && !st_tex.active) {
        const uint32_t tbpp = texture->pixel_bytes ? texture->pixel_bytes : 2u;
        const uint32_t t_span = (texture->height - 1u) * texture->pitch + texture->width * tbpp;
        flush_dma_range(lfb + texture->offset, t_span);
    }
    if (!skl_console(&active_caps.profile))
        flush_dma_range(hw_state_page, sizeof(hw_state_page));
    if (!skl_console(&active_caps.profile))
        flush_dma_range(hw_shader_page, sizeof(hw_shader_page));

    if (!submit_native_engine_and_wait(BARE_GPU_ENGINE_3D_RENDER, pkt, n, expected_fence)) {
        amd_stage_end(&st_depth);
        amd_stage_end(&st_tex);
        native_resident_failed = true;
        return false;
    }
    if (st_depth.active && !(cmd->flags & WGPU_TRIANGLE_DEPTH_READ_ONLY))
        amd_stage_commit_back(&st_depth, lfb + depth_sub_off, depth_pitch,
                              s->window.width, s->window.height, 2u);
    /* The tiled depth buffer has already been synchronized and copied
     * by the CPU. Remember this before amd_stage_end clears the stage. */
    const bool direct_depth = has_depth && !(st_depth.active && kabini_depth());
    amd_stage_end(&st_depth);
    amd_stage_end(&st_tex);
    if (direct_depth && count > 1u)
        flush_batch_surface(list, count, lfb + depth_sub_off, depth_pitch, 2u, depth_sub_span);
    else if (direct_depth)
        flush_triangle_surface(&local, skl_console(&active_caps.profile), lfb + depth_sub_off, depth_pitch, 2u, depth_sub_span);
    return true;
}

bool bare_gpu_driver_resident_begin(void *opaque, const WgpuColorWindow *window)
{
    if (active_caps.profile.fw_chip==BARE_GPU_FW_CHIP_NV_GP107) return false;
    if (active_caps.backend == BARE_GPU_BACKEND_VIRGL)
        return bare_virgl_resident_begin(opaque, window);
    if (!opaque || !window || !active_caps.hw_ring_armed || !active_caps.can_3d_triangle ||
        active_caps.quarantined || suspended || !active_caps.has_35arch_bridge)
        return false;
    if (native_resident_active_slot >= 0)
        resident_abort_all();
    native_resident_failed = false;
    if (!resident_setup_slot(0, (const uint8_t *)opaque, window))
        return false;
    native_resident_active_slot = 0;
    return true;
}

bool bare_gpu_driver_resident_switch(void *opaque, const WgpuColorWindow *window)
{
    if (active_caps.backend == BARE_GPU_BACKEND_VIRGL)
        return bare_virgl_resident_switch(opaque, window);
    if (!opaque || !window || native_resident_active_slot < 0 || native_resident_failed ||
        !active_caps.hw_ring_armed || active_caps.quarantined || suspended)
        return false;
    if (resident_window_equal(&native_resident_slots[native_resident_active_slot].window, window))
        return true;
    const int other = 1 - native_resident_active_slot;
    if (native_resident_slots[other].active &&
        resident_window_equal(&native_resident_slots[other].window, window)) {
        native_resident_active_slot = other;
        return true;
    }
    if (native_resident_slots[other].active) {
        resident_copy_to_lfb((uint8_t *)opaque, other);
        resident_unmap_slot(other);
    }
    if (!resident_setup_slot(other, (const uint8_t *)opaque, window))
        return false;
    native_resident_active_slot = other;
    return true;
}

bool bare_gpu_driver_resident_draw(void *opaque, const WgpuTextureTriangleCommand *commands,
                                   unsigned count)
{
    if (active_caps.backend == BARE_GPU_BACKEND_VIRGL)
        return bare_virgl_resident_draw(opaque, commands, count);
    if (!opaque || !commands || count == 0u || native_resident_active_slot < 0 || native_resident_failed)
        return false;
    const NativeResidentSlot *slot = &native_resident_slots[native_resident_active_slot];
    const WgpuColorWindow *w = &slot->window;
    for (unsigned i = 0u; i < count;) {
        const WgpuTriangleCommand *first = &commands[i].triangle;
        const WgpuTriangleTexture *tex = &commands[i].texture;
        const bool kabini_list = kabini_depth() && !(tex->flags & WGPU_TEXTURE_FOG) &&
            (!(first->flags & WGPU_TRIANGLE_DEPTH_TEST) ||
             (!(first->width & 7u) && first->depth_pitch == first->width * 2u)) &&
            !amd_tex_needs_stage(tex->offset, tex->pitch, tex->pixel_bytes, tex->height);
        const unsigned group = (skl_console(&active_caps.profile) || kabini_list) ?
            bare_gen9_resident_prefix(commands + i, count - i, w, slot->pitch) : 1u;
        if (!resident_submit_tri_into_slot((uint8_t *)opaque, native_resident_active_slot,
                                           first, tex, commands + i, group))
            return false;
        i += group;
    }
    return true;
}

bool bare_gpu_driver_resident_flat(void *opaque, const WgpuTriangleCommand *cmd)
{
    if (active_caps.backend == BARE_GPU_BACKEND_VIRGL)
        return bare_virgl_resident_flat(opaque, cmd);
    if (!opaque || !cmd || native_resident_active_slot < 0 || native_resident_failed)
        return false;
    return resident_submit_tri_into_slot((uint8_t *)opaque, native_resident_active_slot, cmd, NULL, NULL, 1u);
}

bool bare_gpu_driver_resident_fill(void *opaque, const WgpuRectCommand *cmd)
{
    if (active_caps.backend == BARE_GPU_BACKEND_VIRGL)
        return bare_virgl_resident_fill(opaque, cmd);
    if (!opaque || !cmd || native_resident_active_slot < 0 || native_resident_failed ||
        !active_caps.hw_ring_armed || !active_caps.can_2d_fill ||
        active_caps.quarantined || suspended || !active_caps.has_35arch_bridge)
        return false;
    const NativeResidentSlot *s = &native_resident_slots[native_resident_active_slot];
    if (!s->active || cmd->op != WGPU_RECT_FILL || cmd->pixel_bytes != 2u ||
        cmd->dst.offset != s->window.color_offset || cmd->dst.pitch != s->window.color_pitch)
        return false;
    if (cmd->width == 0u || cmd->height == 0u ||
        cmd->dst.x < s->window.x || cmd->dst.y < s->window.y ||
        (uint64_t)cmd->dst.x + cmd->width > (uint64_t)s->window.x + s->window.width ||
        (uint64_t)cmd->dst.y + cmd->height > (uint64_t)s->window.y + s->window.height)
        return false;

    /* P110a: Strip-chunk tall non-contiguous AMD resident fills (> 64 rows) so sub-rect fills succeed on HW. */
    const bool need_strip = (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD) &&
                            (cmd->height > 64u) && (s->pitch != cmd->width * 2u);
    const uint32_t strip_h = need_strip ? 64u : cmd->height;
    for (uint32_t y_done = 0u; y_done < cmd->height;) {
        const uint32_t chunk = (cmd->height - y_done > strip_h) ? strip_h : (cmd->height - y_done);
        WgpuRectCommand local = *cmd;
        /* The rectangle encoder adds the guest framebuffer base. */
        local.dst.offset = (s->va_page - guest_fb_page(active_caps.pci_vendor)) * 4096u;
        local.dst.pitch = s->pitch;
        local.dst.x = cmd->dst.x - s->window.x;
        local.dst.y = (cmd->dst.y - s->window.y) + y_done;
        local.height = chunk;
        uint32_t pkt[512];
        const uint32_t expected_fence = next_valid_fence();
        const size_t n = bare_velocity_bridge_encode_wgpu_rect(&universal_bridge, &local, pkt, 512u);
        if (n == 0u)
            return false;
        if (!submit_native_engine_and_wait(BARE_GPU_ENGINE_2D_BLT, pkt, n, expected_fence)) {
            native_resident_failed = true;
            return false;
        }
        y_done += chunk;
    }
    return true;
}

bool bare_gpu_driver_resident_end(void *opaque)
{
    if (active_caps.backend == BARE_GPU_BACKEND_VIRGL)
        return bare_virgl_resident_end(opaque);
    if (native_resident_active_slot < 0) {
        const bool ok = !native_resident_failed;
        native_resident_failed = false;
        return ok;
    }
    const bool can_commit = opaque != NULL && !native_resident_failed &&
                            active_caps.hw_ring_armed && !active_caps.quarantined && !suspended;
    if (can_commit) {
        for (int i = 0; i < 2; ++i) {
            if (native_resident_slots[i].active)
                resident_copy_to_lfb((uint8_t *)opaque, i);
        }
    }
    if (can_commit && (skl_console(&active_caps.profile) || kabini_depth())) {
        native_resident_slots[0].active = native_resident_slots[1].active = false;
        native_resident_active_slot = -1;
    } else {
        resident_abort_all();
    }
    return can_commit;
}

bool bare_gpu_driver_s3_suspend(void)
{
    skl_rps_release();
    /* P238a/P238i: Separate command admission (hw_ring_armed) from hardware ownership (hw_owned).
     * Even after fence-timeout quarantine clears hw_ring_armed, live engines/contexts/MMU MUST be
     * verified quiesced BEFORE reporting suspend success or releasing page tables / fence mappings! */
    const bool needs_quiesce =
        hw_owned || hw_shutdown_unverified() || active_caps.hw_ring_armed ||
        active_caps.hw_mmu_programmed || nv_gsp_channel_active || nv_acr_active ||
        intel_guc_ctx_registered || intel_guc_ctb_enabled ||
        amd_vm_active || amd_psp_ring_active || amd_mes_active || amd_rlc_active;

    if (!needs_quiesce) {
        if (native_resident_active_slot >= 0 || native_resident_slots[0].raw_alloc || native_resident_slots[1].raw_alloc) {
            if (native_resident_active_slot >= 0) native_resident_failed = true;
            resident_unmap_slot(0);
            resident_unmap_slot(1);
            native_resident_active_slot = -1;
        }
        return true;
    }
    if (!active_mmio) {
        quarantine_backend("GPU hardware owned with no MMIO on suspend");
        return false;
    }

    active_caps.hw_ring_armed = false;

    if (active_caps.profile.vendor == BARE_GPU_VENDOR_AMD) {
        if (amd_shutdown_unverified()) {
            if (amd_cp_halt_unverified) {
                if (!amd_cp_halt_and_verify(&active_caps.profile)) {
                    quarantine_backend("AMD CP halt still unverified on suspend");
                    return false;
                }
                if (active_caps.profile.arch >= BARE_GPU_AMD_RDNA3 && amd_mes_active) {
                    if (!amd_mes_set_enable(false, 0ull)) {
                        quarantine_backend("AMD MES halt still unverified on suspend");
                        return false;
                    }
                }
                amd_cp_halt_unverified = false;
            }
            if (amd_rlc_stop_unverified || (active_caps.profile.arch >= BARE_GPU_AMD_RDNA3 && amd_rlc_active)) {
                if (!amd_rlc_stop()) {
                    amd_rlc_stop_unverified = true;
                    quarantine_backend("AMD RLC stop still unverified on suspend");
                    return false;
                }
                amd_rlc_stop_unverified = false;
            }
            if (amd_psp_bl_unverified) {
                const AmdPspRegs *r = amd_psp_regs(&active_caps.profile);
                if (!r) {
                    quarantine_backend("AMD PSP BL regs missing on suspend recovery");
                    return false;
                }
                bool bl_done = false;
                if (amd_psp_bl_wait_sos) {
                    const uint32_t s81 = mmio_r32(r->c2pmsg_81);
                    const uint32_t s35 = mmio_r32(r->c2pmsg_35);
                    bl_done = (s81 != 0u && s81 != 0xFFFFFFFFu) ||
                              (s35 != 0xFFFFFFFFu && (s35 & 0x80000000u) != 0u);
                } else {
                    const uint32_t s35 = mmio_r32(r->c2pmsg_35);
                    bl_done = (s35 != 0xFFFFFFFFu && (s35 & 0x80000000u) != 0u);
                }
                if (!bl_done) {
                    quarantine_backend("AMD PSP BL completion still unverified on suspend");
                    return false;
                }
                amd_psp_bl_unverified = false;
                amd_psp_bl_wait_sos = false;
            }
            if (amd_psp_ring_active) {
                if (!amd_psp_ring_destroy(&active_caps.profile)) {
                    amd_psp_destroy_unverified = true;
                    quarantine_backend("AMD PSP ring destroy still unverified on suspend");
                    return false;
                }
            }
            amd_psp_destroy_unverified = false;
            if (!amd_psp_release_fw_staging(active_caps.mmu_model, &active_caps.profile)) {
                quarantine_backend("AMD PSP FW staging TLB flush still unverified on suspend");
                return false;
            }
            if (active_caps.hw_mmu_programmed)
                amd_clear_rb0_policy(&active_caps.profile);
        } else {
            /* P233/P233b/P238a: Halt & verify CP (and MES/RLC/PSP on RDNA3/4) BEFORE disabling RB0 or VM/GART/GMC/GFXHUB!
             * If halt cannot be verified, quarantine and retain VM + page tables + fence + IOMMU isolation! */
            const bool halted_ok = amd_cp_halt_and_verify(&active_caps.profile);
            if (!halted_ok) {
                amd_cp_halt_unverified = true;
                quarantine_backend("AMD CP failed to halt on S3 suspend");
                return false;
            }
            if (active_caps.profile.arch >= BARE_GPU_AMD_RDNA3) {
                if (amd_mes_active && !amd_mes_set_enable(false, 0ull)) {
                    amd_cp_halt_unverified = true;
                    quarantine_backend("AMD MES failed to halt on S3 suspend");
                    return false;
                }
                if (amd_rlc_active && !amd_rlc_stop()) {
                    amd_rlc_stop_unverified = true;
                    quarantine_backend("AMD RLC failed to stop on S3 suspend");
                    return false;
                }
                if (amd_psp_ring_active && !amd_psp_ring_destroy(&active_caps.profile)) {
                    amd_psp_destroy_unverified = true;
                    quarantine_backend("AMD PSP ring destroy failed on S3 suspend");
                    return false;
                }
                if (!amd_psp_release_fw_staging(active_caps.mmu_model, &active_caps.profile)) {
                    quarantine_backend("AMD PSP FW staging TLB flush failed on S3 suspend");
                    return false;
                }
            }
            amd_clear_rb0_policy(&active_caps.profile);
        }
    } else if (active_caps.profile.vendor == BARE_GPU_VENDOR_INTEL) {
        if ((intel_guc_ctx_registered || intel_guc_ctb_enabled) && !intel_guc_quiesce()) {
            intel_guc_shutdown_unverified = true;
            quarantine_backend("Intel GuC context/CTB shutdown unverified on suspend");
            return false;
        }
        intel_guc_shutdown_unverified = false;
        if (!intel_rings_disable_and_verify(&active_caps.profile)) {
            intel_ring_stop_unverified = true;
            quarantine_backend("Intel RCS/BCS ring disable unverified on suspend");
            return false;
        }
        intel_ring_stop_unverified = false;
    } else if (active_caps.profile.vendor == BARE_GPU_VENDOR_NVIDIA) {
        if (nv_gsp_channel_active || nv_gsp_alloc_mask != 0u) {
            if (!nv_r570_teardown_handles()) {
                nv_gsp_shutdown_unverified = true;
                quarantine_backend("NVIDIA GSP-RM S3 FREE failed");
                return false;
            }
            nv_gsp_shutdown_unverified = false;
            nv_gsp_channel_active = false;
            nv_gsp_shared_release();
        } else {
            nv_gsp_shared_release();
        }
        if (active_caps.profile.fw_chip == BARE_GPU_FW_CHIP_NV_GP107) {
            if (nv_acr_shutdown_unverified) return false;
            uint32_t binding = 0xa0000000u | (uint32_t)(active_nv_inst_dma >> 12);
            if (!gp107_detach(binding, nv_gp_put_idx)) {
                nv_acr_shutdown_unverified = true;
                quarantine_backend("GP107 channel still active");
                return false;
            }
            mmio_w32(NV_PFIFO_RUNLIST_BASE, 0);
            mmio_w32(0x2254, gp107_saved_fifo);
            if (mmio_r32(NV_PFIFO_RUNLIST_BASE) || mmio_r32(0x2254) != gp107_saved_fifo ||
                !nv_acr_unload(active_caps.mmu_model, &active_caps.profile)) {
                nv_acr_shutdown_unverified = true;
                quarantine_backend("GP107 unload failed");
                return false;
            }
        } else {
            mmio_w32(NV_PFIFO_GP_PUT, 0u);
            if (active_caps.profile.arch == BARE_GPU_NV_TESLA) {
                mmio_w32(NV_NV50_PFIFO_RUNLIST_SUBMIT, 0u);
                mmio_w32(NV_NV50_PFIFO_CHAN_TABLE0, 0u);
            } else if (!(active_caps.profile.caps & BARE_GPU_CAP_REQUIRES_GSP)) {
                if (nv_acr_active) {
                    if (!nv_acr_unload(active_caps.mmu_model, &active_caps.profile)) {
                        nv_acr_shutdown_unverified = true;
                        quarantine_backend("NVIDIA HS ACR S3 unload failed");
                        return false;
                    }
                    nv_acr_shutdown_unverified = false;
                }
                if (active_caps.profile.arch >= BARE_GPU_NV_FERMI &&
                    active_caps.profile.arch <= BARE_GPU_NV_VOLTA)
                    mmio_w32(NV_PGRAPH_PRI_FECS_CTXSW_MB0,
                             0u); /* Clear GR FECS state so S3 resume re-authenticates */
                mmio_w32(NV_PFIFO_RUNLIST_SUBMIT, 0u);
                mmio_w32((active_caps.profile.arch == BARE_GPU_NV_FERMI) ? NV_GF100_PFIFO_CHAN_TABLE0
                                                                         : NV_PCCSR_CHANNEL_INST0,
                         0u);
            }
        }
    }

    /* Hardware quiesce confirmed: now safe to unmap resident slots, page tables (incl. fence page), & detach IOMMU! */
    if (native_resident_active_slot >= 0 || native_resident_slots[0].raw_alloc || native_resident_slots[1].raw_alloc) {
        if (native_resident_active_slot >= 0) native_resident_failed = true;
        resident_unmap_slot(0);
        resident_unmap_slot(1);
        native_resident_active_slot = -1;
    }
    unmap_hw_page_tables(active_caps.mmu_model, &active_caps.profile);
    active_caps.hw_mmu_programmed = false;
    if (vtd_attached_auto || amdvi_attached_auto) {
        if (vtd_attached_auto) {
            bare_iommu_vtd_detach();
            vtd_attached_auto = false;
        }
        if (amdvi_attached_auto) {
            bare_iommu_amdvi_detach();
            amdvi_attached_auto = false;
        }
        dma_ops = NULL;
    }
    hw_owned = false;
    suspended = true;
    return true;
}

bool bare_gpu_driver_s3_resume(void)
{
    if (hw_shutdown_unverified() || (hw_owned && active_caps.quarantined))
        return false;
    if (!suspended)
        return true;
    suspended = false;
    if (!active_caps.has_35arch_bridge || active_caps.quarantined)
        return true;
    if (!arm_native_hw_ring(active_pci, &active_caps.profile)) {
        quarantine_backend("S3 resume MMU/ring rearm failed");
        return false;
    }
    active_caps.hw_ring_armed = true;
    active_caps.uses_cpu_fallback = false;
    return true;
}

void bare_gpu_driver_teardown(void)
{
    if (!bare_gpu_driver_s3_suspend() || hw_shutdown_unverified() || hw_owned)
        return;
    if (nv_gsp_channel_active) {
        (void)nv_r570_teardown_handles();
        nv_gsp_channel_active = false;
    }
    nv_gsp_shared_release();
    unmap_hw_page_tables(active_caps.mmu_model, &active_caps.profile);
    if (gpu_page_dma_handles) {
        free(gpu_page_dma_handles);
        gpu_page_dma_handles = NULL;
    }
    if (vtd_attached_auto) {
        bare_iommu_vtd_detach();
        dma_ops = NULL;
        vtd_attached_auto = false;
    }
    if (amdvi_attached_auto) {
        bare_iommu_amdvi_detach();
        dma_ops = NULL;
        amdvi_attached_auto = false;
    }
    active_depth_base_off = 0u;
    active_depth_pages = 0u;
    active_tex_base_off = 0u;
    active_tex_pages = 0u;
    active_caps.depth_mapped_bytes = 0u;
    active_caps.tex_mapped_bytes = 0u;
    active_caps.hw_mmu_programmed = false;
    active_caps.hw_ring_armed = false;
    active_caps.uses_cpu_fallback = true;
    active_mmio = 0u;
    suspended = false;
    torn_down = true;
    if (registered_fw_from_bundle) {
        zero_bytes(registered_fw, sizeof(registered_fw));
        registered_fw_from_bundle = false;
    }
}

bool bare_gpu_driver_set_vbe_mode(const BareGpuModesetOps *ops, BareGpuConnectorType conn,
                                  const uint8_t edid[128], uint32_t bpp)
{
    if (!active_caps.has_35arch_bridge)
        return false;
    return bare_velocity_bridge_set_vbe_mode(&universal_bridge, ops, conn, edid, bpp);
}

size_t bare_gpu_driver_encode_rect(const WgpuRectCommand *cmd, uint32_t *out, size_t max_dwords)
{
    if (!active_caps.has_35arch_bridge)
        return 0;
    return bare_velocity_bridge_encode_wgpu_rect(&universal_bridge, cmd, out, max_dwords);
}

size_t bare_gpu_driver_encode_tri(const WgpuTriangleCommand *cmd, bool textured,
                                  BareGpuShaderKind *out_shader, uint32_t *out, size_t max_dwords)
{
    if (!active_caps.has_35arch_bridge || textured)
        return 0;
    return bare_velocity_bridge_encode_wgpu_tri(&universal_bridge, cmd, false, out_shader, out, max_dwords);
}

size_t bare_gpu_driver_encode_tri_textured(const WgpuTriangleCommand *cmd,
                                           const WgpuTriangleTexture *texture,
                                           BareGpuShaderKind *out_shader,
                                           uint32_t *out, size_t max_dwords)
{
    if (!active_caps.has_35arch_bridge || !cmd || !texture)
        return 0;
    return bare_velocity_bridge_encode_wgpu_tri_addrs(
        &universal_bridge, cmd, texture,
        (uint64_t)guest_fb_page(active_caps.pci_vendor) * 4096ull + (uint64_t)cmd->color_offset,
        (uint64_t)GPU_VA_DEPTH_PAGE * 4096ull,
        (uint64_t)GPU_VA_TEX_PAGE * 4096ull,
        out_shader, out, max_dwords);
}
