/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_USB_NET_H
#define FENIX86_USB_NET_H
#include <stdint.h>

enum { BARE_USB_NET_RX_FRAMES = 256 };

typedef struct {
    uint16_t offset, length;
} BareUsbNetRange;

typedef struct {
    unsigned count;
    BareUsbNetRange frame[BARE_USB_NET_RX_FRAMES];
} BareUsbNetRx;
#endif
