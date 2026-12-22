/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Independent behavioral & negative tests for ACTIVE native/media.c (IA-32 & x64). */
#include "media.h"
#include "ata.h"
#include "ff.h"
#include "floppy_host.h"
#include "payload.h"
#include "settings.h"
#include "storage_pci.h"
#include "usb_storage.h"
#include <stdint.h>
#include <stddef.h>
#include <string.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);

void *memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = (uint8_t)c;
    return dst;
}
void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}
int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i) if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}
int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}
int strncmp(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i] || !a[i]) return (int)(uint8_t)a[i] - (int)(uint8_t)b[i];
    }
    return 0;
}

#if defined(__i386__)
uint64_t __udivdi3(uint64_t n, uint64_t d)
{
    uint64_t q = 0, r = 0;
    if (!d) return 0;
    for (int i = 63; i >= 0; --i) {
        r = (r << 1) | ((n >> i) & 1u);
        if (r >= d) { r -= d; q |= (uint64_t)1u << i; }
    }
    return q;
}
uint64_t __umoddi3(uint64_t n, uint64_t d)
{
    return d ? n - __udivdi3(n, d) * d : 0;
}
#endif

/* Minimal stubs for native/media.c */
void *malloc(size_t n) { (void)n; return NULL; }
int snprintf(char *dst, size_t n, const char *fmt, ...)
{
    (void)fmt;
    if (n) dst[0] = 0;
    return 0;
}
bool bare_ata_next_native(BareAta *a, unsigned *cursor) { (void)a; (void)cursor; return false; }
uint32_t bare_image_open(unsigned slot, unsigned i) { (void)slot; (void)i; return 0; }
void bare_image_close(unsigned slot) { (void)slot; }
bool bare_image_read(unsigned slot, uint32_t off, void *b, unsigned n)
{ (void)slot; (void)off; (void)b; (void)n; return false; }
bool bare_ata_open_primary_master(BareAta *ata) { (void)ata; return false; }
const char *bare_ahci_identify_status(void) { return ""; }
void *calloc(size_t n, size_t size) { (void)n; (void)size; return NULL; }
void free(void *p) { (void)p; }
void bare_serial(const char *s) { (void)s; }
bool bare_settings_reserved(unsigned s) { (void)s; return false; }
bool bare_ata_open(BareAta *a, unsigned s) { (void)a; (void)s; return false; }
bool bare_ata_read(const BareAta *a, uint32_t l, uint8_t *d) { (void)a; (void)l; (void)d; return false; }
bool bare_ata_read_run(const BareAta *a, uint32_t l, unsigned n, uint8_t *d) { (void)a; (void)l; (void)n; (void)d; return false; }
bool bare_ata_write(const BareAta *a, uint32_t l, const uint8_t *d) { (void)a; (void)l; (void)d; return false; }
bool bare_ata_s3_save(const BareAta *a, bool p, uint8_t d[32]) { (void)a; (void)p; (void)d; return false; }
bool bare_ata_s3_restore(BareAta *a, const uint8_t d[32]) { (void)a; (void)d; return false; }
bool bare_atapi_open(BareAta *a) { (void)a; return false; }
bool bare_atapi_read(const BareAta *a, uint32_t l, uint8_t *d) { (void)a; (void)l; (void)d; return false; }
bool bare_atapi_s3_probe(BareAta *a, uint64_t s, uint8_t d[32]) { (void)a; (void)s; (void)d; return false; }
uint64_t bare_ahci_size(void) { return 0; }
static bool emmc_permanent, reject_write;
static unsigned emmc_writes;
static uint8_t last_sector[512];
uint64_t bare_emmc_open(uintptr_t base, bool persistent) {
    emmc_permanent = persistent;
    return base == 4096 ? 1048576 : 0;
}
bool bare_emmc_write(uint32_t l, const uint8_t *o) {
    if (!emmc_permanent || l != 2047) ExitProcess(45);
    if (reject_write) return false;
    ++emmc_writes;
    memcpy(last_sector, o, 512);
    return true;
}
static unsigned emmc_reads;
bool bare_emmc_read(uint32_t l, unsigned s, uint8_t *o) {
    if (l >= 2048 || s > 2048 - l) return false;
    ++emmc_reads;
    memset(o, 0x55, s * 512u);
    if (emmc_writes && l + s == 2048) memcpy(o + (s - 1) * 512u, last_sector, 512);
    return true;
}
bool bare_ahci_read(uint32_t l, unsigned s, uint8_t *o) { (void)l; (void)s; (void)o; return false; }
bool bare_ahci_write(uint32_t l, const uint8_t *i) { (void)l; (void)i; return false; }
bool bare_ahci_write_batch(uint32_t l, unsigned n, const uint8_t *i)
{ (void)l; (void)n; (void)i; return false; }
unsigned bare_ahci_block_bytes(void) { return 512; }
uint64_t bare_ahci_games_size(void) { return 0; }
bool bare_ahci_games_read(uint32_t l, unsigned s, uint8_t *o) { (void)l; (void)s; (void)o; return false; }
uint32_t bare_ahci_optical_open(void) { return 0; }
bool bare_ahci_optical_read(uint32_t l, uint8_t *o) { (void)l; (void)o; return false; }
uint64_t bare_nvme_size(void) { return 0; }
bool bare_nvme_read(uint32_t l, unsigned s, uint8_t *o) { (void)l; (void)s; (void)o; return false; }
bool bare_nvme_write(uint32_t l, const uint8_t *i) { (void)l; (void)i; return false; }
unsigned bare_nvme_block_bytes(void) { return 512; }
uint64_t bare_nvme_games_size(void) { return 0; }
bool bare_nvme_games_read(uint32_t l, unsigned s, uint8_t *o) { (void)l; (void)s; (void)o; return false; }
uint64_t bare_usb_storage_open(bool h, bool f) { (void)h; (void)f; return 0; }
bool bare_usb_storage_read(uint32_t l, unsigned s, uint8_t *o) { (void)l; (void)s; (void)o; return false; }
bool bare_usb_storage_write(uint32_t l, const uint8_t *i) { (void)l; (void)i; return false; }
unsigned bare_usb_storage_block_bytes(void) { return 512; }
uint64_t bare_usb_optical_open(bool h) { (void)h; return 0; }
bool bare_usb_optical_ready(void) { return false; }
bool bare_usb_optical_read(uint32_t l, uint8_t *o) { (void)l; (void)o; return false; }
BareUsbOpticalCache bare_usb_optical_cache_revalidate(void) { return BARE_USB_OPTICAL_CACHE_LOST; }
unsigned bare_usb_floppy_open(bool h, uint8_t **img) { (void)h; (void)img; return 0; }
void bare_usb_floppy_close(void) {}
bool bare_usb_floppy_ready(void) { return false; }
unsigned bare_fdc_open(void) { return 0; }
void bare_fdc_close(void) {}
bool bare_fdc_ready(void) { return false; }
bool bare_fdc_read(unsigned l, unsigned c, uint8_t *o) { (void)l; (void)c; (void)o; return false; }
BareFdcWrite bare_fdc_write(unsigned l, const uint8_t i[512]) { (void)l; (void)i; return BARE_FDC_WRITE_ERROR; }

