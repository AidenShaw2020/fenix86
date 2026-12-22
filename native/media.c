#include "usb_images.h"
/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ata.h"
#include "volume.h"
#include "ff.h"
#include "floppy_host.h"
#include "media.h"
#include "emmc.h"
#include "payload.h"
#include "settings.h"
#include "storage_pci.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    SECTOR_SIZE = 512, CD_SECTOR_SIZE = 2048, OVERLAY_BUCKET_BITS = 10,
    OVERLAY_BUCKETS = 1 << OVERLAY_BUCKET_BITS, MAX_WRITTEN_SECTORS = 16384,
    OVERLAY_BATCH_SECTORS = 64,
};

typedef struct OverlaySector {
    struct OverlaySector *next;
    uint32_t lba;
    uint8_t data[SECTOR_SIZE];
} OverlaySector;

typedef struct {
    OverlaySector sectors[OVERLAY_BATCH_SECTORS];
    unsigned used;
} OverlayBatch;

typedef struct {
    uint8_t *ram;
    uint64_t size;
    BareAta ata;
    uint32_t base_sector;
    bool (*read_blocks)(uint32_t lba, unsigned sectors, uint8_t *buffer);
    bool (*write_sector)(uint32_t lba, const uint8_t *buffer);
    OverlaySector *overlay[OVERLAY_BUCKETS];
    OverlayBatch *batch;
    unsigned written;
    bool write_failure_logged;
    bool persistent;
} Medium;

static Medium media[BARE_MEDIA_COUNT];
static const char *const filenames[BARE_MEDIA_COUNT] = {"guest.img", "games.img", "guest.iso", "usbfloppy.img", "fdcfloppy.img", "floppy-a.img",
    "floppy-b.img", "ata0-1.img", "ata1-0.img", "ata1-1.img"};
static bool primary_floppy, optical_configured, optical_usb, optical_ahci, usb_floppy, fdc_floppy, high_usb_mmio;
static bool fdc_floppy_write;
static uint8_t fdc_loaded[(2880 * 1024 / SECTOR_SIZE + 7) / 8];
static unsigned shared_overlay_limit;
static unsigned overlay_written_total;
static const BareSpan *overlay_spans;
static unsigned next_overlay_span;
static OverlayBatch *overlay_batch;
static size_t overlay_batches_left;
static bool pata_optical_mounted, pata_optical_saved;
static bool pata_disks_configured;
static bool pata_saved[2];
static uint8_t pata_digest[2][32];
static uint8_t pata_optical_digest[32];
static uint8_t cd_block[CD_SECTOR_SIZE];
static uint32_t cd_lba = UINT32_MAX;
static bool cd_usb_probe_pending, cd_usb_route_lost, cd_usb_read_failed;

static bool open_persistent_ide(Medium *disk)
{
    static const char identity[16] = "BARE86-IDE1";
    uint8_t footer[SECTOR_SIZE];
    uint32_t sectors;
    if (disk->ata.sectors < 2 || disk->ata.sectors > UINT32_C(0x10000000) ||
        !bare_ata_read(&disk->ata, (uint32_t)disk->ata.sectors - 1, footer))
        return false;
    memcpy(&sectors, footer + sizeof(identity), sizeof(sectors));
    if (memcmp(footer, identity, sizeof(identity)) || sectors != disk->ata.sectors - 1)
        return false;
    for (unsigned i = sizeof(identity) + sizeof(sectors); i < sizeof(footer); ++i) {
        if (footer[i])
            return false;
    }
    disk->size = (uint64_t)sectors * SECTOR_SIZE;
    disk->persistent = true;
    bare_serial("Fenix86: persistent IDE guest disk ready\n");
    return true;
}

bool bare_storage_persistent_identity(const uint8_t *footer, unsigned block_bytes, uint64_t data_bytes)
{
    static const char identity[16] = "BARE86-DISK1";
    uint64_t image_bytes;
    uint32_t recorded_block_bytes;
    if (!footer || (block_bytes != 512 && block_bytes != 4096))
        return false;
    memcpy(&image_bytes, footer + sizeof(identity), sizeof(image_bytes));
    memcpy(&recorded_block_bytes, footer + sizeof(identity) + sizeof(image_bytes), sizeof(recorded_block_bytes));
    if (memcmp(footer, identity, sizeof(identity)) || data_bytes != image_bytes || block_bytes != recorded_block_bytes)
        return false;
    for (unsigned i = sizeof(identity) + sizeof(image_bytes) + sizeof(recorded_block_bytes); i < block_bytes; ++i) {
        if (footer[i])
            return false;
    }
    return true;
}

static bool open_persistent_block_disk(Medium *disk, unsigned block_bytes)
{
    uint8_t footer[4096];
    if ((block_bytes != 512 && block_bytes != sizeof(footer)) ||
        disk->size <= block_bytes || disk->size % block_bytes)
        return false;
    const uint64_t data_bytes = disk->size - block_bytes;
    if (!disk->read_blocks((uint32_t)(data_bytes / SECTOR_SIZE), block_bytes / SECTOR_SIZE, footer) ||
        !bare_storage_persistent_identity(footer, block_bytes, data_bytes))
        return false;
    disk->size = data_bytes;
    disk->persistent = true;
    return true;
}

static Volume installed_volume;

static const char *disk_error = "Guest disk initialization failed";
const char *bare_media_error(void) { return disk_error; }
static bool disk_failed(const char *reason)
{
    disk_error = reason;
    return false;
}

/* Keep the furthest stage reached on any bus. A later empty port must
 * never hide a readable disk rejected by the boot identity checks. */
