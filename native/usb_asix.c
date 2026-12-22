/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "usb_asix.h"
#include <string.h>

static void write_length(uint8_t *data, unsigned length)
{
    data[0] = (uint8_t)length;
    data[1] = length >> 8;
    data[2] = (uint8_t)~data[0];
    data[3] = (uint8_t)~data[1];
}

unsigned bare_asix_transmit(uint8_t *data, const uint8_t *frame, unsigned length, unsigned packet)
{
    if (!data || !frame || length < 14 || length > BARE_ASIX_MAX_FRAME || !packet)
        return 0;
    const unsigned padded = length < 60 ? 60 : length;
    write_length(data, padded);
    memcpy(data + 4, frame, length);
    memset(data + 4 + length, 0, padded - length);
    unsigned total = padded + 4;
    /* A zero-length ASIX header terminates a transfer at a USB packet boundary. */
    if (!(total % packet)) {
        write_length(data + total, 0);
        total += 4;
    }
    return total;
}

bool bare_asix_receive(BareAsixRx *state, BareUsbNetRx *result, const uint8_t *data, unsigned length)
{
    if (!state || !result)
        return false;
    result->count = 0;
    if (length > BARE_ASIX_RX_BYTES || (length && !data) ||
        state->tail > sizeof(state->bytes) ||
        state->tail_bytes > sizeof(state->bytes) - state->tail ||
        length > sizeof(state->bytes) - state->tail_bytes)
        goto invalid;
    if (!length)
        return true;
    memmove(state->bytes, state->bytes + state->tail, state->tail_bytes);
    memcpy(state->bytes + state->tail_bytes, data, length);
    const unsigned total = state->tail_bytes + length;
    unsigned offset = 0, count = 0;
    while (total - offset >= 4) {
        const uint8_t *header = state->bytes + offset;
        const unsigned bytes = (header[0] | (unsigned)header[1] << 8) & 0x7ff;
        const unsigned inverse = (header[2] | (unsigned)header[3] << 8) & 0x7ff;
        if ((bytes ^ inverse) != 0x7ff || bytes > BARE_ASIX_MAX_FRAME ||
            (bytes && bytes < 14))
            goto invalid;
        const unsigned coded = 4 + ((bytes + 1) & ~1u);
        if (coded > total - offset)
            break;
        if (bytes) {
            if (count == BARE_USB_NET_RX_FRAMES)
                goto invalid;
            result->frame[count++] = (BareUsbNetRange){offset + 4, bytes};
        }
        offset += coded;
    }
    state->tail = offset;
    state->tail_bytes = total - offset;
    result->count = count;
    return true;
invalid:
    state->tail = state->tail_bytes = 0;
    return false;
}
