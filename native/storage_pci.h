/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_STORAGE_PCI_H
#define FENIX86_STORAGE_PCI_H
#include "pci_host.h"

#define BARE_AHCI_BYTES 4096u
#define BARE_NVME_BYTES 8192u
#define BARE_GUEST_DISK_MAX (UINT64_C(2) << 40) /* 2^32 guest sectors */

/* PxSSTS.DET: no device (0) or PHY offline (4). Keep partial
 * detection visible so a drive that fails to establish a link is reported. */
static inline bool bare_ahci_probe_link(uint32_t status)
{
    unsigned det = status & 15u;
    return det != 0u && det != 4u;
}

/* Older controllers such as ICH7-M expose
 * only 1 KiB and may share a 4 KiB page with unrelated PCI functions.
 * Keep the original register address, including bits 10 and 11. */
static inline uintptr_t bare_ahci_base(BarePci device)
{
    if (((bare_pci_read(device, 8) >> 8) & 0xffffffu) != 0x010601u)
        return 0;
    return bare_pci_mmio32(device, 0x24, 1024);
}

static inline unsigned bare_ahci_window(BarePci device, uintptr_t base)
{
    if ((base & 1023u) || !base)
        return 0;
    if ((base & 1024u) || bare_pci_read(device, 0) == 0x27c58086u)
        return 1024;
    if (base & 2048u)
        return 2048;
    return (base & 4096u) ? BARE_AHCI_BYTES : 8192u;
}

/* PI can be sparse. Port n occupies 128 bytes at 0x100 + n * 0x80. */
static inline uint32_t bare_ahci_ports(BarePci device, uintptr_t base, uint32_t pi)
{
    unsigned bytes = bare_ahci_window(device, base);
    if (!bytes)
        return 0;
    /* Preserve the full port bitmap on controllers with a large BAR. */
    if (bytes >= 256 + 128 * 32)
        return pi;
    unsigned count = (bytes - 256) / 128;
    return pi & ((UINT32_C(1) << count) - 1);
}

enum BareDiskProgress {
    BARE_NO_CONTROLLER, BARE_CONTROLLER, BARE_NO_PORT, BARE_LINK, BARE_IDENTIFY,
    BARE_SECTOR, BARE_OTHER_ID, BARE_LAYOUT
};
void bare_disk_progress(enum BareDiskProgress step, const char *bus, unsigned port,
                        uint32_t address, uint32_t detail);
bool bare_disk_check(const uint8_t *mbr, unsigned bytes, uint64_t last, uint32_t id,
                     const char *bus, unsigned port, uint32_t address);