static enum BareDiskProgress progress;
static char disk_detail[72];

void bare_disk_progress(enum BareDiskProgress step, const char *bus, unsigned port,
                        uint32_t address, uint32_t detail)
{
    if (step <= progress)
        return;
    const char *reason;
    switch (step) {
    case BARE_CONTROLLER: reason = "controller unavailable"; break;
    case BARE_NO_PORT:    reason = "no active disk"; break;
    case BARE_LINK:       reason = "port not ready"; break;
    case BARE_IDENTIFY:   reason = bare_ahci_identify_status(); break;
    case BARE_SECTOR:     reason = "cannot read sector 0"; break;
    case BARE_OTHER_ID:   reason = "boot ID mismatch"; break;
    case BARE_LAYOUT:     reason = "partition layout mismatch"; break;
    default: return;
    }
    progress = step;
    snprintf(disk_detail, sizeof(disk_detail), "%s %u @%08x  %s  [%08x]",
             bus, port, address, reason, detail);
}

bool bare_disk_check(const uint8_t *mbr, unsigned bytes, uint64_t last, uint32_t id,
                     const char *bus, unsigned port, uint32_t address)
{
    Volume volume;
    if (volume_layout(mbr, bytes, last, id, &volume))
        return true;
    uint32_t found = volume_word(mbr + 440);
    bare_disk_progress(found == id ? BARE_LAYOUT : BARE_OTHER_ID, bus, port, address,
                       found == id ? (uint32_t)last : found);
    return false;
}

/* Keep transport addresses private. The emulated PC can only use offsets
 * relative to the installed guest extent, including partial-sector writes. */
static bool open_system_volume(Medium *disk, uint32_t id)
{
    uint8_t block[4096];
    Volume vol;
    unsigned bytes = 512;
    uint64_t capacity = 0;
    if (!id || bare_ahci_games_size() || bare_nvme_games_size())
        return disk_failed("Invalid or duplicate system disk identity");
    if (bare_ahci_size()) {
        capacity = bare_ahci_size();
        bytes = bare_ahci_block_bytes();
        disk->read_blocks = bare_ahci_read;
        disk->write_sector = bare_ahci_write;
    }
    if (bare_nvme_size()) {
        if (capacity)
            return disk_failed("Multiple matching system disks. Disconnect duplicates.");
        capacity = bare_nvme_size();
        bytes = bare_nvme_block_bytes();
        disk->read_blocks = bare_nvme_read;
        disk->write_sector = bare_nvme_write;
    }
    unsigned cursor = 0;
    for (unsigned i = 0;; ++i) {
        BareAta candidate;
        if (i < 4) {
            if (!(i ? bare_ata_open(&candidate, i-1) : bare_ata_open_primary_master(&candidate)))
                continue;
        } else if (!bare_ata_next_native(&candidate, &cursor)) {
            break;
        }
        bare_disk_progress(BARE_SECTOR, "IDE", candidate.device, candidate.io, (uint32_t)candidate.sectors);
        if (!bare_ata_read(&candidate, 0, block) ||
            !bare_disk_check(block, 512, candidate.sectors-1, id, "IDE", candidate.device, candidate.io))
            continue;
        if (capacity)
            return disk_failed("Multiple matching system disks. Disconnect duplicates.");
        disk->ata = candidate;
        capacity = candidate.sectors * 512;
        pata_disks_configured = true;
    }
    if (!capacity)
        return disk_failed(progress ? disk_detail : "No usable IDE, AHCI or NVMe disk detected");
    if (bytes != 512 && bytes != 4096)
        return disk_failed("Unsupported system disk sector size");
    unsigned factor = bytes / 512;
    uint64_t last = (capacity >> (bytes == 4096 ? 12 : 9)) - 1;
    if (!(disk->read_blocks ? disk->read_blocks(0, factor, block) : bare_ata_read(&disk->ata, 0, block)) ||
        !volume_layout(block, bytes, last, id, &vol))
        return disk_failed("Cannot verify system disk partition table");
    uint32_t at = vol.start * factor;
    if (!(disk->read_blocks ? disk->read_blocks(at, factor, block) : bare_ata_read(&disk->ata, at, block)) ||
        memcmp(block, &vol, sizeof(vol)))
        return disk_failed("Guest partition header unreadable or damaged");
    installed_volume = vol;
    disk->base_sector = at + 2048;
    disk->size = (uint64_t)vol.count * bytes - 1048576u;
    disk->persistent = true;
    bare_serial("Fenix86: isolated persistent guest partition ready\n");
    return true;
}

