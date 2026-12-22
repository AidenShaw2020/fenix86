/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_OHCI_H
#define FENIX86_OHCI_H

#include "pci_host.h"
#include "usb_hid.h"
#include "usb_storage.h"

#define BARE_OHCI_BYTES 256u
enum { BARE_OHCI_STORAGE_BYTES = 32 * 1024, BARE_OHCI_STORAGE_TARGETS = 3 };

uintptr_t bare_ohci_base(BarePci device, bool high_mmio);
void bare_ohci_start(bool high_mmio, bool keyboard, bool mouse);
void bare_ohci_poll(void);
bool bare_ohci_keyboard(uint8_t report[BARE_USB_KEYBOARD_BYTES]);
bool bare_ohci_mouse(BareUsbMouse *mouse);

bool bare_ohci_storage_start(unsigned target, bool high_mmio, bool floppy);
bool bare_ohci_storage_ready(unsigned target);
bool bare_ohci_storage_revalidate(unsigned target);
uint32_t bare_ohci_storage_generation(unsigned target);
void bare_ohci_storage_pin(unsigned target);
bool bare_ohci_storage_ufi(unsigned target);
bool bare_ohci_storage_cbi(unsigned target);
BareUsbBulkResult bare_ohci_cbi_command(unsigned target, const uint8_t *command);
bool bare_ohci_cbi_status(unsigned target, uint8_t *status);
unsigned bare_ohci_storage_max_lun(unsigned target);
bool bare_ohci_storage_clear_halt(unsigned target, bool in);
bool bare_ohci_storage_recover(unsigned target);
BareUsbBulkResult bare_ohci_bulk(unsigned target, bool in, void *data, unsigned length, unsigned *actual);
BareUsbBulkResult bare_ohci_read(unsigned target, const uint8_t cbw[31], void *data, unsigned length,
                                 unsigned *actual, uint8_t csw[13], BareUsbBulkResult *csw_result);

#endif
