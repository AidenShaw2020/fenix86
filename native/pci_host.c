/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "pci_host.h"
#include "x86.h"

static void select_register(BarePci device, unsigned offset)
{
    uint32_t address = device.address | (offset & 0xfc);
    out32(0xcf8, address);
}

uint32_t bare_pci_read(BarePci device, unsigned offset)
{
    select_register(device, offset);
    return in32(0xcfc);
}

void bare_pci_write(BarePci device, unsigned offset, uint32_t value)
{
    select_register(device, offset);
    out32(0xcfc, value);
}

bool bare_pci_next(uint16_t class_subclass, unsigned *cursor, BarePci *device)
{
    if (!cursor || !device)
        return false;
    while (*cursor < 65536) {
        unsigned location = (*cursor)++;
        BarePci candidate = {0x80000000u | location << 8};
        uint32_t id = bare_pci_read(candidate, 0);
        if (!(location & 7) &&
            ((uint16_t)id == UINT16_MAX || !(bare_pci_read(candidate, 0x0c) & (1u << 23))))
            *cursor += 7;
        if ((uint16_t)id != UINT16_MAX &&
            bare_pci_read(candidate, 8) >> 16 == class_subclass) {
            *device = candidate;
            return true;
        }
    }
    return false;
}

void bare_pci_write16(BarePci device, unsigned offset, uint16_t value)
{
    if (offset > 0xfeu || (offset & 1u))
        return;
    select_register(device, offset);
    out16(0xcfc + (offset & 2u), value);
}

/* The adjacent PCI status register is write-one-to-clear. */
void bare_pci_set_command(BarePci device, uint16_t command)
{
    bare_pci_write16(device, 4, command);
}

void bare_pci_enable_dma(BarePci device)
{
    bare_pci_set_command(device, (uint16_t)bare_pci_read(device, 4) | 6);
}

void bare_pci_enable_io_dma(BarePci device)
{
    bare_pci_set_command(device, (uint16_t)bare_pci_read(device, 4) | 5);
}

uintptr_t bare_pci_mmio(BarePci device, unsigned offset, unsigned bytes, bool high_mmio)
{
    if (!bytes || (bytes & (bytes - 1u)) != 0u ||
        offset < 0x10u || offset > 0x24u || (offset & 3u) != 0u)
        return 0;
    uint32_t low = bare_pci_read(device, offset);
    unsigned type = low & 7;
    if (type != 0 && type != 4)
        return 0;
    if (type == 4 && offset > 0x20u)
        return 0;
    uint64_t base = low & ~15u;
    if (type == 4)
        base |= (uint64_t)bare_pci_read(device, offset + 4) << 32;
    uint64_t maximum = high_mmio && sizeof(uintptr_t) == 8 ? (UINT64_C(1) << 47) - 1 :
                                                            UINT32_MAX;
    if ((uint64_t)bytes - 1u > maximum)
        return 0;
    return base >= 0x100000 && !(base & (bytes - 1)) && base <= maximum - (bytes - 1) ?
           (uintptr_t)base : 0;
}

uintptr_t bare_pci_mmio32(BarePci device, unsigned offset, unsigned bytes)
{
    return bare_pci_mmio(device, offset, bytes, false);
}
