/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Signed GPU Firmware Header Parser, Freestanding SHA-256 & Boot-Media Bundle Loader.
 *
 * Security model (strictly distinguished):
 *   1. Structural & transport integrity: vendor container headers (AMD common_firmware_header
 *      v1.0/v1.1 + IEEE CRC32, NVIDIA NVFW_BIN_HDR 0x10DE, Intel GuC uc_css_header) prevent
 *      truncation, malformed offsets, and accidental corruption.
 *   2. Cryptographic digest integrity (FIPS 180-4 SHA-256): each entry in GPUFW.PAK carries a
 *      32-byte SHA-256 digest verified by bare_gpu_fw_sha256() before registration.
 *   3. Vendor cryptographic signature authenticity (RSA/ECDSA): NOT performed in host CPU C code;
 *      on physical hardware, the GPU's internal ROM / Falcon / CSME / PSP root-of-trust verifies
 *      the vendor signature embedded in the binary before reporting ready in HW status registers. */
#ifndef FENIX86_GPU_FW_LOADER_H
#define FENIX86_GPU_FW_LOADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BARE_GPU_FW_BUNDLE_MAGIC   0x46555047u /* "GPUF" */
#define BARE_GPU_FW_BUNDLE_VERSION 1u
#define BARE_GPU_FW_BUNDLE_MAX_ENTRIES 512u
#define BARE_GPU_FW_BUNDLE_MAX_BYTES   (64u * 1024u * 1024u)
#define BARE_GPU_FW_BIOS_MAX_BYTES     (16u * 1024u * 1024u)

/* Encode (BareGpuArch, BareGpuFwChip) into the 32-bit target_arch bundle key:
 *   low  16 bits = BareGpuArch (0 = wildcard arch)
 *   high 16 bits = BareGpuFwChip (0 = arch-wide wildcard, non-zero = exact silicon firmware family) */
#define BARE_GPU_FW_TARGET(arch, chip) \
    (((uint32_t)(uint16_t)(arch)) | ((uint32_t)(uint16_t)(chip) << 16))

typedef enum {
    BARE_GPU_FW_NONE = 0,
    BARE_GPU_FW_AMD_PFP,
    BARE_GPU_FW_AMD_ME,
    BARE_GPU_FW_AMD_CE,
    BARE_GPU_FW_AMD_SDMA,
    BARE_GPU_FW_AMD_PSP_SOS,
    BARE_GPU_FW_AMD_MES,
    BARE_GPU_FW_NV_BOOTER_LOAD,
    BARE_GPU_FW_NV_BOOTLOADER,
    BARE_GPU_FW_NV_GSP,
    BARE_GPU_FW_INTEL_GUC,
    BARE_GPU_FW_NV_FECS_BL,
    BARE_GPU_FW_NV_FECS_INST,
    BARE_GPU_FW_NV_FECS_DATA,
    BARE_GPU_FW_NV_FECS_SIG,
    BARE_GPU_FW_NV_GPCCS_BL,
    BARE_GPU_FW_NV_GPCCS_INST,
    BARE_GPU_FW_NV_GPCCS_DATA,
    BARE_GPU_FW_NV_GPCCS_SIG,
    BARE_GPU_FW_NV_GRCTX_CSDATA,
    BARE_GPU_FW_NV_ACR_BL,
    BARE_GPU_FW_NV_ACR_LOAD,
    BARE_GPU_FW_NV_SEC2_DESC,
    BARE_GPU_FW_NV_SEC2_IMAGE,
    BARE_GPU_FW_NV_SEC2_SIG,
    BARE_GPU_FW_NV_ACR_UNLOAD_BL,
    BARE_GPU_FW_NV_ACR_UNLOAD,
    BARE_GPU_FW_AMD_RLC,
    BARE_GPU_FW_AMD_IMU,
    BARE_GPU_FW_NV_GR_NONCTX,
    BARE_GPU_FW_NV_GR_CTX,
    BARE_GPU_FW_NV_GR_BUNDLE_INIT,
    BARE_GPU_FW_NV_GR_METHOD_INIT,
    BARE_GPU_FW_KIND_COUNT
} BareGpuFwKind;

