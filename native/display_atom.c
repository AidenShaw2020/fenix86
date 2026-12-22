/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display.h"
#include "pci_host.h"
#include <string.h>

enum {
    ATOM_ROM_POINTER = 0x48, MASTER_LIST = 32, MASTER_GPIO = 28, MASTER_OBJECT = 48,
    MASTER_I2C = 24, I2C_ASSIGNMENT_BYTES = 27,
    MASTER_FW_INFO = 12, MASTER_INTERNAL_SS = 56, GPU_PLL_CLOCK = 20,
    SS_ENTRY = 12, SS_INTERNAL_DP = 7, SS_DCPLL = 8, SS_EXTERNAL_DP = 9, SS_GPU_PLL = 11,
    OBJECT_HEADER = 16, OBJECT_BYTES = 8, MAX_CONNECTORS = 32, DISPLAY_PATH_BYTES = 8,
    GPIO_ENTRY = 4, GPIO_HPD_A = 0x488d, DCE8_GPIO_HPD_A = 0x196d,
    OBJECT_TYPE_MASK = 0x7000, ENCODER_OBJECT = 0x2000, CONNECTOR_OBJECT = 0x3000,
    HDMI_A = 0x0c, HDMI_B = 0x0d, DISPLAYPORT = 0x13,
    RECORD_I2C = 1, RECORD_HPD = 2, RECORD_END = 0xff,
    VFCT_HEADER = 76, VFCT_IMAGE_HEADER = 28, LEGACY_SHADOW_BYTES = 0x20000,
};

static unsigned read16(const uint8_t *p)
{
    return p[0] | (unsigned)p[1] << 8;
}

static uint32_t read32(const uint8_t *p)
{
    return read16(p) | (uint32_t)read16(p + 2) << 16;
}

static bool fits(size_t bytes, unsigned off, size_t count)
{
    return off <= bytes && count <= bytes - off;
}

static unsigned table_size(const uint8_t *data, size_t bytes, unsigned off, unsigned minimum)
{
    if (!off || !fits(bytes, off, 4))
        return 0;
    const unsigned size = read16(data + off);
    return size >= minimum && fits(bytes, off, size) ? size : 0;
}

static unsigned gpio_hpd(const uint8_t *table, unsigned size, unsigned id, bool kabini)
{
    static const uint8_t shifts[] = {0, 8, 16, 24, 26, 28};
    unsigned found = 0, claims = 0;
    for (unsigned off = 4; off < size; off += GPIO_ENTRY) {
        const uint8_t *pin = table + off;
        if (pin[3] != id)
            continue;
        ++claims;
        if (read16(pin) == (kabini ? DCE8_GPIO_HPD_A : GPIO_HPD_A))
            for (unsigned hpd = 0; hpd < sizeof(shifts); ++hpd)
                if (pin[2] == shifts[hpd])
                    found = hpd + 1;
    }
    return claims == 1 ? found : 0;
}

static unsigned ddc_gpio(const uint8_t *table, unsigned size, unsigned id, bool kabini)
{
    if (!size || table[2] != 1 || table[3] < 1 || table[3] > 2 ||
        (size - 4) % I2C_ASSIGNMENT_BYTES)
        return 0;
    const unsigned first = kabini ? 0x194c : 0x4868;
    unsigned pad = 0, claims = 0;
    for (unsigned off = 4; off < size; off += I2C_ASSIGNMENT_BYTES) {
        const uint8_t *entry = table + off;
        if (entry[16] != id)
            continue;
        ++claims;
        const unsigned base = read16(entry);
        if (base < first || base > first + 5 * 4 || (base & 3))
            continue;
        const uint8_t offsets[] = {0, 2, 3, 1};
        bool valid = true;
        for (unsigned i = 0; i < 8; ++i)
            valid &= read16(entry + 2 * i) == base + offsets[i % 4] &&
                     entry[17 + i] == (i < 4 ? 0 : 8);
        if (valid)
            pad = (base - first) / 4 + 1;
    }
    return claims == 1 ? pad : 0;
}

typedef struct {
    unsigned hpd, ddc, gpio;
    bool have_ddc;
} ConnectorRecords;

