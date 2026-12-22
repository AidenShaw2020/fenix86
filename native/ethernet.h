/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_ETHERNET_H
#define FENIX86_ETHERNET_H
#include "ne2000.h"
#include "pci_host.h"

#define BARE_E1000_MMIO_BYTES (128u * 1024u)
#define BARE_RTL8168_MMIO_BYTES 256u
#define BARE_ATL1C_MMIO_BYTES (256u * 1024u)
#define BARE_ATL1E_MMIO_BYTES (256u * 1024u)
#define BARE_IGC_MMIO_BYTES (128u * 1024u)
#define BARE_RTL8125_MMIO_BYTES (16u * 1024u)
#define BARE_TG3_MMIO_BYTES (64u * 1024u)

uintptr_t bare_atl1c_base(BarePci pci, bool high);
bool bare_atl1c_attach(BarePci pci, NE2000State *card, bool high);
uintptr_t bare_atl1e_base(BarePci device);
bool bare_atl1e_attach(BarePci pci, NE2000State *card);
uintptr_t bare_e1000_base(BarePci device, bool high_mmio);
bool bare_xhci_network_attach(NE2000State *card);
void bare_ethernet_bind(NE2000State *card, bool uefi);
bool bare_pro100_attach(BarePci pci, NE2000State *card);
bool bare_pcnet_attach(BarePci pci, NE2000State *card);
bool bare_rtl8139_attach(BarePci pci, NE2000State *card);
uintptr_t bare_rtl8168_base(BarePci pci, bool high_mmio);
bool bare_rtl8168_attach(BarePci pci, NE2000State *card, bool high_mmio);
uintptr_t bare_igc_base(BarePci pci, bool high_mmio);
bool bare_igc_attach(BarePci pci, NE2000State *card, bool high_mmio);
uintptr_t bare_rtl8125_base(BarePci pci, bool high_mmio);
bool bare_rtl8125_attach(BarePci pci, NE2000State *card, bool high_mmio);
uintptr_t bare_tg3_base(BarePci pci, bool high_mmio);
bool bare_tg3_attach(BarePci pci, NE2000State *card, bool high_mmio);
typedef struct {
    uint8_t bar_offset, decode;
    bool (*mapping_valid)(BarePci);
    bool (*drain)(void);
    bool (*stop)(void);
    bool (*restart)(BarePci);
} BareEthernetSleepOps;

void bare_ethernet_set_sleep_ops(BarePci device, const BareEthernetSleepOps *ops);
#endif
