/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "bios.h"
#define INSTALL_GRAPHICS 1
#include "bios-install-io.h"
#include "bios-display.h"
#include "upgrade-hash.h"

static unsigned key(void) { return bios_install_key(); }

enum {
    SECTOR = INSTALL_SECTOR, UPDATER_SECTORS = BIOS_UPDATER_SECTORS,
    HEADER = 1 + UPDATER_SECTORS, LEGACY = HEADER + 1,
    TEMPLATE = LEGACY + 2, STAGE2 = TEMPLATE + 1, FLAT = STAGE2 + BIOS_STAGE2_SECTORS,
    ORIGINAL = 1 + BIOS_STAGE2_SECTORS,
    MAX_PAYLOAD = 0x4060018, MAX_SLOT = 2 * ((BIOS_RUNTIME_MAX + MAX_PAYLOAD) / SECTOR) + 32,
    SLOT_RECORD = 48,
};

typedef struct {
    char magic[8];
    uint32_t sectors, crc, bytes[2], entry[2];
} MediaHeader;

typedef struct {
    uint32_t sector, bytes, heap, index;
} Guest;

typedef struct {
    const Drive *drive;
    const uint8_t *fixed;
    uint32_t first, sectors, bytes;
} Extent;

typedef struct {
    Extent extents[8];
    unsigned count;
    uint32_t start, end;
} Plan;

typedef struct {
    unsigned drive;
    uint32_t size, crc;
} Target;

static uint8_t *const current = (void *)0x1000;
static uint8_t *const backup = (void *)0x1200;
static uint8_t *const template = (void *)0x1400;
static uint8_t *const manifest = (void *)0x1600;
static uint8_t *const record = (void *)0x1a00;
static uint8_t *const data = (void *)0x2000;
static uint8_t *const verify = (void *)0xc000;

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = (uint8_t)(value >> (i * 8));
}

static bool same(const uint8_t *a, const uint8_t *b, unsigned bytes)
{
    while (bytes--)
        if (*a++ != *b++)
            return false;
    return true;
}

static bool zero(const uint8_t *p, unsigned bytes)
{
    while (bytes--)
        if (*p++)
            return false;
    return true;
}

static void clear(uint8_t *p, unsigned bytes)
{
    while (bytes--)
        *p++ = 0;
}

static bool media_valid(Drive *source, MediaHeader *header)
{
    if (!disk_read(source, HEADER, 1, data))
        return false;
    *header = *(const MediaHeader *)data;
    if (!same((const uint8_t *)header->magic, (const uint8_t *)"B86BIOU1", 8))
        return false;
    for (unsigned i = 0; i < 2; ++i)
        if (!header->bytes[i] || header->bytes[i] > BIOS_RUNTIME_MAX || (header->bytes[i] & 4095) ||
            header->entry[i] < BIOS_IMAGE || header->entry[i] >= BIOS_IMAGE + header->bytes[i])
            return false;
    uint32_t end = FLAT + header->bytes[0] / SECTOR + header->bytes[1] / SECTOR;
    if (header->sectors != end - LEGACY || source->sectors < end)
        return false;
    uint32_t crc = UINT32_MAX;
    for (uint32_t lba = LEGACY; lba < end;) {
        unsigned count = end - lba < CHUNK ? (unsigned)(end - lba) : CHUNK;
        if (!disk_read(source, lba, count, data))
            return false;
        crc = install_crc_update(crc, data, count * SECTOR);
        lba += count;
    }
    return ~crc == header->crc && disk_read(source, TEMPLATE, 1, template) &&
           get32(template + BIOS_SLOT_OFFSET) == BIOS_SLOT_MAGIC &&
           zero(template + BIOS_SLOT_OFFSET + 4, 12) && template[510] == 0x55 && template[511] == 0xaa;
}

