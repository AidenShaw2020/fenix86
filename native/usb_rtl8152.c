/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "usb_rtl8152.h"
#include <string.h>

enum {
    PLA = 0x100, USB = 0, RX_HEADER = 24, TX_HEADER = 8, FCS = 4,
    IDR = 0xc000, RX_CONTROL = 0xc010, RX_LIMIT = 0xc016, RX_FIFO = 0xc0a0,
    MAC_FILTER = 0xc0b4, MULTICAST = 0xcd00, GPHY_EVENTS = 0xe022, EEEP = 0xe080, MAC_CLOCK = 0xe0c0,
    TX_CONTROL = 0xe610, VERSION = 0xe612, TX_FIFO = 0xe618, TALLY = 0xe800,
    COMMAND = 0xe813, CONFIG_LOCK = 0xe81c, PHY_POWER = 0xe84c, OOB = 0xe84f,
    VLAN_CONTROL = 0xe854, RX_GATE = 0xe85a, PHY_PAGE = 0xe86c,
    FIFO_LINK_LIST = 0xe8de, LINK = 0xe908,
    USB_MASS_TIMER = 0xcbfc, USB_RX_CONTROL = 0xd406, USB_TX_AGG = 0xd40a,
    USB_RX_THRESHOLD = 0xd40c, USB_TIMER = 0xd428, USB_RESUME = 0xd432,
    USB_TX_DMA = 0xd434, USB_POWER = 0xd800,
    PHY_WINDOW = 0xb000, MII = 0xb400,
    BOOT_CONTROL = 0xe004, EFUSE_DATA = 0xdd00, EFUSE_COMMAND = 0xdd02,
    TX_PACKET_LIMIT = 0xe615, USB_LINK_POWER = 0xcfd8, USB_U2P3 = 0xb460,
    USB_POWER_CUT = 0xd80a, USB_POWER_STATUS = 0xd81a, USB_UPS_CONFIG = 0xd842,
    USB_AGG_TIMEOUT = 0xd42c, USB_AGG_SIZE = 0xd42e, USB_AGG_TIMER = 0xd432,
    USB_OWNERSHIP = 0xd437, USB_BUFFER_RESET = 0xd4b0, USB_IDLE_TIMER = 0xd4da,
    PATCH_BASE = 0xfc26, PATCH_BREAKPOINTS = 0xfc28,
    PLA_PATCH_ENABLE = 0xfc38, USB_PATCH_ENABLE = 0xfc48,
    USB_PATCH_CONTROL = 0xd334, USB_PATCH_TASK = 0xd4e8, USB_PATCH_TIMER = 0xd340,
    USB_FIRMWARE_FIX = 0xcfcc, USB_PACKAGE = 0xd81f, PLA_PACKAGE = 0xdc00,
    REVISION_8152B = 0x4800, REVISION_8153B = 0x6000, REVISION_8153B_PATCH = 0x6010,
    REVISION_8153A_2 = 0x5c10, REVISION_8153A_3 = 0x5c20, REVISION_8153A_4 = 0x5c30,
    PHY_SRAM_ADDRESS = 0xa436, PHY_SRAM_DATA = 0xa438, PHY_PATCH_STATUS = 0xb800,
    PHY_PATCH_COMMAND = 0xb820, PHY_PATCH_LOCK = 0xb82e,
};

extern const uint8_t bare_rtl8153b_2[], bare_rtl8153b_2_end[];
extern const uint8_t bare_rtl8153a_2[], bare_rtl8153a_2_end[];
extern const uint8_t bare_rtl8153a_3[], bare_rtl8153a_3_end[];
extern const uint8_t bare_rtl8153a_4[], bare_rtl8153a_4_end[];

static uint32_t from_le(const uint8_t *p, unsigned bytes)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < bytes; ++i)
        value |= (uint32_t)p[i] << (8 * i);
    return value;
}

static void to_le(uint8_t *p, uint32_t value, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i)
        p[i] = (uint8_t)(value >> (8 * i));
}

static bool read_reg(const BareRtl8152Io *io, unsigned bank, unsigned reg, unsigned bytes,
                     uint32_t *value)
{
    uint8_t data[4];
    if (!io->transfer(io->context, true, reg & ~3u, bank, data, sizeof(data)))
        return false;
    *value = from_le(data + (reg & 3), bytes);
    return true;
}

