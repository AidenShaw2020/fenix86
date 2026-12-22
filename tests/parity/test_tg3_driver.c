/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hosted behavioral test for active production native/tg3.c against official Linux tg3.h:
 * verifies Send/StdRX/RetRX RCB programming, HostCoalescing Status Block, GRC_MODE_HOST_SENDBDS,
 * low-32-bit mailboxes (0x0304/0x026C/0x0284), TX ring-full backpressure, RX return ring + FCS
 * strip + RXD_FLAG_ERROR drop, S3 suspend/resume MAC preservation, and negative paths. */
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

uint64_t bare_time_us(void) { return 1000u; }
void bare_serial(const char *s) { (void)s; }

static _Alignas(4096) uint8_t g_mmio[65536];
static uint32_t g_pci_id = 0x165F14E4u; /* BCM5720 */
static bool g_dma_enabled = false;
static NE2000Host g_host_ops;
static uint8_t g_card_mac[6];
static const BareEthernetSleepOps *g_sleep_ops = NULL;

uint32_t bare_pci_read(BarePci p, unsigned off) { (void)p; return (off == 0u) ? g_pci_id : 0u; }
uintptr_t bare_pci_mmio(BarePci p, unsigned bar, unsigned len, bool high) {
    (void)p; (void)high;
    if (bar != 0x10u || len != 65536u) return 0u;
    return (uintptr_t)g_mmio;
}
void bare_pci_enable_dma(BarePci p) { (void)p; g_dma_enabled = true; }
void ne2000_set_mac(NE2000State *card, const uint8_t mac[6]) { (void)card; memcpy(g_card_mac, mac, 6); }
void ne2000_set_host(const NE2000Host *host) { g_host_ops = *host; }
void bare_ethernet_set_sleep_ops(BarePci pci, const BareEthernetSleepOps *ops) { (void)pci; g_sleep_ops = ops; }

#include "tg3.c"

static void reset_hw(uint32_t pci_id, bool link_up, bool zero_mac)
{
    memset(g_mmio, 0, sizeof(g_mmio));
    g_pci_id = pci_id;
    g_dma_enabled = false;
    g_sleep_ops = NULL;
    memset(&g_host_ops, 0, sizeof(g_host_ops));
    memset(g_card_mac, 0, sizeof(g_card_mac));
    if (!zero_mac) {
        *(uint32_t *)(g_mmio + REG_MAC_ADDR0) = 0x0010u;
        *(uint32_t *)(g_mmio + REG_MAC_ADDR1) = 0x18570001u;
    }
    if (link_up) *(uint32_t *)(g_mmio + REG_MAC_STAT) = MAC_STAT_LINK;
}

static uint64_t read_rcb_addr(uint32_t off)
{
    return ((uint64_t)*(uint32_t *)(g_mmio + off) << 32) | *(uint32_t *)(g_mmio + off + 4u);
}