static bool partitions(const uint8_t *mbr, uint32_t size, uint32_t *first, uint32_t *floor)
{
    uint32_t begin[4], end[4];
    unsigned type = 0;
    *first = UINT32_MAX;
    *floor = 0;
    if (mbr[510] != 0x55 || mbr[511] != 0xaa)
        return false;
    for (unsigned i = 0; i < 4; ++i) {
        const uint8_t *p = mbr + 446 + i * 16;
        uint32_t at = get32(p + 8), count = get32(p + 12);
        begin[i] = end[i] = 0;
        if (!p[4] && !at && !count)
            continue;
        if (!p[4] || p[4] == 0xee || at <= ORIGINAL || at >= size || !count || count > size - at)
            return false;
        begin[i] = at;
        end[i] = at + count;
        for (unsigned j = 0; j < i; ++j)
            if (begin[i] < end[j] && begin[j] < end[i])
                return false;
        if (at < *first) {
            *first = at;
            type = p[4];
        }
        if (end[i] > *floor)
            *floor = end[i];
    }
    return type == 0xef;
}

static bool legacy_boot(Drive *source, const uint8_t *mbr)
{
    for (unsigned i = 0; i < 2; ++i)
        if (disk_read(source, LEGACY + i, 1, data) && same(mbr, data, 440))
            return true;
    return false;
}

static bool slot_bounds(const uint8_t *mbr, uint32_t floor, uint32_t limit, uint32_t *start, uint32_t *end)
{
    uint32_t stage = get32(mbr + BIOS_SLOT_OFFSET + 4);
    uint32_t boot_manifest = get32(mbr + BIOS_SLOT_OFFSET + 8);
    *start = stage - 2;
    *end = get32(mbr + BIOS_SLOT_OFFSET + 12);
    return get32(mbr + BIOS_SLOT_OFFSET) == BIOS_SLOT_MAGIC &&
           same(mbr, template, BIOS_SLOT_OFFSET) &&
           same(mbr + BIOS_SLOT_OFFSET + 16, template + BIOS_SLOT_OFFSET + 16, 440 - BIOS_SLOT_OFFSET - 16) &&
           stage >= 2 && *start >= floor && stage < *end &&
           *end - stage > BIOS_STAGE2_SECTORS && boot_manifest == stage + BIOS_STAGE2_SECTORS &&
           *end <= limit && *end - *start <= MAX_SLOT;
}

static bool active_digest(Drive *disk, uint32_t start, uint32_t end, uint8_t digest[32])
{
    if (!disk_read(disk, start, 1, record) ||
        !same(record, (const uint8_t *)"B86SLOT1", 8) ||
        get32(record + 8) != start || get32(record + 12) != end ||
        !zero(record + SLOT_RECORD, SECTOR - SLOT_RECORD))
        return false;
    UpgradeHash hash;
    upgrade_hash_init(&hash);
    unsigned previous = 101;
    for (uint32_t lba = start + 1; lba < end;) {
        unsigned percent = 85 + (lba-start)*14/(end-start);
        if (previous != percent)
            bar(previous = percent);
        unsigned count = end - lba < CHUNK ? (unsigned)(end - lba) : CHUNK;
        if (!disk_read(disk, lba, count, data))
            return false;
        upgrade_hash_add(&hash, data, count * SECTOR);
        lba += count;
    }
    upgrade_hash_finish(&hash, digest);
    return same(digest, record + 16, 32);
}

static bool read_guest(Drive *disk, uint32_t lba, uint32_t first, Guest *guest,
                       uint32_t *alternate, uint32_t *after)
{
    if (lba < ORIGINAL || lba >= first || !disk_read(disk, lba, 1, data))
        return false;
    uint32_t bits = get32(data + BI_BITS), bytes = get32(data + BI_IMAGE_SIZE);
    uint32_t entry = get32(data + BI_ENTRY);
    guest->bytes = get32(data + BI_PAYLOAD_SIZE);
    guest->heap = get32(data + BI_HEAP_SIZE);
    if (get32(data) != BIOS_MAGIC || (bits != 32 && bits != 64) ||
        !bytes || bytes > BIOS_RUNTIME_MAX || (bytes & 4095) ||
        entry < BIOS_IMAGE || entry >= BIOS_IMAGE + bytes || guest->bytes > MAX_PAYLOAD ||
        guest->heap < BIOS_HEAP_MIN || guest->heap > BIOS_HEAP_MAX || (guest->heap & 4095))
        return false;
    uint32_t runtime = bytes / SECTOR, payload = (guest->bytes + SECTOR - 1) / SECTOR;
    if (runtime + payload >= first - lba)
        return false;
    guest->index = bits == 64;
    guest->sector = lba + 1 + runtime;
    *after = guest->sector + payload;
    *alternate = get32(data + BI_ALTERNATE_LBA);
    return !guest->bytes || (guest->bytes >= 24 && disk_read(disk, guest->sector, 1, data) &&
                             same(data, (const uint8_t *)"B8D3", 4));
}

