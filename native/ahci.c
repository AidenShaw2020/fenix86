/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "laptop/suspend.h"
#include "storage_pci.h"
#include "ata.h"
#include "settings.h"
#include "x86.h"
#include <string.h>
#include <stdio.h>

enum {
    GHC = 0x04, IMPLEMENTED = 0x0c, CAP2 = 0x24, BOHC = 0x28,
    CLB = 0x00, FB = 0x08, IS = 0x10, IE = 0x14, CMD = 0x18, TFD = 0x20,
    SIG = 0x24, SSTS = 0x28, SCTL = 0x2c, SERR = 0x30, SACT = 0x34, CI = 0x38,
    ST = 1, FRE = 1 << 4, FR = 1 << 14, CR = 1 << 15,
    ATAPI = 1 << 24,
    TASK_FILE_ERROR = 1u << 30, PACKET = 0xa0, IDENTIFY_PACKET = 0xa1,
    PORT_LINK_CHANGED = (1 << 6) | (1 << 22),
    READ_DMA_EXT = 0x25, WRITE_DMA_EXT = 0x35, FLUSH_EXT = 0xea, IDENTIFY = 0xec,
};

static const uint32_t atapi_signature = 0xeb140101u;

typedef struct {
    uint16_t flags, regions;
    volatile uint32_t transferred;
    uint64_t table;
    uint32_t reserved[4];
} CommandHeader;

typedef struct {
    uint8_t fis[64], packet[16], reserved[48];
    uint64_t data;
    uint32_t zero, count;
} CommandTable;

_Static_assert(sizeof(CommandHeader) == 32, "AHCI command header");
_Static_assert(offsetof(CommandTable, data) == 128, "AHCI PRDT");

typedef struct {
    _Alignas(1024) CommandHeader commands[32];
    _Alignas(256) uint8_t received_fis[256];
    _Alignas(128) CommandTable table;
    _Alignas(512) uint8_t sector[512 * BARE_STORAGE_READ_MAX];
} PortDma;

typedef struct {
    volatile uint32_t *port;
    PortDma *dma;
    BarePci controller;
    uint64_t blocks;
    unsigned block_bytes;
    bool removed;
} Disk;

#include "volume.h"
#include "ftp/volumes.h"
static uint32_t local_id;
void bare_ahci_local(uint32_t id) { local_id = id; }

static bool ftp_only;
enum { GUEST_DRIVES = FTP_PORTS };
/* Keep one DMA buffer for probing after both guest disks and settings attach. */
static PortDma buffers[GUEST_DRIVES + 2];
static Disk guest_disks[GUEST_DRIVES], settings_disk;
static unsigned settings_count;
static PortDma optical_dma;
static Disk optical_drive;

#define REG(base, offset) ((base)[(offset) / 4])

static uint32_t port_map(BarePci device, volatile uint32_t *controller)
{
    return bare_ahci_ports(device, (uintptr_t)controller, REG(controller, IMPLEMENTED));
}

static bool wait_clear(volatile uint32_t *reg, uint32_t mask, uint32_t timeout)
{
    uint64_t until = bare_time_us() + timeout;
    do {
        if (!(*reg & mask))
            return true;
        cpu_pause();
    } while (bare_time_us() < until);
    return false;
}

static void write_address(volatile uint32_t *port, unsigned reg, const void *address)
{
    uint64_t physical = (uintptr_t)address;
    REG(port, reg) = (uint32_t)physical;
    REG(port, reg + 4) = (uint32_t)(physical >> 32);
}

static bool stop_port(volatile uint32_t *port)
{
    REG(port, CMD) &= ~(uint32_t)ST;
    if (!wait_clear(&REG(port, CMD), CR, 500000))
        return false;
    REG(port, CMD) &= ~(uint32_t)FRE;
    return wait_clear(&REG(port, CMD), FR, 500000);
}

/* Probe only, before any guest I/O. Preserve the actual failed check:
 * a ready TFD alone says nothing about the received byte count or geometry. */
static char id_status[42];
const char *bare_ahci_identify_status(void) { return id_status; }

static bool id_failure(const char *reason, uint32_t value)
{
    snprintf(id_status, sizeof(id_status), "ID %s %08x", reason, value);
    return false;
}

static bool wait_running(volatile uint32_t *port, uint32_t mask)
{
    uint64_t until = bare_time_us() + 500000;
    do {
        if ((REG(port, CMD) & mask) == mask) return true;
        cpu_pause();
    } while (bare_time_us() < until);
    return false;
}

