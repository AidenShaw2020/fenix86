/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_GPU_ARCH_H
#define FENIX86_GPU_ARCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    BARE_PCI_VENDOR_NVIDIA = 0x10deu,
    BARE_PCI_VENDOR_AMD    = 0x1002u,
    BARE_PCI_VENDOR_INTEL  = 0x8086u,
};

typedef enum {
    BARE_GPU_VENDOR_NONE = 0,
    BARE_GPU_VENDOR_NVIDIA,
    BARE_GPU_VENDOR_AMD,
    BARE_GPU_VENDOR_INTEL,
} BareGpuVendor;

/* All 35 primary GPU architectures (2008-2026) across NVIDIA, AMD, and Intel. */
typedef enum {
    BARE_GPU_ARCH_UNKNOWN = 0,

    /* NVIDIA (10 architectures: 2008-2026) */
    BARE_GPU_NV_TESLA,        /* 2008-2009: G80/G92/GT200 (Copy 0x50B5) */
    BARE_GPU_NV_FERMI,        /* 2010-2011: GF100/GF11x   (Copy 0x90B5) */
    BARE_GPU_NV_KEPLER,       /* 2012-2013: GK10x/GK110   (Copy 0xA0B5) */
    BARE_GPU_NV_MAXWELL,      /* 2014-2015: GM10x/GM20x   (Copy 0xB0B5) */
    BARE_GPU_NV_PASCAL,       /* 2016:      GP10x         (Copy 0xC0B5) */
    BARE_GPU_NV_VOLTA,        /* 2017:      GV100         (Copy 0xC3B5) */
    BARE_GPU_NV_TURING,       /* 2018-2019: TU10x/TU11x   (Copy 0xC5B5, GSP-RM) */
    BARE_GPU_NV_AMPERE,       /* 2020-2021: GA10x         (Copy 0xC6B5, GSP-RM) */
    BARE_GPU_NV_ADA,          /* 2022-2024: AD10x         (Copy 0xC7B5, GSP-RM) */
    BARE_GPU_NV_BLACKWELL,    /* 2025-2026: GB20x         (Copy 0xC9B5, GSP-RM) */

    /* AMD (12 architectures: 2008-2026) */
    BARE_GPU_AMD_TERASCALE1,  /* 2008:      RV7xx (R700) */
    BARE_GPU_AMD_TERASCALE2,  /* 2009:      Evergreen / Redwood / Juniper / Cypress */
    BARE_GPU_AMD_TERASCALE3,  /* 2010:      Northern Islands (Cayman / Aruba) */
    BARE_GPU_AMD_GCN1,        /* 2011-2012: Southern Islands (GFX6) */
    BARE_GPU_AMD_GCN2,        /* 2013:      Sea Islands (GFX7) */
    BARE_GPU_AMD_GCN3,        /* 2014-2015: Volcanic Islands (GFX8.0: Tonga/Fiji/Carrizo) */
    BARE_GPU_AMD_POLARIS,     /* 2016:      Polaris 10/11/12 (GFX8.0.3 / DCE11.2) */
    BARE_GPU_AMD_VEGA,        /* 2017-2018: Vega 10/20/Raven (GFX9) */
    BARE_GPU_AMD_RDNA1,       /* 2019:      Navi 10/14 (GFX10.1) */
    BARE_GPU_AMD_RDNA2,       /* 2020-2021: Navi 21/22/23/24 (GFX10.3) */
    BARE_GPU_AMD_RDNA3,       /* 2022-2024: Navi 31/32/33 + Phoenix/Strix (GFX11 / 11.5) */
    BARE_GPU_AMD_RDNA4,       /* 2025-2026: Navi 44/48 (GFX12) */

    /* Intel (13 architectures: 2008-2026) */
    BARE_GPU_INTEL_GEN4_5,    /* 2008-2009: Cantiga / Eaglelake (GMA 4500) */
    BARE_GPU_INTEL_GEN5,      /* 2010:      Ironlake */
    BARE_GPU_INTEL_GEN6,      /* 2011:      Sandy Bridge */
    BARE_GPU_INTEL_GEN7,      /* 2012:      Ivy Bridge / Valleyview */
    BARE_GPU_INTEL_GEN7_5,    /* 2013:      Haswell */
    BARE_GPU_INTEL_GEN8,      /* 2014:      Broadwell / Cherryview */
    BARE_GPU_INTEL_GEN9,      /* 2015:      Skylake / Broxton */
    BARE_GPU_INTEL_GEN9_5,    /* 2016-2018: Kaby Lake / Coffee Lake / Comet Lake / Gemini Lake */
    BARE_GPU_INTEL_GEN11,     /* 2019:      Ice Lake / Elkhart Lake / Jasper Lake */
    BARE_GPU_INTEL_XE_LP,     /* 2020-2021: Tiger Lake / DG1 / Alder Lake / Raptor Lake */
    BARE_GPU_INTEL_XE_HPG,    /* 2022-2023: Arc Alchemist (DG2) / Meteor Lake (Xe-LPG) */
    BARE_GPU_INTEL_XE2,       /* 2024-2025: Lunar Lake (Xe2-LPG) / Battlemage (Xe2-HPG) */
    BARE_GPU_INTEL_XE3,       /* 2026:      Panther Lake / Celestial (Xe3) */

    BARE_GPU_ARCH_COUNT       /* Total enum entries (35 architectures + UNKNOWN) */
} BareGpuArch;

