/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display_dp_aux.h"
#include "edid.h"
#include "x86.h"

static int aux_edid_transfer(const BareAux *aux, const uint8_t *request, unsigned bytes,
                             uint8_t response[20], uint64_t until, bool reading)
{
    enum { NATIVE_DEFER = 0x20, I2C_DEFER = 0x80, DEFER_US = 500, ATTEMPTS = 7 };
    for (unsigned attempt = 0; attempt < ATTEMPTS && bare_time_us() < until; ++attempt) {
        const int size = aux->transfer(aux->context, request, bytes, response);
        if (size != 1 || (response[0] != NATIVE_DEFER &&
                          (!reading || response[0] != I2C_DEFER)))
            return size;
        const uint64_t retry_at = bare_time_us() + DEFER_US;
        for (unsigned spin = 0; spin < 100000 && bare_time_us() < retry_at; ++spin)
            cpu_pause();
    }
    return AUX_UNCERTAIN_XFER;
}

static bool aux_edid_block(const BareAux *aux, uint8_t offset, uint8_t block[128], uint64_t until)
{
    const uint8_t start[] = {0x40, 0, 0x50, 0, offset}; /* Offset write, keep I2C open. */
    const uint8_t stop[] = {0x10, 0, 0x50};           /* Address-only read, release I2C. */
    uint8_t response[20];
    const int written = aux_edid_transfer(aux, start, sizeof(start), response, until, false);
    if (written == AUX_ALREADY_BUSY)
        return false;
    bool ok = (written == 1 || (written == 2 && response[1] == 1)) && response[0] == 0;
    for (unsigned done = 0; ok && done < 128;) {
        const unsigned count = 128 - done < 16 ? 128 - done : 16;
        const uint8_t request[] = {0x50, 0, 0x50, (uint8_t)(count - 1)};
        const int size = aux_edid_transfer(aux, request, sizeof(request), response, until, true);
        ok = size > 1 && size <= (int)count + 1 && response[0] == 0;
        if (ok)
            for (int i = 1; i < size; ++i)
                block[done++] = response[i];
    }
    const int stopped = aux->transfer(aux->context, stop, sizeof(stop), response);
    return ok && stopped == 1 && response[0] == 0;
}

unsigned bare_display_dp_edid(const BareAux *aux, uint8_t edid[256])
{
    if (!aux || !aux->transfer || !edid)
        return 0;
    const uint64_t until = bare_time_us() + 70000;
    if (!aux_edid_block(aux, 0, edid, until) || !edid_valid_bytes(edid, 128))
        return 0;
    unsigned bytes = 128;
    if (edid[126] && bare_time_us() < until && aux_edid_block(aux, 128, edid + 128, until))
        bytes = edid_valid_bytes(edid, 256);
    return bytes;
}