static int run_tests(void)
{
    BarePci pci = {0};
    NE2000State *card = (NE2000State *)(uintptr_t)0x1000u;

    /* 1. Reject non-tg3 PCI ID */
    reset_hw(0x100E8086u, true, false);
    if (bare_tg3_attach(pci, card, false)) return 1;

    /* 2. Attach BCM5720: verify GRC_MODE_HOST_SENDBDS|HOST_STACKUP, all 3 RCBs, unused RCBs disabled,
     *    HostCoalescing Status Block address, and initial mailboxes */
    reset_hw(0x165F14E4u, true, false);
    if (!bare_tg3_attach(pci, card, false)) return 2;
    if (!g_dma_enabled || !g_host_ops.send || !g_host_ops.poll || !g_sleep_ops) return 3;
    const uint32_t grc = *(uint32_t *)(g_mmio + REG_GRC_MODE);
    if ((grc & (GRC_MODE_HOST_STACKUP | GRC_MODE_HOST_SENDBDS)) != (GRC_MODE_HOST_STACKUP | GRC_MODE_HOST_SENDBDS)) return 4;
    if (read_rcb_addr(REG_SRAM_SEND_RCB0) != (uint64_t)(uintptr_t)tx_ring) return 5;
    if (read_rcb_addr(REG_RCVDBDI_STD_BD) != (uint64_t)(uintptr_t)rx_std_ring) return 6;
    if (read_rcb_addr(REG_SRAM_RCV_RET_RCB0) != (uint64_t)(uintptr_t)rx_ret_ring) return 7;
    if (*(uint32_t *)(g_mmio + REG_SRAM_SEND_RCB0 + 0x18u) != BDINFO_FLAGS_DISABLED) return 8;
    if (*(uint32_t *)(g_mmio + REG_RCVDBDI_JUMBO_BD + 8u) != BDINFO_FLAGS_DISABLED) return 9;
    if (read_rcb_addr(REG_HOSTCC_STATUS_HI) != (uint64_t)(uintptr_t)&hw_status) return 10;
    if (*(uint32_t *)(g_mmio + REG_HOSTCC_MODE) != HOSTCC_MODE_ENABLE) return 11;
    if (*(uint32_t *)(g_mmio + REG_RX_STD_PROD_LO) != RING_COUNT - 1u) return 12;
    if (g_card_mac[0] != 0x00u || g_card_mac[1] != 0x10u || g_card_mac[5] != 0x01u) return 13;

    /* 3. TX short frame (20 B -> padded to 60 B): MUST ring 0x0304 (LOW), NEVER 0x0300 (HIGH)! */
    uint8_t tx[20]; for (unsigned i = 0; i < 20u; ++i) tx[i] = (uint8_t)(0x40u + i);
    if (g_host_ops.send(NULL, tx, 20) != 1) return 14;
    if (*(uint32_t *)(g_mmio + 0x0300u) != 0u) return 15; /* HIGH word MUST stay 0! */
    if (*(uint32_t *)(g_mmio + REG_TX_PROD_LO) != 1u) return 16;
    if (tx_ring[0].len_flags != ((60u << 16) | TXD_FLAG_END)) return 17;
    if (tx_buf[0][19] != (uint8_t)(0x40u + 19u) || tx_buf[0][20] != 0u || tx_buf[0][59] != 0u) return 18;

    /* 4. TX ring-full backpressure: fill remaining 14 slots (15 total), 16th MUST return 0! */
    for (unsigned k = 0; k < RING_COUNT - 2u; ++k) {
        if (g_host_ops.send(NULL, tx, 20) != 1) return 19;
    }
    if (g_host_ops.send(NULL, tx, 20) != 0) return 20; /* Ring full! */
    hw_status.idx[0].tx_consumer = 1u; /* HW frees slot 0 */
    if (g_host_ops.send(NULL, tx, 20) != 1) return 21;

    /* 5. Negative TX: oversized (>1518B), zero len, link down */
    uint8_t big[1600]; memset(big, 0xCC, sizeof(big));
    if (g_host_ops.send(NULL, big, 1519) != 0) return 22;
    if (g_host_ops.send(NULL, tx, 0) != 0) return 23;
    *(uint32_t *)(g_mmio + REG_MAC_STAT) = 0u;
    if (g_host_ops.send(NULL, tx, 64) != 0) return 24;
    *(uint32_t *)(g_mmio + REG_MAC_STAT) = MAC_STAT_LINK;

    /* 6. RX via Return Ring + Status Block: valid 64B (60B + 4B FCS), then RXD_FLAG_ERROR drop */
    for (unsigned i = 0; i < 64u; ++i) rx_buf[3][i] = (uint8_t)(0x20u + i);
    rx_ret_ring[0].idx_len = (3u << 16) | 64u;
    rx_ret_ring[0].type_flags = RXD_FLAG_END;
    rx_ret_ring[1].idx_len = (4u << 16) | 64u;
    rx_ret_ring[1].type_flags = RXD_FLAG_END | RXD_FLAG_ERROR;
    hw_status.idx[0].rx_producer = 2u;

    uint8_t rx_out[128]; memset(rx_out, 0, sizeof(rx_out));
    if (g_host_ops.poll(NULL, rx_out, sizeof(rx_out)) != 60) return 25;
    if (rx_out[0] != 0x20u || rx_out[59] != (uint8_t)(0x20u + 59u)) return 26;
    if (*(uint32_t *)(g_mmio + REG_RX_RET_CONS_LO) != 1u) return 27;
    if (*(uint32_t *)(g_mmio + REG_RX_STD_PROD_LO) != 0u) return 28; /* wrapped (15+1)%16 == 0 */

    if (g_host_ops.poll(NULL, rx_out, sizeof(rx_out)) != 0) return 29; /* Error frame dropped */
    if (*(uint32_t *)(g_mmio + REG_RX_RET_CONS_LO) != 2u) return 30;
    if (g_host_ops.poll(NULL, rx_out, sizeof(rx_out)) != 0) return 31; /* Empty */

    /* 7. Zero-MAC fallback + S3 suspend/resume preserves MAC & restores RCBs */
    reset_hw(0x16B414E4u, true, true); /* BCM57765 */
    if (!bare_tg3_attach(pci, card, false)) return 32;
    if (g_card_mac[0] != 0x52u || g_card_mac[4] != 0x57u || g_card_mac[5] != 0x01u) return 33;
    if (!g_sleep_ops->drain() || !g_sleep_ops->stop()) return 34;
    if (*(uint32_t *)(g_mmio + REG_HOSTCC_MODE) != 0u || *(uint32_t *)(g_mmio + REG_MAC_MODE) != 0u) return 35;
    *(uint32_t *)(g_mmio + REG_MAC_ADDR0) = 0u; *(uint32_t *)(g_mmio + REG_MAC_ADDR1) = 0u;
    if (!g_sleep_ops->restart(pci)) return 36;
    if (*(uint32_t *)(g_mmio + REG_MAC_ADDR0) != 0x5254u || *(uint32_t *)(g_mmio + REG_HOSTCC_MODE) != HOSTCC_MODE_ENABLE) return 37;

    return 0;
}

void start(void) { ExitProcess((unsigned)run_tests()); }
