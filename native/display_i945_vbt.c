/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display.h"
#include "pci_host.h"
#include "edid.h"
#include <string.h>

enum {
    VBT_HEADER = 48, BDB_HEADER = 22,
    GENERAL_FEATURES = 1, LFP_OPTIONS = 40, LFP_POINTERS = 41, LFP_DATA = 42,
    PANEL_COUNT = 16, POINTER_ENTRY_BYTES = 9,
    OPREGION_SIZE = 8192, OPREGION_VBT = 0x400, OPREGION_ASLE_EXT = 0x1c00,
    LEGACY_ROM_BASE = 0xc0000, LEGACY_ROM_AREA = 0x20000,
};

static unsigned read16(const uint8_t *p)
{
    return p[0] | (unsigned)p[1] << 8;
}

static uint32_t read32(const uint8_t *p)
{
    return read16(p) | (uint32_t)read16(p + 2) << 16;
}

static bool contains(size_t bytes, size_t offset, size_t length)
{
    return offset <= bytes && length <= bytes - offset;
}

static bool checksum_ok(const uint8_t *data, size_t bytes)
{
    uint8_t sum = 0;
    for (size_t i = 0; i < bytes; ++i)
        sum += data[i];
    return sum == 0;
}

static const uint8_t *vbt_bdb(const uint8_t *vbt, size_t bytes, unsigned *bdb_header,
                               unsigned *bdb_size)
{
    if (bytes < VBT_HEADER || memcmp(vbt, "$VBT", 4))
        return NULL;

    const unsigned header = read16(vbt + 22);
    const unsigned size = read16(vbt + 24);
    const uint32_t bdb_offset = read32(vbt + 28);
    if (header < VBT_HEADER || bdb_offset < header || size > bytes ||
        !contains(size, bdb_offset, BDB_HEADER) || !checksum_ok(vbt, size))
        return NULL;

    const uint8_t *bdb = vbt + bdb_offset;
    *bdb_header = read16(bdb + 18);
    *bdb_size = read16(bdb + 20);
    if (memcmp(bdb, "BIOS_DATA_BLOCK ", 16) || *bdb_header < BDB_HEADER ||
        *bdb_header > *bdb_size || *bdb_size > size - bdb_offset)
        return NULL;

    return bdb;
}

static bool panel_dtd(const uint8_t *vbt, size_t bytes, uint8_t dtd[BARE_DISPLAY_DTD_BYTES],
                      uint16_t *ssc_mhz)
{
    unsigned bdb_header, bdb_size;
    const uint8_t *bdb = vbt_bdb(vbt, bytes, &bdb_header, &bdb_size);
    if (!bdb)
        return false;
    const uint8_t *options = NULL, *pointers = NULL;
    const uint8_t *features = NULL;
    unsigned data_offset = 0, data_size = 0;
    for (unsigned offset = bdb_header; offset < bdb_size;) {
        if (!contains(bdb_size, offset, 3))
            return false;
        const unsigned id = bdb[offset];
        const unsigned length = read16(bdb + offset + 1);
        offset += 3;
        if (!contains(bdb_size, offset, length))
            return false;

        switch (id) {
        case GENERAL_FEATURES:
            if (features || length < 2)
                return false;
            features = bdb + offset;
            break;
        case LFP_OPTIONS:
            if (options || length < 1)
                return false;
            options = bdb + offset;
            break;
        case LFP_POINTERS:
            if (pointers || length < 1 + PANEL_COUNT * POINTER_ENTRY_BYTES)
                return false;
            pointers = bdb + offset;
            break;
        case LFP_DATA:
            if (data_offset || !length)
                return false;
            data_offset = offset;
            data_size = length;
            break;
        }
        offset += length;
    }
    if (!options || options[0] >= PANEL_COUNT || !pointers || pointers[0] != 3 || !data_offset)
        return false;

    /* The three pointers in each panel row name FP timing, DVO timing and
     * panel identity. Only DVO timing uses the EDID detailed-timing format. */
    const uint8_t *entry = pointers + 1 + options[0] * POINTER_ENTRY_BYTES;
    const unsigned fp_offset = read16(entry), fp_size = entry[2];
    const unsigned dtd_offset = read16(entry + 3), pnp_offset = read16(entry + 6);
    if (fp_size < 32 || entry[5] != BARE_DISPLAY_DTD_BYTES || entry[8] != 10 ||
        dtd_offset != fp_offset + fp_size || pnp_offset != dtd_offset + BARE_DISPLAY_DTD_BYTES ||
        fp_offset < data_offset ||
        !contains(data_size, fp_offset - data_offset, fp_size + BARE_DISPLAY_DTD_BYTES + entry[8]))
        return false;

    EdidTiming timing;
    if (!edid_detailed_timing(bdb + dtd_offset, &timing))
        return false;
    memcpy(dtd, bdb + dtd_offset, BARE_DISPLAY_DTD_BYTES);
    /* Gen3's General Features byte selects a 96 or 100 MHz SSC source. */
    *ssc_mhz = features && (features[1] & (1u << 1)) ?
               ((features[1] & (1u << 2)) ? 100 : 96) : 0;
    return true;
}