typedef enum {
    BARE_GPU_SUBMIT_NONE = 0,
    BARE_GPU_SUBMIT_NV_DIRECT_FIFO,   /* Tesla..Volta: host FIFO + copy engine class */
    BARE_GPU_SUBMIT_NV_GSP_RM,        /* Turing..Blackwell: signed SEC2/FRTS + GSP-RM + C46F/C5B5+ */
    BARE_GPU_SUBMIT_AMD_PM4_LEGACY,   /* TeraScale 1..3: R600/Evergreen PM4 Type-3 */
    BARE_GPU_SUBMIT_AMD_PM4_GCN,      /* GCN 1..3, Polaris, Vega: GFX6..GFX9 PM4 Type-3 + SDMA */
    BARE_GPU_SUBMIT_AMD_PM4_RDNA,     /* RDNA 1..4: GFX10..GFX12 PM4 Type-3 / MES + SDMA */
    BARE_GPU_SUBMIT_INTEL_RING_BLT,   /* Gen 4.5..7.5: Legacy Ringbuffer + XY_SRC_COPY_BLT */
    BARE_GPU_SUBMIT_INTEL_EXECLIST,   /* Gen 8..11: Execlist + GGTT/PPGTT + XY_SRC_COPY_BLT */
    BARE_GPU_SUBMIT_INTEL_XE_BLT,     /* Xe-LP..Xe3: GuC/Execlist + XY_FAST_COPY_BLT / XY_BLOCK_COPY_BLT */
} BareGpuSubmitModel;

enum {
    BARE_GPU_CAP_RECT_FILL     = 1u << 0,
    BARE_GPU_CAP_RECT_COPY     = 1u << 1,
    BARE_GPU_CAP_TILED_COPY    = 1u << 2,
    BARE_GPU_CAP_TRIANGLE_3D   = 1u << 3,
    BARE_GPU_CAP_REQUIRES_GSP  = 1u << 4,
    BARE_GPU_CAP_REQUIRES_GUC  = 1u << 5,
    BARE_GPU_CAP_REQUIRES_SMU  = 1u << 6,
    BARE_GPU_CAP_S3_REARM      = 1u << 7,
};