static void fail(unsigned code) { ExitProcess(code); }

static BareBoot g_boot;
static uint8_t g_ram_disk[4096];

static uint8_t g_backing_4k[8192];
static unsigned g_fetch_calls;
static bool mock_fetch_4k(uint32_t block, unsigned blocks, void *output)
{
    ++g_fetch_calls;
    if (block + blocks > 2) return false;
    memcpy(output, g_backing_4k + block * 4096u, blocks * 4096u);
    return true;
}

void start(void)
{
    /* 1. Persistent identity tests */
    if (bare_storage_persistent_identity(NULL, 512, 4096)) fail(10);
    static uint8_t footer[4096];
    memset(footer, 0, sizeof(footer));
    memcpy(footer, "BARE86-DISK1", 12);
    uint64_t dbytes = 1048576;
    uint32_t bbytes = 4096;
    memcpy(footer + 16, &dbytes, 8);
    memcpy(footer + 24, &bbytes, 4);
    if (!bare_storage_persistent_identity(footer, 4096, dbytes)) fail(11);
    if (bare_storage_persistent_identity(footer, 512, dbytes)) fail(12);
    footer[4095] = 1; /* nonzero tail must be rejected */
    if (bare_storage_persistent_identity(footer, 4096, dbytes)) fail(13);

    /* 2. bare_media_init NULL & overflow reject */
    if (bare_media_init(NULL)) fail(14);
    memset(&g_boot, 0, sizeof(g_boot));
    g_boot.disk_overlay_mib = 0x200000u; /* > UINT32_MAX / 2048 -> must fail closed */
    if (bare_media_init(&g_boot)) fail(15);

    /* Persistent guest block I/O must preserve adjacent bytes at EOF,
     * clip requests to the partition, and report a failed write. */
    {
        g_boot.emmc_guest = true;
        g_boot.firmware = BARE_UEFI;
        g_boot.emmc_base = 4096;
        g_boot.disk_overlay_mib = 0;
        g_boot.persistent_disk = true;
        FIL drive;
        UINT n;
        uint8_t pair[2];
        if (!bare_media_init(&g_boot) ||
            f_open(&drive, "386/guest.img", FA_READ | FA_WRITE) != FR_OK) fail(46);
        if (f_lseek(&drive, 1048575) || f_write(&drive, "AB", 2, &n) ||
            n != 1 || emmc_writes != 1 || last_sector[511] != 'A') fail(47);
        for (unsigned i = 0; i < 511; ++i) if (last_sector[i] != 0x55) fail(48);
        if (f_lseek(&drive, 1048574) || f_read(&drive, pair, 2, &n) ||
            n != 2 || pair[0] != 0x55 || pair[1] != 'A') fail(49);
        reject_write = true;
        if (f_lseek(&drive, 1048575) || f_write(&drive, "C", 1, &n) != FR_DISK_ERR ||
            n || emmc_writes != 1 || f_close(&drive)) fail(50);
    }

    /* Default eMMC mode stores guest writes exclusively in RAM. */
    {
        static _Alignas(16) uint8_t arena[2 * 1024 * 1024];
        g_boot.emmc_guest = true;
        g_boot.firmware = BARE_UEFI;
        g_boot.emmc_base = 4096;
        g_boot.disk_overlay_mib = 1;
        g_boot.disk_overlay[0] = (BareSpan){(uintptr_t)arena, sizeof(arena)};
        g_boot.persistent_disk = true;
        if (bare_media_init(&g_boot)) fail(38);
        g_boot.persistent_disk = false;
        if (!bare_media_init(&g_boot)) fail(39);
        FIL drive;
        UINT n;
        uint8_t pair[2] = {0};
        if (f_open(&drive, "386/guest.img", FA_READ | FA_WRITE) != FR_OK) fail(40);
        if (f_write(&drive, "X", 1, &n) != FR_OK || n != 1 || !emmc_reads) fail(41);
        unsigned previous = emmc_reads;
        if (f_lseek(&drive, 0) != FR_OK || f_read(&drive, pair, 2, &n) != FR_OK ||
            n != 2 || pair[0] != 'X' || pair[1] != 0x55 || emmc_reads != previous) fail(42);
        if (!bare_emmc_read(0, 1, arena + sizeof(arena) - 512) || arena[sizeof(arena)-512] != 0x55) fail(43);
        if (f_close(&drive) != FR_OK) fail(44);
    }

    /* 3. Valid RAM disk init + FatFs f_open/f_write/f_read/f_lseek/f_sync/f_close + NULL guards */
    memset(&g_boot, 0, sizeof(g_boot));
    g_boot.disk.base = (uint64_t)(uintptr_t)g_ram_disk;
    g_boot.disk.size = sizeof(g_ram_disk);
    if (!bare_media_init(&g_boot)) fail(16);

    FIL f;
    UINT done = 0;
    if (f_open(NULL, "386/guest.img", FA_READ) != FR_INVALID_PARAMETER) fail(17);
    if (f_open(&f, NULL, FA_READ) != FR_INVALID_PARAMETER) fail(18);
    if (f_close(NULL) != FR_INVALID_OBJECT) fail(19);
    if (f_lseek(NULL, 0) != FR_INVALID_OBJECT) fail(20);
    if (f_sync(NULL) != FR_INVALID_OBJECT) fail(21);
    if (f_read(&f, NULL, 10, NULL) != FR_INVALID_PARAMETER) fail(22);
    if (f_write(&f, NULL, 10, NULL) != FR_INVALID_PARAMETER) fail(23);

    if (f_open(&f, "386/guest.img", FA_READ | FA_WRITE) != FR_OK) fail(24);
    if (f_read(&f, NULL, 16, &done) != FR_INVALID_PARAMETER) fail(25);
    if (f_write(&f, NULL, 16, &done) != FR_INVALID_PARAMETER) fail(26);

    static const uint8_t pat[17] = "FENIX86-MEDIA-OK!";
    if (f_write(&f, pat, 16, &done) != FR_OK || done != 16) fail(27);
    if (f_lseek(&f, 0) != FR_OK) fail(28);
    uint8_t out[16] = {0};
    if (f_read(&f, out, 16, &done) != FR_OK || done != 16 || memcmp(out, pat, 16) != 0) fail(29);
    if (f_sync(&f) != FR_OK) fail(30);
    if (f_close(&f) != FR_OK) fail(31);

    /* 4. bare_storage_read_page 4Kn caching & boundary check */
    for (unsigned i = 0; i < sizeof(g_backing_4k); ++i) g_backing_4k[i] = (uint8_t)(i * 7u + 3u);
    static uint8_t cache_buf[4096], sec[512];
    BareStoragePage page = {
        .size = sizeof(g_backing_4k), .data = cache_buf,
        .block_bytes = 4096, .buffer_bytes = 4096, .fetch = mock_fetch_4k,
    };
    g_fetch_calls = 0;
    if (!bare_storage_read_page(&page, 1, 1, sec)) fail(32);
    if (g_fetch_calls != 1 || memcmp(sec, g_backing_4k + 512, 512) != 0) fail(33);
    /* Second read inside same 4K block must hit cache (g_fetch_calls stays 1) */
    if (!bare_storage_read_page(&page, 7, 1, sec)) fail(34);
    if (g_fetch_calls != 1 || memcmp(sec, g_backing_4k + 3584, 512) != 0) fail(35);
    /* Out-of-bounds LBA must fail */
    if (bare_storage_read_page(&page, 16, 1, sec)) fail(36);
    if (bare_storage_read_page(NULL, 0, 1, sec)) fail(37);

    ExitProcess(0);
}