static bool write_reg(const BareRtl8152Io *io, unsigned bank, unsigned reg, unsigned bytes,
                      uint32_t value)
{
    uint8_t data[4] = {0};
    const unsigned offset = reg & 3;
    const unsigned mask = ((1u << bytes) - 1) << offset;
    to_le(data + offset, value, bytes);
    return io->transfer(io->context, false, reg & ~3u, bank | mask | (mask << 4),
                        data, sizeof(data));
}

static bool update(const BareRtl8152Io *io, unsigned bank, unsigned reg, unsigned bytes,
                   uint32_t clear, uint32_t set)
{
    uint32_t value;
    return read_reg(io, bank, reg, bytes, &value) &&
           write_reg(io, bank, reg, bytes, (value & ~clear) | set);
}

static bool wait_bits(const BareRtl8152Io *io, unsigned reg, unsigned mask, unsigned expected)
{
    for (unsigned i = 0; i < 200; ++i) {
        uint32_t value;
        if (!read_reg(io, PLA, reg, 1, &value))
            return false;
        if ((value & mask) == expected)
            return true;
        io->delay_ms(1);
    }
    return false;
}

static bool reset_mac(const BareRtl8152Io *io)
{
    return write_reg(io, PLA, COMMAND, 1, 0x10) && wait_bits(io, COMMAND, 0x10, 0);
}

static bool leave_oob(const BareRtl8152Io *io)
{
    return update(io, PLA, OOB, 1, 0x80, 0) &&
           update(io, PLA, FIFO_LINK_LIST, 2, 0x4000, 0) &&
           wait_bits(io, OOB, 2, 2) &&
           update(io, PLA, FIFO_LINK_LIST, 2, 0, 0x8000) &&
           wait_bits(io, OOB, 2, 2);
}

static bool start_fast_ethernet(const BareRtl8152Io *io, bool full_speed)
{
    if (!write_reg(io, PLA, PHY_PAGE, 2, 0x2000) ||
        !write_reg(io, PLA, PHY_WINDOW + 0x10, 2, 0x0310))
        return false;
    io->delay_ms(20);

    /* Quiesce the packet engines and leave the firmware's out-of-band mode. */
    if (!update(io, USB, USB_POWER, 2, 0x0100, 0) ||
        !update(io, USB, USB_RESUME, 2, 1, 0) ||
        !update(io, PLA, PHY_POWER, 2, 0, 0x00c0) ||
        !update(io, PLA, MAC_CLOCK, 4, 0x0f0f0f0f, 0x07014f07) ||
        !write_reg(io, PLA, GPHY_EVENTS, 2, 0x000f) ||
        !update(io, USB, USB_TIMER, 2, 0, 0x8000) ||
        !write_reg(io, USB, USB_MASS_TIMER, 2, 1000) ||
        !update(io, USB, USB_TIMER, 2, 0x8000, 0) ||
        !update(io, PLA, RX_CONTROL, 4, 0x0f, 0) ||
        !update(io, PLA, RX_GATE, 2, 0, 8) ||
        !write_reg(io, PLA, PHY_PAGE, 2, 0xa000) ||
        !update(io, PLA, MII, 2, 0x0800, 0) ||
        !write_reg(io, PLA, CONFIG_LOCK, 1, 0) ||
        !write_reg(io, PLA, COMMAND, 1, 0) ||
        !leave_oob(io) || !reset_mac(io))
        return false;

    return write_reg(io, PLA, RX_FIFO, 4, 0x00080002) &&
           write_reg(io, PLA, RX_FIFO + 4, 4, full_speed ? 0x60 : 0x38) &&
           write_reg(io, PLA, RX_FIFO + 8, 4, full_speed ? 0x78 : 0x48) &&
           write_reg(io, PLA, TX_FIFO, 4, 0x00400008) &&
           write_reg(io, USB, USB_TX_AGG, 1, 3) &&
           write_reg(io, USB, USB_RX_THRESHOLD, 4, 0x7a120180) &&
           write_reg(io, USB, USB_TX_DMA, 4, 0x0101);
}

static bool rtl8153_phy_ready(const BareRtl8152Io *io)
{
    for (unsigned i = 0; i < 200; ++i) {
        uint32_t state;
        if (!read_reg(io, PLA, MII + 0x20, 2, &state))
            return false;
        if ((state & 7) == 3 || (state & 7) == 5)
            return true;
        io->delay_ms(1);
    }
    return false;
}