bool bare_media_init(const BareBoot *boot)
{
    if (!boot || boot->disk_overlay_mib > UINT32_MAX / (1048576u / SECTOR_SIZE))
        return false;
    shared_overlay_limit = boot->disk_overlay_mib * (1048576u / SECTOR_SIZE);
    size_t arena_batches = 0;
    for (unsigned i = 0; i < BARE_DISK_OVERLAY_SPANS; ++i) {
        const BareSpan arena = boot->disk_overlay[i];
        if (!arena.size)
            continue;
        if (!shared_overlay_limit || !arena.base || arena.base > UINTPTR_MAX ||
            arena.base % _Alignof(OverlayBatch) || arena.size > UINTPTR_MAX - arena.base)
            return false;
        arena_batches += (size_t)arena.size / sizeof(OverlayBatch);
    }
    if (arena_batches) {
        /* A partially used batch on one disk cannot be reused by another. */
        const unsigned required_batches =
            shared_overlay_limit / OVERLAY_BATCH_SECTORS + 1;
        if (arena_batches < required_batches)
            return false;
        overlay_spans = boot->disk_overlay;
    }
    if (shared_overlay_limit)
        bare_serial("Fenix86: guest disk shared RAM overlay expanded\n");
    if (boot->emmc_guest) {
        if (boot->firmware != BARE_UEFI || (!!shared_overlay_limit == boot->persistent_disk) ||
            boot->local_disk || boot->setup_test || boot->disk.size ||
            (boot->flags & (BARE_EXTERNAL_DISKS | BARE_SETTINGS_DISK | BARE_INLINE_TYPE)))
            return false;
        Medium *disk = &media[BARE_MEDIA_PRIMARY];
        disk->size = bare_emmc_open(boot->emmc_base, boot->persistent_disk);
        if (!disk->size)
            return false;
        disk->read_blocks = bare_emmc_read;
        disk->persistent = boot->persistent_disk;
        disk->write_sector = disk->persistent ? bare_emmc_write : NULL;
        bare_serial(disk->persistent ? "Fenix86: verified eMMC guest writes enabled\n" :
                                       "Fenix86: eMMC guest container, writes in RAM\n");
    }
    if (boot->disk.size) {
        media[0].ram = (void *)(uintptr_t)boot->disk.base;
        media[0].size = boot->disk.size;
        uint64_t bytes = boot->disk.size;
        if (boot->flags & BARE_INLINE_TYPE)
            primary_floppy = (boot->flags & BARE_INLINE_FDD) != 0;
        else
            primary_floppy = bytes == 720 * 1024 || bytes == 1200 * 1024 ||
                             bytes == 1440 * 1024 || bytes == 2880 * 1024;
    }
    if (boot->setup_test) {
        /* Isolated volatile IDE scratch disk for the guest's PIO test. */
        media[1].size = 2u << 20;
        media[1].ram = calloc(1, media[1].size);
        if (!media[1].ram)
            return false;
    }
    pata_disks_configured = (boot->flags & BARE_EXTERNAL_IDE) != 0;
    if (boot->local_disk && !open_system_volume(&media[0], boot->volume_id))
        return false;
    if (boot->flags & BARE_EXTERNAL_IDE) {
        for (unsigned slot = 0; slot < 2; ++slot) {
            if (!bare_settings_reserved(slot) && bare_ata_open(&media[slot].ata, slot))
                media[slot].size = (uint64_t)media[slot].ata.sectors * SECTOR_SIZE;
        }
        if (boot->persistent_disk && !open_persistent_ide(&media[BARE_MEDIA_PRIMARY])) {
            bare_serial("Fenix86: persistent IDE guest disk missing or invalid\n");
            return false;
        }
        if (!media[0].size)
            return false;
    }
    if (boot->flags & BARE_EXTERNAL_PCI) {
        Medium *disk = &media[BARE_MEDIA_PRIMARY];
        bool ahci = (boot->flags & BARE_EXTERNAL_AHCI) != 0;
        disk->size = ahci ? bare_ahci_size() : bare_nvme_size();
        disk->read_blocks = ahci ? bare_ahci_read : bare_nvme_read;
        if (!disk->size)
            return false;
        if (boot->persistent_disk) {
            if (!open_persistent_block_disk(disk, ahci ? bare_ahci_block_bytes() : bare_nvme_block_bytes())) {
                bare_serial("Fenix86: persistent PCI guest disk missing or invalid\n");
                return false;
            }
            disk->write_sector = ahci ? bare_ahci_write : bare_nvme_write;
            bare_serial(ahci ? "Fenix86: persistent AHCI guest disk ready\n" :
                               "Fenix86: persistent NVMe guest disk ready\n");
        }
        if (boot->flags & BARE_PCI_GAMES) {
            Medium *games = &media[BARE_MEDIA_SECONDARY];
            games->size = ahci ? bare_ahci_games_size() : bare_nvme_games_size();
            games->read_blocks = ahci ? bare_ahci_games_read : bare_nvme_games_read;
        }
    }
    if (boot->flags & BARE_EXTERNAL_USB) {
        Medium *disk = &media[BARE_MEDIA_PRIMARY];
        disk->size = bare_usb_storage_open(boot->firmware == BARE_UEFI, boot->usb_floppy);
        disk->read_blocks = bare_usb_storage_read;
        if (!disk->size)
            return false;
        if (boot->persistent_disk) {
            if (!open_persistent_block_disk(disk, bare_usb_storage_block_bytes())) {
                bare_serial("Fenix86: persistent USB guest disk missing or invalid\n");
                return false;
            }
            disk->write_sector = bare_usb_storage_write;
            bare_serial("Fenix86: persistent USB guest disk ready\n");
        }
    }
    optical_usb = boot->usb_optical;
    usb_floppy = boot->usb_floppy;
    fdc_floppy = boot->fdc_floppy;
    fdc_floppy_write = boot->fdc_floppy_write;
    high_usb_mmio = boot->firmware == BARE_UEFI;
    optical_configured = (boot->flags & BARE_EXTERNAL_ATAPI) != 0 || optical_usb;
    return true;
}

/* Only called while the installed guest is paused and its drive is empty. */
const char *bare_media_drive(bool floppy, bool usb)
{
    if (!floppy) {
        optical_usb = usb;
        optical_configured = true;
        return filenames[BARE_MEDIA_OPTICAL];
    }
    usb_floppy = usb;
    fdc_floppy = !usb;
    fdc_floppy_write = false;
    return filenames[usb ? BARE_MEDIA_USB_FLOPPY : BARE_MEDIA_FDC_FLOPPY];
}