static const uint8_t *opregion_vbt(const BareBoot *boot, uint32_t base, unsigned *bytes)
{
    if (base < 0x100000 || (base & 3) || base > UINT32_MAX - OPREGION_SIZE)
        return NULL;

    for (unsigned i = 0; i < boot->range_count; ++i) {
        const BareRange *range = &boot->ranges[i];
        if ((range->kind != BARE_ACPI_NVS && range->kind != BARE_ACPI_RECLAIM) ||
            range->span.base > base)
            continue;
        const uint64_t delta = base - range->span.base;
        if (delta > range->span.size || OPREGION_SIZE > range->span.size - delta)
            continue;

        const uint8_t *memory = (const void *)(uintptr_t)base;
        if (memcmp(memory, "IntelGraphicsMem", 16) || read32(memory + 16) < 8)
            return NULL;
        const unsigned end = (read32(memory + 88) & (1u << 4)) ?
                             OPREGION_ASLE_EXT : OPREGION_SIZE;
        *bytes = end - OPREGION_VBT;
        return memory + OPREGION_VBT;
    }
    return NULL;
}

static bool legacy_rom_dtd(BareBoot *boot, const uint8_t *rom, unsigned pci_id)
{
    if (read16(rom) != 0xaa55)
        return false;

    const unsigned bytes = rom[2] * 512u;
    const unsigned pcir = read16(rom + 0x18), vbt = read16(rom + 0x1a);
    if (bytes > LEGACY_ROM_AREA || pcir < 0x1c || vbt < 0x1c ||
        !contains(bytes, pcir, 0x18) || !contains(bytes, vbt, VBT_HEADER) ||
        memcmp(rom + pcir, "PCIR", 4) || read32(rom + pcir + 4) != pci_id)
        return false;

    return panel_dtd(rom + vbt, bytes - vbt, boot->panel_dtd, &boot->panel_ssc_mhz);
}

/* These PCH families expose GMBUS in the south display register bank. */
static unsigned ddc_gpio(unsigned pch, unsigned pin)
{
    switch (pch & 0xff80) {
    case 0xa100: case 0x9d00: case 0xa280: case 0xa380: /* SPT, KBP, CMP-V */
        return pin >= 4 && pin <= 6 ? pin : 0;
    case 0xa300: case 0x9d80: case 0x0280: case 0x0680: { /* CNP and CMP */
        static const uint8_t gpio[] = {0, 2, 3, 5, 4};
        return pin < sizeof(gpio) ? gpio[pin] : 0;
    }
    default:
        return 0;
    }
}