static bool calibrate_rtl8153(const BareRtl8152Io *io)
{
    uint32_t command, data, oscillator;
    if (!write_reg(io, PLA, EFUSE_COMMAND, 2, 0x807d) ||
        !read_reg(io, PLA, EFUSE_COMMAND, 2, &command) ||
        !read_reg(io, PLA, EFUSE_DATA, 2, &data))
        return false;
    /* Bit three is a gap in the 17-bit fuse representation. */
    const uint32_t bias = ((command & 0x80) << 8) | ((data & 0xfff0) >> 1) | (data & 7);
    if (bias != 0xffff && (!write_reg(io, PLA, PHY_PAGE, 2, 0xb000) ||
                           !write_reg(io, PLA, 0xbcfc, 2, bias)))
        return false;
    if (!write_reg(io, PLA, PHY_PAGE, 2, 0xc000) ||
        !read_reg(io, PLA, 0xb426, 2, &oscillator))
        return false;
    oscillator &= 0x3fff;
    return !oscillator || update(io, USB, USB_UPS_CONFIG, 2, 0xfff,
                                 (16000000u / oscillator) & 0xfff);
}

typedef struct {
    uint16_t bank, offset, length, data_offset, target, base, enable_register, enable_mask;
    uint16_t version_register;
    uint8_t type, breakpoint_count, version;
} RtlFirmwareBlock;

/* Restrict writes to the layout of the bundled Realtek image. Read the
   breakpoint words and executable bytes from that unmodified image. */
static const RtlFirmwareBlock rtl8153b_blocks[] = {
    {USB, 64, 1232, 88, 0xe600, 0xa000, USB_PATCH_ENABLE, 0xffff, 0xcfd7, 2, 16, 7},
    {PLA, 1296, 576, 92, 0xf800, 0x8000, PLA_PATCH_ENABLE, 0x001e, 0xcfd6, 1, 5, 3},
};

static bool firmware_layout(const uint8_t *image, const uint8_t *end, unsigned bytes,
                            const RtlFirmwareBlock *blocks)
{
    if ((uintptr_t)end - (uintptr_t)image != bytes || from_le(image + bytes - 8, 4) != 0 ||
        from_le(image + bytes - 4, 4) != 8)
        return false;
    for (unsigned i = 0; i < 2; ++i) {
        const RtlFirmwareBlock *part = &blocks[i];
        const uint8_t *record = image + part->offset;
        if (from_le(record, 4) != part->type || from_le(record + 4, 4) != part->length ||
            from_le(record + 8, 2) != part->data_offset || from_le(record + 10, 2) != part->target ||
            from_le(record + 12, 2) != PATCH_BASE || from_le(record + 14, 2) != part->base ||
            from_le(record + 16, 2) != part->enable_register || from_le(record + 18, 2) != part->enable_mask ||
            from_le(record + 20, 2) != PATCH_BREAKPOINTS || from_le(record + 22, 2) != part->breakpoint_count ||
            from_le(record + 60, 2) != part->version_register || record[62] != part->version)
            return false;
    }
    return true;
}

static bool upload_mac_patch(const BareRtl8152Io *io, const uint8_t *image,
                             const RtlFirmwareBlock *part, bool mac_debug)
{
    if (part->version_register) {
        uint32_t version;
        if (!read_reg(io, USB, part->version_register, 1, &version))
            return false;
        if (version >= part->version)
            return true;
    }

    uint8_t cleared[32] = {0};
    if (!write_reg(io, part->bank, part->enable_register, part->version_register ? 2 : 1, 0) ||
        !io->transfer(io->context, false, PATCH_BREAKPOINTS, part->bank | 0xff, cleared,
                      part->enable_register == USB_PATCH_ENABLE ? sizeof(cleared) : sizeof(cleared) / 2))
        return false;
    io->delay_ms(3);
    if (!write_reg(io, part->bank, PATCH_BASE, 2, 0))
        return false;
    if (mac_debug) {
        uint32_t state;
        if (!read_reg(io, PLA, 0xd38e, 2, &state) ||
            (!(state & 1) && (!write_reg(io, PLA, 0xd38c, 2, 0x0082) ||
                               !write_reg(io, PLA, 0xd38e, 2, 0x0082))))
            return false;
    }

    const uint8_t *record = image + part->offset;
    unsigned remaining = part->length - part->data_offset;
    for (unsigned sent = 0; remaining; ) {
        uint8_t chunk[64];
        const unsigned length = remaining < sizeof(chunk) ? remaining : sizeof(chunk);
        memcpy(chunk, record + part->data_offset + sent, length);
        if (!io->transfer(io->context, false, part->target + sent, part->bank | 0xff, chunk, length))
            return false;
        sent += length;
        remaining -= length;
    }
    const unsigned table_bytes = (part->breakpoint_count * 2 + 3) & ~3u;
    uint8_t table[32];
    memcpy(table, record + 24, table_bytes);
    if (!write_reg(io, part->bank, PATCH_BASE, 2, part->base) ||
        !io->transfer(io->context, false, PATCH_BREAKPOINTS, part->bank | 0xff, table, table_bytes) ||
        !write_reg(io, part->bank, part->enable_register, 2, part->enable_mask))
        return false;
    /* A lost acknowledgement can leave the version byte committed. Keep
       the matching, complete patch enabled so a later probe can trust it. */
    return !part->version_register || write_reg(io, USB, part->version_register, 1, part->version);
}

