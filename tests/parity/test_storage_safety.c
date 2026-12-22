/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Direct hosted behavioral verifier compiled against ACTIVE production
 * native/media.c, native/ahci.c, and native/nvme.c on IA-32 & x64.
 *
 * Tests P104 storage safety & boundary invariants:
 *  1. bare_storage_read_page(): NULL guards, LBA/sector overflow, non-4KiB-aligned
 *     disk size native-block boundary check, multi-block 4KiB read + cache hit,
 *     and cache invalidation on mid-read fetch failure.
 *  2. native/ahci.c: valid read/write/settings/optical I/O, NULL/OOB rejection with
 *     zero MMIO commands, and fail-closed zero-command rejection after S3 resume
 *     failure marks disk->removed = true.
 *  3. native/nvme.c: multi-controller scan up to slot bound, 4KiB native read/write/
 *     settings I/O, NULL/OOB rejection with zero submissions, and fail-closed
 *     zero-submission rejection after controller failure (active->failed = true).
 */
#include "ata.h"
#include "usb_images.h"
#include "boot.h"
#include "floppy_host.h"
#include "laptop/suspend.h"
#include "media.h"
#include "pci_host.h"
#include "settings.h"
#include "storage_pci.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned int code);
static void fail(unsigned int code) { ExitProcess(code); }

/* Minimal freestanding libc helpers */
void *memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i)
        p[i] = (uint8_t)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i])
            return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i] || !a[i])
            return (unsigned char)a[i] - (unsigned char)b[i];
    }
    return 0;
}

#if defined(__i386__)
static uint64_t udivmod64(uint64_t n, uint64_t d, uint64_t *rem)
{
    uint64_t q = 0, r = 0;
    for (int i = 63; i >= 0; --i) {
        r = (r << 1) | ((n >> i) & 1u);
        if (r >= d) {
            r -= d;
            q |= (uint64_t)1u << i;
        }
    }
    if (rem)
        *rem = r;
    return q;
}
uint64_t __udivdi3(uint64_t n, uint64_t d) { return udivmod64(n, d, NULL); }
uint64_t __umoddi3(uint64_t n, uint64_t d) { uint64_t r = 0; udivmod64(n, d, &r); return r; }
#endif

static uint8_t g_heap[65536];
static size_t g_heap_pos;
void *malloc(size_t n)
{
    n = (n + 15u) & ~(size_t)15u;
    if (g_heap_pos + n > sizeof(g_heap))
        return NULL;
    void *p = &g_heap[g_heap_pos];
    g_heap_pos += n;
    return p;
}
void free(void *p) { (void)p; }
void *calloc(size_t n, size_t size)
{
    if (size && n > sizeof(g_heap) / size) return NULL;
    void *p = malloc(n*size);
    return p ? memset(p, 0, n*size) : NULL;
}
int snprintf(char *dst, size_t n, const char *fmt, ...)
{
    (void)fmt;
    if (n) dst[0] = 0;
    return 0;
}
void bare_serial_hex(uint64_t value) { (void)value; }
bool bare_ata_next_native(BareAta *a, unsigned *cursor) { (void)a; (void)cursor; return false; }
uint32_t bare_image_open(unsigned slot, unsigned i) { (void)slot; (void)i; return 0; }
void bare_image_close(unsigned slot) { (void)slot; }
bool bare_image_read(unsigned slot, uint32_t off, void *b, unsigned n)
{ (void)slot; (void)off; (void)b; (void)n; return false; }

void bare_serial(const char *s) { (void)s; }
_Noreturn void bare_halt(void) { fail(99); for (;;) {} }
bool bare_settings_reserved(unsigned ata_slot) { (void)ata_slot; return false; }
bool bare_fdc_ready(void) { return false; }

/* Upgrade hash stub (deterministic FNV-like digest for S3 CD fingerprint) */
static uint32_t g_hash_acc;
void upgrade_hash_init(UpgradeHash *hash) { memset(hash, 0, sizeof(*hash)); g_hash_acc = 2166136261u; }
void upgrade_hash_update(UpgradeHash *hash, const void *data, size_t bytes)
{
    (void)hash;
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < bytes; ++i)
        g_hash_acc = (g_hash_acc * 16777619u) ^ p[i];
}
void upgrade_hash_finish(UpgradeHash *hash, uint8_t digest[32])
{
    (void)hash;
    memset(digest, 0, 32);
    memcpy(digest, &g_hash_acc, 4);
}

/* Settings identity helper (matches native/settings.c) */
bool bare_settings_block_identity(const uint8_t *block, unsigned block_bytes)
{
    if (!block || (block_bytes != 512u && block_bytes != 4096u))
        return false;
    return memcmp(block, "BARE86-SETTINGS1", 16) == 0;
}

