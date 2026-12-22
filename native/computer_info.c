/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "computer_info.h"
#include "hda.h"
#include "x86.h"
#include <stdio.h>
#include <string.h>

/* Firmware data is only used for describing the machine. Keep strings
 * bounded, never expose entire tables or copy serial/asset/UUID fields. */
typedef struct {
    char processor[51], vendor[51], model[51], board[51], bios[51], date[51];
    unsigned installed, modules, slots, cores, threads, mhz;
} Machine;
static Machine machine;
static unsigned revision;

static bool ssp_mapped;

void bare_board_ssp_mapped(void)
{
    ssp_mapped = true;
}

bool bare_board_ssp_ready(void)
{
    return ssp_mapped && !strcmp(machine.vendor, "Dell Inc.") && !strcmp(machine.model, "Wyse 3040 Thin Client");
}

static unsigned word(const uint8_t *p)
{
    return p[0] | ((unsigned)p[1] << 8);
}

static uint32_t dword(const uint8_t *p)
{
    return word(p) | ((uint32_t)word(p + 2) << 16);
}

static void field(char out[51], const uint8_t *p, const uint8_t *end, unsigned index)
{
    if (!index) return;
    while (p < end && --index) {
        while (p < end && *p) ++p;
        if (p < end) ++p;
    }
    if (p >= end) return;
    unsigned n = 0;
    while (p < end && *p == ' ') ++p;
    while (p < end && *p && n < 50) {
        out[n++] = *p >= 32 && *p <= 126 ? (char)*p : '?';
        ++p;
    }
    while (n && out[n-1] == ' ') --n;
    out[n] = 0;
}

static bool parse_smbios(const uint8_t *data, size_t bytes, unsigned limit, Machine *m)
{
    const uint8_t *end = data + bytes;
    for (unsigned i = 0; i < limit; ++i) {
        if (end - data < 6 || data[1] < 4 || data[1] > end - data - 2)
            return false;
        unsigned len = data[1];
        const uint8_t *pool = data + len, *next = pool;
        while (end - next >= 2 && (next[0] || next[1])) ++next;
        if (end - next < 2) return false;
        if (data[0] == 127) return true;
        if (data[0] == 0 && len >= 9) {
            field(m->bios, pool, next, data[5]);
            field(m->date, pool, next, data[8]);
        } else if (data[0] == 1 && len >= 6) {
            field(m->vendor, pool, next, data[4]);
            field(m->model, pool, next, data[5]);
        } else if (data[0] == 2 && len >= 6) {
            field(m->board, pool, next, data[5]);
        } else if (data[0] == 4 && len >= 25 && (data[24] & 64)) {
            field(m->processor, pool, next, data[16]);
            m->mhz = word(data + 22);
            if (len >= 38) {
                if (data[35] != 255) m->cores += data[35];
                if (data[37] != 255) m->threads += data[37];
            }
        } else if (data[0] == 17 && len >= 14) {
            unsigned size = word(data + 12);
            ++m->slots;
            if (size && size != 0xffff) {
                ++m->modules;
                if (size == 0x7fff)
                    size = len >= 32 ? dword(data + 28) & 0x7fffffffu : 0;
                else if (size & 0x8000)
                    size = (size & 0x7fff) / 1024;
                if (size > UINT32_MAX - m->installed) return false;
                m->installed += size;
            }
        }
        data = next + 2;
    }
    return data == end;
}

static bool checksum(const uint8_t *p, unsigned n)
{
    uint8_t v = 0;
    while (n--) v += *p++;
    return v == 0;
}

static bool readable(const BareBoot *boot, uint64_t address, unsigned bytes)
{
    if (!bytes || bytes > 0x100000 || address < 0x1000 || address > UINTPTR_MAX - bytes)
        return false;
    if (boot->firmware == BARE_BIOS) {
        if (address >= 0xf0000 && address + bytes <= 0x100000) return true;
        if (address + bytes > 0xc0000000u) return false;
    }
    for (unsigned i = 0; i < boot->range_count && i < BARE_MAX_RANGES; ++i) {
        BareRange r = boot->ranges[i];
        if (r.kind != BARE_MMIO && address >= r.span.base && r.span.size >= bytes &&
            address - r.span.base <= r.span.size - bytes)
            return true;
    }
    return false;
}

