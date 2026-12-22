/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hosted behavioral test for active production native/igc.c against official Linux igc_main.c
 * Intel I225/I226 rules (CTRL_SLU, RXDCTL/TXDCTL disable -> ring setup -> QUEUE_ENABLE wait ->
 * RDT publish, 60B TX padding, RX DD/EOP/errors, S3 suspend/resume, negative timeout/error paths). */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "ethernet.h"

extern void __stdcall ExitProcess(unsigned code);

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}
void *memset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) d[i] = (uint8_t)c;
    return dst;
}

static uint64_t g_now_us = 1000u;
static bool g_stuck_reset = false;
static unsigned g_reset_polls = 0u;
static _Alignas(4096) uint8_t g_mmio[131072];
uint64_t bare_time_us(void) {
    g_now_us += 100u;
    volatile uint32_t *ctrl = (volatile uint32_t *)(g_mmio + 0x0000u);
    if (!g_stuck_reset && (*ctrl & (1u << 26))) {
        if (++g_reset_polls >= 2u) { *ctrl &= ~(1u << 26); g_reset_polls = 0u; }
    }
    return g_now_us;
}
void bare_serial(const char *s) { (void)s; }

static uint32_t g_pci_id = 0x15F28086u; /* I225-LM */
static bool g_dma_enabled = false;
static NE2000Host g_host_ops;
static uint8_t g_card_mac[6];
static const BareEthernetSleepOps *g_sleep_ops = NULL;

uint32_t bare_pci_read(BarePci p, unsigned off) { (void)p; return (off == 0u) ? g_pci_id : 0u; }
uintptr_t bare_pci_mmio(BarePci p, unsigned bar, unsigned len, bool high) {
    (void)p; (void)high;
    if (bar != 0x10u || len != 131072u) return 0u;
    return (uintptr_t)g_mmio;
}
void bare_pci_enable_dma(BarePci p) { (void)p; g_dma_enabled = true; }
void ne2000_set_mac(NE2000State *card, const uint8_t mac[6]) { (void)card; memcpy(g_card_mac, mac, 6); }
void ne2000_set_host(const NE2000Host *host) { g_host_ops = *host; }
void bare_ethernet_set_sleep_ops(BarePci pci, const BareEthernetSleepOps *ops) { (void)pci; g_sleep_ops = ops; }

#include "igc.c"

static void reset_hw(uint32_t pci_id, bool link_up, bool zero_mac)
{
    memset(g_mmio, 0, sizeof(g_mmio));
    g_pci_id = pci_id;
    g_dma_enabled = false;
    g_sleep_ops = NULL;
    g_stuck_reset = false;
    g_reset_polls = 0u;
    memset(&g_host_ops, 0, sizeof(g_host_ops));
    memset(g_card_mac, 0, sizeof(g_card_mac));
    if (!zero_mac) {
        *(uint32_t *)(g_mmio + IGC_RAL0) = 0x44332200u;
        *(uint32_t *)(g_mmio + IGC_RAH0) = 0x80006655u;
    }
    if (link_up) *(uint32_t *)(g_mmio + IGC_STATUS) = IGC_STATUS_LU;
}

