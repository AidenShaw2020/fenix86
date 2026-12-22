/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gpu_esp_loader.h"

static uint16_t esp_rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t esp_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool name83_eq(const uint8_t entry_name[11], const char want[11])
{
    for (unsigned i = 0u; i < 11u; ++i) {
        uint8_t a = entry_name[i];
        uint8_t b = (uint8_t)want[i];
        if (a >= 'a' && a <= 'z') a = (uint8_t)(a - ('a' - 'A'));
        if (b >= 'a' && b <= 'z') b = (uint8_t)(b - ('a' - 'A'));
        if (a != b)
            return false;
    }
    return true;
}

static void copy11(char dst[11], const char src[11])
{
    for (unsigned i = 0u; i < 11u; ++i)
        dst[i] = src[i];
}

void bare_gpu_fw_esp_path_for_arch(BareGpuArch arch, bool *has_subdir,
                                   char subdir_83[11], char file_83[11])
{
    if (arch == BARE_GPU_NV_TURING) {
        *has_subdir = true;
        copy11(subdir_83, "GPUFW      ");
        copy11(file_83,   "NV_TUR  PAK");
    } else if (arch == BARE_GPU_NV_AMPERE || arch == BARE_GPU_NV_ADA || arch == BARE_GPU_NV_BLACKWELL) {
        *has_subdir = true;
        copy11(subdir_83, "GPUFW      ");
        copy11(file_83,   "NV_LIB3 PAK");
    } else if (arch == BARE_GPU_AMD_RDNA1 || arch == BARE_GPU_AMD_RDNA2) {
        *has_subdir = true;
        copy11(subdir_83, "GPUFW      ");
        copy11(file_83,   "AMD_R12 PAK");
    } else if (arch == BARE_GPU_AMD_RDNA3 || arch == BARE_GPU_AMD_RDNA4) {
        *has_subdir = true;
        copy11(subdir_83, "GPUFW      ");
        copy11(file_83,   "AMD_R34 PAK");
    } else {
        *has_subdir = false;
        copy11(subdir_83, "           ");
        copy11(file_83,   "GPUFW   PAK");
    }
}

void bare_gpu_fw_esp_path_for_profile(const BareGpuProfile *prof, bool *has_subdir,
                                      char subdir_83[11], char file_83[11])
{
    if (!prof) {
        bare_gpu_fw_esp_path_for_arch(BARE_GPU_ARCH_UNKNOWN, has_subdir, subdir_83, file_83);
        return;
    }
    if (prof->arch == BARE_GPU_NV_TURING || prof->fw_chip == BARE_GPU_FW_CHIP_NV_GA100) {
        *has_subdir = true;
        copy11(subdir_83, "GPUFW      ");
        copy11(file_83,   "NV_TUR  PAK");
        return;
    }
    bare_gpu_fw_esp_path_for_arch(prof->arch, has_subdir, subdir_83, file_83);
}

typedef struct {
    BareEspReadSectorsFn read_fn;
    void *ctx;
    uint32_t part_lba;
    uint32_t fat_lba;
    uint32_t root_lba;       /* FAT16 fixed root LBA */
    uint32_t root_sectors;   /* FAT16 fixed root sector count (0 for FAT32) */
    uint32_t data_lba;
    uint32_t root_cluster;   /* FAT32 root cluster */
    uint32_t sec_per_clus;
    uint32_t total_clusters;
    bool is_fat32;
    uint32_t cached_fat_lba;
    uint8_t  fat_sec[512];
} EspFat;

static bool fat_next_cluster(EspFat *fs, uint32_t clus, uint32_t *out_next)
{
    if (clus < 2u || clus >= fs->total_clusters + 2u)
        return false;
    const uint32_t byte_off = fs->is_fat32 ? (clus * 4u) : (clus * 2u);
    const uint32_t lba = fs->fat_lba + (byte_off / 512u);
    const uint32_t off = byte_off & 511u;
    if (fs->cached_fat_lba != lba) {
        if (!fs->read_fn(fs->ctx, lba, 1u, fs->fat_sec))
            return false;
        fs->cached_fat_lba = lba;
    }
    if (fs->is_fat32) {
        const uint32_t v = esp_rd32(fs->fat_sec + off) & 0x0FFFFFFFu;
        *out_next = (v >= 0x0FFFFFF8u) ? 0u : v;
    } else {
        const uint16_t v = esp_rd16(fs->fat_sec + off);
        *out_next = (v >= 0xFFF8u) ? 0u : (uint32_t)v;
    }
    return true;
}

