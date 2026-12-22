/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hosted behavioral test for active production native/rtl8125.c against official Linux r8169_main.c
 * RTL8125/RTL8125B/RTL8126 hardware rules (TxPoll_8125 = 0x90 BIT(0), Cfg9346 = 0x50 unlock/lock,
 * MAC programming, 60B TX padding, RX FCS stripping, S3 suspend/resume, negative error paths). */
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
static _Alignas(4096) uint8_t g_mmio[16384];
uint64_t bare_time_us(void) {
    g_now_us += 100u;
    if (!g_stuck_reset && (g_mmio[0x37u] & 0x10u)) {
        if (++g_reset_polls >= 2u) { g_mmio[0x37u] &= (uint8_t)~0x10u; g_reset_polls = 0u; }
    }
    return g_now_us;
}
void bare_serial(const char *s) { (void)s; }

static uint32_t g_pci_id = 0x812510ECu;
static bool g_dma_enabled = false;
static NE2000Host g_host_ops;
static uint8_t g_card_mac[6];
static const BareEthernetSleepOps *g_sleep_ops = NULL;

uint32_t bare_pci_read(BarePci p, unsigned off) { (void)p; return (off == 0u) ? g_pci_id : 0u; }
uintptr_t bare_pci_mmio(BarePci p, unsigned bar, unsigned len, bool high) {
    (void)p; (void)high;
    if (bar != 0x18u || len != 16384u) return 0u;
    return (uintptr_t)g_mmio;
}
void bare_pci_enable_dma(BarePci p) { (void)p; g_dma_enabled = true; }
void ne2000_set_mac(NE2000State *card, const uint8_t mac[6]) { (void)card; memcpy(g_card_mac, mac, 6); }
void ne2000_set_host(const NE2000Host *host) { g_host_ops = *host; }
void bare_ethernet_set_sleep_ops(BarePci pci, const BareEthernetSleepOps *ops) { (void)pci; g_sleep_ops = ops; }

#include "rtl8125.c"

static void reset_hw_state(uint32_t pci_id, bool link_up, bool zero_mac)
{
    memset(g_mmio, 0, sizeof(g_mmio));
    g_pci_id = pci_id;
    g_dma_enabled = false;
    g_sleep_ops = NULL;
    memset(&g_host_ops, 0, sizeof(g_host_ops));
    memset(g_card_mac, 0, sizeof(g_card_mac));
    if (!zero_mac) {
        g_mmio[0] = 0x00; g_mmio[1] = 0xE0; g_mmio[2] = 0x4C;
        g_mmio[3] = 0x68; g_mmio[4] = 0x25; g_mmio[5] = 0x01;
    }
    if (link_up) *(uint32_t *)(g_mmio + 0x6Cu) = 0x02u; /* PHY_LINK */
}