_Static_assert(BARE_MEDIA_IMAGE_FDD + IMAGE_SLOTS == BARE_MEDIA_COUNT, "one medium per OSD drive");

void bare_media_release_image(unsigned drive)
{
    if (drive >= IMAGE_SLOTS) return;
    Medium *m = &media[BARE_MEDIA_IMAGE_FDD + drive];
    bare_image_close(drive);
    free(m->ram);
    m->ram = NULL;
    m->size = 0;
}

const char *bare_media_image(unsigned drive, unsigned index)
{
    if (drive >= IMAGE_SLOTS) return NULL;
    unsigned slot = BARE_MEDIA_IMAGE_FDD + drive;
    Medium *m = &media[slot];
    if (m->size) return NULL;
    uint32_t size = bare_image_open(drive, index);
    if (!size) return NULL;
    if (drive < IMAGE_IDE1) {
        m->ram = malloc(size);
        if (!m->ram || !bare_image_read(drive, 0, m->ram, size)) {
            bare_media_release_image(drive);
            return NULL;
        }
        bare_image_close(drive);
    }
    m->size = size;
    return filenames[slot];
}

const char *bare_media_name(unsigned slot)
{
    if (slot == BARE_MEDIA_OPTICAL)
        return optical_configured ? filenames[slot] : NULL;
    if (slot == BARE_MEDIA_USB_FLOPPY)
        return usb_floppy ? filenames[slot] : NULL;
    if (slot == BARE_MEDIA_FDC_FLOPPY)
        return fdc_floppy ? filenames[slot] : NULL;
    return slot < BARE_MEDIA_COUNT && media[slot].size ? filenames[slot] : NULL;
}

bool bare_media_floppy(void) { return primary_floppy; }

const char *bare_media_floppy_name(void)
{
    if (usb_floppy)
        return bare_media_name(BARE_MEDIA_USB_FLOPPY);
    if (fdc_floppy)
        return bare_media_name(BARE_MEDIA_FDC_FLOPPY);
    return primary_floppy ? bare_media_name(BARE_MEDIA_PRIMARY) : NULL;
}

static unsigned bucket(uint32_t lba)
{
    return (lba * 2654435761u) >> (32 - OVERLAY_BUCKET_BITS);
}

static OverlaySector *overlay_find(Medium *medium, uint32_t lba)
{
    for (OverlaySector *sector = medium->overlay[bucket(lba)]; sector; sector = sector->next) {
        if (sector->lba == lba)
            return sector;
    }
    return NULL;
}

static bool backing_read(Medium *medium, uint32_t lba, unsigned sectors, uint8_t *buffer)
{
    if (medium->base_sector) {
        if ((uint64_t)lba + sectors > medium->size / 512)
            return false;
        lba += medium->base_sector;
    }
    if (medium->read_blocks)
        return medium->read_blocks(lba, sectors, buffer);
    return bare_ata_read_run(&medium->ata, lba, sectors, buffer);
}

/* NVMe and USB can reuse a page even when the guest reads only a slice
 * of a physical block. The common media layer decides which sectors are
 * clean before it asks either transport to read a contiguous run. */
bool bare_storage_read_page(BareStoragePage *page, uint32_t lba,
                            unsigned sectors, uint8_t *output)
{
    if (!page || !output || !page->data || !page->fetch)
        return false;
    uint64_t offset = (uint64_t)lba * 512;
    if (!sectors || sectors > BARE_STORAGE_READ_MAX ||
        (page->block_bytes != 512 && page->block_bytes != 4096) || page->buffer_bytes < page->block_bytes ||
        offset >= page->size || sectors > (page->size - offset) / 512)
        return false;

    unsigned remaining = sectors * 512u;
    unsigned block_bytes = page->block_bytes;
    const uint64_t total_blocks = page->size / block_bytes;
    while (remaining) {
        uint32_t block = (uint32_t)(offset >> (block_bytes == 512 ? 9 : 12));
        unsigned skip = (unsigned)offset & (block_bytes - 1);
        if (block < page->first || block - page->first >= page->blocks) {
            unsigned blocks = (remaining + skip + block_bytes - 1) / block_bytes;
            unsigned capacity = page->buffer_bytes / block_bytes;
            if (blocks > capacity)
                blocks = capacity;
            if (block >= total_blocks || blocks > total_blocks - block)
                return false;
            page->blocks = 0;
            if (!page->fetch(block, blocks, page->data))
                return false;
            page->first = block;
            page->blocks = blocks;
        }
        unsigned start = (block - page->first) * block_bytes + skip;
        unsigned bytes = page->blocks * block_bytes - start;
        if (bytes > remaining)
            bytes = remaining;
        memcpy(output, page->data + start, bytes);
        output += bytes;
        offset += bytes;
        remaining -= bytes;
    }
    return true;
}

static bool open_usb_floppy(Medium *medium)
{
    if (medium->ram)
        return false;
    uint8_t *image = NULL;
    const unsigned sectors = bare_usb_floppy_open(high_usb_mmio, &image);
    if (!sectors)
        return false;
    medium->size = sectors * SECTOR_SIZE;
    medium->ram = image;
    return true;
}

