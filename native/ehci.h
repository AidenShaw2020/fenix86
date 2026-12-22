/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_EHCI_H
#define FENIX86_EHCI_H

#include "pci_host.h"
#include "usb_storage.h"

/* EHCI BAR0 can share a page with other devices. The standard
 * register set ends at the last PORTSC, relative to CAPLENGTH. */
#define BARE_EHCI_PORTSC 0x44u
static inline uintptr_t bare_ehci_base(BarePci device, bool high_mmio)
{
    if (((bare_pci_read(device, 8) >> 8) & 0xffffffu) != 0x0c0320u)
        return 0;
    return bare_pci_mmio(device, 0x10, 256u, high_mmio);
}

static inline unsigned bare_ehci_window(uintptr_t base)
{
    if (!base || (base & 255u))
        return 0;
    return (base & 256u) ? 256u : 512u;
}

static inline bool bare_ehci_layout(uintptr_t base, unsigned offset, unsigned ports)
{
    return offset >= 0x10 && offset <= 0xff && !(offset & 3) && ports && ports <= 15 &&
           offset + BARE_EHCI_PORTSC + 4 * ports <= bare_ehci_window(base);
}

enum { BARE_EHCI_STORAGE_TARGETS = 3 };

bool bare_ehci_storage_start(unsigned target, bool high_mmio, bool floppy);
void bare_ehci_poll(void);
bool bare_ehci_storage_ready(unsigned target);
uint32_t bare_ehci_storage_generation(unsigned target);
void bare_ehci_storage_pin(unsigned target);
bool bare_ehci_storage_ufi(unsigned target);
bool bare_ehci_storage_cbi(unsigned target);
BareUsbBulkResult bare_ehci_cbi_command(unsigned target, const uint8_t *command);
bool bare_ehci_cbi_status(unsigned target, uint8_t *status);
unsigned bare_ehci_storage_max_lun(unsigned target);
bool bare_ehci_storage_recover(unsigned target);
bool bare_ehci_storage_clear_halt(unsigned target, bool in);
BareUsbBulkResult bare_ehci_bulk(unsigned target, bool in, void *data, unsigned length, unsigned *actual);

#endif