static bool anchor(const BareBoot *boot, uintptr_t ep)
{
    if (!readable(boot, ep, 24)) return false;
    const uint8_t *p = (const void *)ep;
    unsigned size, count;
    uint64_t table;
    if (!memcmp(p, "_SM3_", 5) && p[6] == 24 && checksum(p, 24)) {
        table = dword(p + 16) | ((uint64_t)dword(p + 20) << 32);
        size = dword(p + 12);
        count = 65535;
    } else if (!memcmp(p, "_SM_", 4) && p[5] == 31 && readable(boot, ep, 31) &&
               checksum(p, 31) && !memcmp(p + 16, "_DMI_", 5) && checksum(p + 16, 15)) {
        table = dword(p + 24);
        size = word(p + 22);
        count = word(p + 28);
    } else return false;
    Machine tmp = {0};
    if (!readable(boot, table, size) ||
        !parse_smbios((const void *)(uintptr_t)table, size, count, &tmp)) return false;
    machine = tmp;
    return true;
}

void bare_info_capture(const BareBoot *boot, uintptr_t sm3, uintptr_t sm2, unsigned uefi)
{
    revision = uefi;
    if (boot->firmware == BARE_UEFI) {
        if (!anchor(boot, sm3)) anchor(boot, sm2);
    } else {
        for (uintptr_t ep = 0xf0000; ep < 0xffff0; ep += 16)
            if (anchor(boot, ep)) break;
    }
}

static void row(InfoReport *info, const char *key, const char *value)
{
    if (info->count >= INFO_LINES) return;
    InfoLine *line = &info->line[info->count++];
    snprintf(line->key, sizeof(line->key), "%s", key);
    snprintf(line->value, sizeof(line->value), "%s", value[0] ? value : "N/A");
}

/* The index lives on the diagnostic floppy, never in the installed runtime.
 * Treat its contents as guest data. Offsets and names are checked on use. */
typedef struct {
    const uint8_t *base;
    unsigned start[6], count[6], names, end;
} PciIndex;
static const unsigned widths[] = {2, 4, 8, 1, 2, 3};

static bool pci_index(const BareBoot *boot, PciIndex *db)
{
    if (!boot->setup_test || boot->disk.size != 1440*1024 || !boot->disk.base) return false;
    const uint8_t *p = (const uint8_t *)(uintptr_t)boot->disk.base + 32768;
    if (memcmp(p, "B86PCI01", 8)) return false;
    unsigned end = dword(p + 8), offset = 36;
    if (end < offset || end > boot->disk.size - 32768) return false;
    for (unsigned i = 0; i < 6; ++i) {
        unsigned size = widths[i] + 3, n = dword(p + 12 + 4*i);
        if (n > (end - offset) / size) return false;
        db->start[i] = offset;
        db->count[i] = n;
        offset += size * n;
    }
    db->end = end;
    db->names = offset;
    db->base = p;
    return true;
}

static bool lookup(const PciIndex *db, unsigned kind, uint64_t key, char name[192])
{
    if (!db->base || kind >= 6) return false;
    unsigned lo = 0, hi = db->count[kind], w = widths[kind];
    while (lo < hi) {
        unsigned mid = lo + (hi-lo)/2;
        const uint8_t *p = db->base + db->start[kind] + mid*(w+3);
        uint64_t id = 0;
        for (unsigned i = 0; i < w; ++i) id = (id << 8) | p[i];
        if (id < key) lo = mid + 1;
        else if (id > key) hi = mid;
        else {
            unsigned off = word(p+w) | ((unsigned)p[w+2] << 16);
            if (off < db->names || off >= db->end) return false;
            for (unsigned j = 0; j < 192 && off+j < db->end; ++j) {
                uint8_t c = db->base[off+j];
                if (c && (c < 32 || c > 126)) return false;
                name[j] = (char)c;
                if (!c) return j != 0;
            }
            return false;
        }
    }
    return false;
}

static void wrap(InfoReport *info, const char *key, const char *name)
{
    if (!name[0]) row(info, key, "N/A");
    while (*name && info->count < INFO_LINES) {
        char part[51];
        unsigned n = 0;
        while (n < 44 && name[n]) ++n;
        if (name[n]) {
            unsigned split = n;
            while (split && name[split] != ' ') --split;
            if (split) n = split;
        }
        memcpy(part, name, n);
        part[n] = 0;
        row(info, key, part);
        name += n;
        while (*name == ' ') ++name;
        key = "";
    }
}

