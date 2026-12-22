/* SPDX-License-Identifier: GPL-3.0-or-later */
/* AR8132 register model and queue tests. */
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

/* Synthetic Atheros L2C MMIO + PCI model */
static _Alignas(4096) uint8_t g_mmio[BARE_ATL1C_MMIO_BYTES];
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
        else if (phy_reg == 2u) val = 0x004d;
        else if (phy_reg == 17u) val = (1u << 11) | (1u << 13) | (1u << 14); /* 100FD resolved */
        *reg32(0x1414) = (mdio & ~((1u << 23) | (1u << 27) | 0xffffu)) | val;
    }
    *reg32(0x1600) = 0;
    /* Reflect TX_PRODUCER -> TX_CONSUMER */
    *reg16(0x15f6) = *reg16(0x15f2);
}

uint64_t bare_time_us(void)
{
    service_mmio();
    return g_clock_us += 1000u;
}

uint32_t bare_pci_read(BarePci dev, unsigned off)
{
    (void)dev;
    if (off == 0u) return 0x10621969u;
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
    /* Verify TX_RING_BASE (0x1580) & RX_FREE (0x1550) are already programmed! */
    g_dma_enabled_after_rings = (*reg32(0x1580) != 0u && *reg32(0x1550) != 0u && *reg32(0x1568) != 0u);
}
uintptr_t bare_pci_mmio(BarePci dev, unsigned bar, unsigned bytes, bool high)
{
    (void)dev; (void)high;
    if (bar != 0x10 || bytes != 256 * 1024) return 0;
    return (uintptr_t)g_mmio;
}

void start(void)
{
    BarePci pci = {.address = 0x80001000u};
    uint8_t dummy_card[16] = {0};

    /* 1. Invalid zero MAC -> must fail with ZERO BME enables */
    reset_hw();
    *reg32(0x1488) = 0;
    *reg32(0x148c) = 0;
    if (bare_atl1c_attach(pci, (NE2000State *)dummy_card, false)) fail(10);
    if (g_dma_enable_calls != 0u || (g_pci_cmd & 4u)) fail(11);

    /* 2. Stuck MASTER reset -> must fail with ZERO BME enables */
    reset_hw();
    g_stuck_reset = true;
    if (bare_atl1c_attach(pci, (NE2000State *)dummy_card, false)) fail(20);
    if (g_dma_enable_calls != 0u || (g_pci_cmd & 4u)) fail(21);

    /* 3. Valid attach -> BME enabled ONLY AFTER TX/RX rings are programmed */
    reset_hw();
    if (!bare_atl1c_attach(pci, (NE2000State *)dummy_card, false)) fail(30);
    if (g_dma_enable_calls != 1u || !g_dma_enabled_after_rings) fail(31);
    if (g_mac[0] != 0x02u || g_mac[5] != 0x55u) fail(32);

    /* 4. Valid TX frame accepted */
    uint8_t tx_frame[64];
    memset(tx_frame, 0xAB, sizeof(tx_frame));
    if (g_host.send(NULL, tx_frame, 64) != NE2000_TX_ACCEPTED) fail(40);

    if (*reg16(0x15f2) != 1 || *reg16(0x15f0)) fail(41);
    uint32_t *tx = (void *)(uintptr_t)*reg32(0x1580);
    if (tx[0] != 64 || tx[1] != 0x80000000u || tx[3] ||
        memcmp((void *)(uintptr_t)tx[2], tx_frame, 64)) fail(42);

    /* Recycle two full receive rings, stripping FCS and dropping bad lengths. */
    uint64_t *buffers = (void *)(uintptr_t)*reg32(0x1550);
    uint32_t *rr = (void *)(uintptr_t)*reg32(0x1568);
    uint8_t rx[64];
    for (unsigned j = 0; j < 128; j++) {
        unsigned i = j % 64;
        memset((void *)(uintptr_t)buffers[i], (int)j, 64);
        rr[i*4] = (i << 20) | (1u << 16);
        rr[i*4+3] = 0x80000000u | (j == 0 ? 3 : j == 1 ? 69 : j == 2 ? 0x100044 : 68);
        int n = g_host.poll(NULL, rx, sizeof(rx));
        if (n != (j < 3 ? 0 : 64) || (n && rx[63] != j) ||
            rr[i*4+3] || *reg32(0x15e0) != i) fail(43);
    }

    /* 5. S3 sleep ops: drain -> stop -> restart */
    if (!g_sleep || !g_sleep->drain || !g_sleep->stop || !g_sleep->restart) fail(50);
    if (!g_sleep->drain()) fail(51);
    if (!g_sleep->stop()) fail(52);
    g_pci_cmd = 2u; /* BME cleared by ethernet.c before restart */
    g_dma_enabled_after_rings = false;
    if (!g_sleep->restart(pci)) fail(53);
    if (!g_dma_enabled_after_rings || !(g_pci_cmd & 4u)) fail(54);

    rr[0] = 0xfff10000u;
    rr[3] = 0x80000044u;
    if (g_host.poll(NULL, rx, sizeof(rx)) || (*reg32(0x1480) & 3)) fail(55);
    ExitProcess(0);
}
