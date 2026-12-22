/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_USB_NCM_H
#define FENIX86_USB_NCM_H

#include "usb_net.h"
#include <stdbool.h>
#include <stdint.h>

enum { BARE_NCM_NTB_BYTES = 16 * 1024 };

typedef struct {
    unsigned in_bytes, in_align, out_bytes, out_device_bytes, ndp_out, frame_out;
    uint16_t sequence;
    bool select_ntb16;
} BareNcm;

bool bare_ncm_parameters(BareNcm *ncm, const uint8_t data[28], unsigned max_frame);
unsigned bare_ncm_transmit(BareNcm *ncm, uint8_t *ntb, const uint8_t *frame, unsigned length);
bool bare_ncm_receive(const BareNcm *ncm, BareUsbNetRx *rx, const uint8_t *ntb,
                      unsigned size, unsigned max_frame);

#endif