typedef enum {
    BARE_GPU_FW_CHIP_NONE = 0u,
    /* NVIDIA */
    BARE_GPU_FW_CHIP_NV_G80 = 1u,
    BARE_GPU_FW_CHIP_NV_TESLA_OTHER = 2u,
    BARE_GPU_FW_CHIP_NV_FERMI = 3u,
    BARE_GPU_FW_CHIP_NV_KEPLER = 4u,
    BARE_GPU_FW_CHIP_NV_GM107 = 5u,
    BARE_GPU_FW_CHIP_NV_GM200 = 6u,
    BARE_GPU_FW_CHIP_NV_GM206 = 7u,
    BARE_GPU_FW_CHIP_NV_GP100 = 8u,
    BARE_GPU_FW_CHIP_NV_GP102 = 9u,
    BARE_GPU_FW_CHIP_NV_GP104 = 10u,
    BARE_GPU_FW_CHIP_NV_GP106 = 11u,
    BARE_GPU_FW_CHIP_NV_GP107 = 12u,
    BARE_GPU_FW_CHIP_NV_GP108 = 13u,
    BARE_GPU_FW_CHIP_NV_GV100 = 14u,
    BARE_GPU_FW_CHIP_NV_TU10X = 15u,
    BARE_GPU_FW_CHIP_NV_TU11X = 16u,
    BARE_GPU_FW_CHIP_NV_GA100 = 17u,
    BARE_GPU_FW_CHIP_NV_GA10X = 18u,
    BARE_GPU_FW_CHIP_NV_AD10X = 19u,
    BARE_GPU_FW_CHIP_NV_GB10X = 20u,
    BARE_GPU_FW_CHIP_NV_GB20X = 21u,
    /* AMD */
    BARE_GPU_FW_CHIP_AMD_TERASCALE = 22u,
    BARE_GPU_FW_CHIP_AMD_TAHITI = 23u,
    BARE_GPU_FW_CHIP_AMD_PITCAIRN = 24u,
    BARE_GPU_FW_CHIP_AMD_VERDE = 25u,
    BARE_GPU_FW_CHIP_AMD_OLAND = 26u,
    BARE_GPU_FW_CHIP_AMD_HAINAN = 27u,
    BARE_GPU_FW_CHIP_AMD_BONAIRE = 28u,
    BARE_GPU_FW_CHIP_AMD_HAWAII = 29u,
    BARE_GPU_FW_CHIP_AMD_KABINI = 30u,
    BARE_GPU_FW_CHIP_AMD_KAVERI = 31u,
    BARE_GPU_FW_CHIP_AMD_MULLINS = 32u,
    BARE_GPU_FW_CHIP_AMD_TONGA = 33u,
    BARE_GPU_FW_CHIP_AMD_FIJI = 34u,
    BARE_GPU_FW_CHIP_AMD_TOPAZ = 35u,
    BARE_GPU_FW_CHIP_AMD_CARRIZO = 36u,
    BARE_GPU_FW_CHIP_AMD_STONEY = 37u,
    BARE_GPU_FW_CHIP_AMD_POLARIS10 = 38u,
    BARE_GPU_FW_CHIP_AMD_POLARIS11 = 39u,
    BARE_GPU_FW_CHIP_AMD_POLARIS12 = 40u,
    BARE_GPU_FW_CHIP_AMD_VEGAM = 41u,
    BARE_GPU_FW_CHIP_AMD_VEGA10 = 42u,
    BARE_GPU_FW_CHIP_AMD_VEGA12 = 43u,
    BARE_GPU_FW_CHIP_AMD_VEGA20 = 44u,
    BARE_GPU_FW_CHIP_AMD_RAVEN = 45u,
    BARE_GPU_FW_CHIP_AMD_RENOIR = 46u,
    BARE_GPU_FW_CHIP_AMD_NAVI10 = 47u,
    BARE_GPU_FW_CHIP_AMD_NAVI12 = 48u,
    BARE_GPU_FW_CHIP_AMD_NAVI14 = 49u,
    BARE_GPU_FW_CHIP_AMD_SIENNA_CICHLID = 50u,
    BARE_GPU_FW_CHIP_AMD_NAVY_FLOUNDER = 51u,
    BARE_GPU_FW_CHIP_AMD_DIMGREY_CAVEFISH = 52u,
    BARE_GPU_FW_CHIP_AMD_BEIGE_GOBY = 53u,
    BARE_GPU_FW_CHIP_AMD_VANGOGH = 54u,
    BARE_GPU_FW_CHIP_AMD_YELLOW_CARP = 55u,
    BARE_GPU_FW_CHIP_AMD_CYAN_SKILLFISH = 56u,
    BARE_GPU_FW_CHIP_AMD_GC_10_3_6 = 57u,
    BARE_GPU_FW_CHIP_AMD_GC_10_3_7 = 58u,
    BARE_GPU_FW_CHIP_AMD_GC_11_0_0 = 59u,
    BARE_GPU_FW_CHIP_AMD_GC_11_0_1 = 60u,
    BARE_GPU_FW_CHIP_AMD_GC_11_0_2 = 61u,
    BARE_GPU_FW_CHIP_AMD_GC_11_0_3 = 62u,
    BARE_GPU_FW_CHIP_AMD_GC_11_0_4 = 63u,
    BARE_GPU_FW_CHIP_AMD_GC_11_5_0 = 64u,
    BARE_GPU_FW_CHIP_AMD_GC_11_5_1 = 65u,
    BARE_GPU_FW_CHIP_AMD_GC_11_5_2 = 66u,
    BARE_GPU_FW_CHIP_AMD_GC_12_0_0 = 67u,
    BARE_GPU_FW_CHIP_AMD_GC_12_0_1 = 68u,
    /* Intel */
    BARE_GPU_FW_CHIP_INTEL_LEGACY = 69u,
    BARE_GPU_FW_CHIP_INTEL_TGL = 70u,
    BARE_GPU_FW_CHIP_INTEL_DG1 = 71u,
    BARE_GPU_FW_CHIP_INTEL_ADLP = 72u,
    BARE_GPU_FW_CHIP_INTEL_DG2 = 73u,
    BARE_GPU_FW_CHIP_INTEL_MTL = 74u,
    BARE_GPU_FW_CHIP_INTEL_LNL = 75u,
    BARE_GPU_FW_CHIP_INTEL_BMG = 76u,
    BARE_GPU_FW_CHIP_INTEL_PTL = 77u,
    BARE_GPU_FW_CHIP_INTEL_NVL = 78u,
    BARE_GPU_FW_CHIP_NV_GK110 = 79u,
    BARE_GPU_FW_CHIP_NV_GK208 = 80u,
    /* P232: Chip-exact NVIDIA Fermi & AMD TeraScale 1-3 firmware families */
    BARE_GPU_FW_CHIP_NV_GF104 = 81u, /* GF104 / GF106 / GF114 / GF116 */
    BARE_GPU_FW_CHIP_NV_GF108 = 82u,
    BARE_GPU_FW_CHIP_NV_GF117 = 83u,
    BARE_GPU_FW_CHIP_NV_GF119 = 84u,
    BARE_GPU_FW_CHIP_AMD_RV770 = 85u,
    BARE_GPU_FW_CHIP_AMD_RV730 = 86u, /* RV730 / RV740 */
    BARE_GPU_FW_CHIP_AMD_RV710 = 87u,
    BARE_GPU_FW_CHIP_AMD_CYPRESS = 88u, /* CYPRESS / HEMLOCK */
    BARE_GPU_FW_CHIP_AMD_JUNIPER = 89u,
    BARE_GPU_FW_CHIP_AMD_REDWOOD = 90u,
    BARE_GPU_FW_CHIP_AMD_CEDAR = 91u,
    BARE_GPU_FW_CHIP_AMD_PALM = 92u,
    BARE_GPU_FW_CHIP_AMD_SUMO = 93u,
    BARE_GPU_FW_CHIP_AMD_SUMO2 = 94u,
    BARE_GPU_FW_CHIP_AMD_BARTS = 95u,
    BARE_GPU_FW_CHIP_AMD_TURKS = 96u,
    BARE_GPU_FW_CHIP_AMD_CAICOS = 97u,
    BARE_GPU_FW_CHIP_AMD_CAYMAN = 98u,
    BARE_GPU_FW_CHIP_AMD_ARUBA = 99u,
    /* P232: R600 / RV6xx / RS780 / RS880 TeraScale 1 (VLIW5) */
    BARE_GPU_FW_CHIP_AMD_R600 = 100u,
    BARE_GPU_FW_CHIP_AMD_RV610 = 101u,
    BARE_GPU_FW_CHIP_AMD_RV620 = 102u,
    BARE_GPU_FW_CHIP_AMD_RV630 = 103u,
    BARE_GPU_FW_CHIP_AMD_RV635 = 104u,
    BARE_GPU_FW_CHIP_AMD_RV670 = 105u,
    BARE_GPU_FW_CHIP_AMD_RS780 = 106u, /* RS780 / RS880 */
    BARE_GPU_FW_CHIP_COUNT = 107u,
} BareGpuFwChip;