static bool read_records(const uint8_t *object, unsigned bytes, unsigned off,
                         const uint8_t *gpio, unsigned gpio_bytes, ConnectorRecords *records, bool kabini)
{
    unsigned hpd_records = 0, ddc_records = 0;
    while (fits(bytes, off, 2)) {
        const unsigned kind = object[off], size = object[off + 1];
        if (kind == RECORD_END) {
            if (hpd_records != 1)
                records->hpd = 0;
            records->have_ddc &= ddc_records == 1;
            return true;
        }
        if (size < 2 || !fits(bytes, off, size))
            return false;
        if (kind == RECORD_HPD || kind == RECORD_I2C) {
            if (size < 4)
                return false;
            if (kind == RECORD_HPD) {
                ++hpd_records;
                if (object[off + 3] <= 1)
                    records->hpd = gpio_hpd(gpio, gpio_bytes, object[off + 2], kabini);
            } else {
                ++ddc_records;
                if (!object[off + 3]) {
                    records->ddc = object[off + 2];
                    records->have_ddc = true;
                }
            }
        }
        off += size;
    }
    return false;
}

static bool uniphy(unsigned id)
{
    if ((id & OBJECT_TYPE_MASK) != ENCODER_OBJECT)
        return false;
    switch (id & 255) {
    case 0x1e: case 0x20: case 0x21: case 0x25:
        return true;
    default:
        return false;
    }
}

static bool decode_paths(const uint8_t *object, unsigned size, unsigned path, unsigned connector[],
                         unsigned count, uint8_t paths[MAX_CONNECTORS], uint8_t direct[MAX_CONNECTORS])
{
    if (path < OBJECT_HEADER || !fits(size, path, 4) || object[path + 1] != 1)
        return false;
    const unsigned entries = object[path];
    path += 4;
    for (unsigned i = 0; i < entries; ++i) {
        if (!fits(size, path, DISPLAY_PATH_BYTES))
            return false;
        const unsigned length = read16(object + path + 2);
        const unsigned id = read16(object + path + 4);
        if (length < DISPLAY_PATH_BYTES || (length & 1) || !fits(size, path, length))
            return false;
        for (unsigned j = 0; j < count; ++j) {
            if (connector[j] != id)
                continue;
            ++paths[j];
            direct[j] |= length == DISPLAY_PATH_BYTES + 2 && uniphy(read16(object + path + DISPLAY_PATH_BYTES));
        }
        path += length;
    }
    return true;
}

static uint32_t atom_unspread_vco(const uint8_t *rom, size_t bytes, unsigned master, unsigned master_size)
{
    if (master_size < MASTER_INTERNAL_SS + 2)
        return 0;
    const unsigned firmware = read16(rom + master + MASTER_FW_INFO);
    if (!table_size(rom, bytes, firmware, GPU_PLL_CLOCK + 4) ||
        rom[firmware + 2] != 2 || rom[firmware + 3] != 2)
        return 0;
    const uint32_t vco = read32(rom + firmware + GPU_PLL_CLOCK);
    if (vco < 100000 || vco > 800000)
        return 0;
    const unsigned spread = read16(rom + master + MASTER_INTERNAL_SS);
    if (spread) {
        const unsigned ss_size = table_size(rom, bytes, spread, 4);
        if (!ss_size || (ss_size - 4) % SS_ENTRY || rom[spread + 3] != 1 ||
            (rom[spread + 2] != 2 && rom[spread + 2] != 3))
            return 0;
        for (unsigned i = 4; i < ss_size; i += SS_ENTRY) {
            const uint8_t *entry = rom + spread + i;
            const unsigned clock = entry[8];
            if ((clock == SS_INTERNAL_DP || clock == SS_DCPLL ||
                 clock == SS_EXTERNAL_DP || clock == SS_GPU_PLL) &&
                (read16(entry + 4) || (entry[9] & 2)))
                return 0;
        }
    }
    return vco * 10; /* ATOM units are 10 kHz. */
}