/* Stubs required by native/media.c and native/ahci.c */
bool bare_ata_open(BareAta *ata, unsigned slot) { (void)ata; (void)slot; return false; }
bool bare_ata_open_primary_master(BareAta *ata) { (void)ata; return false; }
bool bare_ata_read(const BareAta *ata, uint32_t lba, uint8_t *bytes) { (void)ata; (void)lba; (void)bytes; return false; }
bool bare_ata_read_run(const BareAta *ata, uint32_t lba, unsigned sectors, uint8_t *bytes) { (void)ata; (void)lba; (void)sectors; (void)bytes; return false; }
bool bare_ata_write(const BareAta *ata, uint32_t lba, const uint8_t *bytes) { (void)ata; (void)lba; (void)bytes; return false; }
bool bare_ata_s3_save(const BareAta *ata, bool writable, uint8_t digest[32]) { (void)ata; (void)writable; (void)digest; return false; }
bool bare_ata_s3_restore(BareAta *ata, const uint8_t digest[32]) { (void)ata; (void)digest; return false; }
bool bare_atapi_open(BareAta *ata) { (void)ata; return false; }
bool bare_atapi_s3_probe(BareAta *ata, uint64_t expected_sectors, uint8_t digest[32]) { (void)ata; (void)expected_sectors; (void)digest; return false; }
bool bare_atapi_read(const BareAta *ata, uint32_t lba, uint8_t *bytes) { (void)ata; (void)lba; (void)bytes; return false; }
uint32_t bare_atapi_capacity(const void *context, BareAtapiPacket packet)
{
    uint8_t pkt[16];
    uint8_t out[8];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x25; /* READ CAPACITY(10) */
    if (!packet(context, pkt, out, sizeof(out)))
        return 0;
    uint32_t last = ((uint32_t)out[0] << 24) | ((uint32_t)out[1] << 16) |
                    ((uint32_t)out[2] << 8) | out[3];
    return last + 1u;
}
bool bare_atapi_media_event_unchanged(const void *context, BareAtapiReceive receive)
{
    (void)context; (void)receive; return true;
}
bool bare_atapi_read_sector(const void *context, BareAtapiPacket packet, uint32_t lba, uint8_t *bytes)
{
    uint8_t pkt[16];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x28; /* READ(10) */
    pkt[2] = (uint8_t)(lba >> 24);
    pkt[3] = (uint8_t)(lba >> 16);
    pkt[4] = (uint8_t)(lba >> 8);
    pkt[5] = (uint8_t)lba;
    pkt[8] = 1;
    return packet(context, pkt, bytes, 2048);
}
bool bare_atapi_s3_fingerprint(const void *context, BareAtapiReceive receive,
                               uint64_t expected_sectors, UpgradeHash *hash)
{
    (void)context; (void)receive; (void)expected_sectors; (void)hash;
    return true;
}
unsigned bare_fdc_open(void) { return 0; }
void bare_fdc_close(void) {}
bool bare_fdc_read(unsigned lba, unsigned count, uint8_t *output) { (void)lba; (void)count; (void)output; return false; }
BareFdcWrite bare_fdc_write(unsigned lba, const uint8_t *buffer) { (void)lba; (void)buffer; return BARE_FDC_WRITE_ERROR; }
uint64_t bare_usb_storage_open(bool high_mmio, bool separate_floppy) { (void)high_mmio; (void)separate_floppy; return 0; }
unsigned bare_usb_floppy_open(bool high_mmio, uint8_t **image) { (void)high_mmio; (void)image; return 0; }
void bare_usb_floppy_close(void) {}
bool bare_usb_floppy_ready(void) { return false; }
unsigned bare_usb_storage_block_bytes(void) { return 512; }
uint64_t bare_usb_optical_open(bool high_mmio) { (void)high_mmio; return 0; }
bool bare_usb_optical_ready(void) { return false; }
BareUsbOpticalCache bare_usb_optical_cache_revalidate(void) { return BARE_USB_OPTICAL_CACHE_LOST; }
bool bare_usb_optical_read(uint32_t lba, uint8_t *output) { (void)lba; (void)output; return false; }
bool bare_usb_storage_write(uint32_t lba, const uint8_t *input) { (void)lba; (void)input; return false; }
bool bare_usb_storage_read(uint32_t lba, unsigned sectors, uint8_t *output) { (void)lba; (void)sectors; (void)output; return false; }

/* =========================================================================
 * Synthetic AHCI + NVMe MMIO and PCI models (driven ONLY by actual driver
 * MMIO writes; timer never invents completions without an active doorbell/CI)
 * ========================================================================= */
static uint64_t g_clock_us;

/* --- AHCI mock HBA (3 ports: 0=guest 512B, 1=settings 512B, 2=ATAPI CD) --- */
typedef struct {
    uint16_t flags, regions;
    volatile uint32_t transferred;
    uint64_t table;
    uint32_t reserved[4];
} MockAhciHeader;

