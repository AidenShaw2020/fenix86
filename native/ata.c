/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ata.h"
#include "pci_host.h"
#include "boot.h"
#include "storage_pci.h"
#include "x86.h"
#include <string.h>

enum { ATA_ERR = 1, ATA_DRQ = 8, ATA_DF = 0x20, ATA_BSY = 0x80 };

static void settle(const BareAta *ata)
{
    for (unsigned i = 0; i < 4; ++i)
        in8(ata->control);
}

static bool wait_status(const BareAta *ata, bool require_data)
{
    uint64_t deadline = bare_time_us() + 200000;
    for (unsigned i = 0; i < 1000000; ++i) {
        uint8_t status = in8(ata->control);
        if (!status || status == 0xff)
            return false;
        if (!(status & ATA_BSY)) {
            if (require_data && (status & (ATA_ERR | ATA_DF)))
                return false;
            if (!require_data || (status & ATA_DRQ))
                return true;
        }
        if (bare_time_us() >= deadline)
            break;
        cpu_pause();
    }
    return false;
}

static void hash_identify_word(UpgradeHash *hash, unsigned index, uint16_t word)
{
    if ((index >= 10 && index <= 19) || (index >= 23 && index <= 46)) {
        const uint8_t bytes[] = {(uint8_t)word, (uint8_t)(word >> 8)};
        upgrade_hash_add(hash, bytes, sizeof(bytes));
    }
}

static bool identify_disk(BareAta *ata)
{
    if (in8(ata->control) == 0xff)
        return false;

    out8(ata->control, 2); /* Poll with the ATA interrupt disabled. */
    out8(ata->io + 6, (uint8_t)(0xa0 | (ata->device << 4)));
    settle(ata);
    if (!wait_status(ata, false))
        return false;
    for (unsigned reg = 2; reg <= 5; ++reg)
        out8(ata->io + reg, 0);
    out8(ata->io + 7, 0xec);
    settle(ata);
    if (!wait_status(ata, true))
        return false;

    uint16_t words[256];
    for (unsigned i = 0; i < 256; ++i)
        words[i] = in16(ata->io);
    if (!(words[49] & (1u << 9)))
        return false;
    uint64_t sectors = words[60] | ((uint32_t)words[61] << 16);
    if ((words[83] & 0xc400u) == 0x4400u) {
        uint64_t extended = 0;
        for (unsigned i = 0; i < 4; ++i)
            extended |= (uint64_t)words[100 + i] << (i * 16);
        if (extended > sectors)
            sectors = extended;
    } else if (sectors > 0x10000000) {
        return false;
    }
    if (!sectors || sectors > BARE_GUEST_DISK_MAX / 512)
        return false;
    if ((words[106] & 0xd000u) == 0x5000u &&
        (words[117] != 256 || words[118] != 0))
        return false;
    bare_disk_model(ata->model, (const uint8_t *)(words + 27), true);
    ata->sectors = sectors;
    UpgradeHash hash;
    upgrade_hash_init(&hash);
    for (unsigned i = 10; i <= 46; ++i)
        hash_identify_word(&hash, i, words[i]);
    upgrade_hash_finish(&hash, ata->identity);
    return true;
}

bool bare_ata_open(BareAta *ata, unsigned slot)
{
    /* Primary slave, secondary master and secondary slave. */
    if (slot > 2)
        return false;
    *ata = slot == 0 ? (BareAta){.io = 0x1f0, .control = 0x3f6, .device = 1} :
                       (BareAta){.io = 0x170, .control = 0x376, .device = slot == 2};
    return identify_disk(ata);
}

/* Some firmware leaves PCI IDE in native I/O mode. Only inspect already
 * enabled channels. Do not reprogram the controller or probe MMIO BARs. */
bool bare_ata_next_native(BareAta *ata, unsigned *cursor)
{
    while (*cursor < 65536u * 4) {
        unsigned location = *cursor / 4;
        BarePci controller;
        if (!bare_pci_next(0x0101, &location, &controller))
            return false;
        unsigned base = (location - 1) * 4;
        if (*cursor < base)
            *cursor = base;
        if (!(bare_pci_read(controller, 4) & 1)) {
            *cursor = location * 4;
            continue;
        }
        unsigned mode = bare_pci_read(controller, 8) >> 8;
        while (*cursor < location * 4) {
            unsigned unit = (*cursor)++ - base, channel = unit >> 1;
            if (!(mode & (1u << (channel * 2))))
                continue;
            uint32_t cmd = bare_pci_read(controller, 0x10 + channel * 8);
            uint32_t ctl = bare_pci_read(controller, 0x14 + channel * 8);
            if ((cmd & 7) != 1 || (ctl & 3) != 1 || cmd < 0x400 || ctl < 0x400 ||
                cmd > 0xfff9 || ctl > 0xfffd || (cmd & ~7u) == (ctl & ~7u))
                continue;
            *ata = (BareAta){.io = cmd & ~7u, .control = (ctl & ~3u) + 2, .device = unit & 1};
            if (identify_disk(ata))
                return true;
        }
    }
    return false;
}