static bool atom_connectors(const uint8_t *rom, size_t bytes, uint32_t subsystem,
                            BareDceConnector *map, uint32_t *vco, bool kabini)
{
    if (!fits(bytes, ATOM_ROM_POINTER, 2))
        return false;
    const unsigned rom_header = read16(rom + ATOM_ROM_POINTER);
    if (!table_size(rom, bytes, rom_header, 34) ||
        memcmp(rom + rom_header + 4, "ATOM", 4) ||
        (subsystem && read32(rom + rom_header + 24) != subsystem))
        return false;

    const unsigned master = read16(rom + rom_header + MASTER_LIST);
    const unsigned master_size = table_size(rom, bytes, master, MASTER_OBJECT + 2);
    if (!master_size || rom[master + 2] != 1)
        return false;
    const unsigned object_off = read16(rom + master + MASTER_OBJECT);
    const unsigned gpio_off = read16(rom + master + MASTER_GPIO);
    const unsigned i2c_off = read16(rom + master + MASTER_I2C);
    const unsigned i2c_bytes = table_size(rom, bytes, i2c_off, 4);
    const uint8_t *i2c = i2c_bytes ? rom + i2c_off : NULL;
    const unsigned size = table_size(rom, bytes, object_off, OBJECT_HEADER);
    const unsigned gpio_bytes = table_size(rom, bytes, gpio_off, 4);
    if (!size || !gpio_bytes || (gpio_bytes - 4) % GPIO_ENTRY ||
        rom[gpio_off + 2] != 1 || rom[gpio_off + 3] != 1)
        return false;
    const uint8_t *object = rom + object_off;
    if (object[2] != 1 || object[3] < 2 || object[3] > 3)
        return false;
    const unsigned objects = read16(object + 6);
    if (objects < (object[3] == 3 ? 18u : OBJECT_HEADER) || !fits(size, objects, 4))
        return false;
    const unsigned count = object[objects];
    if (count > MAX_CONNECTORS || !fits(size, objects + 4, count * OBJECT_BYTES))
        return false;

    unsigned connector[MAX_CONNECTORS], hpd_claims[BARE_DCE_HPD_COUNT + 1] = {0};
    ConnectorRecords records[MAX_CONNECTORS] = {0};
    unsigned gpio_claims[7] = {0};
    uint8_t ddc_claims[256] = {0}, paths[MAX_CONNECTORS] = {0}, direct[MAX_CONNECTORS] = {0};
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *entry = object + objects + 4 + i * OBJECT_BYTES;
        connector[i] = read16(entry);
        if ((connector[i] & OBJECT_TYPE_MASK) != CONNECTOR_OBJECT)
            return false;
        for (unsigned j = 0; j < i; ++j)
            if (connector[j] == connector[i])
                return false;
        const unsigned off = read16(entry + 4);
        if (off && (off < objects + 4 + count * OBJECT_BYTES ||
                    !read_records(object, size, off, rom + gpio_off, gpio_bytes, &records[i], kabini)))
            return false;
        ++hpd_claims[records[i].hpd];
        if (records[i].have_ddc) {
            ++ddc_claims[records[i].ddc];
            records[i].gpio = ddc_gpio(i2c, i2c_bytes, records[i].ddc, kabini);
            ++gpio_claims[records[i].gpio];
        }
    }
    if (!decode_paths(object, size, read16(object + 14), connector, count, paths, direct))
        return false;

    bool found = false;
    for (unsigned i = 0; i < count; ++i) {
        const ConnectorRecords r = records[i];
        const unsigned type = connector[i] & 255;
        if (!r.hpd || hpd_claims[r.hpd] != 1 || !r.have_ddc || ddc_claims[r.ddc] != 1 ||
            paths[i] != 1 || !direct[i] || (type != DISPLAYPORT && type != HDMI_A && type != HDMI_B))
            continue;
        map[r.hpd - 1] = (BareDceConnector){
            .object_id = (uint16_t)connector[i], .ddc = (uint8_t)r.ddc,
            .gpio = gpio_claims[r.gpio] == 1 ? (uint8_t)r.gpio : 0,
        };
        found = true;
    }
    if (found)
        *vco = atom_unspread_vco(rom, bytes, master, master_size);
    return found;
}

