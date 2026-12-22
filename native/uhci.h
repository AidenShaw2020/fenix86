/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_UHCI_H
#define FENIX86_UHCI_H

#include "usb_hid.h"
#include "usb_storage.h"

enum { BARE_UHCI_STORAGE_BYTES = BARE_USB_SUPER_READ_BYTES,
       BARE_UHCI_STORAGE_TARGETS = 3 };

void bare_uhci_start(bool keyboard, bool mouse);
void bare_uhci_before_acpi(void);
void bare_uhci_after_acpi(void);
void bare_uhci_poll(void);
bool bare_uhci_keyboard(uint8_t report[BARE_USB_KEYBOARD_BYTES]);
bool bare_uhci_mouse(BareUsbMouse *mouse);

bool bare_uhci_storage_start(unsigned target, bool floppy);
bool bare_uhci_storage_ready(unsigned target);
bool bare_uhci_storage_revalidate(unsigned target);
uint32_t bare_uhci_storage_generation(unsigned target);
void bare_uhci_storage_pin(unsigned target);
bool bare_uhci_storage_ufi(unsigned target);
bool bare_uhci_storage_cbi(unsigned target);
BareUsbBulkResult bare_uhci_cbi_command(unsigned target, const uint8_t *command);
bool bare_uhci_cbi_status(unsigned target, uint8_t *status);
unsigned bare_uhci_storage_max_lun(unsigned target);
bool bare_uhci_storage_clear_halt(unsigned target, bool in);
bool bare_uhci_storage_recover(unsigned target);
BareUsbBulkResult bare_uhci_bulk(unsigned target, bool in, void *data, unsigned length, unsigned *actual);

BareUsbBulkResult bare_uhci_read(unsigned target, const uint8_t cbw[31], void *data, unsigned length, unsigned *actual,
                               uint8_t csw[13], BareUsbBulkResult *csw_result);

#endif
