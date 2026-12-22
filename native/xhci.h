/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_XHCI_H
#define FENIX86_XHCI_H

#include "pci_host.h"
#include "usb_storage.h"
#include "usb_hid.h"

#define BARE_XHCI_MMIO_BYTES 0x10000u
enum { BARE_XHCI_STORAGE_TARGETS = 3 };

uintptr_t bare_xhci_base(BarePci device, bool high_mmio);
volatile uint32_t *bare_xhci_request_early(BarePci device, uintptr_t base);
void bare_xhci_start(bool high_mmio, bool want_keyboard, bool want_mouse, unsigned storage_targets,
                     bool removable_hotplug, bool want_floppy, bool want_audio, bool want_network);
unsigned bare_xhci_audio_class(void);
bool bare_xhci_audio_playing(void);
void bare_xhci_audio_pump(void (*fill)(int16_t *dst, int frames));
void bare_xhci_poll(void);
bool bare_xhci_keyboard(uint8_t report[BARE_USB_KEYBOARD_BYTES]);
bool bare_xhci_mouse(BareUsbMouse *mouse);
bool bare_xhci_storage_ready(unsigned target);
uint32_t bare_xhci_storage_generation(unsigned target);
void bare_xhci_storage_pin(unsigned target);
bool bare_xhci_storage_ufi(unsigned target);
bool bare_xhci_storage_cbi(unsigned target);
BareUsbBulkResult bare_xhci_cbi_command(unsigned target, const uint8_t *command);
bool bare_xhci_cbi_status(unsigned target, uint8_t *status);
unsigned bare_xhci_storage_max_lun(unsigned target);
unsigned bare_xhci_storage_transfer_limit(unsigned target);
bool bare_xhci_storage_recover(unsigned target);
bool bare_xhci_storage_clear_halt(unsigned target, bool in);
BareUsbBulkResult bare_xhci_bulk(unsigned target, bool in, void *data, unsigned length, unsigned *actual);

#endif