static bool open_fdc_floppy(Medium *medium)
{
    if (medium->ram)
        return false;
    const unsigned sectors = bare_fdc_open();
    if (!sectors || sectors > sizeof(fdc_loaded) * 8) {
        bare_fdc_close();
        return false;
    }
    medium->ram = malloc(sectors * SECTOR_SIZE);
    if (!medium->ram) {
        bare_fdc_close();
        return false;
    }
    medium->size = sectors * SECTOR_SIZE;
    memset(fdc_loaded, 0, sizeof(fdc_loaded));
    bare_serial("Fenix86: Host FDC diskette available\n");
    return true;
}

static bool fdc_range_ready(Medium *medium, FSIZE_t offset, UINT size)
{
    if (!bare_fdc_ready())
        return false;
    if (!size)
        return true;
    unsigned first = offset / SECTOR_SIZE;
    const unsigned end = (offset + size - 1) / SECTOR_SIZE + 1;
    while (first < end) {
        if (fdc_loaded[first / 8] & (1u << (first % 8))) {
            ++first;
            continue;
        }
        unsigned last = first + 1;
        while (last < end && !(fdc_loaded[last / 8] & (1u << (last % 8))))
            ++last;
        if (!bare_fdc_read(first, last - first, medium->ram + first * SECTOR_SIZE))
            return false;
        while (first < last) {
            fdc_loaded[first / 8] |= 1u << (first % 8);
            ++first;
        }
    }
    return true;
}

bool bare_s3_pata_disks_suspend(void)
{
    if (!pata_disks_configured)
        return true;
    for (unsigned slot = 0; slot < sizeof(pata_saved) / sizeof(*pata_saved); ++slot) {
        Medium *medium = &media[slot];
        pata_saved[slot] = medium->ata.sectors &&
            bare_ata_s3_save(&medium->ata, medium->persistent, pata_digest[slot]);
        if (pata_saved[slot])
            continue;
        medium->ata.sectors = 0;
        if (slot == BARE_MEDIA_PRIMARY) {
            bare_serial("Fenix86: S3 PATA primary unavailable\n");
            return false;
        }
        if (medium->size)
            bare_serial("Fenix86: S3 PATA secondary unavailable\n");
    }
    return true;
}

bool bare_s3_pata_disks_resume(void)
{
    bool primary_ready = true;
    for (unsigned slot = 0; slot < sizeof(pata_saved) / sizeof(*pata_saved); ++slot) {
        if (!pata_saved[slot])
            continue;
        pata_saved[slot] = false;
        const bool restored = bare_ata_s3_restore(&media[slot].ata, pata_digest[slot]);
        if (slot == BARE_MEDIA_PRIMARY) {
            primary_ready = restored;
            bare_serial(restored ? "Fenix86: S3 PATA primary restored\n" :
                                   "Fenix86: S3 PATA primary unavailable\n");
        } else {
            bare_serial(restored ? "Fenix86: S3 PATA secondary restored\n" :
                                   "Fenix86: S3 PATA secondary unavailable\n");
        }
    }
    return primary_ready;
}

static bool pata_disk_offline(const Medium *medium)
{
    return pata_disks_configured &&
           (medium == &media[BARE_MEDIA_PRIMARY] || medium == &media[BARE_MEDIA_SECONDARY]) &&
           !medium->ata.sectors;
}

/* Two independent 4 KiB aligned records in the reserved MiB. Verify the
 * installed volume again before accessing either. Never expose the header
 * to the guest or take a caller-supplied absolute sector number. */
static bool local_config_sector(unsigned slot, uint32_t *lba)
{
    Medium *m = &media[BARE_MEDIA_PRIMARY];
    const Volume *v = &installed_volume;
    uint8_t header[512];
    if (!v->id || !m->persistent || pata_disk_offline(m) || slot < 1 || slot > 2 ||
        m->base_sector != v->start * (v->bytes / 512) + 2048)
        return false;
    uint32_t start = m->base_sector - 2048;
    if (!(m->read_blocks ? m->read_blocks(start, 1, header) : bare_ata_read(&m->ata, start, header)) ||
        memcmp(header, v, sizeof(*v)))
        return false;
    *lba = start + slot * 8;
    return true;
}

bool bare_local_config_read(unsigned slot, uint8_t *data)
{
    Medium *m = &media[BARE_MEDIA_PRIMARY];
    uint32_t lba;
    return data && local_config_sector(slot, &lba) &&
           (m->read_blocks ? m->read_blocks(lba, 1, data) : bare_ata_read(&m->ata, lba, data));
}

bool bare_local_config_write(unsigned slot, const uint8_t *data)
{
    Medium *m = &media[BARE_MEDIA_PRIMARY];
    uint32_t lba;
    return data && local_config_sector(slot, &lba) &&
           (m->write_sector ? m->write_sector(lba, data) : bare_ata_write(&m->ata, lba, data));
}

void bare_s3_pata_optical_suspend(void)
{
    Medium *medium = &media[BARE_MEDIA_OPTICAL];
    BareAta candidate;
    pata_optical_saved = pata_optical_mounted &&
        bare_atapi_s3_probe(&candidate, medium->ata.sectors, pata_optical_digest);
    if (pata_optical_mounted && !pata_optical_saved) {
        /* Probing can consume a media-change notification before S3 is
           committed. Cancelled sleep must also invalidate that mount. */
        cd_lba = UINT32_MAX;
        medium->ata.sectors = 0;
    }
}

