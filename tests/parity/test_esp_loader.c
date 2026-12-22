/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hosted IA-32 & x64 verification of native/gpu_universal/gpu_esp_loader.c + gpu_fw_loader.c
 * directly against a REAL production combined BIOS+UEFI disk image produced by native/install-image.py. */
#include "gpu_esp_loader.h"
#include "gpu_fw_loader.h"
#include "gpu_fw_manifest_sha256.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    FILE *fp;
    uint64_t bytes;
} ImgCtx;

static bool img_read_sectors(void *ctx, uint32_t lba, unsigned sectors, uint8_t *buf)
{
    ImgCtx *ic = (ImgCtx *)ctx;
    const uint64_t off = (uint64_t)lba * 512ull;
    const uint64_t len = (uint64_t)sectors * 512ull;
    if (off + len > ic->bytes)
        return false;
#ifdef _WIN32
    if (_fseeki64(ic->fp, (long long)off, SEEK_SET) != 0)
        return false;
#else
    if (fseeko(ic->fp, (off_t)off, SEEK_SET) != 0)
        return false;
#endif
    return fread(buf, 1u, (size_t)len, ic->fp) == (size_t)len;
}

static unsigned g_alloc_calls = 0u;
static void *test_alloc(size_t bytes) { g_alloc_calls++; return malloc(bytes); }
static void  test_free(void *p) { free(p); }

/* Expected roles come from the pinned manifest, not from the FAT copy under test.
 * GSP is shared across devices within each of the two NVIDIA packages. */
static uint64_t expected_kinds(BareGpuArch arch, BareGpuFwChip chip)
{
    uint64_t mask = 0;
    for (size_t i = 0; i < sizeof(PINNED_FW_MANIFEST_SHA256) / sizeof(PINNED_FW_MANIFEST_SHA256[0]); ++i) {
        const BareGpuFwPinnedDigest *p = &PINNED_FW_MANIFEST_SHA256[i];
        if (p->arch == arch && p->chip == chip)
            mask |= UINT64_C(1) << p->kind;
    }
    if (arch >= BARE_GPU_NV_TURING && arch <= BARE_GPU_NV_BLACKWELL)
        mask |= UINT64_C(1) << BARE_GPU_FW_NV_GSP;
    return mask;
}

static unsigned g_calls, g_reg_count;
static uint64_t g_kinds;
static bool test_register_cb(BareGpuFwKind kind, const uint8_t *data, size_t size)
{
    ++g_calls;
    BareGpuFwParsed fw;
    memset(&fw, 0, sizeof(fw));
    bool ok = false;
    if ((kind >= BARE_GPU_FW_AMD_PFP && kind <= BARE_GPU_FW_AMD_MES) ||
        kind == BARE_GPU_FW_AMD_RLC || kind == BARE_GPU_FW_AMD_IMU)
        ok = bare_gpu_fw_parse_amd(kind, data, size, &fw);
    else if ((kind >= BARE_GPU_FW_NV_BOOTER_LOAD && kind <= BARE_GPU_FW_NV_GSP) ||
             (kind >= BARE_GPU_FW_NV_FECS_BL && kind <= BARE_GPU_FW_NV_ACR_UNLOAD))
        ok = bare_gpu_fw_parse_nvidia(kind, data, size, &fw);
    else if (kind == BARE_GPU_FW_INTEL_GUC)
        ok = bare_gpu_fw_parse_intel_guc(data, size, &fw);
    if (ok) {
        const uint64_t bit = UINT64_C(1) << kind;
        if (g_kinds & bit) return false;
        g_kinds |= bit;
        ++g_reg_count;
    }
    return ok;
}

