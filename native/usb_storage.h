/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_USB_STORAGE_H
#define FENIX86_USB_STORAGE_H

#include <stdbool.h>
#include <stdint.h>

/* The speed IDs match the default xHCI port speed IDs. */
enum { BARE_BOT_FULL_SPEED = 1, BARE_BOT_HIGH_SPEED = 3, BARE_BOT_SUPER_SPEED = 4,
       BARE_USB_SUPER_READ_BYTES = 16 * 1024 };

typedef struct {
    uint16_t packet;
    uint8_t number, burst;
} BareUsbBulkEndpoint;

typedef struct {
    BareUsbBulkEndpoint endpoints[2]; /* OUT, IN */
    uint8_t interface;
    bool ufi;
    uint8_t status_endpoint, status_packet, status_interval;
} BareUsbBot;

typedef enum {
    BARE_USB_BULK_OK,
    BARE_USB_BULK_STALL,
    BARE_USB_BULK_ERROR,
} BareUsbBulkResult;

bool bare_usb_bot_endpoints(const uint8_t *configuration, unsigned total, unsigned speed, bool allow_cbi,
                            BareUsbBot *bot);

bool bare_usb_log_sector(uint32_t lba, const uint8_t *input);
bool bare_usb_images_start(bool high_mmio);
bool bare_usb_images_ready(void);
bool bare_usb_images_read(uint32_t lba, unsigned sectors, uint8_t *dst);
#endif