static bool send_request(Disk *disk, uint8_t opcode, uint32_t lba, unsigned blocks,
                         const uint8_t packet[16], unsigned bytes, unsigned *actual)
{
    volatile uint32_t *port = disk->port;
    PortDma *dma = disk->dma;
    bool write = opcode == WRITE_DMA_EXT;
    if ((REG(port, SSTS) & 0xf0f) != 0x103 || (REG(port, IS) & PORT_LINK_CHANGED))
        disk->removed = true;
    if (disk->removed || bytes > sizeof(dma->sector) || !wait_clear(&REG(port, TFD), 0x88, 500000) ||
        REG(port, CI) || REG(port, SACT))
        return false;
    CommandTable *table = &dma->table;
    memset(table, 0, sizeof(*table));
    dma->commands[0] = (CommandHeader){.flags = 5 | (packet ? 1u << 5 : 0) | (write ? 1u << 6 : 0),
                                       .regions = bytes != 0, .table = (uintptr_t)table};
    if (bytes) {
        table->data = (uintptr_t)dma->sector;
        table->count = bytes - 1;
    }
    table->fis[0] = 0x27;
    table->fis[1] = 0x80;
    table->fis[2] = opcode;
    if (packet) {
        memcpy(table->packet, packet, sizeof(table->packet));
        /* The HBA moves PIO data into the PRDT just as it does for IDENTIFY. */
        table->fis[5] = (uint8_t)bytes;
        table->fis[6] = (uint8_t)(bytes >> 8);
    } else if (opcode == READ_DMA_EXT || write) {
        table->fis[4] = (uint8_t)lba;
        table->fis[5] = (uint8_t)(lba >> 8);
        table->fis[6] = (uint8_t)(lba >> 16);
        table->fis[7] = 0x40;
        table->fis[8] = (uint8_t)(lba >> 24);
        table->fis[12] = (uint8_t)blocks;
    }
    /* Preserve any link-change interrupt which may arrive while setting up this command. */
    REG(port, IS) = UINT32_MAX & ~PORT_LINK_CHANGED;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    if (REG(port, IS) & PORT_LINK_CHANGED) {
        disk->removed = true;
        return false;
    }
    REG(port, CI) = 1;
    if (packet) {
        const uint64_t deadline = bare_time_us() + 500000;
        while ((REG(port, CI) & 1) && !(REG(port, IS) & (TASK_FILE_ERROR | PORT_LINK_CHANGED)) &&
               bare_time_us() < deadline)
            cpu_pause();
        if (REG(port, CI) & 1) {
            if (REG(port, IS) & TASK_FILE_ERROR) {
                /* Retire the failed slot without resetting the drive's sense data. */
                REG(port, CMD) &= ~(uint32_t)ST;
                if (wait_clear(&REG(port, CMD), CR, 500000) && !REG(port, CI))
                    REG(port, CMD) |= ST;
            }
            return false;
        }
    } else if (!wait_clear(&REG(port, CI), 1, opcode == IDENTIFY ? 5000000 :
                                               opcode == FLUSH_EXT ? 2000000 : 500000)) {
        return false;
    }
    if (REG(port, IS) & PORT_LINK_CHANGED)
        disk->removed = true;
    if (disk->removed || (REG(port, IS) & 0x7d000000u) || (REG(port, TFD) & 0x21))
        return false;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const unsigned transferred = dma->commands[0].transferred;
    if (actual)
        *actual = transferred;
    return transferred <= bytes && (actual || transferred == bytes);
}

static bool send_command(Disk *disk, uint8_t opcode, uint32_t lba, unsigned blocks)
{
    const unsigned bytes = opcode == IDENTIFY || opcode == IDENTIFY_PACKET ? 512 : blocks * disk->block_bytes;
    return send_request(disk, opcode, lba, blocks, NULL, bytes, NULL);
}

static uint16_t identify_word(const PortDma *dma, unsigned index)
{
    return dma->sector[index * 2] | (uint16_t)dma->sector[index * 2 + 1] << 8;
}

static bool identify_transfer(Disk *disk)
{
    volatile uint32_t *port = disk->port;
    if (send_command(disk, IDENTIFY, 0, 0)) return true;
    const uint32_t irq = REG(port, IS), tfd = REG(port, TFD);
    if (disk->removed) return id_failure("link", REG(port, SSTS));
    if (irq & 0x7d000000u) return id_failure("PxIS", irq);
    if (tfd & 0xa9) return id_failure("PxTFD", tfd);
    if (REG(port, CI)) return id_failure("timeout CI", REG(port, CI));
    if (REG(port, SACT)) return id_failure("active", REG(port, SACT));
    return id_failure("bytes", disk->dma->commands[0].transferred);
}

static uint64_t identify(Disk *disk)
{
    const PortDma *dma = disk->dma;
    if (!identify_transfer(disk)) return 0;
    if (!(identify_word(dma, 83) & (1u << 10)))
        return id_failure("no LBA48 w83", identify_word(dma, 83));
    disk->block_bytes = 512;
    if ((identify_word(dma, 106) & 0xd000) == 0x5000) {
        const unsigned words = identify_word(dma, 117) | (unsigned)identify_word(dma, 118) << 16;
        if (words != 256 && words != 2048)
            return id_failure("sector words", words);
        disk->block_bytes = words * 2;
    }
    uint64_t count = 0;
    for (unsigned i = 0; i < 4; ++i)
        count |= (uint64_t)identify_word(dma, 100 + i) << (i * 16);
    if (!count || count > BARE_GUEST_DISK_MAX / disk->block_bytes)
        return id_failure("capacity high", (uint32_t)(count >> 32));
    return count;
}

/* Only initial discovery, before any commands or device identity are
 * retained. Some BIOSes leave aggressive link power management enabled.
 * Partial/Slumber can report DET=1. Never interpret this as a ready disk. */
static bool discovery_link(volatile uint32_t *port)
{
    uint32_t status = REG(port, SSTS);
    if ((status & 0xf0f) == 0x103) return true;
    unsigned ipm = (status >> 8) & 15, det = status & 15;
    if ((ipm != 2 && ipm != 6) || (det != 1 && det != 3))
        return id_failure("link", status);
    if (REG(port, CI) || REG(port, SACT) || !wait_clear(&REG(port, CMD), 0xf0000000u, 100000))
        return id_failure("wake busy", REG(port, CMD));
    bare_serial("Fenix86: requesting active SATA link\n");
    REG(port, CMD) = (REG(port, CMD) & 0x03ffffffu) | (1u << 28);
    uint64_t until = bare_time_us() + 500000;
    do {
        status = REG(port, SSTS);
        if ((status & 0xf0f) == 0x103 && !(REG(port, CMD) >> 28)) return true;
        cpu_pause();
    } while (bare_time_us() < until);
    return id_failure("wake link", status);
}

static bool prepare_disk(volatile uint32_t *port)
{
    if (REG(port, CI) || REG(port, SACT))
        return id_failure("active", REG(port, CI) | REG(port, SACT));
    if (!discovery_link(port)) return false;
    if (REG(port, SIG) != 0x101) return id_failure("signature", REG(port, SIG));
    /* Keep the link awake across stop/start and subsequent polled I/O.
     * Preserve speed and DET, never initiate a COMRESET. */
    REG(port, CMD) &= ~((3u << 26) | (15u << 28));
    REG(port, SCTL) |= 3u << 8;
    if (!stop_port(port)) return id_failure("stop", REG(port, CMD));
    return discovery_link(port);
}