static bool start_rtl8153b_firmware(const BareRtl8152Io *io)
{
    uint32_t package, board;
    if (!firmware_layout(bare_rtl8153b_2, bare_rtl8153b_2_end, 1880, rtl8153b_blocks) ||
        !read_reg(io, PLA, PLA_PACKAGE, 1, &package) ||
        ((package & 0x20) && !update(io, PLA, PHY_POWER, 2, 0, 0x10)) ||
        !write_reg(io, USB, USB_PATCH_TIMER, 2, 0x8000 | 125))
        return false;
    for (unsigned i = 0; i < sizeof(rtl8153b_blocks) / sizeof(*rtl8153b_blocks); ++i)
        if (!upload_mac_patch(io, bare_rtl8153b_2, &rtl8153b_blocks[i], false))
            return false;
    return read_reg(io, USB, USB_PACKAGE, 1, &board) &&
           (!(board & 4) || update(io, PLA, PLA_PATCH_ENABLE, 2, 0, 1)) &&
           update(io, USB, USB_PATCH_CONTROL, 2, 0, 2) &&
           update(io, USB, USB_PATCH_TASK, 2, 0, 2) &&
           update(io, USB, USB_FIRMWARE_FIX, 2, 0, 0x200);
}

typedef struct {
    const uint8_t *image, *end;
    uint16_t revision, bytes, phy_start, phy_bytes, phy_data, key;
    RtlFirmwareBlock mac[2];
} Rtl8153aImage;

static const Rtl8153aImage rtl8153a_images[] = {
    {bare_rtl8153a_2, bare_rtl8153a_2_end, REVISION_8153A_2, 1768, 64, 100, 70, 0x7001,
     {{USB, 192, 452, 104, 0xf800, 0xa000, 0xfc38, 0xff, 0, 2, 8, 0},
      {PLA, 648, 1112, 88, 0xf800, 0x8000, 0xfc38, 0x7f, 0, 1, 7, 0}}},
    {bare_rtl8153a_3, bare_rtl8153a_3_end, REVISION_8153A_3, 1440, 1304, 100, 70, 0x7001,
     {{USB, 64, 488, 88, 0xf800, 0xa000, 0xfc38, 0xf3, 0, 2, 8, 0},
      {PLA, 552, 748, 92, 0xf800, 0x8000, 0xfc38, 0xe6, 0, 1, 8, 0}}},
    {bare_rtl8153a_4, bare_rtl8153a_4_end, REVISION_8153A_4, 1184, 1064, 84, 70, 0x7003,
     {{USB, 64, 332, 84, 0xf800, 0xa000, 0xfc38, 0xfc, 0, 2, 8, 0},
      {PLA, 400, 660, 88, 0xf800, 0x8000, 0xfc38, 0x0f, 0, 1, 4, 0}}},
};

static bool phy_layout(const Rtl8153aImage *variant)
{
    const uint8_t *first = variant->image + variant->phy_start;
    const uint8_t *phy = first + 16;
    const uint8_t *last = phy + ((variant->phy_bytes + 7) & ~7u);
    return from_le(first, 4) == 3 && from_le(first + 4, 4) == 16 &&
           from_le(first + 8, 2) == 0x8146 && from_le(first + 10, 2) == variant->key &&
           from_le(phy, 4) == 5 && from_le(phy + 4, 4) == variant->phy_bytes &&
           from_le(phy + 8, 2) == variant->phy_data && from_le(phy + 10, 2) == 0xa014 &&
           from_le(phy + 12, 4) == 0x0000a012 && from_le(phy + 16, 4) == 0x0000a01a &&
           from_le(phy + 20, 2) == PHY_PATCH_COMMAND &&
           from_le(phy + 22, 4) == 0x02100290 &&
           from_le(phy + 28, 4) == 0x0004a000 &&
           from_le(last, 4) == 4 && from_le(last + 4, 4) == 8;
}

