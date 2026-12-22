/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "usb_rndis.h"
#include <string.h>

uint32_t bare_rndis_read(const uint8_t *bytes)
{
    return bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

void bare_rndis_write(uint8_t *bytes, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        bytes[i] = (uint8_t)(value >> (8 * i));
}

bool bare_rndis_response(const uint8_t *data, unsigned size, unsigned minimum,
                         uint32_t request, unsigned type)
{
    return size >= minimum && bare_rndis_read(data) == (0x80000000u | type) &&
           bare_rndis_read(data + 4) >= minimum && bare_rndis_read(data + 4) <= size &&
           bare_rndis_read(data + 8) == request && !bare_rndis_read(data + 12);
}

unsigned bare_rndis_transmit(uint8_t *data, const uint8_t *frame, unsigned length, unsigned packet)
{
    if (!data || !frame || length < 14u || length > 1518u || !packet)
        return 0;
    const unsigned payload = length < 60 ? 60 : length;
    const unsigned message = BARE_RNDIS_HEADER + payload;
    const unsigned transfer = message + !(message % packet);
    memset(data, 0, transfer);
    bare_rndis_write(data, 1);
    bare_rndis_write(data + 4, message);
    bare_rndis_write(data + 8, BARE_RNDIS_HEADER - 8);
    bare_rndis_write(data + 12, payload);
    memcpy(data + BARE_RNDIS_HEADER, frame, length);
    return transfer;
}

bool bare_rndis_receive(BareUsbNetRx *rx, const uint8_t *data, unsigned size, unsigned max_frame)
{
    rx->count = 0;
    if (size > BARE_RNDIS_RX_BYTES)
        return false;
    unsigned count = 0;
    for (unsigned pos = 0; pos < size;) {
        const unsigned remaining = size - pos;
        const uint8_t *message = data + pos;
        if (count && message[0] == 0) {
            /* The transfer can end in USB padding outside MessageLength. */
            for (unsigned i = 1; i < remaining; ++i)
                if (message[i])
                    return false;
            break;
        }
        if (remaining < BARE_RNDIS_HEADER || count == BARE_USB_NET_RX_FRAMES ||
            bare_rndis_read(message) != 1)
            return false;
        const unsigned advance = bare_rndis_read(message + 4);
        const unsigned offset = bare_rndis_read(message + 8);
        const unsigned length = bare_rndis_read(message + 12);
        if (advance < BARE_RNDIS_HEADER || advance > remaining ||
            offset < BARE_RNDIS_HEADER - 8 || (offset & 3) || offset > advance - 8 ||
            length < 14 || length > max_frame || length > advance - 8 - offset)
            return false;
        rx->frame[count++] = (BareUsbNetRange){(uint16_t)(pos + 8 + offset), (uint16_t)length};
        pos += advance;
        if (pos < size && data[pos] && (pos & 7))
            return false;
    }
    rx->count = count;
    return count != 0;
}