static bool start_port(Disk *disk)
{
    volatile uint32_t *port = disk->port;
    PortDma *dma = disk->dma;
    memset(dma->commands, 0, sizeof(dma->commands));
    memset(dma->received_fis, 0, sizeof(dma->received_fis));
    write_address(port, CLB, dma->commands);
    write_address(port, FB, dma->received_fis);
    REG(port, IE) = 0;
    REG(port, SERR) = UINT32_MAX;
    REG(port, IS) = UINT32_MAX;
    /* AHCI 10.3.1: program the receive buffer and enable FIS reception
     * before starting the command engine. Firmware may still be settling. */
    REG(port, CMD) |= FRE;
    if (!wait_running(port, FRE | FR))
        return id_failure("FIS engine", REG(port, CMD));
    if (!wait_clear(&REG(port, TFD), 0x88, 5000000))
        return id_failure("busy", REG(port, TFD));
    if ((REG(port, SSTS) & 0xf0f) != 0x103 || (REG(port, IS) & PORT_LINK_CHANGED))
        return id_failure("link", REG(port, SSTS));
    if (REG(port, CI) || REG(port, SACT) || (REG(port, CMD) & CR))
        return id_failure("not idle", REG(port, CMD));
    REG(port, CMD) |= ST;
    if (!wait_running(port, ST | CR))
        return id_failure("cmd engine", REG(port, CMD));
    return true;
}

/* Retry only initial discovery, only after an idle, stable port has been
 * stopped. Never retry a write, a hot-unplug or a resume identity check. */
static uint64_t probe_disk(Disk *disk)
{
    volatile uint32_t *port = disk->port;
    REG(port, CMD) &= ~(uint32_t)ATAPI;
    if (!start_port(disk)) return 0;
    uint64_t blocks = identify(disk);
    if (blocks || disk->removed || (REG(port, IS) & (PORT_LINK_CHANGED | 0x3d000000u)) ||
        (REG(port, SSTS) & 0xf0f) != 0x103 || REG(port, SACT) || REG(port, CI) ||
        (REG(port, TFD) & 0xa9) || REG(port, SIG) != 0x101 ||
        disk->dma->commands[0].transferred == 512)
        return blocks;
    if (!stop_port(port) || (REG(port, IS) & PORT_LINK_CHANGED) || !start_port(disk))
        return 0;
    bare_serial("Fenix86: retrying incomplete AHCI IDENTIFY once\n");
    return identify(disk);
}

static volatile uint32_t *claim_controller(BarePci device, const PortDma *dma, size_t dma_bytes)
{
    uintptr_t base = bare_ahci_base(device);
    if (!base)
        return NULL;
    volatile uint32_t *controller = (void *)base;
    if (!(controller[0] & (1u << 31)) &&
        (uint64_t)(uintptr_t)dma + dma_bytes - 1 > UINT32_MAX)
        return NULL;
    bare_pci_enable_dma(device);
    if (REG(controller, CAP2) & 1) {
        REG(controller, BOHC) |= 2;
        if (!wait_clear(&REG(controller, BOHC), 0x11, 2000000))
            return NULL;
    }
    REG(controller, GHC) = (REG(controller, GHC) | (1u << 31)) & ~2u;
    return controller;
}

static uint16_t ahci_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t ahci_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool ahci_name83_eq(const uint8_t ent[11], const char want[11])
{
    for (unsigned i = 0; i < 11; ++i) {
        uint8_t a = ent[i];
        uint8_t b = (uint8_t)want[i];
        if (a >= 'a' && a <= 'z')
            a = (uint8_t)(a - ('a' - 'A'));
        if (a != b)
            return false;
    }
    return true;
}

/* Read-only fail-closed check whether a candidate AHCI disk (512B or 4Kn) is
 * Fenix86's own boot, installed, live, or installer media (single MBR type-0xEF
 * ESP containing FENIX86.PAK, INSTALL.PAK, or INST4K.PAK in its FAT16/FAT32 root
 * directory). Assumes LBA 0 is already loaded in disk->dma->sector and never
 * writes to the disk. Returns false only when the disk is proven NOT to be
 * Fenix86 self-media (either non-0xEF MBR or complete error-free FAT root scan
 * reaching end-of-directory / EOC without a match). Any read failure, address
 * overflow, corrupt BPB/FAT chain, or incomplete traversal fails closed (true). */