static bool fat_scan_dir_sector(const uint8_t sec[512], const char want[11], bool want_dir,
                                uint32_t *out_clus, uint32_t *out_size, bool *found, bool *end_dir)
{
    for (unsigned off = 0u; off < 512u; off += 32u) {
        const uint8_t first = sec[off];
        if (first == 0x00u) {
            *end_dir = true;
            return true;
        }
        if (first == 0xE5u)
            continue;
        const uint8_t attr = sec[off + 11u];
        if ((attr & 0x0Fu) == 0x0Fu || (attr & 0x08u) != 0u) /* LFN or volume label */
            continue;
        const bool is_dir = (attr & 0x10u) != 0u;
        if (is_dir != want_dir)
            continue;
        if (name83_eq(sec + off, want)) {
            const uint32_t hi = (uint32_t)esp_rd16(sec + off + 20u);
            const uint32_t lo = (uint32_t)esp_rd16(sec + off + 26u);
            *out_clus = (hi << 16) | lo;
            *out_size = esp_rd32(sec + off + 28u);
            *found = true;
            return true;
        }
    }
    return true;
}

static bool fat_find_in_cluster_chain(EspFat *fs, uint32_t start_clus, const char want[11], bool want_dir,
                                      uint32_t *out_clus, uint32_t *out_size)
{
    uint8_t sec[512];
    uint32_t clus = start_clus;
    for (unsigned step = 0u; step < 4096u && clus >= 2u; ++step) {
        if (clus >= fs->total_clusters + 2u)
            return false;
        const uint32_t lba = fs->data_lba + (clus - 2u) * fs->sec_per_clus;
        for (uint32_t s = 0u; s < fs->sec_per_clus; ++s) {
            if (!fs->read_fn(fs->ctx, lba + s, 1u, sec))
                return false;
            bool found = false, end_dir = false;
            fat_scan_dir_sector(sec, want, want_dir, out_clus, out_size, &found, &end_dir);
            if (found)
                return true;
            if (end_dir)
                return false;
        }
        uint32_t next = 0u;
        if (!fat_next_cluster(fs, clus, &next))
            return false;
        clus = next;
    }
    return false;
}

static bool fat_find_in_root(EspFat *fs, const char want[11], bool want_dir,
                             uint32_t *out_clus, uint32_t *out_size)
{
    if (fs->is_fat32)
        return fat_find_in_cluster_chain(fs, fs->root_cluster, want, want_dir, out_clus, out_size);
    uint8_t sec[512];
    for (uint32_t s = 0u; s < fs->root_sectors; ++s) {
        if (!fs->read_fn(fs->ctx, fs->root_lba + s, 1u, sec))
            return false;
        bool found = false, end_dir = false;
        fat_scan_dir_sector(sec, want, want_dir, out_clus, out_size, &found, &end_dir);
        if (found)
            return true;
        if (end_dir)
            return false;
    }
    return false;
}

static uint64_t esp_rd64(const uint8_t *p)
{
    return (uint64_t)esp_rd32(p) | ((uint64_t)esp_rd32(p + 4u) << 32);
}