static const char *device_name(unsigned code)
{
    switch (code) {
    case 0x0101: return "IDE";
    case 0x0104: return "RAID";
    case 0x0106: return "SATA";
    case 0x0108: return "NVMe";
    case 0x0200: return "Ethernet";
    case 0x0280: return "Network";
    case 0x0300: case 0x0302: return "Host GPU";
    case 0x0401: case 0x0403: return "Audio";
    case 0x0600: return "Host bridge";
    case 0x0601: return "ISA bridge";
    case 0x0c03: return "USB";
    case 0x0c05: return "SMBus";
    default: return NULL;
    }
}

typedef struct { unsigned n, id, type, sub; } Function;

static unsigned priority(unsigned type)
{
    switch (type >> 24) {
    case 3: return 0;
    case 4: return 1;
    case 2: return 2;
    case 1: return 3;
    default: return 4;
    }
}

static void pci_report(const BareBoot *boot, InfoReport *info)
{
    PciIndex db = {0};
    Function devices[INFO_LINES];
    unsigned count = 0;
    bool clipped = false;
    if (!pci_index(boot, &db)) row(info, "PCI database", "Unavailable - numeric IDs only");
    for (unsigned n = 0; n < 65536; ++n) {
        BarePci dev = {0x80000000u | (n << 8)};
        uint32_t id = bare_pci_read(dev, 0);
        unsigned header = (uint16_t)id == 65535 ? 0 : (bare_pci_read(dev, 12) >> 16) & 255;
        if ((uint16_t)id != 65535) {
            if (count == INFO_LINES) { clipped = true; break; }
            unsigned sub = (header & 127) == 0 ? bare_pci_read(dev, 0x2c) : 0;
            devices[count++] = (Function){n, id, bare_pci_read(dev, 8), sub};
        }
        if (!(n & 7) && !(header & 128)) n += 7;
    }
    char name[192], buf[64];
    for (unsigned pass = 0; pass <= 4; ++pass) {
        for (unsigned i = 0; i < count; ++i) {
            Function d = devices[i];
            if (priority(d.type) != pass) continue;
            unsigned n = d.n, code = d.type >> 16, vendor = d.id & 65535;
            uint32_t pair = (vendor << 16) | (d.id >> 16);
            const char *key = device_name(code);
            if (!key) {
                if (code >> 8 == 3) key = "Host GPU";
                else if (lookup(&db, 4, code, name) || lookup(&db, 3, code >> 8, name))
                    key = name;
                else key = "PCI device";
            }
            snprintf(buf, sizeof(buf), "%02x:%02x.%u  %04x:%04x  rev %02x  class %06x",
                     n >> 8, (n >> 3) & 31, n & 7, vendor, d.id >> 16, d.type & 255, d.type >> 8);
            row(info, key, buf);
            if (lookup(&db, 0, vendor, name)) wrap(info, "  Vendor", name);
            if (lookup(&db, 1, pair, name)) wrap(info, "  Model", name);
            else if (d.id == 0x11111234 && code == 0x0300)
                row(info, "  Model", "QEMU Standard VGA");
            else if (lookup(&db, 5, d.type >> 8, name) || lookup(&db, 4, code, name))
                wrap(info, "  Type", name);
            if (d.sub && d.sub != UINT32_MAX) {
                uint32_t sub = (d.sub << 16) | (d.sub >> 16);
                snprintf(buf, sizeof(buf), "  %04x:%04x", sub >> 16, sub & 65535);
                if (lookup(&db, 2, ((uint64_t)pair << 32) | sub, name) ||
                    lookup(&db, 0, sub >> 16, name))
                    wrap(info, buf, name);
                else row(info, buf, "Subsystem");
            }
            if (code == 0x0403) {
                BarePci dev = {0x80000000u | (n << 8)};
                for (unsigned j = 0; j < 15; ++j) {
                    unsigned id = bare_hda_codec_id(dev, j);
                    if (!id) continue;
                    /* HDA IDs are a different namespace from PCI IDs. */
                    snprintf(buf, sizeof(buf), "%04x:%04x%s", id >> 16, id & 65535,
                             id == 0x10ec0269 ? "  Realtek ALC269" : "");
                    row(info, "  HDA codec", buf);
                }
            }
        }
    }
    if (clipped || info->count >= INFO_LINES) {
        if (info->count >= INFO_LINES) --info->count;
        row(info, "PCI inventory", "Report limit reached");
    }
}