static bool is_fenix86_self_media(Disk *disk)
{
    if (!disk || !disk->dma || disk->block_bytes < 512u ||
        disk->block_bytes > sizeof(disk->dma->sector))
        return true;
    const uint8_t *mbr = disk->dma->sector;
    if (mbr[510] != 0x55u || mbr[511] != 0xAAu)
        return false;
    if (mbr[450] != 0xEFu || mbr[466] != 0u || mbr[482] != 0u || mbr[498] != 0u)
        return false;
    const uint64_t part_first = ahci_le32(mbr + 454);
    const uint64_t part_count = ahci_le32(mbr + 458);
    if (!part_first || !part_count || part_first >= disk->blocks ||
        part_count > disk->blocks - part_first || part_first > UINT32_MAX)
        return true;
    if (!send_command(disk, READ_DMA_EXT, (uint32_t)part_first, 1))
        return true;
    const uint8_t *bpb = disk->dma->sector;
    const unsigned bps = ahci_le16(bpb + 11);
    const unsigned spc = bpb[13];
    const unsigned rsvd = ahci_le16(bpb + 14);
    const unsigned fats = bpb[16];
    const unsigned root_ents = ahci_le16(bpb + 17);
    const uint32_t fat16 = ahci_le16(bpb + 22);
    const uint32_t fat32 = ahci_le32(bpb + 36);
    if (bps != disk->block_bytes || !spc || (spc & (spc - 1u)) != 0u ||
        !rsvd || !fats || fats > 2u)
        return true;
    if (root_ents == 0 && fat16 == 0 && fat32 > 0) {
        uint32_t clus = ahci_le32(bpb + 44);
        const uint64_t data_off = (uint64_t)rsvd + (uint64_t)fats * fat32;
        if (clus < 2u || data_off >= part_count)
            return true;
        const uint64_t data_blks = part_count - data_off;
        const uint64_t max_clus = 2u + data_blks / spc;
        for (unsigned step = 0; step < 256u; ++step) {
            if (clus < 2u || (uint64_t)clus >= max_clus)
                return true;
            const uint64_t clus_off = (uint64_t)(clus - 2u) * spc;
            if (clus_off >= data_blks || (uint64_t)spc > data_blks - clus_off)
                return true;
            const uint64_t clus_lba = part_first + data_off + clus_off;
            if (clus_lba > UINT32_MAX || (uint64_t)(spc - 1u) > UINT32_MAX - clus_lba)
                return true;
            for (unsigned b = 0; b < spc; ++b) {
                if (!send_command(disk, READ_DMA_EXT, (uint32_t)(clus_lba + b), 1))
                    return true;
                const uint8_t *dir = disk->dma->sector;
                for (unsigned off = 0; off + 32u <= bps; off += 32u) {
                    const uint8_t first = dir[off];
                    if (first == 0x00u)
                        return false;
                    if (first == 0xE5u)
                        continue;
                    const uint8_t attr = dir[off + 11u];
                    if (attr == 0x0Fu || (attr & 0x18u) != 0u)
                        continue;
                    if (ahci_name83_eq(dir + off, "FENIX86 PAK") ||
                        ahci_name83_eq(dir + off, "BARE86  PAK") ||
                        ahci_name83_eq(dir + off, "INSTALL PAK") ||
                        ahci_name83_eq(dir + off, "INST4K  PAK"))
                        return true;
                }
            }
            const uint64_t fat_byte = (uint64_t)clus * 4u;
            const uint64_t fat_blk = fat_byte / bps;
            const unsigned fat_off = (unsigned)(fat_byte % bps);
            if (fat_blk >= fat32 || (uint64_t)rsvd + fat_blk >= part_count ||
                fat_off + 4u > bps)
                return true;
            const uint64_t fat_lba = part_first + (uint64_t)rsvd + fat_blk;
            if (fat_lba > UINT32_MAX ||
                !send_command(disk, READ_DMA_EXT, (uint32_t)fat_lba, 1))
                return true;
            const uint32_t next_clus = ahci_le32(disk->dma->sector + fat_off) & 0x0FFFFFFFu;
            if (next_clus >= 0x0FFFFFF8u)
                return false;
            if (next_clus < 2u || next_clus == clus || (uint64_t)next_clus >= max_clus)
                return true;
            clus = next_clus;
        }
        return true;
    } else if (root_ents > 0 && fat16 > 0) {
        const uint64_t root_off = (uint64_t)rsvd + (uint64_t)fats * fat16;
        const unsigned root_blks = ((unsigned)root_ents * 32u + bps - 1u) / bps;
        if (root_off >= part_count || !root_blks || root_blks > 256u ||
            root_blks > part_count - root_off)
            return true;
        const uint64_t root_lba = part_first + root_off;
        if (root_lba > UINT32_MAX || (uint64_t)(root_blks - 1u) > UINT32_MAX - root_lba)
            return true;
        for (unsigned b = 0; b < root_blks; ++b) {
            if (!send_command(disk, READ_DMA_EXT, (uint32_t)(root_lba + b), 1))
                return true;
            const uint8_t *dir = disk->dma->sector;
            for (unsigned off = 0; off + 32u <= bps; off += 32u) {
                const uint8_t first = dir[off];
                if (first == 0x00u)
                    return false;
                if (first == 0xE5u)
                    continue;
                const uint8_t attr = dir[off + 11u];
                if (attr == 0x0Fu || (attr & 0x18u) != 0u)
                    continue;
                if (ahci_name83_eq(dir + off, "FENIX86 PAK") ||
                    ahci_name83_eq(dir + off, "BARE86  PAK") ||
                    ahci_name83_eq(dir + off, "INSTALL PAK") ||
                    ahci_name83_eq(dir + off, "INST4K  PAK"))
                    return true;
            }
        }
        return false;
    }
    return true;
}

