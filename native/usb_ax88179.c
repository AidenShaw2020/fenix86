/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "usb_ax88179.h"
#include <string.h>

enum { AX_ETH_HEADER = 14, AX_RX_PREFIX = 2, AX_TX_HEADER = 8, AX_WORD = 4 };
enum {
    AX_MAC = 1, AX_PHY = 2, AX_PHY_ID = 3, AX_FIFO = 0x81,
    AX_RX_CONTROL = 0x0b, AX_STATION = 0x10, AX_MEDIUM = 0x22, AX_PHY_POWER = 0x26,
    AX_BULK_CONTROL = 0x2e, AX_CLOCK = 0x33, AX_RX_CHECKSUM = 0x34, AX_TX_CHECKSUM = 0x35,
    AX_PAUSE_HIGH = 0x54, AX_PAUSE_LOW = 0x55, AX_FIFO_STATUS = 0x8c,
    AX_RX_FILTER = 0x0100 | 0x0200 | 0x0080 | 0x0020 | 0x0008 | 0x0002,
    AX_PHY_STATUS = 0x11, AX_PHY_LINK = 0x0400, AX_PHY_FULL = 0x2000, AX_PHY_SPEED = 0xc000,
};

static unsigned read_half(const uint8_t *bytes)
{
    return bytes[0] | (unsigned)bytes[1] << 8;
}

static bool mac_write(const BareAx88179Io *io, unsigned reg, unsigned bytes, unsigned value)
{
    uint8_t data[2] = {(uint8_t)value, (uint8_t)(value >> 8)};
    return io->transfer(io->context, false, AX_MAC, reg, bytes, data, bytes);
}

static bool phy_write(const BareAx88179Io *io, unsigned reg, unsigned value)
{
    uint8_t data[2] = {(uint8_t)value, (uint8_t)(value >> 8)};
    return io->transfer(io->context, false, AX_PHY, AX_PHY_ID, reg, data, sizeof(data));
}

bool bare_ax88179_start(const BareAx88179Io *io, unsigned packet, uint8_t mac[6])
{
    if (packet != 64 && packet != 512 && packet != 1024)
        return false;
    if (!mac_write(io, AX_PHY_POWER, 2, 0) || !mac_write(io, AX_PHY_POWER, 2, 0x20))
        return false;
    io->delay_ms(500);
    if (!mac_write(io, AX_CLOCK, 1, 3))
        return false;
    io->delay_ms(200);
    if (!io->transfer(io->context, true, AX_MAC, AX_STATION, 6, mac, 6))
        return false;
    if ((mac[0] & 1) || !(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]))
        return false;

    /* The fifth and second/third bytes select the interframe gap and timeout.
       Keep the controller's aggregate within the shared xHCI receive buffer. */
    const unsigned timer = packet == 1024 ? 0x004f : packet == 512 ? 0x0320 : 0x4ccc;
    uint8_t queue[5] = {7, (uint8_t)timer, (uint8_t)(timer >> 8),
                        BARE_AX88179_RX_BYTES / 1024 - 2, packet == 64 ? 8 : 0xff};
    return mac_write(io, AX_MEDIUM, 2, 0) &&
           io->transfer(io->context, false, AX_MAC, AX_BULK_CONTROL, sizeof(queue), queue, sizeof(queue)) &&
           mac_write(io, AX_PAUSE_LOW, 1, 0x34) && mac_write(io, AX_PAUSE_HIGH, 1, 0x52) &&
           mac_write(io, AX_RX_CHECKSUM, 1, 0) && mac_write(io, AX_TX_CHECKSUM, 1, 0) &&
           mac_write(io, AX_RX_CONTROL, 2, AX_RX_FILTER) &&
           phy_write(io, 4, 0x05e1) && phy_write(io, 9, 0x0200) && phy_write(io, 0, 0x1200);
}

bool bare_ax88179_link(const BareAx88179Io *io, uint16_t *medium)
{
    uint8_t data[4];
    if (!io->transfer(io->context, true, AX_PHY, AX_PHY_ID, AX_PHY_STATUS, data, 2))
        return false;
    const unsigned status = read_half(data);
    const unsigned speed = status & AX_PHY_SPEED;
    uint16_t next = 0;
    if ((status & AX_PHY_LINK) && speed != 0xc000) {
        next = 0x0130;
        if (status & AX_PHY_FULL)
            next |= 2;
        if (speed == 0x8000)
            next |= 0x09;
        else if (speed == 0x4000)
            next |= 0x200;
    }
    if (*medium != next) {
        if (next) {
            if (!io->transfer(io->context, true, AX_FIFO, AX_FIFO_STATUS, 0, data, 4))
                return false;
            if (data[3] & 0x40) {
                if (mac_write(io, AX_RX_CONTROL, 2, 0))
                    mac_write(io, AX_RX_CONTROL, 2, AX_RX_FILTER);
                return false;
            }
        }
        if (!mac_write(io, AX_MEDIUM, 2, next))
            return false;
        *medium = next;
    }
    return next != 0;
}

bool bare_ax88179_receive(BareUsbNetRx *rx, const uint8_t *buffer, unsigned size)
{
    if (!rx)
        return false;
    rx->count = 0;
    if (!buffer || size < AX_WORD || size > BARE_AX88179_RX_BYTES)
        return false;
    const unsigned footer = size - AX_WORD;
    const unsigned entries = read_half(buffer + footer);
    const unsigned metadata = read_half(buffer + footer + 2);
    if (metadata > footer || entries > (footer - metadata) / AX_WORD)
        return false;

    unsigned offset = 0, accepted = 0;
    for (unsigned i = 0; i < entries; ++i) {
        const uint8_t *entry = buffer + metadata + i * AX_WORD;
        const unsigned status = read_half(entry + 2);
        const unsigned length = status & 0x1fff;
        const unsigned aligned = (length + 7) & ~7u;
        if (aligned > metadata - offset)
            return false;
        if (!(status & 0xa000) && length >= AX_RX_PREFIX + AX_ETH_HEADER &&
            length <= AX_RX_PREFIX + BARE_AX88179_MAX_FRAME) {
            if (accepted == BARE_USB_NET_RX_FRAMES)
                return false;
            rx->frame[accepted++] = (BareUsbNetRange){offset + AX_RX_PREFIX, length - AX_RX_PREFIX};
        }
        offset += aligned;
    }
    if (offset != metadata)
        return false;
    rx->count = accepted;
    return accepted != 0;
}

unsigned bare_ax88179_transmit(uint8_t *buffer, const uint8_t *frame, unsigned size, unsigned packet)
{
    if (!buffer || !frame || size < AX_ETH_HEADER || size > BARE_AX88179_MAX_FRAME ||
        (packet != 64 && packet != 512 && packet != 1024))
        return 0;
    const unsigned total = AX_TX_HEADER + size;
    const bool padded = total % packet == 0;
    memset(buffer, 0, AX_TX_HEADER);
    buffer[0] = (uint8_t)size;
    buffer[1] = (uint8_t)(size >> 8);
    if (padded)
        buffer[5] = buffer[7] = 0x80;
    memcpy(buffer + AX_TX_HEADER, frame, size);
    if (padded)
        buffer[total] = 0;
    return total + padded;
}