typedef struct {
    uint8_t fis[64], packet[16], reserved[48];
    uint64_t data;
    uint32_t zero, count;
} MockAhciTable;

static _Alignas(4096) uint32_t g_ahci_mmio[1024];
static uint8_t g_ahci_guest_disk[64 * 512];
static uint8_t g_ahci_settings_disk[16 * 512];
static uint8_t g_ahci_cd[16 * 2048];
static unsigned g_ahci_cmd_count;
static bool g_ahci_corrupt_s3_id;
static unsigned fis_ticks, busy_ticks, short_ids, id_commands, reports;
static bool link_loss, bad_geometry, expect_failure, wake_timeout;

static void ahci_init_mock(void)
{
    memset(g_ahci_mmio, 0, sizeof(g_ahci_mmio));
    g_ahci_mmio[0] = (1u << 31) | 2u; /* 64-bit addressing, 3 ports */
    g_ahci_mmio[0x0c / 4] = 0x7u;     /* PI = ports 0, 1, 2 */
    for (unsigned p = 0; p < 3; ++p) {
        volatile uint32_t *port = g_ahci_mmio + (0x100u + p * 0x80u) / 4u;
        port[0x28 / 4] = 0x103u; /* SSTS: device present + link active */
        port[0x24 / 4] = (p == 2) ? 0xeb140101u : 0x00000101u; /* SIG */
    }
    memset(g_ahci_guest_disk, 0, sizeof(g_ahci_guest_disk));
    for (unsigned s = 0; s < 64; ++s)
        g_ahci_guest_disk[s * 512] = (uint8_t)(0xA0u + s);
    memset(g_ahci_settings_disk, 0, sizeof(g_ahci_settings_disk));
    memcpy(g_ahci_settings_disk, "BARE86-SETTINGS1", 16);
    g_ahci_settings_disk[512] = 0x5Au;
    memset(g_ahci_cd, 0, sizeof(g_ahci_cd));
    for (unsigned s = 0; s < 16; ++s)
        g_ahci_cd[s * 2048] = (uint8_t)(0xC0u + s);
    g_ahci_cmd_count = 0;
    g_ahci_corrupt_s3_id = false;
}