typedef struct {
    BareGpuVendor      vendor;
    BareGpuArch        arch;
    BareGpuSubmitModel submit_model;
    const char        *name;
    uint16_t           year_start;
    uint16_t           year_end;
    uint32_t           hw_class_or_ip; /* NV copy class (0x5039..0xC9B5), AMD GFX IP (6..12), Intel Gen (45..300) */
    uint32_t           caps;
    uint16_t           fw_chip;        /* Exact BareGpuFwChip firmware family populated by bare_gpu_classify() */
} BareGpuProfile;

/* Classify a PCI (vendor_id, device_id) into one of the 35 primary GPU architectures. */
bool bare_gpu_classify(uint16_t vendor_id, uint16_t device_id, BareGpuProfile *out);

/* Return the canonical profile for a known BareGpuArch enum value. */
bool bare_gpu_profile_by_arch(BareGpuArch arch, BareGpuProfile *out);

/* Unified WGPU pitched rectangle operation descriptor. */
typedef struct {
    uint32_t width_px;
    uint32_t height_px;
    uint32_t bpp;          /* 2 = RGB565, 4 = XRGB8888 */
    uint32_t src_pitch;
    uint32_t dst_pitch;
    uint32_t fill_color;
    uint64_t src_gpu;
    uint64_t dst_gpu;
    uint64_t fence_gpu;
    uint32_t fence_value;
    bool     is_fill;
} BareGpuRectOp;