static bool select_phy_page(const BareRtl8152Io *io, unsigned address)
{
    return write_reg(io, PLA, PHY_PAGE, 2, address & 0xf000);
}

static unsigned phy_window(unsigned address)
{
    return PHY_WINDOW | (address & 0xfff);
}

static bool phy_sram_write(const BareRtl8152Io *io, unsigned address, unsigned data)
{
    return write_reg(io, PLA, phy_window(PHY_SRAM_ADDRESS), 2, address) &&
           write_reg(io, PLA, phy_window(PHY_SRAM_DATA), 2, data);
}

static bool phy_patch_ready(const BareRtl8152Io *io, bool requested)
{
    for (unsigned attempt = 0; attempt < 2000; ++attempt) {
        uint32_t status;
        if (!read_reg(io, PLA, phy_window(PHY_PATCH_STATUS), 2, &status))
            return false;
        if (!!(status & 0x40) == requested)
            return true;
        io->delay_ms(1);
    }
    return false;
}

static bool write_phy_patch(const BareRtl8152Io *io, const Rtl8153aImage *variant)
{
    const uint8_t *phy = variant->image + variant->phy_start + 16;
    if (!select_phy_page(io, PHY_SRAM_ADDRESS) ||
        !phy_sram_write(io, 0x8146, variant->key) ||
        !phy_sram_write(io, PHY_PATCH_LOCK, 1) ||
        !phy_sram_write(io, PHY_PATCH_COMMAND, 0x0290) ||
        !phy_sram_write(io, 0xa012, 0) ||
        !write_reg(io, PLA, phy_window(PHY_SRAM_ADDRESS), 2, 0xa014))
        return false;
    for (unsigned i = variant->phy_data; i < variant->phy_bytes; i += 2)
        if (!write_reg(io, PLA, phy_window(PHY_SRAM_DATA), 2, from_le(phy + i, 2)))
            return false;
    if (!phy_sram_write(io, 0xa01a, 0))
        return false;
    for (unsigned i = 0; i < 4; ++i)
        if (!phy_sram_write(io, 0xa000 + 2*i, from_le(phy + 32 + 2*i, 2)))
            return false;
    return phy_sram_write(io, PHY_PATCH_COMMAND, 0x0210);
}

static bool upload_phy_patch(const BareRtl8152Io *io, const Rtl8153aImage *variant)
{
    if (!select_phy_page(io, PHY_PATCH_COMMAND))
        return false;
    const bool requested = update(io, PLA, phy_window(PHY_PATCH_COMMAND), 2, 0, 0x10);
    const bool ready = requested && phy_patch_ready(io, true);
    const bool uploaded = ready && write_phy_patch(io, variant);
    bool key_cleared = true;
    if (ready) {
        const bool stop_sram = select_phy_page(io, PHY_SRAM_ADDRESS) && phy_sram_write(io, 0, 0);
        const bool unlock = select_phy_page(io, PHY_PATCH_LOCK) &&
                            update(io, PLA, phy_window(PHY_PATCH_LOCK), 2, 1, 0);
        const bool forget_key = select_phy_page(io, PHY_SRAM_ADDRESS) && phy_sram_write(io, 0x8146, 0);
        key_cleared = stop_sram && unlock && forget_key;
    }
    const bool released = select_phy_page(io, PHY_PATCH_COMMAND) &&
                          update(io, PLA, phy_window(PHY_PATCH_COMMAND), 2, 0x10, 0) &&
                          phy_patch_ready(io, false);
    return uploaded && key_cleared && released;
}

static bool rtl8153a_wait_watchdog(const BareRtl8152Io *io)
{
    for (unsigned i = 0; i < 104; ++i) {
        uint32_t value;
        if (!read_reg(io, USB, 0xe404, 1, &value))
            return false;
        if (!(value & 1))
            return true;
        io->delay_ms(1);
    }
    return false;
}