static unsigned guests(Drive *disk, uint32_t first, Guest result[2])
{
    uint32_t next, after;
    if (!read_guest(disk, ORIGINAL, first, result, &next, &after))
        return 0;
    if (!next)
        return 1;
    return result[0].index == 0 && next == after &&
           read_guest(disk, next, first, result + 1, &next, &after) &&
           result[1].index == 1 && !next ? 2 : 0;
}

static void add(Plan *plan, const Drive *drive, uint32_t first, uint32_t bytes, const uint8_t *fixed)
{
    if (!bytes)
        return;
    Extent *extent = &plan->extents[plan->count++];
    extent->drive = drive;
    extent->fixed = fixed;
    extent->first = first;
    extent->bytes = bytes;
    extent->sectors = (bytes + SECTOR - 1) / SECTOR;
    plan->end += extent->sectors;
}

static bool make_plan(Plan *plan, Drive *source, Drive *target, const MediaHeader *header,
                      const Guest guest[], unsigned length, const uint8_t *old, uint32_t start, uint32_t limit)
{
    if (start >= limit || start > UINT32_MAX - MAX_SLOT)
        return false;
    plan->start = start;
    plan->end = start + 1;
    plan->count = 0;
    add(plan, 0, 0, SECTOR, old);
    add(plan, source, STAGE2, BIOS_STAGE2_SECTORS * SECTOR, 0);
    for (unsigned i = 0; i < length; ++i) {
        const Guest *g = &guest[i];
        unsigned arch = g->index;
        uint8_t *m = manifest + i * SECTOR;
        uint32_t bytes = header->bytes[arch];
        clear(m, SECTOR);
        put32(m, BIOS_MAGIC);
        put32(m + BI_BITS, arch ? 64 : 32);
        put32(m + BI_IMAGE_SIZE, bytes);
        put32(m + BI_ENTRY, header->entry[arch]);
        put32(m + BI_PAYLOAD_SIZE, g->bytes);
        put32(m + BI_HEAP_SIZE, g->heap);
        if (i + 1 < length)
            put32(m + BI_ALTERNATE_LBA, plan->end + 1 + bytes / SECTOR + (g->bytes + SECTOR - 1) / SECTOR);
        add(plan, 0, 0, SECTOR, m);
        add(plan, source, FLAT + (arch ? header->bytes[0] / SECTOR : 0), bytes, 0);
        add(plan, target, g->sector, g->bytes, 0);
    }
    return plan->end <= limit;
}

enum { CALCULATE, PREFLIGHT, COPY };

static bool walk(const Plan *plan, Drive *target, unsigned mode, bool resume, uint8_t digest[32])
{
    UpgradeHash hash;
    if (mode == CALCULATE)
        upgrade_hash_init(&hash);
    show(mode == CALCULATE ? "Fenix86 BIOS updater: preparing slot\n" :
         mode == PREFLIGHT ? "Fenix86 BIOS updater: checking slot\n" : "Fenix86 BIOS updater: copying slot\n");
    unsigned base = mode == CALCULATE ? 10 : mode == PREFLIGHT ? 45 : 65;
    unsigned previous = 101;
    uint32_t dst = plan->start + 1;
    for (unsigned i = 0; i < plan->count; ++i) {
        const Extent *span = &plan->extents[i];
        for (uint32_t done = 0; done < span->sectors;) {
            unsigned percent = base + (dst-plan->start) * (mode == CALCULATE ? 35 : 20) /
                                      (plan->end-plan->start);
            if (previous != percent)
                bar(previous = percent);
            unsigned count = span->sectors - done < CHUNK ? (unsigned)(span->sectors - done) : CHUNK;
            unsigned bytes = count * SECTOR;
            const uint8_t *expected = span->fixed;
            if (!expected) {
                if (!disk_io(span->drive, span->first + done, count, data, EDD_READ))
                    return false;
                unsigned used = span->bytes - done * SECTOR;
                if (used < bytes)
                    clear(data + used, bytes - used);
                expected = data;
            }
            if (mode == CALCULATE) {
                upgrade_hash_add(&hash, expected, bytes);
            } else {
                if (!disk_read(target, dst, count, verify))
                    return false;
                if (!resume || !same(expected, verify, bytes)) {
                    for (unsigned j = 0; j < bytes; j += SECTOR)
                        if (!zero(verify + j, SECTOR) &&
                            (!resume || !same(expected + j, verify + j, SECTOR)))
                            return false;
                    if (mode == COPY && !same(expected, verify, bytes) &&
                        (!disk_write(target, dst, count, expected) ||
                         !disk_read(target, dst, count, verify) || !same(expected, verify, bytes)))
                        return false;
                }
            }
            dst += count;
            done += count;
        }
    }
    if (mode == CALCULATE)
        upgrade_hash_finish(&hash, digest);
    return true;
}