void bare_ahci_scan(unsigned guest_drives, bool want_settings)
{
    BarePci device;
    unsigned cursor = 0, reserved = 0, attached = 0;
    if (guest_drives > GUEST_DRIVES)
        return;
    while (bare_pci_next(0x0106, &cursor, &device)) {
        uint32_t address = bare_pci_read(device, 0x24) & ~15u;
        if (local_id)
            bare_disk_progress(BARE_CONTROLLER, "AHCI", 0, address, bare_pci_read(device, 0));
        volatile uint32_t *controller = claim_controller(device, buffers, sizeof(buffers));
        if (!controller)
            continue;
        uint32_t ports = port_map(device, controller);
        if (local_id) {
            bare_serial("Fenix86: AHCI ABAR ");
            bare_serial_hex(address);
            bare_serial(" PI ");
            bare_serial_hex(ports);
            bare_serial("\n");
            bare_disk_progress(BARE_NO_PORT, "AHCI", 0, address, ports);
        }
        for (unsigned i = 0; i < 32; ++i) {
            if (!(ports & (1u << i)))
                continue;
            volatile uint32_t *port = controller + (0x100 + i * 0x80) / 4;
            uint32_t link = REG(port, SSTS);
            if (local_id && bare_ahci_probe_link(link))
                bare_disk_progress(BARE_LINK, "AHCI", i, address, link);
            if (!bare_ahci_probe_link(link) || REG(port, SIG) == atapi_signature) continue;
            if (!prepare_disk(port)) {
                if (local_id)
                    bare_disk_progress(BARE_IDENTIFY, "AHCI", i, address, REG(port, TFD));
                continue;
            }
            Disk candidate = {.port = port, .controller = device, .dma = &buffers[reserved]};
            candidate.blocks = probe_disk(&candidate);
            if (local_id)
                bare_disk_progress(candidate.blocks ? BARE_SECTOR : BARE_IDENTIFY,
                                   "AHCI", i, address, REG(port, TFD));
            /* Exclude both marked settings disks and Fenix86's own boot/installed/installer media (512B & 4Kn). */
            const bool small = candidate.blocks * candidate.block_bytes == BARE_SETTINGS_SECTORS * UINT64_C(512);
            const bool lba0_ok = candidate.blocks && send_command(&candidate, READ_DMA_EXT, 0, 1);
            const bool settings = small && lba0_ok &&
                                  bare_settings_block_identity(candidate.dma->sector, candidate.block_bytes);
            const bool self_media = !settings && lba0_ok && (local_id ?
                !bare_disk_check(candidate.dma->sector, candidate.block_bytes, candidate.blocks - 1,
                                 ftp_only ? volume_word(candidate.dma->sector + 440) : local_id, "AHCI", i, address) : is_fenix86_self_media(&candidate));
            if (want_settings && small && !lba0_ok)
                settings_count = 2;
            if (settings && want_settings) {
                if (!settings_count) {
                    settings_count = 1;
                    settings_disk = candidate;
                    ++reserved;
                    continue;
                }
                settings_count = 2;
            } else if (lba0_ok && !settings && !self_media && attached < guest_drives &&
                       !candidate.removed && candidate.blocks) {
                guest_disks[attached++] = candidate;
                ++reserved;
                bare_serial(local_id ? "Fenix86: AHCI system partition candidate\n" : attached == 1 ? "Fenix86: AHCI companion attached\n" :
                                            "Fenix86: AHCI games companion attached\n");
                if (attached == guest_drives && !want_settings)
                    return;
                continue;
            } else if (self_media && !local_id) {
                bare_serial("Fenix86: AHCI skipped Fenix86 system media\n");
            }
            if (!stop_port(port))
                return; /* The probe DMA storage may still be in use. */
        }
    }
}

static bool read_disk(Disk *disk, uint32_t lba, unsigned sectors, uint8_t *output)
{
    const unsigned sectors_per_block = disk->block_bytes / 512;
    const uint64_t guest_sectors = disk->blocks * sectors_per_block;
    if (!output || !disk->port || disk->removed || !sectors || sectors > BARE_STORAGE_READ_MAX ||
        lba >= guest_sectors || sectors > guest_sectors - lba)
        return false;
    uint32_t block = lba / sectors_per_block;
    unsigned skip = lba % sectors_per_block;
    const unsigned limit = sizeof(disk->dma->sector) / disk->block_bytes;
    while (sectors) {
        unsigned blocks = (skip + sectors + sectors_per_block - 1) / sectors_per_block;
        if (blocks > limit)
            blocks = limit;
        unsigned copy = blocks * sectors_per_block - skip;
        if (copy > sectors)
            copy = sectors;
        if (!send_command(disk, READ_DMA_EXT, block, blocks))
            return false;
        memcpy(output, disk->dma->sector + skip * 512u, copy * 512u);
        output += copy * 512u;
        sectors -= copy;
        block += blocks;
        skip = 0;
    }
    return true;
}

static bool ahci_esp_read(void *ctx, uint32_t lba, unsigned sectors, uint8_t *buf)
{
    return read_disk((Disk *)ctx, lba, sectors, buf);
}

static bool probe_ports(BareEspDiskVisitor visitor, void *user_ctx, BareDiskTest report)
{
    if (!visitor && !report)
        return false;
    BarePci device;
    unsigned cursor = 0;
    PortDma *probe_dma = &buffers[GUEST_DRIVES + 1];
    while (bare_pci_next(0x0106, &cursor, &device)) {
        volatile uint32_t *controller = claim_controller(device, probe_dma, sizeof(*probe_dma));
        if (!controller) {
            if (report) report("AHCI", 0, 0, 0, NULL, NULL, "controller unavailable", NULL);
            continue;
        }
        const uint32_t ports = port_map(device, controller);
        for (unsigned i = 0; i < 32; ++i) {
            if (!(ports & (1u << i)))
                continue;
            volatile uint32_t *port = controller + (0x100 + i * 0x80) / 4;
            if (!bare_ahci_probe_link(REG(port, SSTS)) || REG(port, SIG) == atapi_signature) continue;
            if (!prepare_disk(port)) {
                if (report) report("AHCI", i, 0, 0, NULL, NULL, id_status, NULL);
                continue;
            }
            Disk candidate = {.port = port, .controller = device, .dma = probe_dma};
            candidate.blocks = probe_disk(&candidate);
            bool done = false;
            if (report) {
                char model[41] = {0};
                if (candidate.blocks) bare_disk_model(model, probe_dma->sector + 54, true);
                report("AHCI", i, candidate.blocks * candidate.block_bytes, candidate.block_bytes,
                       ahci_esp_read, &candidate, candidate.blocks ? NULL : id_status, model);
            } else if (!candidate.removed && candidate.blocks && candidate.block_bytes)
                done = visitor(ahci_esp_read, &candidate, user_ctx);
            if (!stop_port(port))
                return done;
            if (done)
                return true;
        }
    }
    return false;
}

bool bare_ahci_probe_esp(BareEspDiskVisitor visitor, void *user_ctx)
{
    return probe_ports(visitor, user_ctx, NULL);
}

void bare_ahci_test(BareDiskTest report)
{
    probe_ports(NULL, NULL, report);
}

static bool optical_receive(const void *context, const uint8_t packet[16],
                            uint8_t *data, unsigned length, unsigned *actual)
{
    (void)context;
    if (!send_request(&optical_drive, PACKET, 0, 0, packet, length, actual))
        return false;
    const unsigned copied = actual ? *actual : length;
    if (copied)
        memcpy(data, optical_dma.sector, copied);
    return true;
}

