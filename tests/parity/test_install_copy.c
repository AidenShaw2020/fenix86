/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hosted behavioral & negative-boundary verification of ACTIVE native/install-copy.c */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "install-copy.h"

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);

static void check(bool cond, unsigned code)
{
    if (!cond) ExitProcess(code);
}

/* 4K sector image: 512 sectors = 2 MiB (minimum valid size for BAREINS2) */
enum { TEST_SECTORS = 512u, TEST_SEC_BYTES = 4096u, TEST_DISK_BYTES = TEST_SECTORS * TEST_SEC_BYTES };

static uint8_t g_src[TEST_DISK_BYTES];
static uint8_t g_dst[TEST_DISK_BYTES];
static uint8_t g_mbr[TEST_SEC_BYTES];
static uint8_t g_buf[4u * TEST_SEC_BYTES];
static uint8_t g_ver[4u * TEST_SEC_BYTES];

typedef struct {
    uint8_t *mem;
    unsigned writes, fail_write_after, corrupt_readback_at, flushes;
} MemDisk;

static bool md_read(void *ctx, uint64_t lba, unsigned sectors, void *out_ptr)
{
    uint8_t *out = (uint8_t *)out_ptr;
    MemDisk *d = (MemDisk *)ctx;
    if (lba >= TEST_SECTORS || sectors > TEST_SECTORS - lba) return false;
    const uint8_t *src = d->mem + (size_t)lba * TEST_SEC_BYTES;
    const size_t n = (size_t)sectors * TEST_SEC_BYTES;
    for (size_t i = 0; i < n; ++i) out[i] = src[i];
    if (d->corrupt_readback_at && d->writes == d->corrupt_readback_at)
        out[0] ^= 0x55u;
    return true;
}

static bool md_write(void *ctx, uint64_t lba, unsigned sectors, const void *in_ptr)
{
    const uint8_t *in = (const uint8_t *)in_ptr;
    MemDisk *d = (MemDisk *)ctx;
    if (lba >= TEST_SECTORS || sectors > TEST_SECTORS - lba) return false;
    d->writes++;
    if (d->fail_write_after && d->writes > d->fail_write_after)
        return false;
    uint8_t *dst = d->mem + (size_t)lba * TEST_SEC_BYTES;
    const size_t n = (size_t)sectors * TEST_SEC_BYTES;
    for (size_t i = 0; i < n; ++i) dst[i] = in[i];
    return true;
}

