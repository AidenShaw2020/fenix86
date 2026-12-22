/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_PCI_HOST_H
#define FENIX86_PCI_HOST_H

#include "boot.h"

typedef struct { uint32_t address; } BarePci;

bool bare_pci_next(uint16_t class_subclass, unsigned *cursor, BarePci *device);
uint32_t bare_pci_read(BarePci device, unsigned offset);
void bare_pci_write(BarePci device, unsigned offset, uint32_t value);
uintptr_t bare_pci_mmio32(BarePci device, unsigned offset, unsigned bytes);
uintptr_t bare_pci_mmio(BarePci device, unsigned offset, unsigned bytes, bool high_mmio);
void bare_pci_write16(BarePci device, unsigned offset, uint16_t value);
void bare_pci_set_command(BarePci device, uint16_t command);
void bare_pci_enable_dma(BarePci device);
void bare_pci_enable_io_dma(BarePci device);

#endif