void bare_s3_pata_optical_resume(void)
{
    if (!pata_optical_mounted)
        return;
    Medium *medium = &media[BARE_MEDIA_OPTICAL];
    BareAta candidate;
    uint8_t digest[32];
    cd_lba = UINT32_MAX;
    if (pata_optical_saved && bare_atapi_s3_probe(&candidate, medium->ata.sectors, digest) &&
        !memcmp(digest, pata_optical_digest, sizeof(digest))) {
        medium->ata = candidate;
        bare_serial("Fenix86: S3 PATA optical rebound\n");
    } else {
        /* Retain the mounted handle, but make it stop serving the old disc. */
        medium->ata.sectors = 0;
        bare_serial("Fenix86: S3 PATA optical unavailable\n");
    }
}

FRESULT f_open(FIL *file, const TCHAR *path, BYTE mode)
{
    if (!file || !path)
        return FR_INVALID_PARAMETER;
    if (strncmp(path, "386/", 4) != 0)
        return FR_NO_FILE;
    unsigned slot = 0;
    while (slot < BARE_MEDIA_COUNT && strcmp(path + 4, filenames[slot]) != 0)
        ++slot;
    if (slot == BARE_MEDIA_COUNT)
        return FR_NO_FILE;
    if (!bare_media_name(slot))
        return FR_NO_FILE;
    if (mode & ~(FA_READ | FA_WRITE))
        return FR_DENIED;
    Medium *medium = &media[slot];
    if (slot >= BARE_MEDIA_IMAGE_IDE1 && (mode & FA_WRITE))
        return FR_WRITE_PROTECTED;
    if (slot == BARE_MEDIA_OPTICAL) {
        if (mode & FA_WRITE)
            return FR_WRITE_PROTECTED;
        /* Every mount starts with fresh capacity and no cached host sector. */
        cd_lba = UINT32_MAX;
        cd_usb_probe_pending = cd_usb_route_lost = cd_usb_read_failed = false;
        optical_ahci = false;
        pata_optical_mounted = false;
        medium->size = 0;
        if (optical_usb) {
            medium->size = bare_usb_optical_open(high_usb_mmio);
            bare_serial(medium->size ? "Fenix86: USB optical disc available\n" :
                                      "Fenix86: USB optical disc unavailable\n");
        } else {
            if (bare_atapi_open(&medium->ata)) {
                pata_optical_mounted = true;
                medium->size = medium->ata.sectors * CD_SECTOR_SIZE;
            } else if (!medium->ata.packet_words) {
                medium->size = (uint64_t)bare_ahci_optical_open() * CD_SECTOR_SIZE;
                optical_ahci = medium->size != 0;
            }
            bare_serial(optical_ahci ? "Fenix86: AHCI ATAPI disc available\n" :
                        medium->size ? "Fenix86: ATAPI disc available\n" : "Fenix86: ATAPI disc unavailable\n");
        }
        if (!medium->size)
            return FR_NO_FILE;
    }
    if ((slot == BARE_MEDIA_USB_FLOPPY && !open_usb_floppy(medium)) ||
        (slot == BARE_MEDIA_FDC_FLOPPY && !open_fdc_floppy(medium)))
        return FR_NO_FILE;
    *file = (FIL){.obj = {medium, 0, medium->size}, .flag = mode};
    return FR_OK;
}

FRESULT f_close(FIL *file)
{
    if (!file)
        return FR_INVALID_OBJECT;
    for (unsigned i = 0; i < IMAGE_SLOTS; ++i)
        if (file->obj.fs == &media[BARE_MEDIA_IMAGE_FDD+i])
            bare_media_release_image(i);
    if (file->obj.fs == &media[BARE_MEDIA_OPTICAL])
        pata_optical_mounted = false;
    if (file->obj.fs == &media[BARE_MEDIA_FDC_FLOPPY])
        bare_fdc_close();
    if (file->obj.fs == &media[BARE_MEDIA_USB_FLOPPY])
        bare_usb_floppy_close();
    if (file->obj.fs == &media[BARE_MEDIA_USB_FLOPPY] || file->obj.fs == &media[BARE_MEDIA_FDC_FLOPPY]) {
        Medium *medium = file->obj.fs;
        free(medium->ram);
        medium->ram = NULL;
        medium->size = 0;
    }
    file->obj.fs = NULL;
    return FR_OK;
}

FRESULT f_lseek(FIL *file, FSIZE_t offset)
{
    if (!file || !file->obj.fs)
        return FR_INVALID_OBJECT;
    if (offset > f_size(file))
        return FR_INVALID_PARAMETER;
    file->fptr = offset;
    if (optical_usb && file->obj.fs == &media[BARE_MEDIA_OPTICAL]) {
        cd_usb_probe_pending = true;
        cd_usb_read_failed = false;
    }
    return FR_OK;
}

static UINT available_bytes(const FIL *file, UINT requested)
{
    FSIZE_t available = f_size(file) - file->fptr;
    return requested < available ? requested : (UINT)available;
}