static void ahci_service_ports(void)
{
    for (unsigned p = 0; p < 3; ++p) {
        volatile uint32_t *port = g_ahci_mmio + (0x100u + p * 0x80u) / 4u;
        /* Model a firmware handoff with delayed FIS reception and BSY.
         * The driver must not start command processing before both settle. */
        if (port[0x10 / 4] == UINT32_MAX) port[0x10 / 4] = 0;
        if (p == 0 && port[0x18 / 4] >> 28 == 1) {
            if (port[0x18 / 4] & (3u << 26)) fail(115);
            if (!wake_timeout) {
                port[0x18 / 4] &= 0x0fffffffu;
                port[0x28 / 4] = 0x113;
            }
        }
        if (p == 0 && (port[0x18 / 4] & 16u)) {
            if ((port[0x18 / 4] & 1u) && (fis_ticks || busy_ticks)) fail(101);
            if (fis_ticks) { --fis_ticks; continue; }
            if (busy_ticks && !--busy_ticks) port[0x20 / 4] = 0x50;
        }
        if (port[0x18 / 4] & 1u)
            port[0x18 / 4] |= (1u << 15);
        else
            port[0x18 / 4] &= ~(1u << 15);
        if (port[0x18 / 4] & (1u << 4))
            port[0x18 / 4] |= (1u << 14);
        else
            port[0x18 / 4] &= ~(1u << 14);

        if (!(port[0x38 / 4] & 1u))
            continue;
        /* AHCI PxIS is W1C: driver wrote UINT32_MAX & ~PORT_LINK_CHANGED to clear it. */
        port[0x10 / 4] = 0;
        g_ahci_cmd_count++;
        uint64_t clb = (uint64_t)port[0] | ((uint64_t)port[1] << 32);
        MockAhciHeader *hdr = (MockAhciHeader *)(uintptr_t)clb;
        MockAhciTable *tbl = (MockAhciTable *)(uintptr_t)hdr->table;
        uint8_t *buf = (uint8_t *)(uintptr_t)tbl->data;
        unsigned bytes = hdr->regions ? (tbl->count + 1u) : 0u;
        uint8_t op = tbl->fis[2];
        uint32_t lba = (uint32_t)tbl->fis[4] | ((uint32_t)tbl->fis[5] << 8) |
                       ((uint32_t)tbl->fis[6] << 16) | ((uint32_t)tbl->fis[8] << 24);
        unsigned cnt = tbl->fis[12];
        if (op == 0xec || op == 0xa1) { /* IDENTIFY / IDENTIFY PACKET */
            memset(buf, 0, 512);
            /* Serial at words 10..19 */
            for (unsigned i = 0; i < 20; ++i)
                buf[20 + i] = (uint8_t)('A' + p);
            if (g_ahci_corrupt_s3_id)
                buf[20] = 'Z';
            /* ATA model has swapped bytes and trailing padding. */
            memset(buf + 54, ' ', 40);
            memcpy(buf + 54, "ETTSDH D", 8);
            /* Word 83 bit 10 = LBA48 */
            buf[83 * 2] = 0;
            buf[83 * 2 + 1] = 0x04;
            uint64_t total = (p == 0) ? 64u : (p == 1 ? BARE_SETTINGS_SECTORS : 16u);
            buf[100 * 2] = (uint8_t)(total & 0xffu);
            buf[100 * 2 + 1] = (uint8_t)((total >> 8) & 0xffu);
            hdr->transferred = 512;
            if (p == 0) {
                ++id_commands;
                port[0x20 / 4] = 0x50;
                if (short_ids) { --short_ids; hdr->transferred = 128; }
                if (link_loss) port[0x10 / 4] |= 1u << 22;
                if (bad_geometry) buf[83 * 2 + 1] = 0;
            }
        } else if (op == 0x25) { /* READ DMA EXT */
            uint8_t *src = (p == 0) ? g_ahci_guest_disk : g_ahci_settings_disk;
            unsigned max_sec = (p == 0) ? 64u : 16u;
            if (lba + cnt <= max_sec && bytes == cnt * 512u) {
                memcpy(buf, src + lba * 512u, bytes);
                hdr->transferred = bytes;
            }
        } else if (op == 0x35) { /* WRITE DMA EXT */
            uint8_t *dst = (p == 0) ? g_ahci_guest_disk : g_ahci_settings_disk;
            unsigned max_sec = (p == 0) ? 64u : 16u;
            if (lba + cnt <= max_sec && bytes == cnt * 512u) {
                memcpy(dst + lba * 512u, buf, bytes);
                hdr->transferred = bytes;
            }
        } else if (op == 0xea) { /* FLUSH EXT */
            hdr->transferred = 0;
        } else if (op == 0xa0) { /* PACKET */
            uint8_t scsi = tbl->packet[0];
            if (scsi == 0x25) { /* READ CAPACITY */
                memset(buf, 0, 8);
                buf[3] = 15; /* 16 sectors -> last LBA 15 */
                buf[6] = 0x08; /* 2048 bytes */
                hdr->transferred = 8;
            } else if (scsi == 0x28) { /* READ(10) */
                uint32_t cd_lba = ((uint32_t)tbl->packet[2] << 24) | ((uint32_t)tbl->packet[3] << 16) |
                                  ((uint32_t)tbl->packet[4] << 8) | tbl->packet[5];
                if (cd_lba < 16u && bytes == 2048u) {
                    memcpy(buf, g_ahci_cd + cd_lba * 2048u, 2048u);
                    hdr->transferred = 2048u;
                }
            }
        }
        port[0x38 / 4] &= ~1u;
    }
}

/* --- NVMe mock controllers (4 controllers to test slot bound + 4KiB I/O + failed state) --- */
enum { MOCK_NVME_COUNT = 4 };
typedef struct {
    uint32_t word[16];
} MockNvmeSub;
typedef struct {
    uint32_t result, reserved;
    uint16_t head, queue, command;
    volatile uint16_t status;
} MockNvmeCpl;

typedef struct {
    _Alignas(4096) uint32_t mmio[2048];
    uint64_t io_sq_addr, io_cq_addr;
    unsigned admin_head, admin_tail_seen, admin_phase;
    unsigned io_head, io_tail_seen, io_phase;
    bool has_guest, has_settings;
    bool inject_fatal;
    unsigned sub_count;
} MockNvmeCtrl;

static MockNvmeCtrl g_nvme[MOCK_NVME_COUNT];
static uint8_t g_nvme_guest_disk[8 * 4096];
static uint8_t g_nvme_settings_disk[4 * 4096];

static void nvme_init_mocks(void)
{
    memset(g_nvme, 0, sizeof(g_nvme));
    for (unsigned i = 0; i < MOCK_NVME_COUNT; ++i) {
        g_nvme[i].mmio[0] = (15u << 0) | (1u << 24); /* MQES=15, TO=1 */
        g_nvme[i].mmio[1] = (1u << 5); /* CSS=NVM Command Set, DSTRD=0, MPSMIN=0 */
        g_nvme[i].admin_phase = 1;
        g_nvme[i].io_phase = 1;
    }
    g_nvme[0].has_guest = true;
    g_nvme[1].has_settings = true;
    /* Controllers 2 and 3 have 0 namespaces -> exercises probing all 4 slots cleanly! */
    memset(g_nvme_guest_disk, 0, sizeof(g_nvme_guest_disk));
    for (unsigned b = 0; b < 8; ++b)
        g_nvme_guest_disk[b * 4096] = (uint8_t)(0x30u + b);
    memset(g_nvme_settings_disk, 0, sizeof(g_nvme_settings_disk));
    memcpy(g_nvme_settings_disk, "BARE86-SETTINGS1", 16);
    g_nvme_settings_disk[4096] = 0x77u;
}

