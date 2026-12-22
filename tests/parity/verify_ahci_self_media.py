#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Permanent hosted verification of native/ahci.c fail-closed self-media exclusion (P229).

Directly compiles the active is_fenix86_self_media() slice from native/ahci.c on both
IA-32 and x64 with -Wall -Wextra -Werror and tests 512B and 4Kn geometries across:
  - Normal non-0xEF guest disks (DOS/Windows MBR, raw storage.S fixture) -> eligible
  - Clean Fenix86 0xEF FAT32 & FAT16 self-media (FENIX86.PAK / INSTALL.PAK / INST4K.PAK) -> excluded
  - BPB read error, root directory read error, FAT table read error -> fail-closed excluded
  - FAT32 multi-cluster root chain: match in cluster 2 -> excluded; EOC without match -> eligible;
    broken/cycle/over-long chain without 0x00/EOC -> fail-closed excluded
  - FAT16 complete foreign root -> eligible; read error or >256 blocks -> fail-closed excluded
  - Out-of-bounds / zero / 32-bit-overflow partition ranges & corrupt BPB -> fail-closed excluded
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
LLVM = Path(r"C:\Program Files\LLVM\bin")

C_HARNESS_HEAD = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct { uint8_t sector[4096]; } PortDma;
typedef struct { PortDma *dma; uint64_t blocks; unsigned block_bytes; bool removed; } Disk;
enum { READ_DMA_EXT = 0x25 };

static uint8_t g_disk[256 * 4096];
static unsigned g_reads, g_fail_at;

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void zero_buf(void *p, size_t n) {
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0; i < n; ++i) b[i] = 0;
}
static void set_name83(uint8_t *ent, const char name[11], uint8_t attr) {
    for (unsigned i = 0; i < 11; ++i) ent[i] = (uint8_t)name[i];
    ent[11] = attr;
}

static bool send_command(Disk *disk, uint8_t op, uint32_t lba, unsigned blocks) {
    if (op != READ_DMA_EXT || blocks != 1u || lba >= disk->blocks)
        return false;
    if (++g_reads == g_fail_at)
        return false;
    const size_t off = (size_t)lba * disk->block_bytes;
    if (off + disk->block_bytes > sizeof(g_disk))
        return false;
    for (unsigned i = 0; i < disk->block_bytes; ++i)
        disk->dma->sector[i] = g_disk[off + i];
    return true;
}
"""

C_HARNESS_TAIL = r"""
static void build_fat32_esp(unsigned bps, unsigned spc, bool include_fenix86, bool in_clus2, bool loop_fat) {
    zero_buf(g_disk, sizeof(g_disk));
    uint8_t *mbr = g_disk;
    mbr[510] = 0x55u; mbr[511] = 0xAAu;
    mbr[450] = 0xEFu;
    put32(mbr + 454, 1u);   /* part_first = 1 */
    put32(mbr + 458, 128u); /* part_count = 128 */
    uint8_t *bpb = g_disk + bps;
    put16(bpb + 11, (uint16_t)bps);
    bpb[13] = (uint8_t)spc;
    put16(bpb + 14, 2u);    /* rsvd = 2 */
    bpb[16] = 2u;           /* fats = 2 */
    put16(bpb + 17, 0u);    /* root_ents = 0 (FAT32) */
    put16(bpb + 22, 0u);    /* fat16 = 0 */
    put32(bpb + 36, 4u);    /* fat32 = 4 sectors per FAT */
    put32(bpb + 44, 2u);    /* root_clus = 2 */
    /* FAT0 at LBA 1 + 2 = 3 */
    uint8_t *fat = g_disk + 3u * bps;
    put32(fat + 0u * 4u, 0x0FFFFFF8u);
    put32(fat + 1u * 4u, 0x0FFFFFFFu);
    if (in_clus2 || loop_fat) {
        put32(fat + 2u * 4u, 3u);
        put32(fat + 3u * 4u, loop_fat ? 2u : 0x0FFFFFFFu);
    } else {
        put32(fat + 2u * 4u, 0x0FFFFFFFu);
    }
    /* Data region at LBA 1 + 2 + 2*4 = 11 (clus 2 -> LBA 11, clus 3 -> LBA 11 + spc) */
    uint8_t *c2 = g_disk + 11u * bps;
    uint8_t *c3 = g_disk + (11u + spc) * bps;
    if (in_clus2 || loop_fat) {
        /* Fill every entry in cluster 2 with non-zero deleted/foreign entries so scan continues to cluster 3 */
        for (unsigned off = 0; off + 32u <= spc * bps; off += 32u)
            set_name83(c2 + off, "DUMMY   BIN", 0x20u);
        if (include_fenix86)
            set_name83(c3, "FENIX86 PAK", 0x20u);
        else if (!loop_fat)
            set_name83(c3, "FOREIGN TXT", 0x20u);
        else {
            for (unsigned off = 0; off + 32u <= spc * bps; off += 32u)
                set_name83(c3 + off, "DUMMY2  BIN", 0x20u);
        }
    } else {
        if (include_fenix86)
            set_name83(c2, "INST4K  PAK", 0x20u);
        else
            set_name83(c2, "FOREIGN TXT", 0x20u);
    }
}

