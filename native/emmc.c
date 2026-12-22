/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "emmc.h"
#include "pci_host.h"
#include <string.h>

/* SDHCI programmed I/O after UEFI handoff. Preserve the negotiated bus
 * width, voltage, timing and card selection. No DMA or partition switching.
 * Accept only an explicitly identified embedded controller. */
enum {
    BLOCK = 0x04, ARG = 0x08, TRANSFER = 0x0c, COMMAND = 0x0e,
    RESPONSE = 0x10, DATA = 0x20, PRESENT = 0x24, POWER = 0x29,
    CLOCK = 0x2c, TIMEOUT = 0x2e, STATUS = 0x30, ENABLE = 0x34, SIGNAL = 0x38,
    RESPONSE_OK = 1, COMPLETE = 2, CAN_WRITE = 16, CAN_READ = 32, READY = 0x800,
    EXT_CSD = 8, READ_BLOCK = 17, SECTOR = 512
};
static uintptr_t host, handoff;
static BarePci owner;
static uint32_t capabilities[2];
static uint16_t version;
static bool write_enabled, cache_enabled;
static uint32_t first_sector, sectors;
static const char *failure;
static uint8_t table[128 * 128];

#ifndef EMMC_MOCK
#define REG8(off) (*(volatile uint8_t *)(host + (off)))
#define REG16(off) (*(volatile uint16_t *)(host + (off)))
#define REG32(off) (*(volatile uint32_t *)(host + (off)))
static void acknowledge(uint32_t status) { REG32(STATUS) = status; }
static void write_fifo(uint32_t word) { REG32(DATA) = word; }
static void start_write(void) { REG16(COMMAND) = (24u << 8) | 0x3au; }
static void start_flush(void) { REG16(COMMAND) = (6u << 8) | 0x1bu; }
static uint32_t read_fifo(void) { return REG32(DATA); }
static void start_read(unsigned command) { REG16(COMMAND) = (uint16_t)((command << 8) | 0x3a); }
#endif

uintptr_t bare_emmc_controller(void)
{
    handoff = 0;
    unsigned cursor = 0;
    BarePci dev;
    uintptr_t base = 0;
    while (bare_pci_next(0x0805, &cursor, &dev)) {
        if (bare_pci_read(dev, 0) != 0x22948086u)
            continue;
        if (base || !(bare_pci_read(dev, 4) & 2))
            return 0;
        owner = dev;
        base = bare_pci_mmio32(dev, 0x10, 4096);
        if (!base)
            return 0;
    }
    if (base) {
        host = base;
        capabilities[0] = REG32(0x40);
        capabilities[1] = REG32(0x44);
        version = REG16(0xfe);
        host = 0;
        if (!capabilities[0] || capabilities[0] == UINT32_MAX || version == UINT16_MAX)
            return 0;
    }
    handoff = base;
    return base;
}

const char *bare_emmc_error(void)
{
    return failure ? failure : "eMMC guest disk unavailable";
}

static bool wait_status(unsigned ready)
{
    uint64_t start = bare_time_us();
    for (unsigned i = 0; i < 1000000; ++i) {
        uint32_t status = REG32(STATUS);
        if (status & 0xffff8000u) {
            failure = "eMMC transfer error";
            return false;
        }
        if (status & ready) {
            acknowledge(ready);
            return true;
        }
        if (bare_time_us() - start > 250000)
            break;
    }
    failure = "eMMC controller timed out";
    return false;
}

static bool read_packet(unsigned command, uint32_t argument, uint8_t *out)
{
    if (!host || (command != EXT_CSD && command != READ_BLOCK))
        return false;
    uint64_t start = bare_time_us();
    for (unsigned spin = 0; REG32(PRESENT) & 3; spin++) {
        if (spin == 1000000 || bare_time_us() - start > 250000) {
            failure = "eMMC bus busy";
            return false;
        }
    }
    acknowledge(0x03ff8033u);
    REG16(BLOCK) = SECTOR;
    REG16(BLOCK + 2) = 1;
    REG32(ARG) = argument;
    REG16(TRANSFER) = 0x10;
    start_read(command);
    if (!wait_status(RESPONSE_OK))
        return false;
    if (REG32(RESPONSE) & 0xfdffa080u) {
        failure = "eMMC rejected read";
        return false;
    }
    if (!wait_status(CAN_READ) || !(REG32(PRESENT) & READY))
        return false;
    for (unsigned i = 0; i < SECTOR; i += 4) {
        uint32_t word = read_fifo();
        memcpy(out + i, &word, 4);
    }
    return wait_status(COMPLETE);
}