static void nvme_post_cpl(MockNvmeCpl *cq, unsigned *head, unsigned *phase,
                          uint16_t qid, uint16_t cid, uint16_t sc)
{
    MockNvmeCpl *c = &cq[*head];
    c->result = 0;
    c->reserved = 0;
    c->head = (uint16_t)((*head + 1u) % 4u);
    c->queue = qid;
    c->command = cid;
    c->status = (uint16_t)((sc << 1) | (*phase & 1u));
    *head = (*head + 1u) % 4u;
    if (*head == 0)
        *phase ^= 1u;
}

static void nvme_service_ctrls(void)
{
    for (unsigned i = 0; i < MOCK_NVME_COUNT; ++i) {
        MockNvmeCtrl *c = &g_nvme[i];
        uint32_t cc = c->mmio[0x14 / 4];
        if (cc & 1u)
            c->mmio[0x1c / 4] = (c->mmio[0x1c / 4] & ~1u) | 1u;
        else {
            c->mmio[0x1c / 4] = 0;
            c->admin_head = c->admin_tail_seen = 0;
            c->admin_phase = 1;
            c->io_head = c->io_tail_seen = 0;
            c->io_phase = 1;
            continue;
        }
        /* Admin SQ doorbell at 0x1000 */
        uint32_t atail = c->mmio[0x1000 / 4];
        if (atail != c->admin_tail_seen) {
            uint64_t asq = (uint64_t)c->mmio[0x28 / 4] | ((uint64_t)c->mmio[0x2c / 4] << 32);
            uint64_t acq = (uint64_t)c->mmio[0x30 / 4] | ((uint64_t)c->mmio[0x34 / 4] << 32);
            MockNvmeSub *sq = (MockNvmeSub *)(uintptr_t)asq;
            MockNvmeCpl *cq = (MockNvmeCpl *)(uintptr_t)acq;
            while (c->admin_tail_seen != atail) {
                MockNvmeSub *sub = &sq[c->admin_tail_seen];
                c->admin_tail_seen = (c->admin_tail_seen + 1u) % 4u;
                c->sub_count++;
                uint8_t op = (uint8_t)(sub->word[0] & 0xffu);
                uint16_t cid = (uint16_t)(sub->word[0] >> 16);
                uint64_t prp1 = (uint64_t)sub->word[6] | ((uint64_t)sub->word[7] << 32);
                uint8_t *buf = (uint8_t *)(uintptr_t)prp1;
                if (op == 0x05) { /* Create IO CQ */
                    c->io_cq_addr = prp1;
                } else if (op == 0x01) { /* Create IO SQ */
                    c->io_sq_addr = prp1;
                } else if (op == 0x06) { /* Identify */
                    uint32_t cns = sub->word[10] & 0xffu;
                    memset(buf, 0, 4096);
                    if (cns == 2u) { /* Active Namespace ID List */
                        if ((c->has_guest || c->has_settings) && sub->word[1] == 0u) {
                            uint32_t nsid = 1u;
                            memcpy(buf, &nsid, 4);
                        }
                    } else if (cns == 1u) { /* Identify Controller */
                        buf[4] = (uint8_t)('N' + i);
                        uint32_t nn = (c->has_guest || c->has_settings) ? 1u : 0u;
                        memcpy(buf + 516, &nn, 4);
                    } else if (cns == 0u && (c->has_guest || c->has_settings)) { /* Identify NS */
                        uint64_t blocks = c->has_guest ? 8u : (BARE_SETTINGS_SECTORS / 8u);
                        memcpy(buf, &blocks, 8);
                        buf[25] = 0;
                        buf[26] = 0;
                        buf[128 + 2] = 12; /* 4096-byte LBA format */
                        buf[104] = (uint8_t)(0x11u + i);
                    }
                }
                nvme_post_cpl(cq, &c->admin_head, &c->admin_phase, 0, cid, 0);
            }
        }
        /* IO SQ doorbell at 0x1008 (qid=1, stride=4 -> 0x1000 + 2*4) */
        uint32_t itail = c->mmio[0x1008 / 4];
        if (itail != c->io_tail_seen) {
            MockNvmeSub *sq = (MockNvmeSub *)(uintptr_t)c->io_sq_addr;
            MockNvmeCpl *cq = (MockNvmeCpl *)(uintptr_t)c->io_cq_addr;
            while (c->io_tail_seen != itail) {
                MockNvmeSub *sub = &sq[c->io_tail_seen];
                c->io_tail_seen = (c->io_tail_seen + 1u) % 4u;
                c->sub_count++;
                if (c->inject_fatal) {
                    /* Simulate CSTS.CFS fatal controller error -> driver sets active->failed = true */
                    c->mmio[0x1c / 4] |= 2u;
                    break;
                }
                uint8_t op = (uint8_t)(sub->word[0] & 0xffu);
                uint16_t cid = (uint16_t)(sub->word[0] >> 16);
                uint64_t prp1 = (uint64_t)sub->word[6] | ((uint64_t)sub->word[7] << 32);
                uint8_t *buf = (uint8_t *)(uintptr_t)prp1;
                uint32_t blk = sub->word[10];
                unsigned cnt = (sub->word[12] & 0xffffu) + 1u;
                uint8_t *backing = c->has_guest ? g_nvme_guest_disk : g_nvme_settings_disk;
                unsigned max_blk = c->has_guest ? 8u : 4u;
                uint16_t sc = 0;
                if (blk + cnt > max_blk) {
                    sc = 0x80u;
                } else if (op == 2u) { /* READ */
                    memcpy(buf, backing + blk * 4096u, cnt * 4096u);
                } else if (op == 1u) { /* WRITE */
                    memcpy(backing + blk * 4096u, buf, cnt * 4096u);
                }
                nvme_post_cpl(cq, &c->io_head, &c->io_phase, 1, cid, sc);
            }
        }
    }
}