typedef struct {
    uint32_t kind;        /* BareGpuFwKind */
    uint32_t offset;      /* Byte offset from start of GPUFW.PAK */
    uint32_t size;        /* Byte length of the signed vendor .bin */
    uint32_t target_arch; /* 0 = wildcard (any arch), or BareGpuArch enum value */
    uint8_t  sha256[32];  /* FIPS 180-4 SHA-256 digest of [offset .. offset+size) */
} BareGpuFwBundleEntry;

typedef struct {
    uint32_t magic;       /* BARE_GPU_FW_BUNDLE_MAGIC */
    uint32_t version;     /* BARE_GPU_FW_BUNDLE_VERSION */
    uint32_t total_bytes; /* Total byte length of GPUFW.PAK */
    uint32_t entry_count; /* 1..BARE_GPU_FW_BUNDLE_MAX_ENTRIES */
} BareGpuFwBundleHeader;

typedef struct {
    BareGpuFwKind  kind;
    const uint8_t *image;
    size_t         image_bytes;
    uint32_t       payload_offset;
    uint32_t       payload_bytes;
    uint32_t       rsa_offset;     /* Intel GuC: byte offset of RSA signature (128 + ucode_bytes) */
    uint32_t       rsa_bytes;      /* Intel GuC: byte length of RSA signature (256 RSA-2048 / 384 RSA-3072) */
    uint32_t       mes_code_offset;/* AMD MES v1.0: mes_ucode_offset_bytes (+0x28) */
    uint32_t       mes_code_bytes; /* AMD MES v1.0: mes_ucode_size_bytes   (+0x24) */
    uint32_t       mes_data_offset;/* AMD MES v1.0: mes_ucode_data_offset_bytes (+0x34) */
    uint32_t       mes_data_bytes; /* AMD MES v1.0: mes_ucode_data_size_bytes   (+0x30) */
    uint64_t       mes_uc_start_addr; /* AMD MES v1.0: 64-bit mes_uc_start_addr (+0x38/+0x3C) */
    uint16_t       hdr_version_major; /* AMD common_firmware_header.header_version_major */
    uint16_t       hdr_version_minor; /* AMD common_firmware_header.header_version_minor */
    uint32_t       cp_code_offset;    /* AMD GFX v2.0: ucode_offset_bytes (+0x28); v1.0: uc_off */
    uint32_t       cp_code_bytes;     /* AMD GFX v2.0: ucode_size_bytes   (+0x24); v1.0: uc_bytes */
    uint32_t       cp_data_offset;    /* AMD GFX v2.0: data_offset_bytes  (+0x30); v1.0: 0 */
    uint32_t       cp_data_bytes;     /* AMD GFX v2.0: data_size_bytes    (+0x2C); v1.0: 0 */
    uint64_t       cp_uc_start_addr;  /* AMD GFX v2.0: 64-bit ucode_start_addr (+0x34/+0x38) */
    uint32_t       psp_comp_offset[13]; /* AMD PSP SOS v2.0/v2.1: file offset per enum psp_fw_type (1..12) */
    uint32_t       psp_comp_bytes[13];  /* AMD PSP SOS v2.0/v2.1: byte size per enum psp_fw_type (0=absent) */
    uint32_t       imu_iram_offset;     /* AMD IMU v1.0: IRAM file offset (uc_off + iram_off) */
    uint32_t       imu_iram_bytes;      /* AMD IMU v1.0: imu_iram_ucode_size_bytes (+0x20) */
    uint32_t       imu_dram_offset;     /* AMD IMU v1.0: DRAM file offset (uc_off + dram_off) */
    uint32_t       imu_dram_bytes;      /* AMD IMU v1.0: imu_dram_ucode_size_bytes (+0x28) */
    /* AMD RLC v2.2/v2.3 slices in Linux v6.14 PSP load order:
     *   [0]=CNTL(22), [1]=GPM(20), [2]=SRM(21), [3]=IRAM(26),
     *   [4]=DRAM(48), [5]=RLCP(25), [6]=RLCV(7), [7]=RLC_G(8) */
    uint32_t       rlc_slice_offset[8];
    uint32_t       rlc_slice_bytes[8];
    uint32_t       ucode_version;
    uint32_t       ip_version;
    uint32_t       crc32;
    uint8_t        sha256[32];
    bool           valid;
} BareGpuFwParsed;