bool bare_display_atom_rom(BareBoot *boot, const void *image, size_t bytes,
                           uint32_t pci_id, uint32_t subsystem)
{
    if (!image || bytes > 4 * 1024 * 1024 || !bare_display_dce_id(pci_id))
        return false;
    const uint8_t *rom = image;
    BareDceConnector map[BARE_DCE_HPD_COUNT] = {0};
    uint32_t vco = 0;
    bool found = false;
    for (unsigned i = 0; i < 32 && bytes >= 0x1a; ++i) {
        const unsigned pcir = read16(rom + 0x18);
        if (read16(rom) != 0xaa55 || pcir < 0x1a || !fits(bytes, pcir, 0x18) ||
            memcmp(rom + pcir, "PCIR", 4))
            return false;
        const uint8_t *info = rom + pcir;
        const unsigned span = read16(info + 0x10) * 512u;
        const unsigned info_bytes = read16(info + 0x0a);
        if (!span || span > bytes || info_bytes < 0x18 || !fits(span, pcir, info_bytes))
            return false;
        if (!info[0x14] && read32(info + 4) == pci_id) {
            const unsigned length = rom[2] * 512u;
            uint8_t sum = 0;
            if (!length || length > span || !fits(length, pcir, info_bytes))
                return false;
            for (unsigned b = 0; b < length; ++b)
                sum += rom[b];
            if (sum)
                return false;
            BareDceConnector candidate[BARE_DCE_HPD_COUNT] = {0};
            uint32_t candidate_vco = 0;
            if (atom_connectors(rom, length, subsystem, candidate, &candidate_vco, bare_display_kabini(pci_id))) {
                if (found)
                    return false;
                memcpy(map, candidate, sizeof(map));
                vco = candidate_vco;
                found = true;
            }
        }
        if (info[0x15] & 0x80) {
            if (found) {
                memcpy(boot->dce_connectors, map, sizeof(map));
                boot->dce_unspread_vco_khz = vco;
            }
            return found;
        }
        bytes -= span;
        rom += span;
    }
    return false;
}

static bool atom_vfct(BareBoot *boot, const BareDisplayAdapter *adapter, const uint8_t *vfct)
{
    if (!vfct)
        return false;
    unsigned limit = read32(vfct + 4);
    if (limit < VFCT_HEADER)
        return false;
    unsigned off = read32(vfct + 52);
    const unsigned lib = read32(vfct + 56);
    if (off < VFCT_HEADER || off >= limit || (lib && (lib <= off || lib > limit)))
        return false;
    if (lib)
        limit = lib;
    const uint32_t pci = adapter->pci_address;
    const uint8_t *image = NULL;
    unsigned length = 0;
    while (off < limit) {
        if (!fits(limit, off, VFCT_IMAGE_HEADER))
            return false;
        const uint8_t *header = vfct + off;
        const unsigned size = read32(header + 24);
        off += VFCT_IMAGE_HEADER;
        if (!fits(limit, off, size))
            return false;
        if (size && read32(header) == ((pci >> 16) & 255) &&
            read32(header + 4) == ((pci >> 11) & 31) && read32(header + 8) == ((pci >> 8) & 7) &&
            read32(header + 12) == adapter->pci_id) {
            if (image)
                return false;
            image = vfct + off;
            length = size;
        }
        off += size;
    }
    return bare_display_atom_rom(boot, image, length, adapter->pci_id, 0);
}

void bare_display_atom_firmware(BareBoot *boot, const BareDisplayAdapter *adapter)
{
    for (unsigned i = 0; i < BARE_DCE_HPD_COUNT; ++i)
        if (boot->dce_connectors[i].object_id)
            return; /* UEFI PCI I/O already supplied the selected device's ROM. */
    if (atom_vfct(boot, adapter, bare_acpi_table(boot, "VFCT")) || boot->firmware != BARE_BIOS)
        return;
    const uint32_t subsystem = bare_pci_read((BarePci){adapter->pci_address}, 0x2c);
    if ((uint16_t)subsystem && subsystem != UINT32_MAX)
        bare_display_atom_rom(boot, (const void *)(uintptr_t)0xc0000, LEGACY_SHADOW_BYTES,
                              adapter->pci_id, subsystem);
}