static bool gpt_find_esp_lba(BareEspReadSectorsFn read_fn, void *ctx, uint32_t *out_lba)
{
    /* UEFI Spec 2.10 Section 5.3: GPT header at LBA 1 ("EFI PART"), ESP Type GUID:
     * C12A7328-F81F-11D2-BA4B-00A0C93EC93B (mixed-endian on disk). */
    static const uint8_t esp_guid[16] = {
        0x28u, 0x73u, 0x2Au, 0xC1u, 0x1Fu, 0xF8u, 0xD2u, 0x11u,
        0xBAu, 0x4Bu, 0x00u, 0xA0u, 0xC9u, 0x3Eu, 0xC9u, 0x3Bu,
    };
    uint8_t hdr[512];
    if (!read_fn(ctx, 1u, 1u, hdr))
        return false;
    if (hdr[0] != 'E' || hdr[1] != 'F' || hdr[2] != 'I' || hdr[3] != ' ' ||
        hdr[4] != 'P' || hdr[5] != 'A' || hdr[6] != 'R' || hdr[7] != 'T')
        return false;
    const uint32_t hdr_sz = esp_rd32(hdr + 12u);
    const uint64_t entries_lba = esp_rd64(hdr + 72u);
    const uint32_t num_entries = esp_rd32(hdr + 80u);
    const uint32_t entry_sz = esp_rd32(hdr + 84u);
    if (hdr_sz < 92u || hdr_sz > 512u || entries_lba < 2u || entries_lba > 0xFFFFFF00ull ||
        num_entries == 0u || entry_sz < 128u || entry_sz > 512u || (512u % entry_sz) != 0u)
        return false;

    const uint32_t scan_entries = (num_entries > 128u) ? 128u : num_entries;
    const uint32_t per_sec = 512u / entry_sz;
    uint8_t sec[512];
    uint32_t cur_sec = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < scan_entries; ++i) {
        const uint32_t sec_idx = i / per_sec;
        if (sec_idx != cur_sec) {
            if (!read_fn(ctx, (uint32_t)entries_lba + sec_idx, 1u, sec))
                return false;
            cur_sec = sec_idx;
        }
        const uint8_t *e = sec + (i % per_sec) * entry_sz;
        bool match = true;
        for (unsigned g = 0u; g < 16u; ++g) {
            if (e[g] != esp_guid[g]) { match = false; break; }
        }
        if (!match)
            continue;
        const uint64_t first_lba = esp_rd64(e + 32u);
        const uint64_t last_lba  = esp_rd64(e + 40u);
        if (first_lba == 0ull || last_lba < first_lba || first_lba > 0xFFFFFFFFull)
            continue;
        *out_lba = (uint32_t)first_lba;
        return true;
    }
    return false;
}