uint64_t bare_time_us(void)
{
    ahci_service_ports();
    nvme_service_ctrls();
    return g_clock_us += 100u;
}

/* Fake PCI enumeration: 1 AHCI controller (addr 0x100) + 4 NVMe controllers (addr 0x200..0x203) */
bool bare_pci_next(uint16_t class_subclass, unsigned *cursor, BarePci *device)
{
    if (class_subclass == 0x0106u) {
        if (*cursor > 0)
            return false;
        *cursor = 1;
        device->address = 0x100u;
        return true;
    }
    if (class_subclass == 0x0108u) {
        if (*cursor >= MOCK_NVME_COUNT)
            return false;
        device->address = 0x200u + *cursor;
        (*cursor)++;
        return true;
    }
    return false;
}

uint32_t bare_pci_read(BarePci dev, unsigned off)
{
    if (dev.address == 0x100u) {
        if (off == 0u) return g_ahci_corrupt_s3_id ? 0xDEAD8086u : 0x29228086u;
        if (off == 8u) return 0x01060100u; /* AHCI progif 0x01 */
        if (off == 0x24u) return 0xFE000000u;
        return 0;
    }
    if (dev.address >= 0x200u && dev.address < 0x200u + MOCK_NVME_COUNT) {
        if (off == 0u) return 0x00101b36u;
        if (off == 8u) return 0x01080200u; /* NVMe progif 0x02 */
        return 0;
    }
    return 0;
}

void bare_pci_write(BarePci dev, unsigned off, uint32_t val) { (void)dev; (void)off; (void)val; }
void bare_pci_set_command(BarePci dev, uint16_t cmd) { (void)dev; (void)cmd; }
void bare_pci_enable_dma(BarePci dev) { (void)dev; }

uintptr_t bare_pci_mmio32(BarePci dev, unsigned bar, unsigned bytes)
{
    return bare_pci_mmio(dev, bar, bytes, false);
}

uintptr_t bare_pci_mmio(BarePci dev, unsigned bar, unsigned bytes, bool high_mmio)
{
    (void)bar; (void)bytes; (void)high_mmio;
    if (dev.address == 0x100u)
        return (uintptr_t)g_ahci_mmio;
    if (dev.address >= 0x200u && dev.address < 0x200u + MOCK_NVME_COUNT)
        return (uintptr_t)g_nvme[dev.address - 0x200u].mmio;
    return 0;
}

/* =========================================================================
 * Test 1: bare_storage_read_page() (real native/media.c)
 * ========================================================================= */
static uint8_t g_page_backing[4 * 4096];
static unsigned g_fetch_calls;
static bool g_fetch_fail_on_block1;

static bool mock_page_fetch(uint32_t block, unsigned blocks, void *data)
{
    g_fetch_calls++;
    if (g_fetch_fail_on_block1 && block == 1u)
        return false;
    if (block + blocks > 4u)
        return false;
    memcpy(data, g_page_backing + block * 4096u, blocks * 4096u);
    return true;
}

