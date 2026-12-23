/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise the production PCI and AHCI address checks with a simulated
 * configuration space. No host PCI access is performed. */
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include "../storage_pci.h"
#include "../ehci.h"

#define FENIX86_X86_H
static uint32_t registers[64], selected;
static void out32(uint16_t port, uint32_t data)
{
    assert(port == 0xcf8);
    selected = (data & 0xfc) / 4;
}
static void out16(uint16_t port, uint16_t data)
{
    (void)port; (void)data;
    assert(0);
}
static uint32_t in32(uint16_t port)
{
    assert(port == 0xcfc);
    return registers[selected];
}
#include "../pci_host.c"

int main(void)
{
    assert(!bare_ahci_probe_link(0));
    assert(!bare_ahci_probe_link(4));
    assert(!bare_ahci_probe_link(0x104));
    assert(bare_ahci_probe_link(1));
    assert(bare_ahci_probe_link(0x123));
    assert(bare_ahci_probe_link(0x603));
    BarePci hba = {.address = 0x8000fa00};
    registers[0] = 0x27c58086;
    registers[2] = 0x01060102;
    static const uint32_t bases[] = {0xf0004400, 0xf7db7800, 0xf0004c00, 0xf0004000};
    for (unsigned i = 0; i < sizeof(bases)/sizeof(*bases); ++i) {
        registers[9] = bases[i];
        uintptr_t base = bare_ahci_base(hba);
        assert(base == bases[i]);
        assert(bare_ahci_window(hba, base) == 1024);
        assert(bare_ahci_ports(hba, base, 0x800000c5) == 5);
        assert(bare_ahci_ports(hba, base, 0x3f) == 0x3f);
        if (i < 3)
            assert(!bare_pci_mmio32(hba, 0x24, 4096));
    }
    registers[0] = 0x29228086;
    registers[9] = 0xf0004800;
    assert(bare_ahci_window(hba, bare_ahci_base(hba)) == 2048);
    assert(bare_ahci_ports(hba, bare_ahci_base(hba), 0x4003) == 3);
    registers[9] = 0xf0005000;
    assert(bare_ahci_window(hba, bare_ahci_base(hba)) == 4096);
    assert(bare_ahci_ports(hba, bare_ahci_base(hba), 0x20000003) == 0x20000003);
    registers[9] = 0xf0004000;
    assert(bare_ahci_ports(hba, bare_ahci_base(hba), 0x80000001) == 0x80000001);
    static const uint32_t invalid[] = {0, 0x80000, 0xffffffff, 0xf0004001, 0xf0004004,
                                       0xf0004200, 0xf0004010};
    for (unsigned i = 0; i < sizeof(invalid)/sizeof(*invalid); ++i) {
        registers[9] = invalid[i];
        assert(!bare_ahci_base(hba));
    }
    registers[9] = bases[1];
    registers[2] = 0x01060002;
    assert(!bare_ahci_base(hba));
    registers[2] = 0x01010102;
    assert(!bare_ahci_base(hba));
    registers[0] = 0x27cc8086;
    registers[2] = 0x0c032001;
    registers[4] = 0xf0004400;
    assert(bare_ehci_base(hba, false) == 0xf0004400);
    assert(bare_ehci_layout(0xf0004400, 0x20, 8));
    assert(bare_ehci_layout(0xf0004100, 0x80, 15));
    assert(!bare_ehci_layout(0xf0004100, 0x84, 15));
    assert(!bare_ehci_layout(0xf0004100, 0x21, 1));
    assert(!bare_ehci_layout(0xf0004100, 0x20, 0));
    registers[4] = 0xf0004480;
    assert(!bare_ehci_base(hba, true));
    registers[4] = 0x4104;
    registers[5] = 1;
    assert(!bare_ehci_base(hba, false));
    if (sizeof(uintptr_t) == 8)
        assert(bare_ehci_base(hba, true) == UINT64_C(0x100004100));
    registers[2] = 0x0c033001;
    assert(!bare_ehci_base(hba, true));
    puts("PASS AHCI and EHCI windows, port bounds, high addresses and incompatible interfaces");
}