FRESULT f_read(FIL *file, void *buffer, UINT size, UINT *done)
{
    if (!done)
        return FR_INVALID_PARAMETER;
    *done = 0;
    if (!file)
        return FR_INVALID_OBJECT;
    if (size && !buffer)
        return FR_INVALID_PARAMETER;
    Medium *medium = file->obj.fs;
    if (!medium || !(file->flag & FA_READ))
        return FR_INVALID_OBJECT;
    if (pata_disk_offline(medium) ||
        (medium == &media[BARE_MEDIA_USB_FLOPPY] && !bare_usb_floppy_ready()))
        return FR_DISK_ERR;
    size = available_bytes(file, size);
    if (medium >= &media[BARE_MEDIA_IMAGE_IDE1]) {
        unsigned drive = (unsigned)(medium - media) - BARE_MEDIA_IMAGE_FDD;
        if (size && !bare_image_read(drive, (uint32_t)file->fptr, buffer, size))
            return FR_DISK_ERR;
        file->fptr += size;
        *done = size;
        return FR_OK;
    }
    if (medium == &media[BARE_MEDIA_FDC_FLOPPY] && !fdc_range_ready(medium, file->fptr, size))
        return FR_DISK_ERR;
    if (medium->ram) {
        memcpy(buffer, medium->ram + (size_t)file->fptr, size);
        file->fptr += size;
        *done = size;
        return FR_OK;
    }

    if (medium == &media[BARE_MEDIA_OPTICAL]) {
        if (optical_usb && (cd_usb_route_lost || !bare_usb_optical_ready())) {
            cd_usb_route_lost = true;
            cd_lba = UINT32_MAX;
            return FR_DISK_ERR;
        }
        if (optical_usb && cd_usb_read_failed)
            return FR_DISK_ERR;
        if (!optical_usb && !optical_ahci && (!pata_optical_mounted || !medium->ata.sectors))
            return FR_DISK_ERR;
        if (!optical_usb)
            cd_lba = UINT32_MAX;
        for (uint8_t *destination = buffer; *done < size;) {
            uint32_t lba = (uint32_t)(file->fptr / CD_SECTOR_SIZE);
            unsigned offset = (unsigned)file->fptr % CD_SECTOR_SIZE;
            unsigned count = CD_SECTOR_SIZE - offset;
            if (count > size - *done)
                count = size - *done;
            /* ATA packet dispatch seeks before the first PIO word. Admit
             * cached data once at that seek or at a new sector boundary. */
            if (optical_usb && lba == cd_lba && (cd_usb_probe_pending || offset == 0)) {
                const BareUsbOpticalCache freshness = bare_usb_optical_cache_revalidate();
                if (freshness != BARE_USB_OPTICAL_CACHE_CHECKED)
                    cd_lba = UINT32_MAX;
                if (freshness == BARE_USB_OPTICAL_CACHE_LOST) {
                    cd_usb_route_lost = true;
                    return FR_DISK_ERR;
                }
                if (freshness == BARE_USB_OPTICAL_CACHE_RETRY) {
                    cd_usb_read_failed = true;
                    return FR_DISK_ERR;
                }
            }
            cd_usb_probe_pending = false;
            if (lba != cd_lba) {
                cd_lba = UINT32_MAX;
                bool read = optical_usb ? bare_usb_optical_read(lba, cd_block) :
                            optical_ahci ? bare_ahci_optical_read(lba, cd_block) :
                            bare_atapi_read(&medium->ata, lba, cd_block);
                if (!read) {
                    if (optical_usb)
                        cd_usb_read_failed = true; /* PIO continues draining the failed packet. */
                    return FR_DISK_ERR;
                }
                cd_lba = lba;
            }
            memcpy(destination, cd_block + offset, count);
            destination += count;
            file->fptr += count;
            *done += count;
        }
        return FR_OK;
    }

    for (uint8_t *destination = buffer; *done < size;) {
        uint32_t lba = (uint32_t)(file->fptr / SECTOR_SIZE);
        unsigned offset = (unsigned)file->fptr % SECTOR_SIZE;
        unsigned count = SECTOR_SIZE - offset;
        if (count > size - *done)
            count = size - *done;

        OverlaySector *sector = overlay_find(medium, lba);
        if (!sector && !offset && count == SECTOR_SIZE) {
            unsigned limit = (size - *done) / SECTOR_SIZE;
            if (limit > BARE_STORAGE_READ_MAX)
                limit = BARE_STORAGE_READ_MAX;
            unsigned sectors = 1;
            while (sectors < limit && !overlay_find(medium, lba + sectors))
                ++sectors;
            if (!backing_read(medium, lba, sectors, destination))
                return FR_DISK_ERR;
            count = sectors * SECTOR_SIZE;
        } else {
            uint8_t backing[SECTOR_SIZE];
            if (!sector && !backing_read(medium, lba, 1, backing))
                return FR_DISK_ERR;
            memcpy(destination, (sector ? sector->data : backing) + offset, count);
        }
        destination += count;
        file->fptr += count;
        *done += count;
    }
    return FR_OK;
}

static OverlayBatch *allocate_overlay_batch(void)
{
    if (!overlay_spans)
        return malloc(sizeof(OverlayBatch));
    while (!overlay_batches_left && next_overlay_span < BARE_DISK_OVERLAY_SPANS) {
        const BareSpan span = overlay_spans[next_overlay_span++];
        overlay_batch = (void *)(uintptr_t)span.base;
        overlay_batches_left = (size_t)span.size / sizeof(*overlay_batch);
    }
    if (!overlay_batches_left)
        return NULL;
    --overlay_batches_left;
    return overlay_batch++;
}

static FRESULT overlay_failure(Medium *medium, FRESULT result, const char *message)
{
    if (!medium->write_failure_logged) {
        medium->write_failure_logged = true;
        bare_serial(message);
    }
    return result;
}

