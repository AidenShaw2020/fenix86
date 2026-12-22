/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_SCALAR_IO_H
#define FENIX86_SCALAR_IO_H

#include "i386.h"

/* Complete a scalar IN or OUT against the shared PC bus. The caller checks
 * the virtualization exit format and advances the guest after success. */
static inline bool bare_scalar_io(const CPU_CB *bus, uint16_t port, unsigned bytes,
                                  bool input, uint64_t *accumulator)
{
    switch (bytes) {
    case 1:
        if (input)
            *accumulator = (*accumulator & ~UINT64_C(0xff)) | bus->io_read8(bus->io, port);
        else
            bus->io_write8(bus->io, port, (uint8_t)*accumulator);
        return true;
    case 2:
        if (input)
            *accumulator = (*accumulator & ~UINT64_C(0xffff)) | bus->io_read16(bus->io, port);
        else
            bus->io_write16(bus->io, port, (uint16_t)*accumulator);
        return true;
    case 4:
        if (input)
            *accumulator = bus->io_read32(bus->io, port);
        else
            bus->io_write32(bus->io, port, (uint32_t)*accumulator);
        return true;
    default:
        return false;
    }
}

#endif