bool bare_ata_open_primary_master(BareAta *ata)
{
    *ata = (BareAta){.io = 0x1f0, .control = 0x3f6, .device = 0};
    return identify_disk(ata);
}

static bool ata_begin(const BareAta *ata, uint32_t lba, unsigned sectors, bool write)
{
    uint64_t end = (uint64_t)lba + sectors;
    bool extended = end > UINT32_C(0x10000000);
    if (!sectors || sectors > BARE_STORAGE_READ_MAX || end > ata->sectors)
        return false;
    out8(ata->io + 6, (uint8_t)(0xe0 | (ata->device << 4) | (extended ? 0 : lba >> 24)));
    settle(ata);
    if (!wait_status(ata, false))
        return false;
    if (extended) {
        out8(ata->io + 1, 0);
        out8(ata->io + 2, 0);
        out8(ata->io + 3, (uint8_t)(lba >> 24));
        out8(ata->io + 4, 0);
        out8(ata->io + 5, 0);
        out8(ata->io + 1, 0);
    }
    out8(ata->io + 2, (uint8_t)sectors);
    out8(ata->io + 3, (uint8_t)lba);
    out8(ata->io + 4, (uint8_t)(lba >> 8));
    out8(ata->io + 5, (uint8_t)(lba >> 16));
    out8(ata->io + 7, write ? (extended ? 0x34 : 0x30) : (extended ? 0x24 : 0x20));
    settle(ata);
    return wait_status(ata, true);
}