static bool start_rtl8153a_firmware(const BareRtl8152Io *io, const Rtl8153aImage *variant)
{
    const unsigned rev = variant->revision;
    if (!firmware_layout(variant->image, variant->end, variant->bytes, variant->mac) ||
        !phy_layout(variant) ||
        (rev != REVISION_8153A_4 && !rtl8153a_wait_watchdog(io)) ||
        (rev == REVISION_8153A_3 && !update(io, USB, 0xcfca, 2, 0x4000, 0)))
        return false;
    /* Execute the delimited PHY upload at its position in the vendor image. */
    const bool phy_first = variant->phy_start < variant->mac[0].offset;
    if ((phy_first && !upload_phy_patch(io, variant)) ||
        !upload_mac_patch(io, variant->image, &variant->mac[0], false) ||
        !upload_mac_patch(io, variant->image, &variant->mac[1], rev == REVISION_8153A_2) ||
        (!phy_first && !upload_phy_patch(io, variant)))
        return false;
    uint32_t mode;
    if (rev != REVISION_8153A_4 &&
        (!read_reg(io, USB, 0xcfef, 1, &mode) ||
         ((mode & 1) && !(rev == REVISION_8153A_2 ?
                          write_reg(io, USB, PATCH_BREAKPOINTS + 8, 2, 0x1578) :
                          update(io, PLA, PLA_PATCH_ENABLE, 2, 0, 1))) ||
         !write_reg(io, PLA, 0xd388, 2, 2250)))
        return false;
    if (rev == REVISION_8153A_2)
        return true;
    if (!update(io, USB, 0xb41e, 1, 0, 3))
        return false;
    return rev == REVISION_8153A_3 ?
        (write_reg(io, PLA, 0xd398, 2, 0x0084) && update(io, USB, 0xcfca, 2, 0, 0x4000)) :
        update(io, USB, USB_FIRMWARE_FIX, 2, 0, 0x200);
}

static bool tune_rtl8153a_usb(const BareRtl8152Io *io, unsigned rev, unsigned packet)
{
    if (rev == REVISION_8153A_2) {
        if (!update(io, USB, 0xb428, 2, 0x3ffe, 192) || !update(io, USB, 0xb41e, 1, 0, 3))
            return false;
    } else {
        uint32_t burst;
        if ((rev == REVISION_8153A_3 && !update(io, PLA, 0xc0b0, 1, 2, 0)) ||
            !read_reg(io, USB, 0xcfc0, 2, &burst) ||
            !update(io, USB, 0xb464, 1, 1, !!burst))
            return false;
    }
    return update(io, USB, 0xb466, 1, 0, 1) &&
           update(io, USB, 0xe43c, 2, 1, 0) &&
           update(io, PLA, 0xdd92, 2, 0x0700, 0) &&
           write_reg(io, USB, 0xd41a, 1, rev == REVISION_8153A_2 && packet < 1024 ? 0x36 : 0x3e) &&
           update(io, USB, 0xd824, 2, 0xf800, 0xa100) &&
           write_reg(io, USB, 0xcbf8, 2, 1);
}

static bool start_8153a(const BareRtl8152Io *io, const Rtl8153aImage *variant, unsigned packet)
{
    if (!select_phy_page(io, PHY_SRAM_ADDRESS) ||
        !update(io, PLA, MII + 0x30, 2, 4, 0) ||
        !write_reg(io, USB, 0xd490, 4, 0) || !write_reg(io, USB, 0xd494, 2, 0))
        return false;
    io->delay_ms(20);
    if (!wait_bits(io, BOOT_CONTROL, 2, 2) || !rtl8153_phy_ready(io) ||
        !update(io, USB, USB_U2P3, 2, 1, 0) ||
        !tune_rtl8153a_usb(io, variant->revision, packet) ||
        !update(io, USB, USB_POWER_CUT, 2, 9, 0) ||
        !update(io, USB, USB_POWER_STATUS, 2, 1, 0) ||
        !update(io, PLA, RX_GATE, 2, 0, 8) ||
        !update(io, PLA, RX_CONTROL, 4, 0x0f, 0) ||
        !update(io, PLA, MII, 2, 0x0800, 0))
        return false;
    if (variant->revision != REVISION_8153A_4 &&
        (!select_phy_page(io, 0xbc06) || !write_reg(io, PLA, phy_window(0xbc06), 2, 0x01c0)))
        return false;
    if (!start_rtl8153a_firmware(io, variant) || !select_phy_page(io, PHY_SRAM_ADDRESS) ||
        !update(io, PLA, MII + 0x30, 2, 0, 0x8001) ||
        !update(io, PLA, MII + 0x42, 2, 0, 0x80) ||
        !phy_sram_write(io, 0x8084, 0x0b13) || !phy_sram_write(io, 0x8012, 0xf70f) ||
        !phy_sram_write(io, 0x8080, 0x00af) || !phy_sram_write(io, 0x8082, 0x0208) ||
        !update(io, PLA, PHY_POWER, 2, 0, 0x40))
        return false;

    const unsigned coalesce = packet == 1024 ? 85000 : packet == 512 ? 250000 : 524280;
    return reset_mac(io) &&
           update(io, USB, USB_BUFFER_RESET, 1, 3, 0) &&
           update(io, USB, USB_BUFFER_RESET, 1, 0, 3) &&
           leave_oob(io) &&
           write_reg(io, PLA, TX_PACKET_LIMIT, 1, 192) &&
           update(io, PLA, TX_CONTROL, 2, 0, 0x80) &&
           reset_mac(io) &&
           write_reg(io, PLA, RX_FIFO, 4, 0x00080002) &&
           write_reg(io, PLA, RX_FIFO + 4, 2, 0x00a0) &&
           write_reg(io, PLA, RX_FIFO + 8, 2, 0x0110) &&
           write_reg(io, PLA, TX_FIFO, 4, 0x01000008) &&
           write_reg(io, USB, USB_AGG_TIMEOUT, 2, coalesce / 8) &&
           write_reg(io, USB, USB_AGG_SIZE, 2, (BARE_RTL8152_RX_BYTES - 1518 - RX_HEADER) / 4);
}

