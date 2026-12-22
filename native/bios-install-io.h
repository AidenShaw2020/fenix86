/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_BIOS_INSTALL_IO_H
#define FENIX86_BIOS_INSTALL_IO_H

#include "install-copy.h"

enum {
    CHUNK = 32, CHUNK_4K = 4, MAX_TARGETS = 9, HARD_DISK = 0x80,
    EDD_READ = 0x4200, EDD_WRITE = 0x4300, EDD_REMOVABLE = 1 << 2,
};

typedef struct __attribute__((packed)) {
    uint16_t size, flags;
    uint32_t cylinders, heads, sectors_per_track;
    uint64_t sectors;
    uint16_t bytes_per_sector;
    uint32_t dpte;
} DriveParameters;

typedef struct __attribute__((packed)) {
    uint16_t size, count, offset, segment;
    uint64_t lba;
} DiskPacket;

typedef struct {
    unsigned drive, sector_bytes;
    uint64_t first, sectors;
    bool read_as_4k;
    InstallTarget kind;
} Drive;

_Static_assert(sizeof(DriveParameters) == 30 && sizeof(DiskPacket) == 16, "EDD packet layout");

extern unsigned bios_install_key(void);
extern void bios_install_show(unsigned character);
extern bool bios_install_transfer(unsigned drive, DiskPacket *packet, unsigned function);
extern bool bios_install_parameters(unsigned drive, DriveParameters *parameters);

static void out(uint16_t port, uint8_t value)
{
    __asm__ volatile("outb %0, %1" :: "a"(value), "Nd"(port));
}

static uint8_t in(uint16_t port)
{
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static void serial_init(void)
{
    out(0x3f9, 0);
    out(0x3fb, 0x80);
    out(0x3f8, 1);
    out(0x3f9, 0);
    out(0x3fb, 3);
}

static void show_char(char c)
{
    for (unsigned retry = 0; retry < 20000; ++retry) {
        if (in(0x3fd) & 0x20) {
            out(0x3f8, (uint8_t)c);
            break;
        }
    }
#ifndef INSTALL_GRAPHICS
    bios_install_show((uint8_t)c);
#endif
}

static void show(const char *text)
{
    while (*text) {
        if (*text == '\n')
            show_char('\r');
        show_char(*text++);
    }
}

static inline void decimal(uint32_t number)
{
    char digits[10];
    unsigned length = 0;
    do {
        digits[length++] = (char)('0' + number % 10);
        number /= 10;
    } while (number);
    while (length)
        show_char(digits[--length]);
}

static bool parameters(unsigned drive, DriveParameters *params)
{
    params->size = sizeof(*params);
    return bios_install_parameters(drive, params) && params->size >= 26 &&
           (params->bytes_per_sector == INSTALL_SECTOR || params->bytes_per_sector == INSTALL_SECTOR_4K) &&
           params->sectors;
}

static bool disk_io(const Drive *drive, uint64_t lba, unsigned sectors,
                    const void *buffer, unsigned function)
{
    const unsigned max_sectors = drive->sector_bytes == INSTALL_SECTOR_4K ? CHUNK_4K : CHUNK;
    if (!sectors || sectors > max_sectors || lba >= drive->sectors ||
        sectors > drive->sectors - lba)
        return false;
    _Alignas(4) DiskPacket packet = {
        .size = sizeof(packet), .count = (uint16_t)sectors,
        .offset = (uint16_t)(uintptr_t)buffer, .lba = lba,
    };
    return bios_install_transfer(drive->drive, &packet, function) && packet.count == sectors;
}

static inline bool disk_read(void *context, uint64_t lba, unsigned sectors, void *buffer)
{
    Drive *drive = context;
    if (drive->read_as_4k)
        return disk_io(drive, drive->first + lba * 8u, sectors * 8u, buffer, EDD_READ);
    return disk_io(drive, lba + drive->first, sectors, buffer, EDD_READ);
}

static inline bool disk_write(void *context, uint64_t lba, unsigned sectors, const void *buffer)
{
    return disk_io(context, lba, sectors, buffer, EDD_WRITE);
}

#endif
