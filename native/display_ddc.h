/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_DISPLAY_DDC_H
#define FENIX86_DISPLAY_DDC_H

#include "boot.h"

enum { BARE_DDC_CLOCK = 1, BARE_DDC_DATA = 2 };

typedef struct {
    void *context;
    /* true releases the line, false drives it low. */
    void (*lines)(void *context, bool clock, bool data);
    uint32_t (*sample)(void *context); /* BARE_DDC_* bits, UINT32_MAX if inaccessible. */
    uint64_t deadline;
} BareDdcBus;

unsigned bare_display_read_ddc(BareDdcBus *bus, uint8_t edid[256]);

#endif