void bare_info_report(const BareBoot *boot, const char *engine, InfoReport *info,
                      const DiskResult *disk, const char models[][41], unsigned count)
{
    char buf[64], brand[49] = {0};
    uint32_t f[4], ext[4];
    cpuid(1, 0, f);
    cpuid(0x80000000u, 0, ext);
    const unsigned max = ext[0];
    if (max >= 0x80000004u) {
        for (unsigned i = 0; i < 3; ++i) {
            cpuid(0x80000002u + i, 0, ext);
            memcpy(brand + 16 * i, ext, 16);
        }
    }
    const char *cpu = brand;
    while (*cpu == ' ') ++cpu;
    if (max >= 0x80000001u) cpuid(0x80000001u, 0, ext);
    info->count = 0;
    wrap(info, "Manufacturer", machine.vendor);
    wrap(info, "Computer", machine.model);
    wrap(info, "Baseboard", machine.board);
    wrap(info, "BIOS version", machine.bios);
    wrap(info, "BIOS date", machine.date);
    if (revision)
        snprintf(buf, sizeof(buf), "UEFI %u.%02u  /  %u bit", revision >> 16, revision & 65535, boot->cpu_bits);
    else
        snprintf(buf, sizeof(buf), "Legacy BIOS  /  %u bit", boot->cpu_bits);
    row(info, "Firmware", buf);
    if (!*cpu && !machine.processor[0]) {
        uint32_t vendor[4];
        cpuid(0, 0, vendor);
        memcpy(brand, vendor+1, 4);
        memcpy(brand+4, vendor+3, 4);
        memcpy(brand+8, vendor+2, 4);
        brand[12] = 0;
        cpu = brand;
    }
    wrap(info, "Host processor", *cpu ? cpu : machine.processor);
    snprintf(buf, sizeof(buf), "%08x  /  stepping %u", f[0], f[0] & 15);
    row(info, "CPUID", buf);
    if (machine.cores && machine.threads) {
        snprintf(buf, sizeof(buf), "Cores %u  /  threads %u", machine.cores, machine.threads);
        row(info, "CPU (SMBIOS)", buf);
    }
    if (machine.mhz) {
        snprintf(buf, sizeof(buf), "%u MHz", machine.mhz);
        row(info, "Clock (SMBIOS)", buf);
    }
    snprintf(buf, sizeof(buf), "VT-x %s   AMD-V %s   x64 %s", f[2]&32 ? "yes":"no",
             max >= 0x80000001u && (ext[2]&4) ? "yes":"no",
             max >= 0x80000001u && (ext[3]&(1u<<29)) ? "yes":"no");
    row(info, "CPU features", buf);
    row(info, "Execution", engine);
    if (machine.installed)
        snprintf(buf, sizeof(buf), "%u MiB  /  slots %u of %u", machine.installed, machine.modules, machine.slots);
    row(info, "RAM (SMBIOS)", machine.installed ? buf : "");
    uint64_t free_ram = 0;
    for (unsigned i = 0; i < boot->range_count && i < BARE_MAX_RANGES; ++i)
        if (boot->ranges[i].kind == BARE_USABLE) free_ram += boot->ranges[i].span.size;
    snprintf(buf, sizeof(buf), "%u MiB", (unsigned)(free_ram >> 20));
    row(info, "Usable at boot", buf);
    snprintf(buf, sizeof(buf), "%u MiB", boot->guest_mib);
    row(info, "Guest RAM", buf);
    snprintf(buf, sizeof(buf), "%u x %u  /  %u bytes per line",
             boot->framebuffer.width, boot->framebuffer.height, boot->framebuffer.stride_bytes);
    row(info, "Framebuffer", buf);
    row(info, "Monitor EDID", boot->edid_bytes ? "Present" : "N/A");
    row(info, "ACPI tables", boot->rsdp ? "Present" : "N/A");
    row(info, "Host clock", bare_timer_fast() ? "TSC" : "Reference timer");
    for (unsigned i = 0; i < count && i < DISK_RESULTS; ++i) {
        if (models[i][0]) row(info, "Disk model", models[i]);
        if (disk[i].reason[0]) row(info, disk[i].drive, disk[i].reason);
        else {
            snprintf(buf, sizeof(buf), "%u MiB  /  %u B sectors%s", disk[i].mib, disk[i].sector,
                     disk[i].installed ? "  /  Fenix86" : "");
            row(info, disk[i].drive, buf);
        }
    }
    if (!count) row(info, "Host disks", "No supported disk detected");
    pci_report(boot, info);
}