static bool optical_packet(const void *context, const uint8_t packet[16], uint8_t *data, unsigned length)
{
    return optical_receive(context, packet, data, length, NULL);
}

static bool quiesce_optical(void)
{
    volatile uint32_t *port = optical_drive.port;
    optical_drive.blocks = 0;
    optical_drive.removed = true;
    return stop_port(port) && !REG(port, CI) && !REG(port, SACT);
}

static bool attach_optical(void)
{
    const Disk previous = optical_drive;
    BarePci device;
    unsigned cursor = 0;
    while (bare_pci_next(0x0106, &cursor, &device)) {
        volatile uint32_t *controller = claim_controller(device, &optical_dma, sizeof(optical_dma));
        if (!controller)
            continue;
        const uint32_t ports = port_map(device, controller);
        for (unsigned i = 0; i < 32; ++i) {
            if (!(ports & (1u << i)))
                continue;
            volatile uint32_t *port = controller + (0x100 + i * 0x80) / 4;
            const bool known_port = port == previous.port && device.address == previous.controller.address;
            /* A stopped port can lose its signature over S3. Reidentify our
               previously owned port after reinstalling its receive FIS area. */
            if ((REG(port, SSTS) & 0xf0f) != 0x103 || (!known_port && REG(port, SIG) != atapi_signature) ||
                REG(port, CI) || REG(port, SACT) || !stop_port(port))
                continue;
            optical_drive = (Disk){.port = port, .controller = device, .dma = &optical_dma};
            REG(port, CMD) |= ATAPI;
            if (start_port(&optical_drive) && send_command(&optical_drive, IDENTIFY_PACKET, 0, 0)) {
                const uint16_t config = identify_word(&optical_dma, 0);
                if (((config >> 8) & 31) == 5 && (config & 3) <= 1)
                    return true;
            }
            if (!quiesce_optical())
                return false;
            optical_drive = previous;
        }
    }
    return false;
}

uint32_t bare_ahci_optical_open(void)
{
    if (optical_drive.port && !quiesce_optical())
        return 0;
    if (!attach_optical())
        return 0;
    optical_drive.blocks = bare_atapi_capacity(NULL, optical_packet);
    if (optical_drive.blocks)
        bare_atapi_media_event_unchanged(NULL, optical_receive);
    else
        quiesce_optical();
    return (uint32_t)optical_drive.blocks;
}

bool bare_ahci_optical_read(uint32_t lba, uint8_t *output)
{
    if (!output || !optical_drive.port || optical_drive.removed || lba >= optical_drive.blocks)
        return false;
    if (bare_atapi_read_sector(NULL, optical_packet, lba, output))
        return true;
    /* A disc change or read error invalidates this mount until the OSD reopens it. */
    optical_drive.blocks = 0;
    return false;
}

uint64_t bare_ahci_size(void) { return guest_disks[0].blocks * guest_disks[0].block_bytes; }
uint64_t bare_ahci_games_size(void) { return guest_disks[1].blocks * guest_disks[1].block_bytes; }

bool bare_ahci_read(uint32_t lba, unsigned sectors, uint8_t *output)
{
    static bool reported_batch;
    if (!read_disk(&guest_disks[0], lba, sectors, output))
        return false;
    if (sectors > 1 && !reported_batch) {
        reported_batch = true;
        bare_serial("Fenix86: AHCI batched read completed\n");
    }
    return true;
}

bool bare_ahci_games_read(uint32_t lba, unsigned sectors, uint8_t *output)
{
    return read_disk(&guest_disks[1], lba, sectors, output);
}

unsigned bare_ahci_block_bytes(void) { return guest_disks[0].block_bytes; }

static bool write_disk(Disk *disk, uint32_t lba, const uint8_t *input)
{
    if (!input || !disk->port || disk->removed || disk->blocks < 2)
        return false;
    const unsigned sectors_per_block = disk->block_bytes / 512;
    const uint32_t block = lba / sectors_per_block;
    if (block >= disk->blocks - 1 || REG(disk->port, CI) || REG(disk->port, SACT))
        return false;
    /* Update only the guest sector within the controller's native block. */
    if (sectors_per_block > 1 && !send_command(disk, READ_DMA_EXT, block, 1))
        return false;
    memcpy(disk->dma->sector + (lba % sectors_per_block) * 512u, input, 512);
    return send_command(disk, WRITE_DMA_EXT, block, 1) && send_command(disk, FLUSH_EXT, 0, 0);
}

/* Only whole 512-byte logical sectors of the primary guest disk.
 * Commit the entire request before returning to the IDE controller. */
bool bare_ahci_write_batch(uint32_t lba, unsigned sectors, const uint8_t *input)
{
    Disk *disk = &guest_disks[0];
    if (!input || !sectors || sectors > BARE_STORAGE_READ_MAX ||
        !disk->port || !disk->dma || disk->removed || disk->block_bytes != 512 ||
        (uint64_t)lba + sectors >= disk->blocks || sectors - 1 > UINT32_MAX - lba ||
        REG(disk->port, CI) || REG(disk->port, SACT))
        return false;
    memcpy(disk->dma->sector, input, sectors * 512u);
    return send_command(disk, WRITE_DMA_EXT, lba, sectors) && send_command(disk, FLUSH_EXT, 0, 0);
}

bool bare_ahci_write(uint32_t lba, const uint8_t *input)
{
    return write_disk(&guest_disks[0], lba, input);
}

void bare_ahci_ftp_scan(void)
{
    ftp_only = true;
    local_id = 1;
    bare_ahci_scan(FTP_PORTS, false);
}
uint64_t bare_ahci_ftp_size(unsigned i, unsigned *bytes)
{
    if (!ftp_only || i >= FTP_PORTS) return 0;
    *bytes = guest_disks[i].block_bytes;
    return guest_disks[i].blocks * *bytes;
}
bool bare_ahci_ftp_io(unsigned i, uint32_t lba, uint8_t *sector, bool write)
{
    if (!ftp_only || i >= FTP_PORTS) return false;
    Disk *d = &guest_disks[i];
    return write ? write_disk(d, lba, sector) : read_disk(d, lba, 1, sector);
}

