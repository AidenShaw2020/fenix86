// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef FENIX86_COVOX_GATE_H
#define FENIX86_COVOX_GATE_H

#include <stdbool.h>
#include <stdint.h>

/* Printer detection writes the control register between data bursts.
 * A Covox DAC uses the data port alone. Leave PCM untouched unless the
 * guest has recently used printer control lines on this particular port. */
typedef struct {
    uint32_t control_us;
    bool probing;
} CovoxGate;

static inline void covox_printer_control(CovoxGate *gate, uint32_t now)
{
    gate->control_us = now;
    gate->probing = true;
}

static inline bool covox_accept_sample(CovoxGate *gate, uint32_t now)
{
    if (gate->probing && (uint32_t)(now - gate->control_us) < 10000u)
        return false;
    gate->probing = false;
    return true;
}
#endif