static bool fat_mount_esp(BareEspReadSectorsFn read_fn, void *ctx, EspFat *fs)
{
    uint8_t sec[512];
    if (!read_fn(ctx, 0u, 1u, sec))
        return false;
    if (sec[510] != 0x55u || sec[511] != 0xAAu)
        return false;

    /* Locate MBR partition (prefer type 0xEF EFI System Partition, else FAT 0x0B/0x0C/0x0E;
     * if GPT Protective MBR 0xEE is present, parse GPT at LBA 1 for ESP GUID). */
    uint32_t part_lba = 0u;
    bool has_gpt_protective = false;
    for (unsigned pass = 0u; pass < 2u && part_lba == 0u; ++pass) {
        for (unsigned p = 0u; p < 4u; ++p) {
            const uint8_t *pe = sec + 446u + p * 16u;
            const uint8_t ptype = pe[4];
            const uint32_t lba = esp_rd32(pe + 8u);
            const uint32_t cnt = esp_rd32(pe + 12u);
            if (lba == 0u || cnt == 0u)
                continue;
            if (ptype == 0xEEu)
                has_gpt_protective = true;
            if ((pass == 0u && ptype == 0xEFu) ||
                (pass == 1u && (ptype == 0x0Bu || ptype == 0x0Cu || ptype == 0x0Eu))) {
                part_lba = lba;
                break;
            }
        }
    }
    if (part_lba == 0u && has_gpt_protective) {
        if (!gpt_find_esp_lba(read_fn, ctx, &part_lba))
            return false;
    }

    if (part_lba != 0u) {
        if (!read_fn(ctx, part_lba, 1u, sec) || sec[510] != 0x55u || sec[511] != 0xAAu)
            return false;
    }

    const uint16_t bps = esp_rd16(sec + 11u);
    const uint8_t spc = sec[13u];
    const uint16_t resv = esp_rd16(sec + 14u);
    const uint8_t nfats = sec[16u];
    const uint16_t root_ents = esp_rd16(sec + 17u);
    const uint16_t tot16 = esp_rd16(sec + 19u);
    const uint16_t fatsz16 = esp_rd16(sec + 22u);
    const uint32_t tot32 = esp_rd32(sec + 32u);
    const uint32_t fatsz32 = esp_rd32(sec + 36u);
    const uint32_t total_sec = tot16 ? (uint32_t)tot16 : tot32;
    const uint32_t fat_sec = fatsz16 ? (uint32_t)fatsz16 : fatsz32;

    if (bps != 512u || spc == 0u || (spc & (spc - 1u)) != 0u || resv == 0u ||
        nfats == 0u || fat_sec == 0u || total_sec == 0u)
        return false;

    /* P167: 64-bit overflow-safe BPB geometry & cluster count validation */
    const uint32_t root_sec = ((uint32_t)root_ents * 32u + 511u) / 512u;
    const uint64_t fats_total_64 = (uint64_t)nfats * (uint64_t)fat_sec;
    const uint64_t data_off_64 = (uint64_t)resv + fats_total_64 + (uint64_t)root_sec;
    if (data_off_64 >= (uint64_t)total_sec || (uint64_t)part_lba + (uint64_t)total_sec > 0xFFFFFFFFull)
        return false;
    const uint32_t data_off = (uint32_t)data_off_64;
    const uint32_t data_sec = total_sec - data_off;
    const uint32_t total_clus = data_sec / spc;
    if (total_clus < 4085u || total_clus > 0x0FFFFFF5u) /* Reject FAT12 and >28-bit FAT32 overflow */
        return false;
    if ((total_clus >= 65525u && fatsz16 != 0u) || (total_clus < 65525u && root_sec == 0u))
        return false;

    fs->read_fn = read_fn;
    fs->ctx = ctx;
    fs->part_lba = part_lba;
    fs->fat_lba = part_lba + resv;
    fs->root_lba = part_lba + resv + (uint32_t)fats_total_64;
    fs->root_sectors = root_sec;
    fs->data_lba = part_lba + data_off;
    fs->sec_per_clus = spc;
    fs->total_clusters = total_clus;
    fs->is_fat32 = (fatsz16 == 0u && total_clus >= 65525u);
    fs->root_cluster = fs->is_fat32 ? esp_rd32(sec + 44u) : 0u;
    fs->cached_fat_lba = 0xFFFFFFFFu;
    if (fs->is_fat32 && (fs->root_cluster < 2u || fs->root_cluster >= total_clus + 2u))
        return false;
    return true;
}