static int run_tests(void)
{
    BarePci pci = {0};
    NE2000State *card = (NE2000State *)(uintptr_t)0x1000u;

    /* 1. Reject non-IGC PCI ID (e1000 0x100E) */
    reset_hw(0x100E8086u, true, false);
    if (bare_igc_attach(pci, card, false)) return 1;

    /* 2. Attach I225-LM (0x15F2): verify CTRL_SLU, RXDCTL/TXDCTL QUEUE_ENABLE, RDT=15, RCTL/TCTL, MAC */
    reset_hw(0x15F28086u, true, false);
    if (!bare_igc_attach(pci, card, false)) return 2;
    if (!g_dma_enabled || !g_host_ops.send || !g_host_ops.poll || !g_sleep_ops) return 3;
    if ((*(uint32_t *)(g_mmio + IGC_CTRL) & IGC_CTRL_SLU) == 0u) return 4;
    if ((*(uint32_t *)(g_mmio + IGC_RXDCTL0) & IGC_QUEUE_ENABLE) == 0u) return 5;
    if ((*(uint32_t *)(g_mmio + IGC_TXDCTL0) & IGC_QUEUE_ENABLE) == 0u) return 6;
    if (*(uint32_t *)(g_mmio + IGC_RDT0) != RING_COUNT - 1u) return 7;
    if (g_card_mac[0] != 0x00u || g_card_mac[3] != 0x44u || g_card_mac[5] != 0x66u) return 8;

    /* 3. TX short frame (24 B -> padded to 60 B), verify TDT0=1, cmd=EOP|IFCS|RS, status cleared */
    uint8_t tx[24]; for (unsigned i = 0; i < 24u; ++i) tx[i] = (uint8_t)(0x30u + i);
    if (g_host_ops.send(NULL, tx, 24) != 1) return 9;
    if (*(uint32_t *)(g_mmio + IGC_TDT0) != 1u) return 10;
    if (tx_ring[0].length != 60u || tx_ring[0].status != 0u ||
        tx_ring[0].cmd != (IGC_TX_CMD_EOP | IGC_TX_CMD_IFCS | IGC_TX_CMD_RS)) return 11;
    if (tx_buf[0][23] != (uint8_t)(0x30u + 23u) || tx_buf[0][24] != 0u || tx_buf[0][59] != 0u) return 12;

    /* 4. Negative TX: oversized (>1518B), zero len, link down */
    uint8_t big[1600]; memset(big, 0xAA, sizeof(big));
    if (g_host_ops.send(NULL, big, 1519) != 0) return 13;
    if (g_host_ops.send(NULL, tx, 0) != 0) return 14;
    *(uint32_t *)(g_mmio + IGC_STATUS) = 0u;
    if (g_host_ops.send(NULL, tx, 64) != 0) return 15;
    *(uint32_t *)(g_mmio + IGC_STATUS) = IGC_STATUS_LU;

    /* 5. RX valid frame + RX error frame drop + RDT0 advance */
    for (unsigned i = 0; i < 64u; ++i) rx_buf[0][i] = (uint8_t)(0x80u + i);
    rx_ring[0].length = 64u; rx_ring[0].errors = 0u; rx_ring[0].status = IGC_RX_STAT_DD | IGC_RX_STAT_EOP;
    uint8_t rx_out[128]; memset(rx_out, 0, sizeof(rx_out));
    if (g_host_ops.poll(NULL, rx_out, sizeof(rx_out)) != 64) return 16;
    if (rx_out[0] != 0x80u || rx_out[63] != (uint8_t)(0x80u + 63u) || rx_ring[0].status != 0u) return 17;
    if (*(uint32_t *)(g_mmio + IGC_RDT0) != 0u) return 18;

    rx_ring[1].length = 64u; rx_ring[1].errors = 0x01u; rx_ring[1].status = IGC_RX_STAT_DD | IGC_RX_STAT_EOP;
    if (g_host_ops.poll(NULL, rx_out, sizeof(rx_out)) != 0) return 19;
    if (rx_ring[1].status != 0u || *(uint32_t *)(g_mmio + IGC_RDT0) != 1u) return 20;

    /* 6. I226-V (0x125C) zero-MAC fallback + S3 drain/stop/restart preserves MAC */
    reset_hw(0x125C8086u, true, true);
    if (!bare_igc_attach(pci, card, false)) return 21;
    if (g_card_mac[0] != 0x52u || g_card_mac[4] != 0x25u || g_card_mac[5] != 0x01u) return 22;
    if (!g_sleep_ops->drain() || !g_sleep_ops->stop()) return 23;
    if (*(uint32_t *)(g_mmio + IGC_RCTL) != 0u || *(uint32_t *)(g_mmio + IGC_RXDCTL0) != 0u) return 24;
    *(uint32_t *)(g_mmio + IGC_RAL0) = 0u; *(uint32_t *)(g_mmio + IGC_RAH0) = 0u;
    if (!g_sleep_ops->restart(pci)) return 25;
    if ((*(uint32_t *)(g_mmio + IGC_RAL0) & 0xFFu) != 0x52u || (*(uint32_t *)(g_mmio + IGC_RAH0) & (1u << 31)) == 0u) return 26;

    /* 7. Negative: stuck CTRL_RST timeout fails cleanly */
    reset_hw(0x15F28086u, true, false);
    g_stuck_reset = true;
    if (bare_igc_attach(pci, card, false)) return 27;

    return 0;
}

void start(void) { ExitProcess((unsigned)run_tests()); }