static bool md_flush(void *ctx)
{
    ((MemDisk *)ctx)->flushes++;
    return true;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void build_valid_4k_image(InstallImage *img)
{
    for (size_t i = 0; i < sizeof(g_src); ++i) g_src[i] = 0u;
    /* LBA 0: MBR with 0xEF ESP starting at 1 MiB (LBA 256), count = 256 sectors */
    g_src[450] = 0xEFu;
    put32(g_src + 454, 256u);
    put32(g_src + 458, 256u);
    g_src[510] = 0x55u; g_src[511] = 0xAAu;
    /* LBA 256: 4K FAT BPB matching first=256, count=256 */
    uint8_t *bpb = g_src + 256u * TEST_SEC_BYTES;
    bpb[11] = (uint8_t)(TEST_SEC_BYTES & 0xFFu);
    bpb[12] = (uint8_t)(TEST_SEC_BYTES >> 8);
    put32(bpb + 28, 256u);
    put32(bpb + 32, 256u);
    bpb[510] = 0x55u; bpb[511] = 0xAAu;
    /* Non-zero payload signature at LBA 260 */
    g_src[260u * TEST_SEC_BYTES + 0] = 0x42u;
    g_src[260u * TEST_SEC_BYTES + 1] = 0x38u;
    g_src[260u * TEST_SEC_BYTES + 2] = 0x36u;

    static const char m2[8] = {'B', 'A', 'R', 'E', 'I', 'N', 'S', '2'};
    for (unsigned i = 0; i < 8u; ++i) img->magic[i] = m2[i];
    img->sectors = TEST_SECTORS;
    img->crc = ~install_crc_update(UINT32_MAX, g_src, TEST_DISK_BYTES);
}

void start(void)
{
    InstallImage img;
    build_valid_4k_image(&img);

    MemDisk src_d = {g_src, 0, 0, 0, 0};
    MemDisk dst_d = {g_dst, 0, 0, 0, 0};
    InstallIo src_io = {&src_d, md_read, NULL, NULL};
    InstallIo dst_io = {&dst_d, md_read, md_write, md_flush};

    /* 1. Negative NULL & bad chunk guards */
    check(install_sector_size(NULL) == 0u, 10);
    check(install_sector_size(&img) == TEST_SEC_BYTES, 11);
    check(!install_validate(NULL, &img, g_mbr, g_buf, 4u), 12);
    check(!install_validate(&src_io, &img, g_mbr, g_buf, 0u), 13);
    check(install_target_kind(NULL, &img, TEST_SECTORS - 1u, g_ver) == INSTALL_INELIGIBLE, 14);
    check(!install_copy(NULL, &dst_io, &img, TEST_SECTORS - 1u, INSTALL_BLANK, g_mbr, g_buf, g_ver, 4u), 15);

    /* 2. Positive install_validate + negative bad CRC */
    check(install_validate(&src_io, &img, g_mbr, g_buf, 4u), 16);
    InstallImage bad_crc = img; bad_crc.crc ^= 1u;
    check(!install_validate(&src_io, &bad_crc, g_mbr, g_buf, 4u), 17);

    /* 3. Negative non-blank disk MUST be rejected without writing a single byte */
    for (size_t i = 0; i < sizeof(g_dst); ++i) g_dst[i] = 0u;
    g_dst[100] = 0x99u;
    check(install_target_kind(&dst_io, &img, TEST_SECTORS - 1u, g_ver) == INSTALL_INELIGIBLE, 18);
    check(!install_copy(&src_io, &dst_io, &img, TEST_SECTORS - 1u, INSTALL_BLANK, g_mbr, g_buf, g_ver, 4u), 19);
    check(dst_d.writes == 0u, 20);

    /* 4. Simulated power-loss after marker + 1 data write -> MUST be INSTALL_RESUME and complete cleanly! */
    for (size_t i = 0; i < sizeof(g_dst); ++i) g_dst[i] = 0u;
    dst_d = (MemDisk){g_dst, 0, 2u, 0, 0}; /* Fail after 2 writes (marker + first non-zero chunk) */
    check(install_target_kind(&dst_io, &img, TEST_SECTORS - 1u, g_ver) == INSTALL_BLANK, 21);
    check(!install_copy(&src_io, &dst_io, &img, TEST_SECTORS - 1u, INSTALL_BLANK, g_mbr, g_buf, g_ver, 4u), 22);
    /* Verify unbootable BAREWRK1 progress marker is in LBA 0 (NOT bootable 0x55AA MBR!) */
    check(g_dst[0] == 'B' && g_dst[4] == 'W' && g_dst[510] == 0u, 23);
    check(install_target_kind(&dst_io, &img, TEST_SECTORS - 1u, g_ver) == INSTALL_RESUME, 24);

    /* Negative: corrupt partial sector during resume MUST fail closed! */
    g_dst[10u * TEST_SEC_BYTES] = 0xEEu;
    dst_d = (MemDisk){g_dst, 0, 0, 0, 0};
    check(!install_copy(&src_io, &dst_io, &img, TEST_SECTORS - 1u, INSTALL_RESUME, g_mbr, g_buf, g_ver, 4u), 25);
    g_dst[10u * TEST_SEC_BYTES] = 0u;

    /* Positive resume completion -> final bootable MBR & exact full image match */
    dst_d = (MemDisk){g_dst, 0, 0, 0, 0};
    check(install_copy(&src_io, &dst_io, &img, TEST_SECTORS - 1u, INSTALL_RESUME, g_mbr, g_buf, g_ver, 4u), 26);
    check(g_dst[510] == 0x55u && g_dst[511] == 0xAAu && dst_d.flushes >= 2u, 27);
    for (size_t i = 0; i < sizeof(g_src); ++i) check(g_dst[i] == g_src[i], 28);

    /* 5. Negative readback mismatch during write MUST abort before installing bootable MBR */
    for (size_t i = 0; i < sizeof(g_dst); ++i) g_dst[i] = 0u;
    dst_d = (MemDisk){g_dst, 0, 0, 2u, 0};
    check(!install_copy(&src_io, &dst_io, &img, TEST_SECTORS - 1u, INSTALL_BLANK, g_mbr, g_buf, g_ver, 4u), 29);
    check(g_dst[0] == 'B' && g_dst[510] == 0u, 30);

    ExitProcess(0);
}