static int verify_arch_from_disk(ImgCtx *ic, BareGpuArch arch, BareGpuFwChip chip, unsigned expected_entries,
                                 size_t expected_min_bytes, const char *label)
{
    bool has_sub = false;
    char sub[11], fn[11];
    BareGpuProfile prof;
    memset(&prof, 0, sizeof(prof));
    prof.arch = arch;
    prof.fw_chip = (uint16_t)chip;
    bare_gpu_fw_esp_path_for_profile(&prof, &has_sub, sub, fn);
    uint8_t *buf = NULL;
    size_t bytes = 0u;
    BareEspFwStatus st = bare_gpu_esp_load_pak(
        img_read_sectors, ic, test_alloc, test_free,
        has_sub, sub, fn, BARE_GPU_FW_BUNDLE_MAX_BYTES, &buf, &bytes);
    if (st != BARE_ESP_FW_OK || !buf || bytes < expected_min_bytes) {
        fprintf(stderr, "FAIL %s: status=%d bytes=%zu\n", label, (int)st, bytes);
        free(buf);
        return 1;
    }
    g_calls = g_reg_count = 0u;
    g_kinds = 0u;
    unsigned n = bare_gpu_fw_load_bundle_for_chip(buf, bytes, (uint32_t)arch, (uint16_t)chip, test_register_cb);
    if (n != expected_entries || g_reg_count != expected_entries ||
        g_calls != expected_entries || g_kinds != expected_kinds(arch, chip)) {
        fprintf(stderr, "FAIL %s: loaded=%u expected=%u\n", label, n, expected_entries);
        free(buf);
        return 2;
    }
    /* Negative: 1-bit tamper in payload MUST fail-closed (return 0) */
    g_calls = 0u;
    g_kinds = 0u;
    buf[bytes - 256u] ^= 0x01u;
    if (bare_gpu_fw_load_bundle_for_chip(buf, bytes, (uint32_t)arch, (uint16_t)chip, test_register_cb) != 0u || g_calls != 0u) {
        fprintf(stderr, "FAIL %s: 1-bit tamper was NOT rejected!\n", label);
        free(buf);
        return 3;
    }
    free(buf);
    printf("PASS ESP %s (%zu bytes, %u SHA-256 verified entries + 1-bit tamper rejected)\n",
           label, bytes, n);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <combined-disk.img>\n", argv[0]);
        return 1;
    }
    FILE *fp = fopen(argv[1], "rb");
    if (!fp) {
        fprintf(stderr, "Cannot open %s\n", argv[1]);
        return 1;
    }
#ifdef _WIN32
    _fseeki64(fp, 0, SEEK_END);
    uint64_t total = (uint64_t)_ftelli64(fp);
#else
    fseeko(fp, 0, SEEK_END);
    uint64_t total = (uint64_t)ftello(fp);