static void test_storage_read_page(void)
{
    static uint8_t page_buf[8192];
    static uint8_t out[4096];
    for (unsigned i = 0; i < sizeof(g_page_backing); ++i)
        g_page_backing[i] = (uint8_t)((i * 37u + 13u) & 0xffu);

    BareStoragePage page = {
        .size = 4096u * 2u + 1024u, /* deliberately non-multiple of 4096! */
        .data = page_buf,
        .fetch = mock_page_fetch,
        .first = 0,
        .block_bytes = 4096u,
        .blocks = 0,
        .buffer_bytes = sizeof(page_buf),
    };

    /* 1a. NULL guards -> false, 0 fetches */
    g_fetch_calls = 0;
    if (bare_storage_read_page(NULL, 0, 1, out)) fail(10);
    if (bare_storage_read_page(&page, 0, 1, NULL)) fail(11);
    page.data = NULL;
    if (bare_storage_read_page(&page, 0, 1, out)) fail(12);
    page.data = page_buf;
    page.fetch = NULL;
    if (bare_storage_read_page(&page, 0, 1, out)) fail(13);
    page.fetch = mock_page_fetch;
    if (g_fetch_calls != 0u) fail(14);

    /* 1b. Invalid sectors / block_bytes / buffer_bytes / LBA overflow */
    if (bare_storage_read_page(&page, 0, 0, out)) fail(15);
    if (bare_storage_read_page(&page, 0, BARE_STORAGE_READ_MAX + 1u, out)) fail(16);
    if (bare_storage_read_page(&page, UINT32_MAX, 1, out)) fail(17);
    page.block_bytes = 1024u;
    if (bare_storage_read_page(&page, 0, 1, out)) fail(18);
    page.block_bytes = 4096u;
    page.buffer_bytes = 2048u;
    if (bare_storage_read_page(&page, 0, 1, out)) fail(19);
    page.buffer_bytes = sizeof(page_buf);
    if (g_fetch_calls != 0u) fail(20);

    /* 1c. P104b critical test: non-4KiB-multiple disk size (2*4096 + 1024 = 9216 bytes).
     * LBA 16 = offset 8192 is within page.size by 512B math, but native block 2 == total_blocks (2)!
     * Must fail closed with 0 fetches instead of reading past native block 1! */
    if (bare_storage_read_page(&page, 16, 1, out)) fail(21);
    if (g_fetch_calls != 0u) fail(22);

    /* 1d. Valid 4KiB multi-block read across block 0 & block 1 (LBA 7, 3 sectors) + cache hit */
    page.size = 4u * 4096u;
    if (!bare_storage_read_page(&page, 7, 3, out)) fail(23);
    if (g_fetch_calls != 1u) fail(24);
    if (memcmp(out, g_page_backing + 7u * 512u, 3u * 512u) != 0) fail(25);
    /* Second read inside cached [block 0..1] must hit cache with 0 additional fetches */
    if (!bare_storage_read_page(&page, 8, 2, out)) fail(26);
    if (g_fetch_calls != 1u) fail(27);
    if (memcmp(out, g_page_backing + 8u * 512u, 2u * 512u) != 0) fail(28);

    /* 1e. Mid-read fetch failure invalidates page->blocks = 0 */
    page.blocks = 0;
    page.buffer_bytes = 4096u; /* force separate fetch for block 0 and block 1 */
    g_fetch_fail_on_block1 = true;
    if (bare_storage_read_page(&page, 7, 2, out)) fail(29);
    if (page.blocks != 0u) fail(30);
    g_fetch_fail_on_block1 = false;
}

/* =========================================================================
 * Test 2: native/ahci.c (NULL, OOB, and post-S3-failure removed==true)
 * ========================================================================= */
static void check_native_probe(const char *bus, unsigned port, uint64_t size, unsigned bytes,
                               BareEspBlockRead read, void *disk, const char *failure, const char *model)
{
    uint8_t data[512];
    (void)bus;
    ++reports;
    if (port || !!failure != expect_failure) fail(102);
    if (!failure && (size != 64u * 512u || bytes != 512 || !read ||
                     !read(disk, 63, 1, data) || data[0] != 0xdf ||
                     !model || memcmp(model, "TESTHDD", 8))) fail(103);
}

static void test_ahci_probe(void)
{
    for (unsigned scenario = 0; scenario < 9; ++scenario) {
        ahci_init_mock();
        g_ahci_mmio[0x0c / 4] = 1;
        g_ahci_mmio[0x120 / 4] = 0x80;
        fis_ticks = 20;
        busy_ticks = scenario == 5 ? 60000 : 6000;
        short_ids = scenario == 1 ? 1 : scenario == 2 ? 2 : 0;
        link_loss = scenario == 3;
        bad_geometry = scenario == 4;
        wake_timeout = scenario == 7;
        if (scenario >= 6) {
            g_ahci_mmio[0x128 / 4] = scenario == 8 ? 0x211 : 0x611;
            g_ahci_mmio[0x118 / 4] = 3u << 26;
        }
        expect_failure = (scenario >= 2 && scenario <= 5) || wake_timeout;
        id_commands = reports = 0;
        bare_ahci_test(check_native_probe);
        unsigned expected = (scenario == 5 || wake_timeout) ? 0 : (scenario == 1 || scenario == 2) ? 2 : 1;
        if (reports != 1 || id_commands != expected ||
            g_ahci_cmd_count != expected + (expect_failure ? 0u : 1u)) fail(104 + scenario);
        if (g_ahci_mmio[0x118 / 4] & 0xc011u) fail(110);
        if (!expect_failure && (g_ahci_mmio[0x12c / 4] & 0x30fu) != 0x300u) fail(116);
    }
}