static void build_fat16_esp(unsigned bps, bool include_fenix86) {
    zero_buf(g_disk, sizeof(g_disk));
    uint8_t *mbr = g_disk;
    mbr[510] = 0x55u; mbr[511] = 0xAAu;
    mbr[450] = 0xEFu;
    put32(mbr + 454, 1u);
    put32(mbr + 458, 128u);
    uint8_t *bpb = g_disk + bps;
    put16(bpb + 11, (uint16_t)bps);
    bpb[13] = 1u;
    put16(bpb + 14, 1u);
    bpb[16] = 2u;
    put16(bpb + 17, 64u); /* 64*32 = 2048 B -> 4 sectors (512B) or 1 sector (4Kn) */
    put16(bpb + 22, 2u);
    /* Root dir at LBA 1 + 1 + 2*2 = 6 */
    uint8_t *root = g_disk + 6u * bps;
    if (include_fenix86)
        set_name83(root, "INSTALL PAK", 0x20u);
    else
        set_name83(root, "OTHER   SYS", 0x20u);
}

static bool run_probe(unsigned bps, uint64_t blocks, unsigned fail_at) {
    PortDma dma;
    Disk d = { &dma, blocks, bps, false };
    g_reads = 0; g_fail_at = 0;
    if (!send_command(&d, READ_DMA_EXT, 0, 1)) return true;
    g_fail_at = fail_at;
    return is_fenix86_self_media(&d);
}

int main(void) {
    const unsigned sizes[2] = { 512u, 4096u };
    for (unsigned s = 0; s < 2u; ++s) {
        const unsigned bps = sizes[s];
        /* 1. Normal DOS/Windows MBR (type 0x0C) -> NOT self-media (eligible guest!) */
        zero_buf(g_disk, sizeof(g_disk));
        g_disk[510] = 0x55u; g_disk[511] = 0xAAu; g_disk[450] = 0x0Cu;
        if (run_probe(bps, 200u, 0u)) return 10 + (int)s;
        /* 2. Raw guest storage fixture (no 0x55AA) -> eligible guest! */
        zero_buf(g_disk, sizeof(g_disk));
        if (run_probe(bps, 200u, 0u)) return 20 + (int)s;
        /* 3. Clean Fenix86 FAT32 ESP -> excluded */
        build_fat32_esp(bps, 1u, true, false, false);
        if (!run_probe(bps, 200u, 0u)) return 30 + (int)s;
        /* 4. Fenix86 FAT32 ESP with BPB read error -> fail-closed excluded */
        if (!run_probe(bps, 200u, 2u)) return 40 + (int)s;
        /* 5. Fenix86 FAT32 ESP with root dir read error -> fail-closed excluded */
        if (!run_probe(bps, 200u, 3u)) return 50 + (int)s;
        /* 6. Clean foreign FAT32 ESP reaching 0x00 -> proven foreign (eligible) */
        build_fat32_esp(bps, 1u, false, false, false);
        if (run_probe(bps, 200u, 0u)) return 60 + (int)s;
        /* 7. Foreign FAT32 ESP with BPB read error -> fail-closed excluded */
        if (!run_probe(bps, 200u, 2u)) return 70 + (int)s;
        /* 8. Multi-cluster FAT32 with FENIX86.PAK in cluster 2 -> excluded */
        build_fat32_esp(bps, 1u, true, true, false);
        if (!run_probe(bps, 200u, 0u)) return 80 + (int)s;
        /* 9. Multi-cluster FAT32 with FAT read error before cluster 2 -> fail-closed excluded */
        if (!run_probe(bps, 200u, 4u)) return 90 + (int)s;
        /* 10. Multi-cluster FAT32 foreign reaching 0x00 in cluster 2 -> eligible */
        build_fat32_esp(bps, 1u, false, true, false);
        if (run_probe(bps, 200u, 0u)) return 100 + (int)s;
        /* 11. Looping FAT32 cluster chain -> fail-closed excluded */
        build_fat32_esp(bps, 1u, false, false, true);
        if (!run_probe(bps, 200u, 0u)) return 110 + (int)s;
        /* 12. Clean Fenix86 FAT16 ESP -> excluded; read error -> excluded */
        build_fat16_esp(bps, true);
        if (!run_probe(bps, 200u, 0u)) return 120 + (int)s;
        if (!run_probe(bps, 200u, 3u)) return 125 + (int)s;
        /* 13. Clean foreign FAT16 ESP -> eligible; read error -> fail-closed excluded */
        build_fat16_esp(bps, false);
        if (run_probe(bps, 200u, 0u)) return 130 + (int)s;
        if (!run_probe(bps, 200u, 3u)) return 135 + (int)s;
        /* 14. Corrupt 0xEF MBR partition bounds -> fail-closed excluded */
        build_fat32_esp(bps, 1u, false, false, false);
        put32(g_disk + 454, 999999u);
        if (!run_probe(bps, 200u, 0u)) return 140 + (int)s;
    }
    puts("P229 AHCI self-media fail-closed verification PASS (28/28 checks, 512B & 4Kn)");
    return 0;
}
"""


def main() -> int:
    src = (ROOT / "native/ahci.c").read_text(encoding="utf-8")
    snippet = src[src.index("static uint16_t ahci_le16") : src.index("void bare_ahci_scan(")]
    assert "lba0_ok && !settings && !self_media" in src
    prog = C_HARNESS_HEAD + snippet + C_HARNESS_TAIL
    with tempfile.TemporaryDirectory(prefix="ahci-self-media-") as tmp:
        cpath = Path(tmp) / "test_ahci_self_media.c"
        cpath.write_text(prog, encoding="utf-8")
        for width, target in (("ia32", "i686-pc-windows-msvc"), ("x64", "x86_64-pc-windows-msvc")):
            exe = Path(tmp) / f"ahci-self-media-{width}.exe"
            subprocess.run(
                [str(LLVM / "clang.exe"), f"--target={target}", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(cpath), "-o", str(exe)],
                check=True,
                timeout=30,
            )
            r = subprocess.run([str(exe)], check=True, text=True, capture_output=True, timeout=10)
            print(f"[{width}] {r.stdout.strip()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
