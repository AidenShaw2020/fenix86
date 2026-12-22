/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "usb_hid.h"

bool bare_usb_boot_hid(const uint8_t *configuration, unsigned total, unsigned protocol,
                      unsigned report_bytes, BareUsbBootHid *hid)
{
    if (!configuration || !hid)
        return false;
    bool boot = false;
    unsigned interface = 0, report_descriptor = 0;
    for (unsigned offset = 0; offset + 2 <= total;) {
        const uint8_t *desc = configuration + offset;
        unsigned size = desc[0];
        if (size < 2 || size > total - offset)
            return false;
        if (desc[1] == 4) {
            if (size < 9)
                return false;
            interface = desc[2];
            report_descriptor = 0;
            boot = !desc[3] && desc[5] == 3 && desc[6] == 1 && desc[7] == protocol;
        }
        if (boot && desc[1] == 0x21 && size >= 9) {
            for (unsigned i = 0; i < desc[5] && 8 + 3 * i < size; ++i) {
                if (desc[6 + 3 * i] == 0x22)
                    report_descriptor = desc[7 + 3 * i] | (unsigned)desc[8 + 3 * i] << 8;
            }
        }
        if (boot && desc[1] == 5 && size >= 7 && (desc[2] & 0xf0) == 0x80 &&
            (desc[2] & 15) && (desc[3] & 3) == 3) {
            unsigned packet = desc[4] | (unsigned)desc[5] << 8;
            if (packet >= report_bytes && packet <= 64 && desc[6]) {
                *hid = (BareUsbBootHid){interface, desc[2] & 15u, packet, desc[6], report_descriptor};
                return true;
            }
        }
        offset += size;
    }
    return false;
}

/* Compact single-report layouts for relative, boot-capable mice. */
enum { HID_X, HID_Y, HID_WHEEL, HID_BUTTON1, HID_BUTTON2, HID_BUTTON3 };

typedef struct {
    uint32_t page, size, count;
    bool signed_values;
} HidGlobals;

typedef struct {
    uint32_t list[16], first, last;
    unsigned used;
    bool range;
} HidUsages;

static uint32_t hid_usage(const HidUsages *local, unsigned index)
{
    if (local->used)
        return local->list[index < local->used ? index : local->used - 1];
    if (local->range && local->first <= local->last)
        return local->first + (index < local->last - local->first ? index : local->last - local->first);
    return 0;
}

static bool hid_mouse_fields(BareUsbMouseLayout *layout, const HidGlobals *g,
                             const HidUsages *local, uint32_t flags, unsigned *bits)
{
    if (!g->size || !g->count || g->size > 64 || g->count > (64 - *bits) / g->size)
        return false;
    for (unsigned i = 0; !(flags & 1) && i < g->count; ++i) {
        const uint32_t usage = hid_usage(local, i);
        unsigned field;
        if ((flags & 7) == 6 && g->signed_values && g->size <= 16 &&
            (usage == 0x10030 || usage == 0x10031 || usage == 0x10038)) {
            field = usage == 0x10030 ? HID_X : usage == 0x10031 ? HID_Y : HID_WHEEL;
        } else if ((flags & 7) == 2 && g->size == 1 && usage >= 0x90001 && usage <= 0x90003) {
            field = HID_BUTTON1 + usage - 0x90001;
        } else {
            continue;
        }
        if (layout->fields[field].size)
            return false;
        layout->fields[field] = (BareUsbHidField){(uint8_t)(*bits + i * g->size), (uint8_t)g->size};
    }
    *bits += g->count * g->size;
    return true;
}

