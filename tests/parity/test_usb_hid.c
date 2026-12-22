/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hosted behavioral & negative-boundary verification of ACTIVE native/usb_hid.c */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "usb_hid.h"

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);

static void check(bool cond, unsigned code)
{
    if (!cond)
        ExitProcess(code);
}

static void test_boot_hid_descriptor(void)
{
    /* Config with Interface 0 (Boot Mouse: class=3, sub=1, proto=2), HID desc (report=52), EP 0x81 IN intr maxPacket=8 */
    static const uint8_t cfg[] = {
        9, 2, 0, 0, 1, 1, 0, 0x80, 50,
        9, 4, 0, 0, 1, 3, 1, 2, 0,
        9, 0x21, 0x11, 0x01, 0, 1, 0x22, 52, 0,
        7, 5, 0x81, 0x03, 8, 0, 10,
    };
    BareUsbBootHid hid = {0};
    check(bare_usb_boot_hid(cfg, sizeof(cfg), 2u, BARE_USB_MOUSE_BYTES, &hid), 10);
    check(hid.interface == 0 && hid.endpoint == 1 && hid.packet == 8 && hid.interval == 10 && hid.report_descriptor == 52, 11);

    /* Negative: NULL pointers, wrong protocol, truncated descriptor */
    check(!bare_usb_boot_hid(NULL, sizeof(cfg), 2u, BARE_USB_MOUSE_BYTES, &hid), 12);
    check(!bare_usb_boot_hid(cfg, sizeof(cfg), 2u, BARE_USB_MOUSE_BYTES, NULL), 13);
    check(!bare_usb_boot_hid(cfg, sizeof(cfg), 1u, BARE_USB_KEYBOARD_BYTES, &hid), 14);
    check(!bare_usb_boot_hid(cfg, sizeof(cfg) - 2, 2u, BARE_USB_MOUSE_BYTES, &hid), 15);
}

static void test_mouse_layout_and_decode(void)
{
    /* Standard 4-byte wheel mouse HID report descriptor:
       Usage Page (Generic Desktop), Usage (Mouse), Collection (Application),
       Usage Page (Button), Usage Min (1), Usage Max (3), Logical Min (0), Logical Max (1),
       Report Count (3), Report Size (1), Input (Data,Var,Abs),
       Report Count (1), Report Size (5), Input (Const),
       Usage Page (Generic Desktop), Usage (X), Usage (Y), Usage (Wheel),
       Logical Min (-127), Logical Max (127), Report Size (8), Report Count (3), Input (Data,Var,Rel),
       End Collection */
    static const uint8_t rdesc[] = {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,
        0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
        0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
        0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38,
        0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x03, 0x81, 0x06,
        0xC0
    };
    BareUsbMouseLayout layout = {0};
    check(bare_usb_mouse_layout(rdesc, sizeof(rdesc), 8, &layout), 20);
    check(layout.length == 4 && layout.id == 0, 21);

    /* Positive decode: buttons=0x05 (L+M), dx=-10, dy=+20, wheel=+2 -> PS/2 wheel=-2 */
    const uint8_t pkt[4] = {0x05, (uint8_t)(int8_t)-10, 20, 2};
    BareUsbMouse ev = {0};
    check(bare_usb_decode_mouse(&layout, pkt, sizeof(pkt), &ev), 22);
    check(ev.buttons == 5 && ev.x == -10 && ev.y == 20 && ev.wheel == -2, 23);

    /* Positive boot-protocol fallback decode (layout.length == 0) */
    BareUsbMouseLayout boot_layout = {0};
    const uint8_t boot_pkt[3] = {0x03, 12, (uint8_t)(int8_t)-5};
    check(bare_usb_decode_mouse(&boot_layout, boot_pkt, sizeof(boot_pkt), &ev), 24);
    check(ev.buttons == 3 && ev.x == 12 && ev.y == -5 && ev.wheel == 0, 25);

    /* Negative: NULL pointers */
    check(!bare_usb_mouse_layout(NULL, sizeof(rdesc), 8, &layout), 26);
    check(!bare_usb_mouse_layout(rdesc, sizeof(rdesc), 8, NULL), 27);
    check(!bare_usb_decode_mouse(NULL, pkt, sizeof(pkt), &ev), 28);
    check(!bare_usb_decode_mouse(&layout, NULL, sizeof(pkt), &ev), 29);
    check(!bare_usb_decode_mouse(&layout, pkt, sizeof(pkt), NULL), 30);

    /* Negative: forged/corrupted layout with out-of-bounds field offset or size > 16 MUST fail closed */
    BareUsbMouseLayout bad_oob = layout;
    bad_oob.fields[0].offset = 28; /* 28 + 8 = 36 > 32 bits */
    check(!bare_usb_decode_mouse(&bad_oob, pkt, sizeof(pkt), &ev), 31);

    BareUsbMouseLayout bad_sz = layout;
    bad_sz.fields[0].size = 24; /* > 16 bits */
    check(!bare_usb_decode_mouse(&bad_sz, pkt, sizeof(pkt), &ev), 32);
}

void start(void)
{
    test_boot_hid_descriptor();
    test_mouse_layout_and_decode();
    ExitProcess(0);
}