static bool write_sector(Drive *target, uint32_t sector, const uint8_t *buf)
{
    return disk_write(target, sector, 1, buf) && disk_read(target, sector, 1, verify) && same(buf, verify, SECTOR);
}

static bool publish(Drive *target, const uint8_t *new)
{
    return disk_read(target, 0, 1, verify) && same(current, verify, SECTOR) && write_sector(target, 0, new);
}

static bool install(Drive *source, Drive *target, const MediaHeader *header, bool rollback)
{
    uint32_t first, floor, size = (uint32_t)target->sectors;
    if (!partitions(current, size, &first, &floor))
        return false;
    Guest guest[2];
    unsigned count = guests(target, first, guest);
    if (!count)
        return false;
    Plan plan;
    uint32_t start = floor, end = 0;
    uint8_t sha[32], existing[32];
    if (!legacy_boot(source, current)) {
        uint32_t active;
        if (!slot_bounds(current, floor, size - 1, &active, &start) ||
            !active_digest(target, active, start, existing) ||
            !disk_read(target, active + 1, 1, backup) ||
            !same(backup + 440, current + 440, SECTOR - 440))
            return false;
        if (rollback) {
            if (!legacy_boot(source, backup)) {
                if (!slot_bounds(backup, floor, active, &end, &start) ||
                    !active_digest(target, end, start, sha))
                    return false;
            }
            return publish(target, backup);
        }
        if (make_plan(&plan, source, target, header, guest, count, backup, active, size - 1) &&
            plan.end == start && walk(&plan, target, CALCULATE, false, sha) && same(sha, existing, 32)) {
            show("Fenix86 BIOS updater: already active\n");
            return true;
        }
    } else if (rollback) {
        return false;
    }

    if (!make_plan(&plan, source, target, header, guest, count, current, start, size - 1) ||
        !walk(&plan, target, CALCULATE, false, sha) || !disk_read(target, plan.start, 1, verify))
        return false;
    bool resume = !zero(verify, SECTOR);
    clear(record, SECTOR);
    for (unsigned i = 0; i < 8; ++i)
        record[i] = (uint8_t)"B86SLOT1"[i];
    put32(record + 8, plan.start);
    put32(record + 12, plan.end);
    for (unsigned i = 0; i < 32; ++i)
        record[16 + i] = sha[i];
    if ((resume && !same(record, verify, SECTOR)) || !walk(&plan, target, PREFLIGHT, resume, sha))
        return false;
    if (!resume && !write_sector(target, plan.start, record))
        return false;
    if (!walk(&plan, target, COPY, true, sha))
        return false;
    bar(85);
    show("Fenix86 BIOS updater: checking staged runtime\n");
    if (!active_digest(target, plan.start, plan.end, existing) ||
        !same(sha, existing, 32))
        return false;
    show("Fenix86 BIOS updater: slot verified\n");
    for (unsigned i = 0; i < 440; ++i)
        backup[i] = template[i];
    for (unsigned i = 440; i < SECTOR; ++i)
        backup[i] = current[i];
    put32(backup + BIOS_SLOT_OFFSET + 4, plan.start + 2);
    put32(backup + BIOS_SLOT_OFFSET + 8, plan.start + 2 + BIOS_STAGE2_SECTORS);
    put32(backup + BIOS_SLOT_OFFSET + 12, plan.end);
    return publish(target, backup);
}

