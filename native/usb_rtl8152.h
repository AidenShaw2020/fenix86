/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_USB_RTL8152_H
#define FENIX86_USB_RTL8152_H

#include "usb_net.h"
#include <stdbool.h>
#include <stdint.h>

enum { BARE_RTL8152_RX_BYTES = 16384, BARE_RTL8152_MAX_FRAME = 1514 };

typedef struct {
    void *context;
    bool (*transfer)(void *context, bool read, uint16_t address, uint16_t index,
                     uint8_t *data, unsigned length);
    void (*delay_ms)(unsigned milliseconds);
} BareRtl8152Io;

bool bare_rtl8152_start(const BareRtl8152Io *io, bool gigabit, unsigned bulk_packet, uint8_t mac[6],
                        const uint8_t *required_mac);
bool bare_rtl8152_link(const BareRtl8152Io *io, bool gigabit);
bool bare_rtl8152_receive(BareUsbNetRx *rx, const uint8_t *buffer, unsigned size);
unsigned bare_rtl8152_transmit(uint8_t *buffer, const uint8_t *frame, unsigned size);

#endif