BareEspFwStatus bare_gpu_esp_load_pak(BareEspReadSectorsFn read_fn, void *read_ctx,
                                      BareEspAllocFn alloc_fn, BareEspFreeFn free_fn,
                                      bool has_subdir, const char subdir_83[11], const char file_83[11],
                                      size_t max_ram_bytes,
                                      uint8_t **out_buf, size_t *out_bytes)
{
    if (!read_fn || !alloc_fn || !free_fn || !out_buf || !out_bytes)
        return BARE_ESP_FW_BAD_FS;
    *out_buf = NULL;
    *out_bytes = 0u;

    EspFat fs;
    if (!fat_mount_esp(read_fn, read_ctx, &fs))
        return BARE_ESP_FW_BAD_FS;

    uint32_t file_clus = 0u, file_size = 0u;
    if (has_subdir) {
        uint32_t dir_clus = 0u, dir_size = 0u;
        if (!fat_find_in_root(&fs, subdir_83, true, &dir_clus, &dir_size) || dir_clus < 2u)
            return BARE_ESP_FW_NOT_FOUND;
        if (!fat_find_in_cluster_chain(&fs, dir_clus, file_83, false, &file_clus, &file_size))
            return BARE_ESP_FW_NOT_FOUND;
    } else {
        if (!fat_find_in_root(&fs, file_83, false, &file_clus, &file_size))
            return BARE_ESP_FW_NOT_FOUND;
    }

    if (file_size < sizeof(BareGpuFwBundleHeader) || file_clus < 2u ||
        file_clus >= fs.total_clusters + 2u)
        return BARE_ESP_FW_BAD_HEADER;

    /* Peek first sector to validate BareGpuFwBundleHeader BEFORE allocating any RAM! */
    uint8_t first_sec[512];
    const uint32_t first_lba = fs.data_lba + (file_clus - 2u) * fs.sec_per_clus;
    if (!read_fn(read_ctx, first_lba, 1u, first_sec))
        return BARE_ESP_FW_IO_ERROR;

    BareGpuFwBundleHeader hdr;
    hdr.magic       = esp_rd32(first_sec + 0u);
    hdr.version     = esp_rd32(first_sec + 4u);
    hdr.total_bytes = esp_rd32(first_sec + 8u);
    hdr.entry_count = esp_rd32(first_sec + 12u);

    const size_t expected = bare_gpu_fw_bundle_bytes(&hdr);
    if (expected == 0u)
        return BARE_ESP_FW_BAD_HEADER;
    if (expected != (size_t)file_size)
        return BARE_ESP_FW_TRUNCATED;
    if (expected > max_ram_bytes || expected > BARE_GPU_FW_BUNDLE_MAX_BYTES)
        return BARE_ESP_FW_OVER_RAM_LIMIT;

    uint8_t *buf = (uint8_t *)alloc_fn(expected);
    if (!buf)
        return BARE_ESP_FW_OOM;

    /* Stream contiguous cluster runs into buf with strict bounds & cycle protection */
    const uint32_t clus_bytes = fs.sec_per_clus * 512u;
    const uint32_t max_clus = (uint32_t)((expected + clus_bytes - 1u) / clus_bytes);
    size_t copied = 0u;
    uint32_t clus = file_clus;
    uint32_t clus_seen = 0u;
    uint8_t tail_sec[512];

    while (copied < expected) {
        if (clus < 2u || clus >= fs.total_clusters + 2u || clus_seen >= max_clus) {
            free_fn(buf);
            return BARE_ESP_FW_TRUNCATED;
        }
        /* Coalesce contiguous clusters up to 32 sectors per read for fast BIOS/AHCI streaming */
        const uint32_t run_start = clus;
        uint32_t run_clus = 1u;
        uint32_t next = 0u;
        while (true) {
            if (!fat_next_cluster(&fs, clus, &next)) {
                free_fn(buf);
                return BARE_ESP_FW_IO_ERROR;
            }
            clus_seen++;
            if (copied + (size_t)run_clus * clus_bytes >= expected)
                break;
            if (next != clus + 1u || (run_clus + 1u) * fs.sec_per_clus > 32u || clus_seen >= max_clus)
                break;
            clus = next;
            run_clus++;
        }

        const uint32_t run_lba = fs.data_lba + (run_start - 2u) * fs.sec_per_clus;
        const size_t rem = expected - copied;
        const size_t run_bytes = (size_t)run_clus * clus_bytes;
        const size_t to_read = (rem < run_bytes) ? rem : run_bytes;
        const uint32_t full_secs = (uint32_t)(to_read / 512u);
        const uint32_t rem_bytes = (uint32_t)(to_read & 511u);

        if (full_secs > 0u) {
            if (!read_fn(read_ctx, run_lba, full_secs, buf + copied)) {
                free_fn(buf);
                return BARE_ESP_FW_IO_ERROR;
            }
            copied += (size_t)full_secs * 512u;
        }
        if (rem_bytes > 0u) {
            if (!read_fn(read_ctx, run_lba + full_secs, 1u, tail_sec)) {
                free_fn(buf);
                return BARE_ESP_FW_IO_ERROR;
            }
            for (uint32_t b = 0u; b < rem_bytes; ++b)
                buf[copied + b] = tail_sec[b];
            copied += rem_bytes;
        }
        clus = next;
    }

    *out_buf = buf;
    *out_bytes = expected;
    return BARE_ESP_FW_OK;
}