unsigned bare_ahci_settings_count(void) { return settings_count; }

bool bare_ahci_settings_read(uint32_t lba, uint8_t *output)
{
    Disk *disk = &settings_disk;
    if (!output || settings_count != 1 || !disk->port || disk->removed || lba > 2 ||
        !send_command(disk, READ_DMA_EXT, lba, 1))
        return false;
    memcpy(output, disk->dma->sector, 512);
    return true;
}

bool bare_ahci_settings_write(uint32_t lba, const uint8_t *input)
{
    Disk *disk = &settings_disk;
    if (!input || settings_count != 1 || !disk->port || disk->removed || (lba != 1 && lba != 2))
        return false;
    uint8_t *data = disk->dma->sector;
    if (!send_command(disk, READ_DMA_EXT, 0, 1) || !bare_settings_block_identity(data, disk->block_bytes) ||
        (disk->block_bytes > 512 && !send_command(disk, READ_DMA_EXT, lba, 1)))
        return false;
    memcpy(data, input, 512);
    return send_command(disk, WRITE_DMA_EXT, lba, 1) && send_command(disk, FLUSH_EXT, 0, 0);
}

/* Host S3. Guest and native workers are stopped by the caller. */
enum { S3_MAX_PORTS = GUEST_DRIVES + 2 };
typedef struct {
    BarePci device;
    volatile uint32_t *mmio;
    uint32_t identity, bar;
    uint16_t command;
    bool touched, restored_port;
} S3Controller;

typedef struct {
    Disk *disk;
    S3Controller *controller;
    uint8_t serial[20];
    uint64_t blocks;
    unsigned block_bytes;
    bool optical, verified;
} S3Port;

static S3Controller s3_controllers[S3_MAX_PORTS];
static S3Port s3_ports[S3_MAX_PORTS];
static unsigned s3_controller_count, s3_port_count;
static uint8_t s3_cd_digest[32];

static S3Controller *s3_controller(Disk *disk)
{
    const BarePci device = disk->controller;
    for (unsigned i = 0; i < s3_controller_count; ++i) {
        if (s3_controllers[i].device.address == device.address)
            return &s3_controllers[i];
    }
    const uintptr_t base = bare_ahci_base(device);
    if (!base || s3_controller_count == S3_MAX_PORTS)
        return NULL;
    S3Controller *controller = &s3_controllers[s3_controller_count++];
    *controller = (S3Controller){
        .device = device, .mmio = (void *)base, .identity = bare_pci_read(device, 0),
        .bar = bare_pci_read(device, 0x24), .command = (uint16_t)bare_pci_read(device, 4)
    };
    return controller;
}

static bool s3_check_cd(const S3Port *port, bool restore)
{
    UpgradeHash hash;
    uint8_t digest[32];
    upgrade_hash_init(&hash);
    if (!bare_atapi_s3_fingerprint(NULL, optical_receive, port->blocks, &hash))
        return false;
    upgrade_hash_finish(&hash, digest);
    if (restore)
        return !memcmp(s3_cd_digest, digest, sizeof(digest));
    memcpy(s3_cd_digest, digest, sizeof(digest));
    return true;
}

static bool s3_record_port(Disk *disk, bool optical)
{
    if (!disk->port)
        return true;
    if (s3_port_count == S3_MAX_PORTS || (!optical && (disk->removed || !disk->blocks)))
        return false;
    S3Controller *controller = s3_controller(disk);
    if (!controller)
        return false;
    S3Port *port = &s3_ports[s3_port_count++];
    *port = (S3Port){
        .disk = disk, .controller = controller, .blocks = disk->blocks,
        .block_bytes = disk->block_bytes, .optical = optical
    };
    if (optical && (disk->removed || !disk->blocks))
        return quiesce_optical();
    const uint32_t opcode = optical ? IDENTIFY_PACKET : IDENTIFY;
    if ((!optical && !send_command(disk, FLUSH_EXT, 0, 0)) ||
        !send_command(disk, opcode, 0, 0))
        return optical && quiesce_optical();

    memcpy(port->serial, disk->dma->sector + 20, sizeof(port->serial));
    bool valid = false;
    for (unsigned i = 0; i < sizeof(port->serial); ++i)
        valid |= port->serial[i] != 0 && port->serial[i] != ' ';
    port->verified = valid && (!optical || s3_check_cd(port, false));
    if (optical && !port->verified) {
        bare_serial("Fenix86: S3 ahci optical unavailable\n");
        return quiesce_optical();
    }
    return port->verified;
}

static bool s3_owned_port(const S3Controller *controller, volatile uint32_t *registers)
{
    for (unsigned i = 0; i < s3_port_count; ++i) {
        if (s3_ports[i].controller == controller && s3_ports[i].disk->port == registers)
            return true;
    }
    return false;
}

static bool s3_stop_controller(S3Controller *controller, bool stop)
{
    const uint32_t implemented = port_map(controller->device, controller->mmio);
    for (unsigned i = 0; i < 32; ++i) {
        if (!(implemented & (1u << i)))
            continue;
        volatile uint32_t *port = controller->mmio + (0x100 + i * 0x80) / 4;
        if (REG(port, CI) || REG(port, SACT))
            return false;
        const uint32_t command = REG(port, CMD);
        if (!(command & (ST | FRE | CR | FR)))
            continue;
        if (!s3_owned_port(controller, port) &&
            ((command & (ST | CR)) || (REG(port, SSTS) & 0xf)))
            return false;
        if (stop && !stop_port(port))
            return false;
    }
    return true;
}