static bool start_gigabit(const BareRtl8152Io *io, bool needs_patch)
{
    /* Keep the link awake while the host owns the device. Wait for the
       adapter ROM and PHY to settle before touching the packet engines. */
    if (!write_reg(io, PLA, PHY_PAGE, 2, 0xa000) ||
        !update(io, PLA, MII + 0x30, 2, 4, 0) ||
        !update(io, USB, USB_LINK_POWER, 2, 1, 0))
        return false;
    io->delay_ms(20);
    if (!wait_bits(io, BOOT_CONTROL, 2, 2) || !rtl8153_phy_ready(io) ||
        !update(io, USB, USB_U2P3, 2, 1, 0) ||
        !write_reg(io, USB, USB_MASS_TIMER, 2, 0x0fff) ||
        !update(io, USB, USB_POWER_CUT, 2, 9, 0) ||
        !update(io, USB, USB_POWER_STATUS, 2, 1, 0) ||
        !update(io, PLA, MAC_CLOCK + 10, 2, 0, 0x8000) ||
        !update(io, PLA, MAC_CLOCK + 12, 2, 0x4000, 0) ||
        !update(io, PLA, RX_GATE, 2, 0, 8) ||
        !update(io, PLA, RX_CONTROL, 4, 0x0f, 0) ||
        !update(io, PLA, MII, 2, 0x0800, 0) ||
        !write_reg(io, USB, USB_IDLE_TIMER, 2, 500) ||
        (needs_patch && !start_rtl8153b_firmware(io)) ||
        !write_reg(io, PLA, MII + 0x36, 2, 0x8011) ||
        !update(io, PLA, MII + 0x38, 2, 0, 0x0800) ||
        !update(io, PLA, MII + 0x2c, 2, 0, 2) ||
        !calibrate_rtl8153(io) ||
        !update(io, PLA, PHY_POWER, 2, 0, 0x40) ||
        !reset_mac(io) ||
        !update(io, USB, USB_BUFFER_RESET, 1, 3, 0) ||
        !update(io, USB, USB_BUFFER_RESET, 1, 0, 3) ||
        !leave_oob(io))
        return false;

    return write_reg(io, PLA, TX_PACKET_LIMIT, 1, 192) &&
           update(io, PLA, TX_CONTROL, 2, 0, 0x80) &&
           reset_mac(io) &&
           write_reg(io, PLA, RX_FIFO, 4, 0x00080002) &&
           write_reg(io, PLA, RX_FIFO + 4, 2, 0x00a0) &&
           write_reg(io, PLA, RX_FIFO + 8, 2, 0x0110) &&
           write_reg(io, PLA, TX_FIFO, 4, 0x01000008) &&
           write_reg(io, USB, USB_AGG_TIMEOUT, 2, 158) &&
           write_reg(io, USB, USB_AGG_TIMER, 2, 10625) &&
           write_reg(io, USB, USB_AGG_SIZE, 2, (BARE_RTL8152_RX_BYTES - 1518 - RX_HEADER) / 8);
}