/* Compute IEEE 802.3 CRC32 (matches AMD common_firmware_header.crc32). */
uint32_t bare_gpu_fw_crc32(const uint8_t *data, size_t size);

/* Compute FIPS 180-4 SHA-256 digest (freestanding, zero libc). */
void bare_gpu_fw_sha256(const uint8_t *data, size_t size, uint8_t out[32]);

/* Validate AMD linux-firmware binary (common_firmware_header v1.0/v1.1 + IEEE CRC32 + SHA-256). */
bool bare_gpu_fw_parse_amd(BareGpuFwKind kind, const uint8_t *data, size_t size, BareGpuFwParsed *out);

/* Validate NVIDIA R570+ signed firmware container (NVFW_BIN_HDR 0x10DE / ELF64 / ELF32 + bounds + SHA-256). */
bool bare_gpu_fw_parse_nvidia(BareGpuFwKind kind, const uint8_t *data, size_t size, BareGpuFwParsed *out);

/* Strictly locate a unique SHT_PROGBITS section inside an ELF64 LE container (turing-gsp-image.c / Nouveau r535). */
bool bare_gpu_fw_find_elf64_section(const uint8_t *data, size_t size, const char *sec_name,
                                    uint32_t *out_offset, uint32_t *out_bytes);

/* Strictly locate a unique SHT_PROGBITS section inside an ELF32 LE container (Blackwell fmc-570.144.bin). */
bool bare_gpu_fw_find_elf32_section(const uint8_t *data, size_t size, const char *sec_name,
                                    uint32_t *out_offset, uint32_t *out_bytes);

/* Return the exact R570+ GSP ELF signature section name for a given NVIDIA PCI Device ID (NULL if unsupported). */
const char *bare_gpu_fw_nv_gsp_sig_section(uint16_t pci_device);

typedef struct {
    uint32_t payload_offset;
    uint32_t payload_bytes;
    uint32_t nonsec_off;
    uint32_t nonsec_bytes;
    uint32_t sec_off;
    uint32_t sec_bytes;
    uint32_t dmem_off;
    uint32_t dmem_bytes;
    uint32_t sig_prod_offset; /* file offset of production signature */
    uint32_t sig_prod_bytes;  /* single signature byte length (16B AES on Turing, 384B RSA on Ampere/Ada) */
    uint32_t patch_dmem_off;  /* offset within dmem where sig_prod is patched in-line */
    uint32_t sig_count;
} BareGpuNvHsInfo;

/* Parse NVIDIA nvfw_bin_hdr + nvfw_hs_header_v2 + nvfw_hs_load_header_v2 (Turing/Ampere/Ada booter_load). */
bool bare_gpu_fw_parse_nv_hs(const uint8_t *data, size_t size, BareGpuNvHsInfo *out);

/* Parse NVIDIA legacy/v1 ACR HS loader (gm200/gm206/gp100 0x3b1d14f0 & gp102/gv100 0x10de nvfw_hs_header v1). */
bool bare_gpu_fw_parse_nv_acr_hs(const uint8_t *data, size_t size, BareGpuNvHsInfo *out);

typedef struct {
    uint32_t start_tag;
    uint32_t dmem_load_off;
    uint32_t code_off;
    uint32_t code_size;
    uint32_t data_off;
    uint32_t data_size;
    uint32_t payload_offset;
    uint32_t payload_bytes;
} BareGpuNvFlcnBlInfo;