static uint32_t get32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static uint64_t get64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static uint32_t crc32(const uint8_t *data, unsigned bytes)
{
    uint32_t crc = UINT32_MAX;
    for (unsigned i = 0; i < bytes; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    }
    return ~crc;
}

/* The guest partition contains a complete virtual hard disk. Do not
 * expose the protective MBR, ESP, GPT or any adjacent partition. */
static bool guest_partition(uint8_t *header, uint32_t capacity, bool persistent)
{
    static const uint8_t type[16] = {
        0x40,0x30,0x5d,0xd0,0x1c,0xa1,0x98,0x4d,0xb2,0x40,0x57,0x59,0x53,0x45,0x44,0x53
    };
    static const uint8_t zero[16] = {0};
    uint32_t size = get32(header + 12), saved = get32(header + 16);
    if (memcmp(header, "EFI PART", 8) || size < 92 || size > SECTOR ||
        get64(header + 24) != 1 || get64(header + 32) != capacity - 1u)
        return false;
    memset(header + 16, 0, 4);
    if (crc32(header, size) != saved)
        return false;
    uint64_t low = get64(header + 40), high = get64(header + 48), at = get64(header + 72);
    uint32_t n = get32(header + 80);
    if (low < 34 || low > high || high > capacity - 34u || !n || n > 128 ||
        get32(header + 84) != 128 || at < 2 || at >= low || low - at < (n + 3) / 4)
        return false;
    for (unsigned i = 0; i < (n + 3) / 4; ++i)
        if (!read_packet(READ_BLOCK, (uint32_t)at + i, table + SECTOR * i))
            return false;
    if (crc32(table, n * 128) != get32(header + 88))
        return false;
    /* Permanent storage is opt-in. Require both GPT copies to describe
     * the same disk and partitions before allowing any sector writes. */
    if (persistent) {
        uint8_t other[SECTOR];
        if (!read_packet(READ_BLOCK, capacity - 1, other) ||
            memcmp(other, header, 16) || get64(other + 24) != capacity - 1u ||
            get64(other + 32) != 1 || memcmp(other + 40, header + 40, 32) ||
            memcmp(other + 80, header + 80, 12))
            return false;
        uint32_t check = get32(other + 16);
        memset(other + 16, 0, 4);
        uint64_t mirror = get64(other + 72);
        if (crc32(other, size) != check || mirror <= high || mirror >= capacity - 1u ||
            capacity - 1u - mirror < (n + 3) / 4)
            return false;
        for (unsigned i = 0; i < (n + 3) / 4; ++i) {
            unsigned entries = n - i * 4;
            if (!read_packet(READ_BLOCK, (uint32_t)mirror + i, other) ||
                memcmp(table + SECTOR * i, other, entries < 4 ? entries * 128 : SECTOR))
                return false;
        }
    }
    uint64_t base = 0, last = 0;
    for (unsigned i = 0; i < n; ++i) {
        const uint8_t *entry = table + 128 * i;
        if (!memcmp(entry, zero, 16))
            continue;
        uint64_t a = get64(entry + 32), b = get64(entry + 40);
        if (a < low || b > high || a > b)
            return false;
        if (!memcmp(entry, type, 16)) {
            if (base || a < 2048 || ((a | (b + 1)) & 127) || b - a >= 0x10000000u)
                return false;
            if (persistent && (get64(entry + 48) & (1ull << 60)))
                return false;
            base = a;
            last = b;
        }
    }
    if (!base)
        return false;
    for (unsigned i = 0; i < n; ++i) {
        const uint8_t *entry = table + 128 * i;
        if (memcmp(entry, zero, 16) && memcmp(entry, type, 16) &&
            get64(entry + 32) <= last && get64(entry + 40) >= base)
            return false;
    }
    first_sector = (uint32_t)base;
    sectors = (uint32_t)(last - base + 1);
    return true;
}