static bool command_done(const BareAta *ata, unsigned timeout)
{
    uint64_t deadline = bare_time_us() + timeout;
    do {
        uint8_t status = in8(ata->control);
        if (!status || status == 0xff)
            return false;
        if (!(status & ATA_BSY))
            return !(status & (ATA_DRQ | ATA_ERR | ATA_DF));
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static bool flush_cache(const BareAta *ata)
{
    out8(ata->io + 7, 0xe7);
    settle(ata);
    return command_done(ata, 2000000);
}

bool bare_ata_read_run(const BareAta *ata, uint32_t lba, unsigned sectors, uint8_t *bytes)
{
    static bool reported_batch;
    if (!ata_begin(ata, lba, sectors, false))
        return false;
    for (unsigned i = 0; i < sectors; ++i) {
        if (i && !wait_status(ata, true))
            return false;
        size_t words = 256;
        __asm__ volatile("rep insw" : "+D"(bytes), "+c"(words) : "d"(ata->io) : "memory");
        settle(ata);
    }
    if (!command_done(ata, 200000))
        return false;
    if (sectors > 1 && !reported_batch) {
        reported_batch = true;
        bare_serial("Fenix86: PATA multi-sector read completed\n");
    }
    return true;
}

bool bare_ata_read(const BareAta *ata, uint32_t lba, uint8_t *bytes)
{
    return bare_ata_read_run(ata, lba, 1, bytes);
}

bool bare_ata_write(const BareAta *ata, uint32_t lba, const uint8_t *bytes)
{
    if (!ata_begin(ata, lba, 1, true))
        return false;
    size_t words = 256;
    __asm__ volatile("rep outsw" : "+S"(bytes), "+c"(words) : "d"(ata->io) : "memory");
    settle(ata);
    return command_done(ata, 200000) && flush_cache(ata);
}

static bool s3_identify_disk(const BareAta *ata, BareAta *current)
{
    *current = *ata;
    return ata->sectors && identify_disk(current) && current->sectors == ata->sectors &&
           !memcmp(current->identity, ata->identity, sizeof(ata->identity));
}

static bool s3_disk_fingerprint(const BareAta *ata, uint8_t digest[32])
{
    const uint32_t last = (uint32_t)(ata->sectors - 1);
    /* Sector zero carries the settings marker and the boot record. The
       following two sectors include both settings journal copies. */
    const uint32_t samples[] = {0, last < 1 ? last : 1, last < 2 ? last : 2, last / 2, last};
    UpgradeHash hash;
    upgrade_hash_init(&hash);
    uint8_t sector[512];
    for (unsigned i = 0; i < sizeof(samples) / sizeof(*samples); ++i) {
        if (!bare_ata_read(ata, samples[i], sector))
            return false;
        upgrade_hash_add(&hash, sector, sizeof(sector));
    }
    upgrade_hash_finish(&hash, digest);
    return true;
}

bool bare_ata_s3_save(const BareAta *ata, bool writable, uint8_t digest[32])
{
    BareAta current;
    /* IDENTIFY selected the verified device. Flush before sampling it. */
    return s3_identify_disk(ata, &current) &&
           (!writable || (command_done(&current, 200000) && flush_cache(&current))) &&
           s3_disk_fingerprint(&current, digest);
}

bool bare_ata_s3_restore(BareAta *ata, const uint8_t digest[32])
{
    BareAta current;
    uint8_t current_digest[32];
    if (!s3_identify_disk(ata, &current) || !s3_disk_fingerprint(&current, current_digest) ||
        memcmp(current_digest, digest, sizeof(current_digest))) {
        ata->sectors = 0;
        return false;
    }
    *ata = current;
    return true;
}

static bool packet_receive(const void *context, const uint8_t command[16], uint8_t *data,
                           unsigned length, unsigned *actual)
{
    const BareAta *ata = context;
    out8(ata->io + 6, (uint8_t)(0xa0 | (ata->device << 4)));
    settle(ata);
    if (!wait_status(ata, false) || (in8(ata->control) & ATA_DRQ))
        return false;
    out8(ata->io + 1, 0); /* PIO, overlap disabled. */
    const unsigned limit = length ? length : 2048;
    out8(ata->io + 4, (uint8_t)limit);
    out8(ata->io + 5, (uint8_t)(limit >> 8));
    out8(ata->io + 7, 0xa0);
    settle(ata);
    if (!wait_status(ata, true) || (in8(ata->io + 2) & 3) != 1)
        return false;
    for (unsigned i = 0; i < ata->packet_words * 2u; i += 2)
        out16(ata->io, command[i] | (uint16_t)command[i + 1] << 8);
    settle(ata);

    unsigned received = 0;
    for (unsigned phase = 0; phase < 32; ++phase) {
        if (!wait_status(ata, false))
            return false;
        uint8_t status = in8(ata->io + 7);
        if (status & (ATA_ERR | ATA_DF))
            return false;
        if (!(status & ATA_DRQ)) {
            if (actual)
                *actual = received;
            return actual || received == length;
        }
        if ((in8(ata->io + 2) & 3) != 2)
            return false;

        unsigned count = in8(ata->io + 4);
        count |= (unsigned)in8(ata->io + 5) << 8;
        if (count == 0 || count > length - received)
            return false;
        for (unsigned i = 0; i < count; i += 2) {
            uint16_t word = in16(ata->io);
            data[received + i] = (uint8_t)word;
            if (i + 1 < count)
                data[received + i + 1] = (uint8_t)(word >> 8);
        }
        received += count;
        settle(ata);
    }
    return false;
}

static bool packet(const void *context, const uint8_t command[16], uint8_t *data, unsigned length)
{
    return packet_receive(context, command, data, length, NULL);
}

static uint32_t read_be32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 |
           (uint32_t)bytes[2] << 8 | bytes[3];
}

uint32_t bare_atapi_capacity(const void *context, BareAtapiPacket transfer)
{
    const uint8_t capacity_command[16] = {0x25};
    const uint8_t sense_command[16] = {0x03, 0, 0, 0, 18};
    uint8_t capacity[8];
    for (unsigned attempt = 0; !transfer(context, capacity_command, capacity, sizeof(capacity)); ++attempt) {
        uint8_t sense[18];
        if (attempt == 2 || !transfer(context, sense_command, sense, sizeof(sense)))
            return 0;
        /* A replacement can report no medium, then unit attention, before
         * accepting commands for the new disc. Retry only those conditions. */
        const unsigned key = sense[2] & 15;
        if (key != 6 && (key != 2 || sense[12] != 0x3a))
            return 0;
    }
    uint32_t last = read_be32(capacity);
    if (last == UINT32_MAX || read_be32(capacity + 4) != 2048)
        return 0;
    return last + 1;
}

bool bare_atapi_read_sector(const void *context, BareAtapiPacket transfer, uint32_t lba, uint8_t *bytes)
{
    const uint8_t command[16] = {
        0x28, 0, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16),
        (uint8_t)(lba >> 8), (uint8_t)lba, 0, 0, 1,
    };
    return transfer(context, command, bytes, 2048);
}

static bool identify_atapi_device(BareAta *ata, UpgradeHash *identity, unsigned device)
{
    *ata = (BareAta){.io = 0x170, .control = 0x376, .device = device};
    if (in8(ata->control) == 0xff)
        return false;
    out8(ata->control, 2);
    out8(ata->io + 6, (uint8_t)(0xa0 | (ata->device << 4)));
    settle(ata);
    if (!wait_status(ata, false))
        return false;
    out8(ata->io + 7, 0xa1); /* IDENTIFY PACKET DEVICE. */
    settle(ata);
    if (!wait_status(ata, true))
        return false;
    uint16_t config = in16(ata->io);
    for (unsigned i = 1; i < 256; ++i) {
        const uint16_t word = in16(ata->io);
        if (identity)
            hash_identify_word(identity, i, word);
    }
    if (((config >> 8) & 31) != 5 || (config & 3) > 1)
        return false;
    ata->packet_words = (config & 1) ? 8 : 6;
    return true;
}