static void ddi_port_maps(const uint8_t *vbt, size_t bytes, unsigned pch, BareBoot *boot)
{
    enum {
        DEFINITIONS = 2, DEFS_SIZE = 5, CHILD_PORT = 16, CHILD_TYPE = 2, CHILD_DDC = 19,
        CHILD_FLAGS = 23, CHILD_AUX = 25, CHILD_TYPEC = 33,
        DIGITAL_DP = 0x0006, DIGITAL_TMDS = 0x0012, NOT_HDMI = 0x0800, INTERNAL_PANEL = 0x1000,
    };
    unsigned start, end;
    const uint8_t *bdb = vbt_bdb(vbt, bytes, &start, &end);
    if (!bdb || read16(bdb + 16) < 158)
        return;
    const unsigned version = read16(bdb + 16);
    for (unsigned offset = start; contains(end, offset, 3);) {
        const unsigned id = bdb[offset], length = read16(bdb + offset + 1);
        offset += 3;
        if (!contains(end, offset, length))
            return;
        if (id != DEFINITIONS) {
            offset += length;
            continue;
        }
        const uint8_t *defs = bdb + offset;
        if (length < DEFS_SIZE)
            return;
        const unsigned stride = defs[4];
        if (stride <= CHILD_AUX || (version >= 195 && stride <= CHILD_TYPEC) ||
            (length - DEFS_SIZE) % stride)
            return;
        uint8_t map[4] = {0}, ddc[4] = {0};
        unsigned claims[4] = {0}, dp_ports[4] = {0}, tmds_ports[4] = {0}, ddc_claims[7] = {0};
        for (unsigned at = DEFS_SIZE; at < length; at += stride) {
            const uint8_t *child = defs + at;
            const unsigned type = read16(child + CHILD_TYPE);
            const bool dp = (type & DIGITAL_DP) == DIGITAL_DP;
            const bool tmds = (type & DIGITAL_TMDS) == DIGITAL_TMDS;
            const unsigned code = child[CHILD_AUX];
            const unsigned channel = code >> 4;
            const bool valid_aux = !(code & 15) && channel >= 1 && channel <= 3;
            const unsigned gpio = type ? ddc_gpio(pch, child[CHILD_DDC]) : 0;
            if (dp && valid_aux)
                ++claims[channel];
            if (gpio)
                ++ddc_claims[gpio];
            const unsigned dvo = child[CHILD_PORT];
            const unsigned port = dvo >= 7 && dvo <= 9 ? dvo - 6 : dvo;
            if (!port || port > 3)
                continue;
            dp_ports[port] += dp;
            tmds_ports[port] += tmds;
            if ((type & INTERNAL_PANEL) || (version >= 192 && (child[CHILD_FLAGS] & 4)) ||
                (version >= 195 && stride > CHILD_TYPEC && (child[CHILD_TYPEC] & 3)))
                continue;
            if (dp && valid_aux)
                map[port] = (uint8_t)channel;
            if (tmds && !(type & NOT_HDMI) && gpio &&
                !(version >= 264 && (child[CHILD_TYPEC] & 8)))
                ddc[port] = (uint8_t)gpio;
        }
        for (unsigned port = 1; port <= 3; ++port) {
            if (dp_ports[port] == 1 && map[port] && claims[map[port]] == 1)
                boot->display_aux[port - 1] = map[port];
            if (tmds_ports[port] == 1 && ddc[port] && ddc_claims[ddc[port]] == 1)
                boot->display_ddc[port - 1] = ddc[port];
        }
        return;
    }
}

void bare_display_firmware_tables(BareBoot *boot, const BareDisplayAdapter *adapter)
{
    if (adapter->kind == BARE_DISPLAY_AMD_DCE) {
        bare_display_atom_firmware(boot, adapter);
        return;
    }
    if (adapter->kind != BARE_DISPLAY_INTEL_DDI && adapter->kind != BARE_DISPLAY_I945)
        return;

    unsigned bytes = 0;
    const uint8_t *vbt = opregion_vbt(boot, adapter->opregion, &bytes);
    if (adapter->kind == BARE_DISPLAY_INTEL_DDI) {
        memset(boot->display_aux, 0, sizeof(boot->display_aux));
        memset(boot->display_ddc, 0, sizeof(boot->display_ddc));
        if (vbt) {
            const BarePci lpc = {0x8000f800}; /* Integrated PCH at 00:1f.0. */
            const uint32_t id = bare_pci_read(lpc, 0);
            unsigned pch = 0;
            if ((uint16_t)id == 0x8086 && bare_pci_read(lpc, 8) >> 16 == 0x0601)
                pch = id >> 16;
            ddi_port_maps(vbt, bytes, pch, boot);
        }
    } else {
        memset(boot->panel_dtd, 0, sizeof(boot->panel_dtd));
        boot->panel_ssc_mhz = 0;
        if ((!vbt || !panel_dtd(vbt, bytes, boot->panel_dtd, &boot->panel_ssc_mhz)) &&
            boot->firmware == BARE_BIOS)
            legacy_rom_dtd(boot, (const void *)(uintptr_t)LEGACY_ROM_BASE, adapter->pci_id);
    }
}