static FRESULT write_fdc_floppy(FIL *file, Medium *medium, const uint8_t *source, UINT size, UINT *done)
{
    while (*done < size) {
        const unsigned lba = file->fptr / SECTOR_SIZE;
        const unsigned offset = file->fptr % SECTOR_SIZE;
        unsigned count = SECTOR_SIZE - offset;
        if (count > size - *done)
            count = size - *done;
        uint8_t disk_sector[SECTOR_SIZE];
        uint8_t *cached = medium->ram + lba * SECTOR_SIZE;
        if (count != SECTOR_SIZE)
            memcpy(disk_sector, cached, SECTOR_SIZE);
        memcpy(disk_sector + offset, source + *done, count);
        const BareFdcWrite written = bare_fdc_write(lba, disk_sector);
        if (written != BARE_FDC_WRITE_OK)
            return written == BARE_FDC_WRITE_PROTECTED ? FR_WRITE_PROTECTED : FR_DISK_ERR;
        memcpy(cached, disk_sector, SECTOR_SIZE);
        file->fptr += count;
        *done += count;
    }
    return FR_OK;
}

FRESULT f_write(FIL *file, const void *buffer, UINT size, UINT *done)
{
    if (!done)
        return FR_INVALID_PARAMETER;
    *done = 0;
    if (!file)
        return FR_INVALID_OBJECT;
    if (size && !buffer)
        return FR_INVALID_PARAMETER;
    Medium *medium = file->obj.fs;
    if (!medium)
        return FR_INVALID_OBJECT;
    if (!(file->flag & FA_WRITE) || medium == &media[BARE_MEDIA_OPTICAL])
        return FR_WRITE_PROTECTED;
    if (pata_disk_offline(medium) ||
        (medium == &media[BARE_MEDIA_USB_FLOPPY] && !bare_usb_floppy_ready()))
        return FR_DISK_ERR;
    size = available_bytes(file, size);
    if (medium == &media[BARE_MEDIA_FDC_FLOPPY]) {
        if (!fdc_range_ready(medium, file->fptr, size))
            return FR_DISK_ERR;
        if (fdc_floppy_write)
            return write_fdc_floppy(file, medium, buffer, size, done);
    }
    if (medium->ram) {
        memcpy(medium->ram + (size_t)file->fptr, buffer, size);
        file->fptr += size;
        *done = size;
        return FR_OK;
    }

    for (const uint8_t *source = buffer; *done < size;) {
        uint32_t lba = (uint32_t)(file->fptr / SECTOR_SIZE);
        unsigned offset = (unsigned)file->fptr % SECTOR_SIZE;
        unsigned count = SECTOR_SIZE - offset;
        if (count > size - *done)
            count = size - *done;

        if (medium->persistent) {
            /* Keep contiguous IDE data together. Limit every transfer to
             * this volume, even if the backing disk has more free space. */
            if (!offset && size - *done >= 2 * SECTOR_SIZE &&
                medium->write_sector == bare_ahci_write && bare_ahci_block_bytes() == SECTOR_SIZE) {
                unsigned sectors = (size - *done) / SECTOR_SIZE;
                if (sectors > BARE_STORAGE_READ_MAX)
                    sectors = BARE_STORAGE_READ_MAX;
                if ((uint64_t)lba + sectors > medium->size / SECTOR_SIZE ||
                    lba > UINT32_MAX - medium->base_sector ||
                    !bare_ahci_write_batch(lba + medium->base_sector, sectors, source))
                    return FR_DISK_ERR;
                count = sectors * SECTOR_SIZE;
                source += count;
                file->fptr += count;
                *done += count;
                continue;
            }
            uint8_t sector_data[SECTOR_SIZE];
            const uint8_t *data = source;
            if (count != SECTOR_SIZE) {
                if (!backing_read(medium, lba, 1, sector_data))
                    return FR_DISK_ERR;
                memcpy(sector_data + offset, source, count);
                data = sector_data;
            }
            if ((uint64_t)lba >= medium->size / SECTOR_SIZE)
                return FR_DISK_ERR;
            lba += medium->base_sector;
            /* The backend confirms durability before reporting success. */
            const bool saved = medium->write_sector ? medium->write_sector(lba, data) :
                                                     bare_ata_write(&medium->ata, lba, data);
            if (!saved)
                return FR_DISK_ERR;
            source += count;
            file->fptr += count;
            *done += count;
            continue;
        }

        OverlaySector *sector = overlay_find(medium, lba);
        if (!sector) {
            if (shared_overlay_limit ? overlay_written_total >= shared_overlay_limit :
                                medium->written >= MAX_WRITTEN_SECTORS)
                return overlay_failure(medium, FR_NOT_ENOUGH_CORE,
                                       "Fenix86: guest disk RAM overlay sector limit reached\n");
            /* Group allocations to keep the firmware heap's first-fit walk
             * bounded when Windows writes thousands of small sectors. */
            if (!medium->batch || medium->batch->used == OVERLAY_BATCH_SECTORS) {
                OverlayBatch *next = allocate_overlay_batch();
                if (!next)
                    return overlay_failure(medium, FR_NOT_ENOUGH_CORE,
                                           "Fenix86: guest disk RAM overlay allocation failed\n");
                next->used = 0;
                medium->batch = next;
            }
            sector = &medium->batch->sectors[medium->batch->used];
            if (count != SECTOR_SIZE && !backing_read(medium, lba, 1, sector->data))
                return overlay_failure(medium, FR_DISK_ERR,
                                       "Fenix86: guest disk RAM overlay backing read failed\n");
            ++medium->batch->used;
            unsigned index = bucket(lba);
            sector->lba = lba;
            sector->next = medium->overlay[index];
            medium->overlay[index] = sector;
            ++medium->written;
            ++overlay_written_total;
        }

        memcpy(sector->data + offset, source, count);
        source += count;
        file->fptr += count;
        *done += count;
    }
    return FR_OK;
}

FRESULT f_sync(FIL *file) { return file && file->obj.fs ? FR_OK : FR_INVALID_OBJECT; }