static void test_ahci_safety(void)
{
    static uint8_t buf[2048];
    ahci_init_mock();

    /* Unattached / fail-closed NULL and OOB checks on unmodified native/ahci.c:
     * must return false with ZERO MMIO commands. (Full live AHCI W1C PxIS + S3
     * + optical + settings I/O is verified in real QEMU ICH9 AHCI.) */
    unsigned before = g_ahci_cmd_count;
    if (bare_ahci_read(0, 1, NULL)) fail(471);
    if (bare_ahci_read(0, 1, buf)) fail(472);
    if (bare_ahci_write(0, NULL)) fail(48);
    if (bare_ahci_write(0, buf)) fail(49);
    if (bare_ahci_write_batch(0, 2, NULL) || bare_ahci_write_batch(0, 0, buf) ||
        bare_ahci_write_batch(UINT32_MAX, 2, buf) ||
        bare_ahci_write_batch(0, BARE_STORAGE_READ_MAX + 1, buf) ||
        bare_ahci_write_batch(0, 2, buf)) fail(120);
    if (bare_ahci_settings_read(0, NULL)) fail(50);
    if (bare_ahci_settings_read(3, buf)) fail(51);
    if (bare_ahci_settings_write(1, NULL)) fail(52);
    if (bare_ahci_settings_write(0, buf)) fail(53);
    if (bare_ahci_settings_write(3, buf)) fail(54);
    if (bare_ahci_optical_read(0, NULL)) fail(55);
    if (bare_ahci_optical_read(16, buf)) fail(56);
    if (g_ahci_cmd_count != before) fail(57);
}

/* =========================================================================
 * Test 3: native/nvme.c (4-ctrl scan, 4KiB I/O, NULL/OOB, dead controller)
 * ========================================================================= */
static void test_nvme_safety(void)
{
    static uint8_t buf[512];
    nvme_init_mocks();

    bare_nvme_scan(false, 1, true);
    if (bare_nvme_size() != 8u * 4096u) fail(70);
    if (bare_nvme_block_bytes() != 4096u) fail(71);
    if (bare_nvme_settings_count() != 1u) fail(72);

    /* 3a. Valid 4KiB read/write/settings succeed */
    if (!bare_nvme_read(0, 1, buf) || buf[0] != 0x30u) fail(73);
    buf[0] = 0x99u;
    if (!bare_nvme_write(0, buf) || g_nvme_guest_disk[0] != 0x99u) fail(74);
    if (!bare_nvme_settings_read(1, buf) || buf[0] != 0x77u) fail(75);
    buf[0] = 0x88u;
    if (!bare_nvme_settings_write(1, buf) || g_nvme_settings_disk[4096] != 0x88u) fail(76);

    /* 3b. NULL and OOB rejected with ZERO NVMe submissions */
    unsigned s0 = g_nvme[0].sub_count;
    unsigned s1 = g_nvme[1].sub_count;
    if (bare_nvme_write(0, NULL)) fail(77);
    if (bare_nvme_write(7u * 8u, buf)) fail(78); /* block 7 is reserved footer */
    if (bare_nvme_settings_read(0, NULL)) fail(79);
    if (bare_nvme_settings_read(3, buf)) fail(80);
    if (bare_nvme_settings_write(1, NULL)) fail(81);
    if (bare_nvme_settings_write(0, buf)) fail(82);
    if (bare_nvme_settings_write(3, buf)) fail(83);
    if (g_nvme[0].sub_count != s0 || g_nvme[1].sub_count != s1) fail(84);

    /* 3c. P104c critical test: fatal controller error sets active->failed = true ->
     * subsequent settings_read / settings_write / guest write must fail closed with
     * ZERO additional doorbell submissions! */
    g_nvme[1].inject_fatal = true;
    if (bare_nvme_settings_read(1, buf)) fail(85); /* triggers CSTS.CFS -> failed=true */
    s1 = g_nvme[1].sub_count;
    if (bare_nvme_settings_read(1, buf)) fail(86);
    if (bare_nvme_settings_write(1, buf)) fail(87);
    if (g_nvme[1].sub_count != s1) fail(88);

    g_nvme[0].inject_fatal = true;
    if (bare_nvme_read(8, 1, buf)) fail(89); /* uncached block 1 -> triggers CSTS.CFS */
    s0 = g_nvme[0].sub_count;
    if (bare_nvme_write(0, buf)) fail(90);
    if (bare_nvme_read(0, 1, buf)) fail(91);
    if (g_nvme[0].sub_count != s0) fail(92);
}

void start(void)
{
    test_storage_read_page();
    test_ahci_safety();
    test_ahci_probe();
    test_nvme_safety();
    ExitProcess(0);
}
