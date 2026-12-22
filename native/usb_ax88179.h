/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_USB_AX88179_H
#define FENIX86_USB_AX88179_H

#include "usb_net.h"
#include <stdbool.h>

enum { BARE_AX88179_RX_BYTES = 16384, BARE_AX88179_MAX_FRAME = 1514 };

typedef struct {
    void *context;
    bool (*transfer)(void *context, bool in, unsigned request, unsigned value,
                     unsigned index, uint8_t *data, unsigned bytes);
    void (*delay_ms)(unsigned count);
} BareAx88179Io;

bool bare_ax88179_start(const BareAx88179Io *io, unsigned packet, uint8_t mac[6]);
bool bare_ax88179_link(const BareAx88179Io *io, uint16_t *medium);
bool bare_ax88179_receive(BareUsbNetRx *rx, const uint8_t *buffer, unsigned size);
unsigned bare_ax88179_transmit(uint8_t *buffer, const uint8_t *frame, unsigned size, unsigned packet);

#endif