bool bare_atapi_media_event_unchanged(const void *context, BareAtapiReceive receive)
{
    const uint8_t event[16] = {0x4a, 1, 0, 0, 1u << 4, 0, 0, 0, 8};
    uint8_t response[8];
    unsigned length;
    if (!receive(context, event, response, sizeof(response), &length)) {
        const uint8_t request_sense[16] = {0x03, 0, 0, 0, 18};
        uint8_t sense[18];
        /* Pre-MMC drives may lack event notification. The fingerprint and
           strict readiness check still apply when the command is unsupported. */
        return receive(context, request_sense, sense, sizeof(sense), NULL) &&
            (sense[0] & 0x7e) == 0x70 && (sense[2] & 15) == 5 &&
            (sense[12] == 0x20 || sense[12] == 0x24);
    }
    if (length >= 4 && (response[2] & 0x80))
        return true;
    return length == sizeof(response) && (response[2] & 7) == 4 &&
        (response[4] & 15) == 0 && (response[5] & 3) == 2;
}

bool bare_atapi_open(BareAta *ata)
{
    if (!identify_atapi_device(ata, NULL, 1) && !identify_atapi_device(ata, NULL, 0))
        return false;
    ata->sectors = bare_atapi_capacity(ata, packet);
    if (ata->sectors)
        bare_atapi_media_event_unchanged(ata, packet_receive); /* Explicit mount accepts the selected disc. */
    return ata->sectors != 0;
}

static bool atapi_s3_ready(const void *context, BareAtapiReceive receive)
{
    static const uint8_t test_ready[16] = {0};
    static const uint8_t request_sense[16] = {0x03, 0, 0, 0, 18};
    uint8_t sense[18];
    if (receive(context, test_ready, NULL, 0, NULL))
        return true;
    if (!receive(context, request_sense, sense, sizeof(sense), NULL))
        return false;
    /* A reset does not imply the disc was changed. Other attention and
       not-ready conditions must not be cleared and retried as the old mount. */
    if ((sense[0] & 0x7e) != 0x70 || (sense[2] & 15) != 6 || sense[12] != 0x29)
        return false;
    return receive(context, test_ready, NULL, 0, NULL);
}

bool bare_atapi_s3_fingerprint(const void *context, BareAtapiReceive receive,
                              uint64_t expected_sectors, UpgradeHash *hash)
{
    if (!expected_sectors || !atapi_s3_ready(context, receive))
        return false;
    if (!bare_atapi_media_event_unchanged(context, receive)) {
        bare_serial("Fenix86: S3 ATAPI medium change reported\n");
        return false;
    }
    const uint8_t read_capacity[16] = {0x25};
    uint8_t capacity[8];
    if (!receive(context, read_capacity, capacity, sizeof(capacity), NULL) ||
        (uint64_t)read_be32(capacity) + 1 != expected_sectors ||
        read_be32(capacity + 4) != 2048)
        return false;

    const uint32_t last = (uint32_t)(expected_sectors - 1);
    const uint32_t samples[] = {0, last < 16 ? last : 16, (uint32_t)(expected_sectors / 2), last};
    uint8_t data[2048];
    for (unsigned i = 0; i < sizeof(samples) / sizeof(*samples); ++i) {
        const uint32_t lba = samples[i];
        const uint8_t read[16] = {
            0x28, 0, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16),
            (uint8_t)(lba >> 8), (uint8_t)lba, 0, 0, 1,
        };
        if (!receive(context, read, data, sizeof(data), NULL))
            return false;
        upgrade_hash_add(hash, data, sizeof(data));
    }
    return true;
}

bool bare_atapi_s3_probe(BareAta *ata, uint64_t expected_sectors, uint8_t digest[32])
{
    UpgradeHash hash;
    upgrade_hash_init(&hash);
    if (!identify_atapi_device(ata, &hash, ata->device) || !bare_atapi_s3_fingerprint(ata, packet_receive, expected_sectors, &hash))
        return false;
    upgrade_hash_finish(&hash, digest);
    ata->sectors = expected_sectors;
    return true;
}

bool bare_atapi_read(const BareAta *ata, uint32_t lba, uint8_t *bytes)
{
    return lba < ata->sectors && bare_atapi_read_sector(ata, packet, lba, bytes);
}
