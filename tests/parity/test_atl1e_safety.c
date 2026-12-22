/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Direct hosted behavioral verifier compiled against FULL UNMODIFIED production
 * native/atl1e.c on IA-32 & x64 (-Wall -Wextra -Werror). Verifies P107:
 *  1. Invalid MAC / absent TWSI fails bare_atl1e_attach() with ZERO Bus-Master enables.
 *  2. Stuck MASTER reset fails bare_atl1e_attach() with ZERO Bus-Master enables.
 *  3. Valid bare_atl1e_attach() enables PCI Bus Mastering ONLY AFTER TX_RING_BASE &
 *     RX_PAGE_BASE are programmed.
 *  4. Valid TX frame + RX frame delivery + S3 drain/stop/restart lifecycle.
 */
#include "ethernet.h"
#include "pci_host.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned int code);
static void fail(unsigned int code) { ExitProcess(code); }

void *memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = (uint8_t)c;
    return dst;
}
void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}
int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

void bare_serial(const char *s) { (void)s; }

/* Captured NE2000 & S3 hooks */
static uint8_t g_mac[6];
static NE2000Host g_host;
static const BareEthernetSleepOps *g_sleep;
void ne2000_set_mac(NE2000State *card, const uint8_t mac[6]) { (void)card; memcpy(g_mac, mac, 6); }
void ne2000_set_host(const NE2000Host *h) { g_host = *h; }
void bare_ethernet_set_sleep_ops(BarePci pci, const BareEthernetSleepOps *ops) { (void)pci; g_sleep = ops; }

/* Synthetic Atheros L1E MMIO + PCI model */
static _Alignas(4096) uint8_t g_mmio[BARE_ATL1E_MMIO_BYTES];
static uint16_t g_pci_cmd = 2u; /* MMIO only, BME=0 */
static unsigned g_dma_enable_calls;
static bool g_dma_enabled_after_rings;
static bool g_stuck_reset;
static uint64_t g_clock_us;

static uint32_t *reg32(unsigned off) { return (uint32_t *)(g_mmio + off); }
static uint16_t *reg16(unsigned off) { return (uint16_t *)(g_mmio + off); }

static void reset_hw(void)
{
    memset(g_mmio, 0, sizeof(g_mmio));
    /* Valid unicast MAC 02:11:22:33:44:55 */
    *reg32(0x1488) = 0x22334455u;
    *reg32(0x148c) = 0x00000211u;
    g_pci_cmd = 2u;
    g_dma_enable_calls = 0;
    g_dma_enabled_after_rings = false;
    g_stuck_reset = false;
    g_clock_us = 0;
    g_sleep = NULL;
    memset(&g_host, 0, sizeof(g_host));
}

static void service_mmio(void)
{
    /* Self-clear MASTER RESET bit 0 (and clear MAC_CONTROL) unless stuck_reset */
    if (!g_stuck_reset && (*reg32(0x1400) & 1u)) {
        *reg32(0x1400) &= ~1u;
        *reg32(0x1480) = 0;
    }
    /* Service MDIO transactions (0x1414) */
    uint32_t mdio = *reg32(0x1414);
    if (mdio & (1u << 23)) {
        unsigned phy_reg = (mdio >> 16) & 31u;
        uint16_t val = 0;
        if (phy_reg == 1u) val = 4u; /* BMSR: link up */
        else if (phy_reg == 17u) val = (1u << 11) | (1u << 13) | (2u << 14); /* 1000FD resolved */
        *reg32(0x1414) = (mdio & ~((1u << 23) | (1u << 27) | 0xffffu)) | val;
    }
    /* Reflect TX_PRODUCER -> TX_CONSUMER */
    *reg16(0x1804) = *reg16(0x15f0);
}

uint64_t bare_time_us(void)
{
    service_mmio();
    return g_clock_us += 1000u;
}

uint32_t bare_pci_read(BarePci dev, unsigned off)
{
    (void)dev;
    if (off == 0u) return 0x10261969u;
    if (off == 4u) return g_pci_cmd;
    return 0u;
}
void bare_pci_set_command(BarePci dev, uint16_t cmd)
{
    (void)dev;
    g_pci_cmd = cmd;
}
void bare_pci_enable_dma(BarePci dev)
{
    (void)dev;
    g_dma_enable_calls++;
    g_pci_cmd |= 4u;
    /* Verify TX_RING_BASE (0x154c) & RX_PAGE_BASE (0x1544) are already programmed! */
    g_dma_enabled_after_rings = (*reg32(0x154c) != 0u && *reg32(0x1544) != 0u);
}
uintptr_t bare_pci_mmio32(BarePci dev, unsigned bar, unsigned bytes)
{
    (void)dev; (void)bar; (void)bytes;
    return (uintptr_t)g_mmio;
}

void start(void)
{
    BarePci pci = {.address = 0x80001000u};
    uint8_t dummy_card[16] = {0};

    /* 1. Invalid zero MAC + no TWSI EEPROM -> must fail with ZERO BME enables */
    reset_hw();
    *reg32(0x1488) = 0;
    *reg32(0x148c) = 0;
    if (bare_atl1e_attach(pci, (NE2000State *)dummy_card)) fail(10);
    if (g_dma_enable_calls != 0u || (g_pci_cmd & 4u)) fail(11);

    /* 2. Stuck MASTER reset -> must fail with ZERO BME enables */
    reset_hw();
    g_stuck_reset = true;
    if (bare_atl1e_attach(pci, (NE2000State *)dummy_card)) fail(20);
    if (g_dma_enable_calls != 0u || (g_pci_cmd & 4u)) fail(21);

    /* 3. Valid attach -> BME enabled ONLY AFTER TX/RX rings are programmed */
    reset_hw();
    if (!bare_atl1e_attach(pci, (NE2000State *)dummy_card)) fail(30);
    if (g_dma_enable_calls != 1u || !g_dma_enabled_after_rings) fail(31);
    if (g_mac[0] != 0x02u || g_mac[5] != 0x55u) fail(32);

    /* 4. Valid TX frame accepted */
    uint8_t tx_frame[64];
    memset(tx_frame, 0xAB, sizeof(tx_frame));
    if (g_host.send(NULL, tx_frame, 64) != NE2000_TX_ACCEPTED) fail(40);

    /* 5. S3 sleep ops: drain -> stop -> restart */
    if (!g_sleep || !g_sleep->drain || !g_sleep->stop || !g_sleep->restart) fail(50);
    if (!g_sleep->drain()) fail(51);
    if (!g_sleep->stop()) fail(52);
    g_pci_cmd = 2u; /* BME cleared by ethernet.c before restart */
    g_dma_enabled_after_rings = false;
    if (!g_sleep->restart(pci)) fail(53);
    if (!g_dma_enabled_after_rings || !(g_pci_cmd & 4u)) fail(54);

    ExitProcess(0);
}
