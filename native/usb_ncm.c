/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "usb_ncm.h"
#include <string.h>

enum { NTH_BYTES = 12, NDP_HEADER_BYTES = 8, DPE_BYTES = 4, TX_NDP_BYTES = 16,
       ETHERNET_HEADER = 14, ETHERNET_MIN = 60 };

static unsigned read16(const uint8_t *p)
{
    return p[0] | (unsigned)p[1] << 8;
}

static uint32_t read32(const uint8_t *p)
{
    return read16(p) | (uint32_t)read16(p + 2) << 16;
}

static void write16(uint8_t *p, unsigned value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static bool modulus(unsigned value)
{
    return value >= 4 && !(value & (value - 1));
}

bool bare_ncm_parameters(BareNcm *ncm, const uint8_t data[28], unsigned max_frame)
{
    if (!ncm || !data)
        return false;
    const unsigned formats = read16(data + 2);
    const unsigned in = read32(data + 4), in_align = read16(data + 12);
    const unsigned out = read32(data + 16), divisor = read16(data + 20);
    const unsigned remainder = read16(data + 22), out_align = read16(data + 24);
    if (read16(data) != 28 || !(formats & 1) || in < 2048 || out < 2048 ||
        !modulus(in_align) || !modulus(out_align) || !modulus(divisor) || remainder >= divisor)
        return false;

    const unsigned ndp = (NTH_BYTES + out_align - 1) & ~(out_align - 1);
    const unsigned first = ndp + TX_NDP_BYTES;
    const unsigned frame = first + ((remainder - first - ETHERNET_HEADER) & (divisor - 1));
    const unsigned limit = out < BARE_NCM_NTB_BYTES ? out : BARE_NCM_NTB_BYTES;
    if (in_align >= BARE_NCM_NTB_BYTES || frame >= limit || max_frame > limit - frame)
        return false;

    *ncm = (BareNcm){.in_bytes = in < BARE_NCM_NTB_BYTES ? in : BARE_NCM_NTB_BYTES,
                     .in_align = in_align, .out_bytes = limit, .out_device_bytes = out,
                     .ndp_out = ndp, .frame_out = frame, .select_ntb16 = (formats & 2) != 0};
    return true;
}

unsigned bare_ncm_transmit(BareNcm *ncm, uint8_t *ntb, const uint8_t *frame, unsigned length)
{
    if (!ncm || !ntb || !frame || !length || ncm->out_bytes > UINT16_MAX ||
        ncm->frame_out >= ncm->out_bytes || ncm->ndp_out > ncm->frame_out ||
        ncm->frame_out - ncm->ndp_out < TX_NDP_BYTES)
        return 0;
    const unsigned bytes = length < ETHERNET_MIN ? ETHERNET_MIN : length;
    if (bytes > ncm->out_bytes - ncm->frame_out)
        return 0;
    const unsigned end = ncm->frame_out + bytes;
    memset(ntb, 0, end);
    memcpy(ntb, "NCMH", 4);
    write16(ntb + 4, NTH_BYTES);
    write16(ntb + 6, ncm->sequence++);
    write16(ntb + 8, end);
    write16(ntb + 10, ncm->ndp_out);
    uint8_t *ndp = ntb + ncm->ndp_out;
    memcpy(ndp, "NCM0", 4);
    write16(ndp + 4, TX_NDP_BYTES);
    write16(ndp + 8, ncm->frame_out);
    write16(ndp + 10, bytes);
    memcpy(ntb + ncm->frame_out, frame, length);
    return end;
}

static bool overlaps(BareUsbNetRange a, BareUsbNetRange b)
{
    return a.offset < (unsigned)b.offset + b.length && b.offset < (unsigned)a.offset + a.length;
}

bool bare_ncm_receive(const BareNcm *ncm, BareUsbNetRx *rx, const uint8_t *ntb,
                      unsigned size, unsigned max_frame)
{
    enum { MAX_TABLES = 32 };
    BareUsbNetRange tables[MAX_TABLES];
    unsigned count = 0, table_count = 0;
    if (!rx)
        return false;
    rx->count = 0;
    if (!ncm || !ntb || !ncm->in_align || ncm->in_bytes > UINT16_MAX ||
        size < NTH_BYTES || size > ncm->in_bytes || memcmp(ntb, "NCMH", 4) ||
        read16(ntb + 4) != NTH_BYTES)
        return false;
    const unsigned declared = read16(ntb + 8);
    if ((declared && declared != size) || (!declared && size == ncm->in_bytes))
        return false;

    unsigned offset = read16(ntb + 10);
    if (!offset)
        return false;
    do {
        if (table_count == MAX_TABLES || offset < NTH_BYTES || offset % ncm->in_align ||
            offset > size || size - offset < TX_NDP_BYTES)
            return false;
        const uint8_t *table = ntb + offset;
        const unsigned length = read16(table + 4);
        if (memcmp(table, "NCM0", 4) || length < TX_NDP_BYTES || length % DPE_BYTES ||
            length > size - offset || read32(table + length - DPE_BYTES))
            return false;
        const BareUsbNetRange range = {(uint16_t)offset, (uint16_t)length};
        for (unsigned i = 0; i < table_count; ++i)
            if (overlaps(tables[i], range))
                return false; /* Also rejects a cycle in the NDP chain. */
        tables[table_count++] = range;
        for (unsigned i = NDP_HEADER_BYTES; i < length - DPE_BYTES; i += DPE_BYTES) {
            unsigned start = read16(table + i), bytes = read16(table + i + 2);
            if (!start && !bytes)
                break;
            if (count == BARE_USB_NET_RX_FRAMES || start < NTH_BYTES || start > size ||
                bytes < ETHERNET_HEADER || bytes > max_frame || bytes > size - start)
                return false;
            const BareUsbNetRange frame = {(uint16_t)start, (uint16_t)bytes};
            for (unsigned j = 0; j < count; ++j)
                if (overlaps(rx->frame[j], frame))
                    return false;
            rx->frame[count++] = frame;
        }
        offset = read16(table + 6);
    } while (offset);
    for (unsigned i = 0; i < count; ++i)
        for (unsigned j = 0; j < table_count; ++j)
            if (overlaps(tables[j], rx->frame[i]))
                return false;
    rx->count = count;
    return true;
}
