/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_USB_RNDIS_H
#define FENIX86_USB_RNDIS_H
#include "usb_net.h"
#include <stdbool.h>

enum {
    BARE_RNDIS_HEADER = 44, BARE_RNDIS_RX_BYTES = 16 * 1024,
    BARE_RNDIS_INITIALIZE = 2, BARE_RNDIS_QUERY = 4,
    BARE_RNDIS_SET = 5, BARE_RNDIS_KEEPALIVE = 8, BARE_RNDIS_INDICATE = 7,
};

uint32_t bare_rndis_read(const uint8_t *bytes);
void bare_rndis_write(uint8_t *bytes, uint32_t value);
bool bare_rndis_response(const uint8_t *data, unsigned size, unsigned minimum,
                         uint32_t request, unsigned type);
unsigned bare_rndis_transmit(uint8_t *data, const uint8_t *frame, unsigned length, unsigned packet);
bool bare_rndis_receive(BareUsbNetRx *rx, const uint8_t *data, unsigned size, unsigned max_frame);
#endif
