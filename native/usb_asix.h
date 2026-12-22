/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_USB_ASIX_H
#define FENIX86_USB_ASIX_H

#include "usb_net.h"
#include <stdbool.h>

enum { BARE_ASIX_RX_BYTES = 2048, BARE_ASIX_MAX_FRAME = 1518 };

typedef struct {
    unsigned tail, tail_bytes;
    uint8_t bytes[BARE_ASIX_RX_BYTES + BARE_ASIX_MAX_FRAME + 4];
} BareAsixRx;

unsigned bare_asix_transmit(uint8_t *data, const uint8_t *frame, unsigned length, unsigned packet);
bool bare_asix_receive(BareAsixRx *state, BareUsbNetRx *result, const uint8_t *data, unsigned length);
#endif