#endif
    ImgCtx ic = {fp, total};

    /* 1. Positive chip-exact per-device loads from all 5 split production FAT32 ESP bundles */
    if (verify_arch_from_disk(&ic, BARE_GPU_NV_TURING,    BARE_GPU_FW_CHIP_NV_TU10X,     3u, 28000000u, "NVIDIA TU10x (GPUFW/NV_TUR.PAK)")) return 10;
    if (verify_arch_from_disk(&ic, BARE_GPU_NV_TURING,    BARE_GPU_FW_CHIP_NV_TU11X,     3u, 28000000u, "NVIDIA TU11x (GPUFW/NV_TUR.PAK)")) return 101;
    if (verify_arch_from_disk(&ic, BARE_GPU_NV_AMPERE,    BARE_GPU_FW_CHIP_NV_GA100,     3u, 28000000u, "NVIDIA GA100 (GPUFW/NV_TUR.PAK)")) return 102;
    if (verify_arch_from_disk(&ic, BARE_GPU_NV_AMPERE,    BARE_GPU_FW_CHIP_NV_GA10X,     3u, 60000000u, "NVIDIA GA10x (GPUFW/NV_LIB3.PAK)")) return 11;
    if (verify_arch_from_disk(&ic, BARE_GPU_NV_ADA,       BARE_GPU_FW_CHIP_NV_AD10X,     3u, 60000000u, "NVIDIA AD10x (GPUFW/NV_LIB3.PAK)")) return 12;
    if (verify_arch_from_disk(&ic, BARE_GPU_NV_BLACKWELL, BARE_GPU_FW_CHIP_NV_GB10X,     3u, 60000000u, "NVIDIA GB10x (GPUFW/NV_LIB3.PAK)")) return 121;
    if (verify_arch_from_disk(&ic, BARE_GPU_NV_BLACKWELL, BARE_GPU_FW_CHIP_NV_GB20X,     3u, 60000000u, "NVIDIA GB20x (GPUFW/NV_LIB3.PAK)")) return 13;
    if (verify_arch_from_disk(&ic, BARE_GPU_INTEL_XE3,    BARE_GPU_FW_CHIP_INTEL_PTL,    1u,  3000000u, "Intel PTL Xe3 (GPUFW.PAK)")) return 14;
    if (verify_arch_from_disk(&ic, BARE_GPU_INTEL_XE3,    BARE_GPU_FW_CHIP_INTEL_NVL,    1u,  3000000u, "Intel NVL Xe3 (GPUFW.PAK)")) return 141;
    if (verify_arch_from_disk(&ic, BARE_GPU_AMD_RDNA1,    BARE_GPU_FW_CHIP_AMD_NAVI12,   4u,  9000000u, "AMD Navi12 RDNA 1 (GPUFW/AMD_R12.PAK)")) return 142;
    if (verify_arch_from_disk(&ic, BARE_GPU_AMD_RDNA2,    BARE_GPU_FW_CHIP_AMD_VANGOGH,  4u,  9000000u, "AMD VanGogh RDNA 2 (GPUFW/AMD_R12.PAK)")) return 143;
    if (verify_arch_from_disk(&ic, BARE_GPU_AMD_RDNA3,    BARE_GPU_FW_CHIP_AMD_GC_11_0_1,5u,  9000000u, "AMD Phoenix RDNA 3 APU (GPUFW/AMD_R34.PAK)")) return 144;
    if (verify_arch_from_disk(&ic, BARE_GPU_AMD_RDNA4,    BARE_GPU_FW_CHIP_AMD_GC_12_0_1,6u,  9000000u, "AMD Navi48 RDNA 4 (GPUFW/AMD_R34.PAK)")) return 15;
    if (verify_arch_from_disk(&ic, BARE_GPU_NV_VOLTA,     BARE_GPU_FW_CHIP_NV_GV100,     15u,  3000000u, "NVIDIA Volta GV100 (GPUFW.PAK)")) return 16;
    if (verify_arch_from_disk(&ic, BARE_GPU_NV_PASCAL,    BARE_GPU_FW_CHIP_NV_GP104,     15u,  3000000u, "NVIDIA GP104 (GPUFW.PAK)")) return 161;
    if (verify_arch_from_disk(&ic, BARE_GPU_AMD_GCN2,     BARE_GPU_FW_CHIP_AMD_HAWAII,   4u,  3000000u, "AMD Hawaii GCN2 (GPUFW.PAK)")) return 17;
    if (verify_arch_from_disk(&ic, BARE_GPU_INTEL_XE2,    BARE_GPU_FW_CHIP_INTEL_LNL,    1u,  3000000u, "Intel LNL Xe2 (GPUFW.PAK)")) return 18;
    if (verify_arch_from_disk(&ic, BARE_GPU_NV_MAXWELL,   BARE_GPU_FW_CHIP_NV_GM107,     5u,  3000000u, "NVIDIA GM107 internal ctxctl (GPUFW.PAK)")) return 19;

    /* 2. Negative memory-limit checks: MUST reject BEFORE calling alloc_fn! */
    {
        bool has_sub = false; char sub[11], fn[11];
        uint8_t *buf = NULL; size_t bytes = 0u;

        bare_gpu_fw_esp_path_for_arch(BARE_GPU_NV_TURING, &has_sub, sub, fn);
        g_alloc_calls = 0u;
        BareEspFwStatus st = bare_gpu_esp_load_pak(
            img_read_sectors, &ic, test_alloc, test_free,
            has_sub, sub, fn, 16u * 1024u * 1024u, &buf, &bytes);
        if (st != BARE_ESP_FW_OVER_RAM_LIMIT || g_alloc_calls != 0u || buf != NULL) {
            fprintf(stderr, "FAIL Turing RAM limit check: st=%d allocs=%u\n", (int)st, g_alloc_calls);
            return 20;
        }

        bare_gpu_fw_esp_path_for_arch(BARE_GPU_NV_BLACKWELL, &has_sub, sub, fn);
        g_alloc_calls = 0u;
        st = bare_gpu_esp_load_pak(
            img_read_sectors, &ic, test_alloc, test_free,
            has_sub, sub, fn, 32u * 1024u * 1024u, &buf, &bytes);
        if (st != BARE_ESP_FW_OVER_RAM_LIMIT || g_alloc_calls != 0u || buf != NULL) {
            fprintf(stderr, "FAIL Blackwell RAM limit check: st=%d allocs=%u\n", (int)st, g_alloc_calls);
            return 21;
        }

        /* 3. Negative missing file */
        st = bare_gpu_esp_load_pak(
            img_read_sectors, &ic, test_alloc, test_free,
            true, "GPUFW      ", "NOFILE  PAK", BARE_GPU_FW_BUNDLE_MAX_BYTES, &buf, &bytes);
        if (st != BARE_ESP_FW_NOT_FOUND || buf != NULL) {
            fprintf(stderr, "FAIL missing file check: st=%d\n", (int)st);
            return 22;
        }
        printf("PASS ESP negative RAM limits (16 MiB Turing, 32 MiB Blackwell, 0 allocs) + missing file\n");
    }

    fclose(fp);
    printf("ALL HOSTED ESP FAT32 PER-DEVICE GPUFW TESTS PASSED!\n");
    return 0;
}