/* Vendor-family hardware command-buffer encoders (freestanding, zero-libc).
 * Return number of 32-bit dwords written, or 0 on invalid arguments / unsupported arch. */
/* Private-page GM965 qualification stream. No device activation or MMIO. */
size_t bare_gpu_i965_blt_probe(uint32_t pci, uint32_t src, uint32_t dst,
                              uint32_t aperture_bytes, uint32_t sequence, uint32_t bpp,
                              uint32_t *out, size_t capacity);
size_t bare_gpu_intel_encode_rect(const BareGpuProfile *prof, const BareGpuRectOp *op,
                                  uint32_t *out_dwords, size_t max_dwords);
size_t bare_gpu_amd_encode_rect(const BareGpuProfile *prof, const BareGpuRectOp *op,
                                uint32_t *out_dwords, size_t max_dwords);
size_t bare_gpu_nvidia_encode_rect(const BareGpuProfile *prof, const BareGpuRectOp *op,
                                   uint32_t *out_dwords, size_t max_dwords);

/* Unified dispatch encoder routing to Intel / AMD / NVIDIA family encoder by profile. */
size_t bare_gpu_encode_rect(const BareGpuProfile *prof, const BareGpuRectOp *op,
                            uint32_t *out_dwords, size_t max_dwords);

#endif