bool bare_usb_mouse_layout(const uint8_t *report, unsigned length, unsigned packet,
                           BareUsbMouseLayout *out)
{
    if (!report || !out || !length || length > 256)
        return false;
    BareUsbMouseLayout layout = {0};
    HidGlobals globals = {0};
    HidUsages local = {0};
    unsigned bits = 0, depth = 0;
    bool mouse = false;
    for (unsigned pos = 0; pos < length;) {
        const unsigned item = report[pos++];
        unsigned bytes = item & 3;
        if (bytes == 3)
            bytes = 4;
        if (item == 0xfe || bytes > length - pos)
            return false;
        uint32_t value = 0;
        for (unsigned i = 0; i < bytes; ++i)
            value |= (uint32_t)report[pos++] << (8 * i);
        switch (item & 0xfc) {
        case 0x04: /* Usage Page */
            if (value > UINT16_MAX)
                return false;
            globals.page = value << 16;
            break;
        case 0x14: /* Logical Minimum */
            globals.signed_values = bytes && (value & (UINT32_C(1) << (8 * bytes - 1)));
            break;
        case 0x74: globals.size = value; break;
        case 0x94: globals.count = value; break;
        case 0x84: /* Report ID */
            if (!value || value > 255 || (layout.id ? layout.id != value : bits != 0))
                return false;
            layout.id = (uint8_t)value;
            bits = bits ? bits : 8;
            break;
        case 0xa4: case 0xb4: /* Global stack */
            return false;
        case 0x08: /* Usage */
            if (local.used == sizeof(local.list) / sizeof(local.list[0]))
                return false;
            local.list[local.used++] = bytes == 4 ? value : globals.page | value;
            break;
        case 0x18: local.first = bytes == 4 ? value : globals.page | value; break;
        case 0x28:
            local.last = bytes == 4 ? value : globals.page | value;
            local.range = true;
            break;
        case 0xa0: /* Collection */
            if (!depth) {
                if (mouse || value != 1 || hid_usage(&local, 0) != 0x10002)
                    return false;
                mouse = true;
            }
            ++depth;
            break;
        case 0xc0:
            if (!depth)
                return false;
            --depth;
            break;
        case 0x80: /* Input */
            if (!depth || !hid_mouse_fields(&layout, &globals, &local, value, &bits))
                return false;
            break;
        case 0x00: /* Reserved main item */
            return false;
        default:
            break;
        }
        if ((item & 0x0c) == 0)
            local = (HidUsages){0};
    }
    layout.length = (uint8_t)((bits + 7) / 8);
    if (depth || !mouse || layout.length > packet ||
        !layout.fields[HID_X].size || !layout.fields[HID_Y].size ||
        !layout.fields[HID_WHEEL].size || !layout.fields[HID_BUTTON1].size)
        return false;
    *out = layout;
    return true;
}

static int hid_mouse_value(const uint8_t *report, BareUsbHidField field, bool signed_value)
{
    unsigned value = 0;
    for (unsigned i = 0; i < field.size; ++i) {
        const unsigned bit = field.offset + i;
        value |= ((report[bit / 8] >> (bit & 7)) & 1u) << i;
    }
    return signed_value && field.size && (value & (1u << (field.size - 1))) ?
        (int)value - (int)(1u << field.size) : (int)value;
}

bool bare_usb_decode_mouse(const BareUsbMouseLayout *layout, const uint8_t *report,
                           unsigned length, BareUsbMouse *event)
{
    if (!layout || !report || !event)
        return false;
    if (!layout->length) {
        if (length != BARE_USB_MOUSE_BYTES)
            return false;
        *event = (BareUsbMouse){(int8_t)report[1], (int8_t)report[2], 0, report[0] & 7};
        return true;
    }
    if (length != layout->length || (layout->id && report[0] != layout->id))
        return false;
    const unsigned total_bits = length * 8u;
    for (unsigned i = 0; i < 6; ++i) {
        if (layout->fields[i].size > 16u ||
            (unsigned)layout->fields[i].offset + (unsigned)layout->fields[i].size > total_bits)
            return false;
    }
    *event = (BareUsbMouse){
        .x = hid_mouse_value(report, layout->fields[HID_X], true),
        .y = hid_mouse_value(report, layout->fields[HID_Y], true),
        /* HID's positive wheel direction is opposite to the guest PS/2 convention. */
        .wheel = -hid_mouse_value(report, layout->fields[HID_WHEEL], true),
    };
    for (unsigned i = 0; i < 3; ++i)
        event->buttons |= hid_mouse_value(report, layout->fields[HID_BUTTON1 + i], false) << i;
    return true;
}