void bios_installer_main(unsigned boot)
{
    serial_init();
    /* Keep the graphical installer's logo when launched from the setup menu. */
    unsigned mode;
    __asm__ volatile("int $0x10" : "=a"(mode) : "a"(0x0f00) : "bx", "cc");
    if ((mode & 127) != 0x10) {
        __asm__ volatile("int $0x10" : : "a"(0x90) : "memory", "cc");
        rectangle(0, 0, 80, 480, BACKGROUND);
    }
    message("", "Reading the runtime package...", 0);
    show("Fenix86 BIOS updater: validating source\n");
    DriveParameters params;
    MediaHeader header;
    if (!parameters(boot, &params) || params.bytes_per_sector != SECTOR)
        goto invalid;
    Drive source = {.drive = boot, .sectors = params.sectors};
    if (!media_valid(&source, &header))
        goto invalid;

    Target targets[MAX_TARGETS];
    unsigned found = 0;
    clear_panel();
    DiskRow names[MAX_TARGETS];
    bool can_restore[MAX_TARGETS];
    static const char hex[] = "0123456789ABCDEF";
    for (unsigned number = HARD_DISK; number < HARD_DISK + 16 && found < MAX_TARGETS; ++number) {
        if (number == boot || !parameters(number, &params) ||
            params.bytes_per_sector != SECTOR || params.sectors > UINT32_MAX || (params.flags & EDD_REMOVABLE))
            continue;
        Drive target = {.drive = number, .sectors = params.sectors};
        uint32_t first, floor, start, end;
        if (!disk_read(&target, 0, 1, current) ||
            !partitions(current, (uint32_t)params.sectors, &first, &floor) ||
            (!legacy_boot(&source, current) && !slot_bounds(current, floor, (uint32_t)params.sectors - 1, &start, &end)))
            continue;
        uint32_t crc = install_crc_update(UINT32_MAX, current, SECTOR);
        can_restore[found] = get32(current + BIOS_SLOT_OFFSET) == BIOS_SLOT_MAGIC;
        targets[found++] = (Target){number, (uint32_t)params.sectors, crc};
        char name[] = "BIOS disk 0x80";
        name[13] = hex[number & 15];
        disk_info(&names[found-1], name, params.sectors-1, false,
                  can_restore[found-1] ? "Restore available" : "Installed");
    }
    if (!found) {
        message("No matching Fenix86 installation", "Only existing BIOS installations can be updated. Restart to exit.", 0);
        show("Fenix86 BIOS updater: no eligible target\n");
        return;
    }
    show("Fenix86 BIOS updater: select target\n");
    unsigned chosen = select_update(names, found, false);
    if (chosen == found) goto canceled;
    const Target *choice = &targets[chosen];
    show("Fenix86 BIOS updater: select action\n");
    unsigned action = update_action(&names[chosen], true, can_restore[chosen], false);
    if (!action) goto canceled;
    bool rollback = action == 2;
    message("", "Writing and verifying the runtime...", 10);
    Drive target = {.drive = choice->drive, .sectors = choice->size};
    if (!parameters(choice->drive, &params) || params.sectors != choice->size || params.bytes_per_sector != SECTOR ||
        (params.flags & EDD_REMOVABLE) || !disk_read(&target, 0, 1, current) ||
        install_crc_update(UINT32_MAX, current, SECTOR) != choice->crc ||
        !install(&source, &target, &header, rollback)) {
        failure_screen("Update stopped", "Check the disk and available space before retrying.");
        show("Fenix86 BIOS updater: update failed\n");
        return;
    }
    popup(rollback ? "Rollback verified" : "Update verified");
    line(24, "Remove the USB drive before restarting.", WHITE);
    button(40, "Restart computer", true);
    show(rollback ? "Fenix86 BIOS updater: rollback verified\n" : "Fenix86 BIOS updater: update verified\n");
    while (key() != 13) { }
    out(0x64, 0xfe);
    out(0xcf9, 6);
    return;

invalid:
    message("Update package unavailable", "Check the USB drive and restart.", 0);
    show("Fenix86 BIOS updater: source validation failed\n");
    return;
canceled:
    message("Update canceled", "No changes made. Restart to exit.", 0);
    show("Fenix86 BIOS updater: canceled\n");
}
