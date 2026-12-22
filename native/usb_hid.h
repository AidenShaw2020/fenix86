/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_USB_HID_H
#define FENIX86_USB_HID_H

#include <stdbool.h>
#include <stdint.h>

#define BARE_USB_KEYBOARD_BYTES 8u
#define BARE_USB_MOUSE_BYTES 3u

typedef struct {
    unsigned interface, endpoint, packet, interval, report_descriptor;
} BareUsbBootHid;

bool bare_usb_boot_hid(const uint8_t *configuration, unsigned total, unsigned protocol,
                      unsigned report_bytes, BareUsbBootHid *hid);

typedef struct { uint8_t offset, size; } BareUsbHidField;
typedef struct {
    BareUsbHidField fields[6];
    uint8_t length, id;
} BareUsbMouseLayout;
typedef struct { int x, y, wheel, buttons; } BareUsbMouse;

bool bare_usb_mouse_layout(const uint8_t *report, unsigned length, unsigned packet,
                           BareUsbMouseLayout *out);
bool bare_usb_decode_mouse(const BareUsbMouseLayout *layout, const uint8_t *report,
                           unsigned length, BareUsbMouse *event);

#endif