bool bare_rtl8152_start(const BareRtl8152Io *io, bool gigabit, unsigned bulk_packet, uint8_t mac[6],
                        const uint8_t *required_mac)
{
    uint32_t version;
    uint8_t address[8];
    if (!read_reg(io, PLA, VERSION, 2, &version))
        return false;
    version &= 0x7cf0;
    const Rtl8153aImage *early = NULL;
    for (unsigned i = 0; gigabit && i < sizeof(rtl8153a_images)/sizeof(*rtl8153a_images); ++i)
        if (rtl8153a_images[i].revision == version)
            early = &rtl8153a_images[i];
    const bool known = gigabit ? (early || version == REVISION_8153B || version == REVISION_8153B_PATCH) :
                                version == REVISION_8152B;
    if (!known || !io->transfer(io->context, true, IDR, PLA, address, sizeof(address)))
        return false;
    unsigned nonzero = 0;
    for (unsigned i = 0; i < 6; ++i)
        nonzero |= address[i];
    if (!nonzero || (address[0] & 1) || (required_mac && memcmp(address, required_mac, 6)))
        return false;
    const bool initialized = early ? start_8153a(io, early, bulk_packet) :
        gigabit ? start_gigabit(io, version == REVISION_8153B_PATCH) : start_fast_ethernet(io, bulk_packet == 64);
    if (!initialized ||
        !write_reg(io, PLA, RX_LIMIT, 2, BARE_RTL8152_MAX_FRAME + FCS) ||
        !update(io, PLA, TX_CONTROL, 2, 0, 0x80) ||
        !update(io, PLA, VLAN_CONTROL, 2, 0x40, 0) ||
        !update(io, PLA, EEEP, 2, 2, 0) ||
        !update(io, PLA, TALLY, 2, 0, 1) ||
        !update(io, USB, USB_RX_CONTROL, 2, 0x90, 0) ||
        !write_reg(io, PLA, PHY_PAGE, 2, 0xa000) ||
        !update(io, PLA, MII + 8, 2, 0x03e0, 0x0de0) ||
        (gigabit && !update(io, PLA, MII + 18, 2, 0x0100, 0x0200)) ||
        !update(io, PLA, MII, 2, 0x2c40, 0x1200) ||
        !update(io, PLA, MAC_FILTER, 2, 1, 0) ||
        !update(io, PLA, MAC_FILTER, 2, 0, 1) ||
        !write_reg(io, PLA, MULTICAST, 4, UINT32_MAX) ||
        !write_reg(io, PLA, MULTICAST + 4, 4, UINT32_MAX) ||
        !write_reg(io, PLA, COMMAND, 1, 0x0c) ||
        (gigabit && !early && !write_reg(io, USB, USB_OWNERSHIP, 1, 3)) ||
        !update(io, PLA, RX_GATE, 2, 8, 0) ||
        !update(io, PLA, RX_CONTROL, 4, 0x0f, 0x0e))
        return false;
    memcpy(mac, address, 6);
    return true;
}

bool bare_rtl8152_link(const BareRtl8152Io *io, bool gigabit)
{
    uint32_t status;
    if (!read_reg(io, PLA, LINK, 1, &status) || !(status & 2))
        return false;
    const unsigned speed = status & 0x1c;
    return speed == 4 || speed == 8 || (gigabit && speed == 16);
}

bool bare_rtl8152_receive(BareUsbNetRx *rx, const uint8_t *buffer, unsigned size)
{
    if (!rx)
        return false;
    rx->count = 0;
    if (!buffer || size > BARE_RTL8152_RX_BYTES)
        return false;
    unsigned count = 0;
    for (unsigned offset = 0; offset < size;) {
        if (size - offset < RX_HEADER)
            return false;
        const uint32_t flags = from_le(buffer + offset, 4);
        const unsigned wire = flags & 0x7fff;
        if (wire < 14 + FCS || wire > BARE_RTL8152_MAX_FRAME + FCS ||
            wire > size - offset - RX_HEADER)
            return false;
        const unsigned end = offset + RX_HEADER + wire;
        if (!(flags & 0x8000)) {
            if (count == BARE_USB_NET_RX_FRAMES)
                return false;
            rx->frame[count++] = (BareUsbNetRange){(uint16_t)(offset + RX_HEADER),
                                                  (uint16_t)(wire - FCS)};
        }
        offset = (end + 7) & ~7u;
        /* A final record may omit its alignment padding. */
        if (offset > size && end != size)
            return false;
    }
    rx->count = count;
    return true;
}

unsigned bare_rtl8152_transmit(uint8_t *buffer, const uint8_t *frame, unsigned size)
{
    if (!buffer || !frame || size < 14 || size > BARE_RTL8152_MAX_FRAME)
        return 0;
    const unsigned length = size < 60 ? 60 : size;
    to_le(buffer, 0xc0000000u | length, 4);
    memset(buffer + 4, 0, 4);
    memcpy(buffer + TX_HEADER, frame, size);
    memset(buffer + TX_HEADER + size, 0, length - size);
    return TX_HEADER + length;
}
