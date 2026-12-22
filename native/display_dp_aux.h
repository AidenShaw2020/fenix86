/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_DISPLAY_DP_AUX_H
#define FENIX86_DISPLAY_DP_AUX_H

#include "boot.h"

enum { AUX_UNCERTAIN_XFER = -1, AUX_HW_TIMEOUT = -2, AUX_ALREADY_BUSY = -3 };

typedef struct {
    void *context;
    int (*transfer)(void *context, const uint8_t *request, unsigned bytes, uint8_t response[20]);
} BareAux;

unsigned bare_display_dp_edid(const BareAux *aux, uint8_t edid[256]);

#endif