/* Parse NVIDIA Falcon bootloader container (0x3b1d14f0 or 0x10de: acr/bl.bin, fecs_bl.bin, gpccs_bl.bin). */
bool bare_gpu_fw_parse_nv_flcn_bl(const uint8_t *data, size_t size, BareGpuNvFlcnBlInfo *out);

typedef struct {
    uint32_t descriptor_size;
    uint32_t image_size;
    uint32_t bootloader_start_offset;
    uint32_t bootloader_size;
    uint32_t bootloader_imem_offset;
    uint32_t bootloader_entry_point;
    uint32_t app_start_offset;
    uint32_t app_size;
    uint32_t app_imem_offset;
    uint32_t app_imem_entry;
    uint32_t app_dmem_offset;
    uint32_t app_resident_code_offset;
    uint32_t app_resident_code_size;
    uint32_t app_resident_data_offset;
    uint32_t app_resident_data_size;
} BareGpuNvLsDescInfo;

/* Parse NVIDIA nvfw_ls_desc_v1 (sec2/desc[-1].bin, 656 B). */
bool bare_gpu_fw_parse_nv_ls_desc(const uint8_t *data, size_t size, BareGpuNvLsDescInfo *out);

typedef struct {
    uint32_t payload_offset;
    uint32_t payload_bytes;
    uint32_t desc_version;
    uint32_t app_version;
    uint32_t code_offset;
    uint32_t data_offset;
    uint32_t manifest_offset;
} BareGpuNvBlInfo;

/* Parse NVIDIA bootloader-570.144.bin nvfw_bin_hdr + bootloader descriptor (v4 Turing, v5 Ampere/Ada/Blackwell). */
bool bare_gpu_fw_parse_nv_bl(const uint8_t *data, size_t size, BareGpuNvBlInfo *out);

/* Validate Intel GuC CSS RSA-2048/3072 signed firmware header (uc_css_header + SHA-256). */
bool bare_gpu_fw_parse_intel_guc(const uint8_t *data, size_t size, BareGpuFwParsed *out);

/* Verify a firmware payload's full 32-byte SHA-256 against the independent pinned manifest
 * (gpu_fw_manifest_sha256.h) for (kind, arch, chip). Never derives trust from the bundle table. */
bool bare_gpu_fw_verify_chip_digest(BareGpuFwKind kind, uint16_t arch, uint16_t chip,
                                    const uint8_t sha256[32], bool require_manifest_entry);

/* Validate GPUFW.PAK header alone (used by UEFI/BIOS boot loaders before allocating pages). */
size_t bare_gpu_fw_bundle_bytes(const BareGpuFwBundleHeader *hdr);

/* Parse & verify every entry in a GPUFW.PAK boot-media bundle (SHA-256 + vendor header).
 * Verifies ALL entries' SHA-256 digests fail-closed; registers entries matching target_arch
 * (0 = wildcard registers all entries; non-zero registers entries with entry.target_arch == 0
 * or entry.target_arch == target_arch). */
unsigned bare_gpu_fw_load_bundle_for_arch(const uint8_t *bundle, size_t bundle_bytes,
                                          uint32_t target_arch,
                                          bool (*register_cb)(BareGpuFwKind kind, const uint8_t *data, size_t size));

unsigned bare_gpu_fw_load_bundle_for_chip(const uint8_t *bundle, size_t bundle_bytes,
                                          uint32_t target_arch, uint16_t fw_chip,
                                          bool (*register_cb)(BareGpuFwKind kind, const uint8_t *data, size_t size));

/* Wildcard wrapper (target_arch = 0) verifying & registering all entries in GPUFW.PAK. */
unsigned bare_gpu_fw_load_bundle(const uint8_t *bundle, size_t bundle_bytes,
                                 bool (*register_cb)(BareGpuFwKind kind, const uint8_t *data, size_t size));

#endif