uint64_t bare_emmc_open(uintptr_t mapped, bool persistent)
{
    uint8_t data[SECTOR];
    sectors = first_sector = 0;
    write_enabled = cache_enabled = false;
    host = 0;
    failure = "eMMC controller unavailable";
    /* Some firmware hides the PCI function after handing it to ACPI.
     * Accept only the controller previously selected by the loader, at
     * the unchanged mapping with the same SDHCI version and capabilities. */
    if (!mapped || mapped != handoff)
        return 0;
    uint32_t id = bare_pci_read(owner, 0);
    if (id != UINT32_MAX && (id != 0x22948086u || !(bare_pci_read(owner, 4) & 2) ||
                             bare_pci_mmio32(owner, 0x10, 4096) != mapped))
        return 0;
    host = mapped;
    if (version != REG16(0xfe) || capabilities[0] != REG32(0x40) || capabilities[1] != REG32(0x44))
        return 0;
    failure = "eMMC not ready after UEFI";
    if (!(REG8(POWER) & 1) || (REG16(CLOCK) & 3) != 3 ||
        (REG32(PRESENT) & 0x10003u) != 0x10000u)
        return 0;
    REG32(SIGNAL) = 0;
    REG32(ENABLE) = 0x03ff8033u;
    REG8(TIMEOUT) = 0x0e;
    if (!(REG16(CLOCK) & 4))
        REG16(CLOCK) |= 4;
    failure = "eMMC EXT_CSD unavailable";
    if (!read_packet(EXT_CSD, 0, data))
        return 0;
    uint32_t count = get32(data + 212);
    failure = "Unsupported eMMC format";
    if (data[192] < 2 || data[61] || (data[179] & 7) || count <= 4194304u)
        return 0;
    cache_enabled = data[192] >= 6 && (data[33] & 1);
    failure = "eMMC guest partition missing or invalid";
    if (!read_packet(READ_BLOCK, 1, data) || !guest_partition(data, count, persistent))
        return 0;
    write_enabled = persistent;
    failure = NULL;
    return (uint64_t)sectors * SECTOR;
}

bool bare_emmc_read(uint32_t lba, unsigned count, uint8_t *data)
{
    if (!data || !count || lba >= sectors || count > sectors - lba)
        return false;
    for (unsigned i = 0; i < count; ++i) {
        if (!read_packet(READ_BLOCK, first_sector + lba + i, data)) {
            sectors = 0;
            return false;
        }
        data += SECTOR;
    }
    return true;
}

static bool wait_idle(void)
{
    uint64_t start = bare_time_us();
    for (unsigned spin = 0; REG32(PRESENT) & 3; spin++) {
        if (spin == 1000000 || bare_time_us() - start > 1000000) {
            failure = "eMMC programming timed out";
            return false;
        }
    }
    return true;
}

static bool flush_cache(void)
{
    if (!cache_enabled)
        return true;
    if (!wait_idle())
        return false;
    acknowledge(0x03ff8033u);
    REG32(ARG) = (3u << 24) | (32u << 16) | (1u << 8); /* EXT_CSD FLUSH_CACHE */
    REG16(TRANSFER) = 0;
    start_flush();
    return wait_status(RESPONSE_OK) && !(REG32(RESPONSE) & 0xfdffa080u) &&
           wait_status(COMPLETE) && wait_idle();
}

bool bare_emmc_write(uint32_t lba, const uint8_t *data)
{
    if (!write_enabled || !host || !data || lba >= sectors)
        return false;
    uint8_t verify[SECTOR];
    if (!wait_idle())
        goto failed;
    acknowledge(0x03ff8033u);
    REG16(BLOCK) = SECTOR;
    REG16(BLOCK + 2) = 1;
    REG32(ARG) = first_sector + lba;
    REG16(TRANSFER) = 0;
    start_write();
    if (!wait_status(RESPONSE_OK) || (REG32(RESPONSE) & 0xfdffa080u) ||
        !wait_status(CAN_WRITE) || !(REG32(PRESENT) & 0x400))
        goto failed;
    for (unsigned i = 0; i < SECTOR; i += 4)
        write_fifo(get32(data + i));
    if (!wait_status(COMPLETE) || !wait_idle() || !flush_cache() ||
        !bare_emmc_read(lba, 1, verify) || memcmp(verify, data, SECTOR))
        goto failed;
    return true;
failed:
    write_enabled = false;
    failure = "eMMC write failed verification";
    return false;
}