const char *bare_ahci_identify_status(void);
void bare_ahci_local(uint32_t id);
void bare_nvme_local(uint32_t id);
void bare_ahci_scan(unsigned guest_drives, bool want_settings);
uint32_t bare_ahci_optical_open(void);
bool bare_ahci_optical_read(uint32_t lba, uint8_t *output);
uint64_t bare_ahci_size(void);
unsigned bare_ahci_block_bytes(void);
bool bare_ahci_write(uint32_t lba, const uint8_t *input);
bool bare_ahci_write_batch(uint32_t lba, unsigned sectors, const uint8_t *input);
uint64_t bare_ahci_games_size(void);
unsigned bare_ahci_settings_count(void);
bool bare_ahci_settings_read(uint32_t lba, uint8_t *output);
bool bare_ahci_settings_write(uint32_t lba, const uint8_t *input);
enum { BARE_STORAGE_READ_MAX = 32 };
bool bare_ahci_read(uint32_t lba, unsigned sectors, uint8_t *output);
bool bare_ahci_games_read(uint32_t lba, unsigned sectors, uint8_t *output);
uintptr_t bare_nvme_base(BarePci device, bool high_mmio);
void bare_nvme_scan(bool high_mmio, unsigned guest_drives, bool want_settings);
uint64_t bare_nvme_size(void);
unsigned bare_nvme_block_bytes(void);
bool bare_nvme_write(uint32_t lba, const uint8_t *input);
uint64_t bare_nvme_games_size(void);
unsigned bare_nvme_settings_count(void);
bool bare_nvme_settings_read(uint32_t lba, uint8_t *output);
bool bare_nvme_settings_write(uint32_t lba, const uint8_t *input);
bool bare_nvme_read(uint32_t lba, unsigned sectors, uint8_t *output);
bool bare_nvme_games_read(uint32_t lba, unsigned sectors, uint8_t *output);
uint64_t bare_usb_storage_open(bool high_mmio, bool separate_floppy);
unsigned bare_usb_floppy_open(bool high_mmio, uint8_t **image);
void bare_usb_floppy_close(void);
bool bare_usb_floppy_ready(void);
unsigned bare_usb_storage_block_bytes(void);
uint64_t bare_usb_optical_open(bool high_mmio);
bool bare_usb_optical_ready(void);
typedef enum {
    BARE_USB_OPTICAL_CACHE_LOST,
    BARE_USB_OPTICAL_CACHE_CHECKED,
    BARE_USB_OPTICAL_CACHE_REFILL,
    BARE_USB_OPTICAL_CACHE_RETRY,
} BareUsbOpticalCache;
BareUsbOpticalCache bare_usb_optical_cache_revalidate(void);
bool bare_usb_optical_read(uint32_t lba, uint8_t *output);
bool bare_usb_storage_write(uint32_t lba, const uint8_t *input);
bool bare_usb_storage_read(uint32_t lba, unsigned sectors, uint8_t *output);

enum { BARE_STORAGE_PAGE_BYTES = 4096 };
typedef struct {
    uint64_t size;
    uint8_t *data;
    bool (*fetch)(uint32_t block, unsigned blocks, void *data);
    uint32_t first;
    unsigned block_bytes, blocks, buffer_bytes;
} BareStoragePage;

bool bare_storage_persistent_identity(const uint8_t *footer, unsigned block_bytes, uint64_t data_bytes);
bool bare_storage_read_page(BareStoragePage *page, uint32_t lba,
                            unsigned sectors, uint8_t *output);

/* P48: Read-only BIOS ESP disk probing across AHCI and NVMe without touching guest drive slots. */
typedef bool (*BareEspBlockRead)(void *ctx, uint32_t lba, unsigned sectors, uint8_t *buf);
typedef bool (*BareEspDiskVisitor)(BareEspBlockRead read_fn, void *read_ctx, void *user_ctx);
/* Only the 40-byte model field is exported, never the serial number. */
static inline void bare_disk_model(char model[41], const volatile uint8_t *src, bool ata)
{
    unsigned n = 0;
    for (unsigned i = 0; i < 40; ++i) {
        uint8_t c = src[i ^ (unsigned)ata];
        if (!c) break;
        if (c == ' ' && !n) continue;
        model[n++] = c >= 32 && c <= 126 ? (char)c : '?';
    }
    while (n && model[n-1] == ' ') --n;
    model[n] = 0;
}

/* A native setup test is read-only. Report failures as well as devices
 * which can be read. The callback must not retain the transient handle. */
typedef void (*BareDiskTest)(const char *bus, unsigned port, uint64_t size, unsigned bytes,
                             BareEspBlockRead read, void *disk, const char *failure, const char *model);
void bare_ahci_test(BareDiskTest report);
void bare_nvme_test(bool high_mmio, BareDiskTest report);
bool bare_ahci_probe_esp(BareEspDiskVisitor visitor, void *user_ctx);
bool bare_nvme_probe_esp(bool high_mmio, BareEspDiskVisitor visitor, void *user_ctx);
bool bare_usb_storage_probe_esp(bool high_mmio, BareEspDiskVisitor visitor, void *user_ctx);
#endif