static bool s3_disable_dma(const S3Controller *controller)
{
    const BarePci device = controller->device;
    if (bare_pci_read(device, 0) != controller->identity)
        return false;
    bare_pci_set_command(device, (uint16_t)bare_pci_read(device, 4) & ~4u);
    return !(bare_pci_read(device, 4) & 4);
}

static void s3_disable_failed_set(void)
{
    bool cleared = true;
    for (unsigned i = 0; i < s3_controller_count; ++i) {
        S3Controller *controller = &s3_controllers[i];
        if (!controller->touched)
            continue;
        if (!s3_disable_dma(controller)) {
            cleared = false;
            continue;
        }
        if (bare_ahci_base(controller->device) != (uintptr_t)controller->mmio) {
            cleared = false;
            continue;
        }
        for (unsigned j = 0; j < s3_port_count; ++j) {
            if (s3_ports[j].controller == controller)
                cleared &= stop_port(s3_ports[j].disk->port);
        }
    }
    for (unsigned i = 0; i < s3_port_count; ++i)
        s3_ports[i].disk->removed = true;
    bare_serial(cleared ? "Fenix86: S3 ahci dma cleaned\n" : "Fenix86: S3 ahci dma cleanup unconfirmed\n");
}

static bool s3_restore_controller(S3Controller *controller)
{
    const BarePci device = controller->device;
    if (bare_pci_read(device, 0) != controller->identity)
        return false;
    bare_pci_set_command(device, 0);
    bare_pci_write(device, 0x24, controller->bar);
    bare_pci_set_command(device, controller->command & ~4u);
    if (bare_ahci_base(device) != (uintptr_t)controller->mmio ||
        bare_pci_read(device, 0x24) != controller->bar || (bare_pci_read(device, 4) & 4) ||
        !s3_stop_controller(controller, true))
        return false;
    PortDma *first = NULL;
    for (unsigned i = 0; i < s3_port_count; ++i) {
        if (s3_ports[i].controller != controller)
            continue;
        PortDma *dma = s3_ports[i].disk->dma;
        if (!(controller->mmio[0] & (1u << 31)) &&
            (uint64_t)(uintptr_t)dma + sizeof(*dma) - 1 > UINT32_MAX)
            return false;
        first = dma;
    }
    /* All engines and command slots were checked with BME clear. A
       controller with only an invalid optional mount needs no DMA. */
    for (unsigned i = 0; i < s3_port_count; ++i) {
        if (s3_ports[i].controller == controller && s3_ports[i].verified)
            return first && claim_controller(device, first, sizeof(*first));
    }
    return true;
}

static bool s3_restore_port(S3Port *port)
{
    Disk *disk = port->disk;
    const uint64_t deadline = bare_time_us() + 500000;
    while ((REG(disk->port, SSTS) & 0xf0f) != 0x103) {
        if (bare_time_us() >= deadline)
            return false;
        cpu_pause();
    }
    if (port->optical)
        REG(disk->port, CMD) |= ATAPI;
    if (!start_port(disk)) return false;
    const bool ready = port->optical ? send_command(disk, IDENTIFY_PACKET, 0, 0) :
                                      identify(disk) == port->blocks && disk->block_bytes == port->block_bytes;
    if (!ready || memcmp(port->serial, disk->dma->sector + 20, sizeof(port->serial)) ||
        (port->optical && !s3_check_cd(port, true))) {
        bare_serial(port->optical ? "Fenix86: S3 ahci optical identity rejected\n" :
                                   "Fenix86: S3 ahci identity rejected\n");
        return false;
    }
    bare_serial(port->optical ? "Fenix86: S3 ahci optical restored\n" : "Fenix86: S3 ahci disk restored\n");
    return true;
}

bool bare_s3_ahci_resume(void)
{
    for (unsigned i = 0; i < s3_controller_count; ++i) {
        S3Controller *controller = &s3_controllers[i];
        if (controller->touched && !s3_restore_controller(controller)) {
            s3_disable_failed_set();
            return false;
        }
    }
    for (unsigned i = 0; i < s3_port_count; ++i) {
        S3Port *port = &s3_ports[i];
        if (!port->controller->touched || !port->verified)
            continue;
        if (s3_restore_port(port)) {
            port->controller->restored_port = true;
            continue;
        }
        if (!port->optical || !quiesce_optical()) {
            s3_disable_failed_set();
            return false;
        }
        port->verified = false;
        bare_serial("Fenix86: S3 ahci optical unavailable\n");
    }
    for (unsigned i = 0; i < s3_controller_count; ++i) {
        S3Controller *controller = &s3_controllers[i];
        if (!controller->touched || controller->restored_port)
            continue;
        if (!s3_disable_dma(controller)) {
            s3_disable_failed_set();
            return false;
        }
        bare_serial("Fenix86: S3 ahci idle controller dma disabled\n");
    }
    for (unsigned i = 0; i < s3_controller_count; ++i)
        s3_controllers[i].touched = false;
    bare_serial("Fenix86: S3 ahci dma restored\n");
    return true;
}

bool bare_s3_ahci_suspend(void)
{
    s3_controller_count = s3_port_count = 0;
    for (unsigned i = 0; i < GUEST_DRIVES; ++i) {
        if (!s3_record_port(&guest_disks[i], false))
            return false;
    }
    if (!s3_record_port(&settings_disk, false) || !s3_record_port(&optical_drive, true))
        return false;
    for (unsigned i = 0; i < s3_controller_count; ++i) {
        if (!s3_stop_controller(&s3_controllers[i], false))
            return false;
    }
    for (unsigned i = 0; i < s3_controller_count; ++i) {
        S3Controller *controller = &s3_controllers[i];
        controller->touched = true;
        if (!s3_stop_controller(controller, true) || !s3_disable_dma(controller)) {
            if (!bare_s3_ahci_resume())
                bare_halt();
            return false;
        }
    }
    bare_serial("Fenix86: S3 ahci dma stopped\n");
    return true;
}