static int run_tests(void)
{
    BarePci pci = {0};
    NE2000State *card = (NE2000State *)(uintptr_t)0x1000u;

    /* 1. Reject non-RTL8125 PCI ID */
    reset_hw_state(0x816810ECu, true, false);
    if (bare_rtl8125_attach(pci, card, false)) return 1;

    /* 2. Attach RTL8125 (0x8125) with valid EEPROM MAC: verify Cfg9346 locked after init,
     *    RX/TX rings programmed, RxMaxSize=1536, TX+RX enabled, DMA enabled */
    reset_hw_state(0x812510ECu, true, false);
    if (!bare_rtl8125_attach(pci, card, false)) return 2;
    if (!g_dma_enabled || !g_host_ops.send || !g_host_ops.poll || !g_sleep_ops) return 3;
    if (g_mmio[0x50u] != 0x00u) return 4; /* Cfg9346 MUST be re-locked (0x00)! */
    if (*(uint16_t *)(g_mmio + 0xDAu) != 1536u) return 5;
    if (g_mmio[0x37u] != (CMD_TX_EN | CMD_RX_EN)) return 6;
    if (g_card_mac[0] != 0x00u || g_card_mac[1] != 0xE0u || g_card_mac[5] != 0x01u) return 7;
    uint64_t tba_reg = ((uint64_t)*(uint32_t *)(g_mmio + 0x24u) << 32) | *(uint32_t *)(g_mmio + 0x20u);
    uint64_t rba_reg = ((uint64_t)*(uint32_t *)(g_mmio + 0xE8u) << 32) | *(uint32_t *)(g_mmio + 0xE4u);
    if (tba_reg != (uint64_t)(uintptr_t)tx_ring || rba_reg != (uint64_t)(uintptr_t)rx_ring) return 8;

    /* 3. TX short frame (20 B -> padded to 60 B): MUST write 16-bit BIT(0)=0x0001 to TxPoll_8125 (0x90), NOT 0x40! */
    uint8_t tx_payload[20];
    for (unsigned i = 0; i < 20u; ++i) tx_payload[i] = (uint8_t)(0xA0u + i);
    *(uint16_t *)(g_mmio + 0x90u) = 0xFFFFu; /* sentinel to prove 16-bit write clears upper bits! */
    if (g_host_ops.send(NULL, tx_payload, 20) != 1) return 9;
    if (*(uint16_t *)(g_mmio + 0x90u) != 0x0001u) return 10; /* CRITICAL: TxPoll_8125 == BIT(0), NOT 0x40! */
    if ((tx_ring[0].opts1 & (DESC_OWN | DESC_FS | DESC_LS | 0xFFFFu)) != (DESC_OWN | DESC_FS | DESC_LS | 60u)) return 11;
    if (tx_buf[0][0] != 0xA0u || tx_buf[0][19] != 0xB3u || tx_buf[0][20] != 0u || tx_buf[0][59] != 0u) return 12;

    /* 4. Negative TX tests: oversized frame (>1518B), zero/negative len, link down */
    uint8_t big[1600]; memset(big, 0x55, sizeof(big));
    if (g_host_ops.send(NULL, big, 1519) != 0) return 13;
    if (g_host_ops.send(NULL, tx_payload, 0) != 0) return 14;
    *(uint32_t *)(g_mmio + 0x6Cu) = 0u; /* Link down */
    if (g_host_ops.send(NULL, tx_payload, 64) != 0) return 15;
    *(uint32_t *)(g_mmio + 0x6Cu) = 0x02u; /* Link up */

    /* 5. RX valid frame (64 B wire = 60 B payload + 4 B FCS) + RX error (DESC_RES) drop + re-arm OWN */
    for (unsigned i = 0; i < 64u; ++i) rx_buf[0][i] = (uint8_t)(0x10u + i);
    rx_ring[0].opts1 = DESC_FS | DESC_LS | 64u; /* HW cleared OWN */
    uint8_t rx_out[128]; memset(rx_out, 0, sizeof(rx_out));
    if (g_host_ops.poll(NULL, rx_out, sizeof(rx_out)) != 60) return 16;
    if (rx_out[0] != 0x10u || rx_out[59] != (uint8_t)(0x10u + 59u)) return 17;
    if ((rx_ring[0].opts1 & DESC_OWN) == 0u) return 18; /* Re-armed for HW */

    /* RX error frame (DESC_RES set) MUST return 0 and still re-arm OWN */
    rx_ring[1].opts1 = DESC_FS | DESC_LS | DESC_RES | 64u;
    if (g_host_ops.poll(NULL, rx_out, sizeof(rx_out)) != 0) return 19;
    if ((rx_ring[1].opts1 & DESC_OWN) == 0u) return 20;

    /* 6. Zero EEPROM MAC fallback + S3 suspend/resume preserves saved MAC & locks Cfg9346 */
    reset_hw_state(0x812610ECu, true, true); /* RTL8126 5GbE with zeroed MAC */
    if (!bare_rtl8125_attach(pci, card, false)) return 21;
    if (g_card_mac[0] != 0x52u || g_card_mac[5] != 0x25u) return 22;
    if (g_mmio[0x50u] != 0x00u) return 23;
    if (!g_sleep_ops->drain() || !g_sleep_ops->stop()) return 24;
    if (*(uint32_t *)(g_mmio + 0x44u) != 0u || g_mmio[0x37u] != 0u) return 25;
    memset(g_mmio, 0, 8); /* Wipe MAC regs across S3 */
    if (!g_sleep_ops->restart(pci)) return 26;
    if (g_mmio[0] != 0x52u || g_mmio[5] != 0x25u || g_mmio[0x50u] != 0x00u) return 27;

    /* 7. Negative test: stuck CMD_RESET timeout MUST fail attach cleanly */
    reset_hw_state(0x812510ECu, true, false);
    g_stuck_reset = true;
    if (bare_rtl8125_attach(pci, card, false)) return 28;
    g_stuck_reset = false;

    return 0;
}

void start(void) { ExitProcess((unsigned)run_tests()); }
