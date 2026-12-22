/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Realtek RTL8125 / RTL8125B / RTL8126 (2.5G/5GbE) native Ethernet driver with S3 lifecycle. */
#include "ethernet.h"
#include "x86.h"
#include <string.h>

enum {
    REG_MAC0           = 0x0000u,
    REG_MAC4           = 0x0004u,
    REG_TNPDS_LO       = 0x0020u,
    REG_TNPDS_HI       = 0x0024u,
    REG_CHIPCMD        = 0x0037u,
    REG_IMR            = 0x0038u,
    REG_TXCONFIG       = 0x0040u,
    REG_RXCONFIG       = 0x0044u,
    REG_CFG9346        = 0x0050u,
    REG_PHYSTATUS      = 0x006Cu,
    REG_TPPOLL         = 0x0090u,
    REG_RXMAXSIZE      = 0x00DAu,
    REG_RDSAR_LO       = 0x00E4u,
    REG_RDSAR_HI       = 0x00E8u,

    CFG9346_LOCK   = 0x00u,
    CFG9346_UNLOCK = 0xC0u,
    TPPOLL_NPQ     = 0x0001u, /* Linux r8169_main.c: RTL_W16(tp, TxPoll_8125, BIT(0)) */
    CMD_RESET = 0x10u,
    CMD_TX_EN = 0x04u,
    CMD_RX_EN = 0x08u,
    PHY_LINK  = 0x02u,
    DESC_OWN  = UINT32_C(1) << 31,
    DESC_EOR  = 1u << 30,
    DESC_FS   = 1u << 29,
    DESC_LS   = 1u << 28,
    DESC_RES  = 1u << 21,

    RING_COUNT = 16u,
    BUF_BYTES  = 2048u,
    MAX_FRAME  = 1518u,
};

typedef struct {
    uint32_t opts1, opts2;
    uint64_t addr;
} Rtl8125Desc;

_Static_assert(sizeof(Rtl8125Desc) == 16, "RTL8125 descriptor size");

static uintptr_t mmio_base;
static bool saved_high_mmio;
static unsigned tx_idx, rx_idx;
static _Alignas(256) Rtl8125Desc tx_ring[RING_COUNT];
static _Alignas(256) Rtl8125Desc rx_ring[RING_COUNT];
static _Alignas(64) uint8_t tx_buf[RING_COUNT][BUF_BYTES];
static _Alignas(64) uint8_t rx_buf[RING_COUNT][BUF_BYTES];
static uint8_t saved_mac[6];

static uint32_t r32(uint32_t off) { return *(volatile uint32_t *)(mmio_base + off); }
static void w32(uint32_t off, uint32_t v) { *(volatile uint32_t *)(mmio_base + off) = v; }
static uint8_t r8(uint32_t off) { return *(volatile uint8_t *)(mmio_base + off); }
static void w8(uint32_t off, uint8_t v) { *(volatile uint8_t *)(mmio_base + off) = v; }
static void w16(uint32_t off, uint16_t v) { *(volatile uint16_t *)(mmio_base + off) = v; }

static bool is_rtl8125_id(uint32_t id)
{
    if ((id & 0xFFFFu) != 0x10ecu) return false;
    uint16_t dev = (uint16_t)((id >> 16) & 0xFFFFu);
    return dev == 0x8125u || dev == 0x3000u || dev == 0x8126u || dev == 0x8127u;
}

static bool rtl8125_init_hw(BarePci pci, uintptr_t base, uint8_t mac[6], const uint8_t *restore_mac)
{
    mmio_base = base;
    w32(REG_IMR, 0u);
    w8(REG_CHIPCMD, CMD_RESET);
    uint64_t deadline = bare_time_us() + 50000u;
    while (r8(REG_CHIPCMD) & CMD_RESET) {
        if (bare_time_us() >= deadline) return false;
        cpu_pause();
    }

    uint32_t m0 = r32(REG_MAC0), m1 = r32(REG_MAC4);
    mac[0] = (uint8_t)(m0 & 0xFFu);
    mac[1] = (uint8_t)((m0 >> 8) & 0xFFu);
    mac[2] = (uint8_t)((m0 >> 16) & 0xFFu);
    mac[3] = (uint8_t)((m0 >> 24) & 0xFFu);
    mac[4] = (uint8_t)(m1 & 0xFFu);
    mac[5] = (uint8_t)((m1 >> 8) & 0xFFu);
    if (restore_mac) {
        memcpy(mac, restore_mac, 6);
        w8(REG_CFG9346, CFG9346_UNLOCK);
        w32(REG_MAC0, (uint32_t)mac[0] | ((uint32_t)mac[1] << 8) | ((uint32_t)mac[2] << 16) | ((uint32_t)mac[3] << 24));
        w32(REG_MAC4, (uint32_t)mac[4] | ((uint32_t)mac[5] << 8));
        w8(REG_CFG9346, CFG9346_LOCK);
    } else if ((mac[0] == 0 && mac[1] == 0 && mac[2] == 0 && mac[3] == 0 && mac[4] == 0 && mac[5] == 0) ||
               (mac[0] & 1u)) {
        mac[0] = 0x52; mac[1] = 0x54; mac[2] = 0x00; mac[3] = 0x12; mac[4] = 0x81; mac[5] = 0x25;
        w8(REG_CFG9346, CFG9346_UNLOCK);
        w32(REG_MAC0, (uint32_t)mac[0] | ((uint32_t)mac[1] << 8) | ((uint32_t)mac[2] << 16) | ((uint32_t)mac[3] << 24));
        w32(REG_MAC4, (uint32_t)mac[4] | ((uint32_t)mac[5] << 8));
        w8(REG_CFG9346, CFG9346_LOCK);
    }

    for (unsigned i = 0; i < RING_COUNT; ++i) {
        uint32_t eor = (i + 1u == RING_COUNT) ? DESC_EOR : 0u;
        tx_ring[i].opts1 = eor;
        tx_ring[i].opts2 = 0u;
        tx_ring[i].addr  = (uint64_t)(uintptr_t)tx_buf[i];
        rx_ring[i].opts1 = DESC_OWN | eor | 1536u;
        rx_ring[i].opts2 = 0u;
        rx_ring[i].addr  = (uint64_t)(uintptr_t)rx_buf[i];
    }
    tx_idx = 0;
    rx_idx = 0;

    uint64_t tba = (uint64_t)(uintptr_t)tx_ring;
    uint64_t rba = (uint64_t)(uintptr_t)rx_ring;
    w8(REG_CFG9346, CFG9346_UNLOCK);
    w32(REG_TNPDS_HI, (uint32_t)(tba >> 32));
    w32(REG_TNPDS_LO, (uint32_t)tba);
    w32(REG_RDSAR_HI, (uint32_t)(rba >> 32));
    w32(REG_RDSAR_LO, (uint32_t)rba);
    w16(REG_RXMAXSIZE, 1536u);
    w32(REG_TXCONFIG, 0x03000700u);
    w32(REG_RXCONFIG, 0x0000E70Eu);
    w8(REG_CFG9346, CFG9346_LOCK);
    bare_pci_enable_dma(pci);
    w8(REG_CHIPCMD, CMD_TX_EN | CMD_RX_EN);
    return true;
}

static int rtl8125_send(void *opaque, const uint8_t *frame, int len_in)
{
    (void)opaque;
    if (!mmio_base || !frame || len_in <= 0 || (unsigned)len_in > MAX_FRAME) return 0;
    if (!(r32(REG_PHYSTATUS) & PHY_LINK)) return 0;
    Rtl8125Desc *d = &tx_ring[tx_idx];
    if (__atomic_load_n(&d->opts1, __ATOMIC_ACQUIRE) & DESC_OWN) return 0;
    unsigned length = (unsigned)len_in;
    unsigned n = length < 60u ? 60u : length;
    memcpy(tx_buf[tx_idx], frame, length);
    if (n > length) memset(tx_buf[tx_idx] + length, 0, n - length);
    uint32_t eor = (tx_idx + 1u == RING_COUNT) ? DESC_EOR : 0u;
    d->opts2 = 0u;
    __atomic_store_n(&d->opts1, DESC_OWN | eor | DESC_FS | DESC_LS | (n & 0xFFFFu), __ATOMIC_RELEASE);
    tx_idx = (tx_idx + 1u) % RING_COUNT;
    w16(REG_TPPOLL, TPPOLL_NPQ);
    return 1;
}

static int rtl8125_poll(void *opaque, uint8_t *frame, int cap_in)
{
    (void)opaque;
    if (!mmio_base || !frame || cap_in <= 0) return 0;
    Rtl8125Desc *d = &rx_ring[rx_idx];
    const uint32_t opts = __atomic_load_n(&d->opts1, __ATOMIC_ACQUIRE);
    if (opts & DESC_OWN) return 0;
    unsigned raw_len = opts & 0x3FFFu;
    unsigned out = 0;
    if ((opts & (DESC_FS | DESC_LS)) == (DESC_FS | DESC_LS) && (opts & DESC_RES) == 0u && raw_len > 4u) {
        unsigned len = raw_len - 4u; /* strip FCS */
        if (len <= BUF_BYTES && len <= (unsigned)cap_in) {
            memcpy(frame, rx_buf[rx_idx], len);
            out = len;
        }
    }
    uint32_t eor = (rx_idx + 1u == RING_COUNT) ? DESC_EOR : 0u;
    d->opts2 = 0u;
    __atomic_store_n(&d->opts1, DESC_OWN | eor | 1536u, __ATOMIC_RELEASE);
    rx_idx = (rx_idx + 1u) % RING_COUNT;
    return (int)out;
}

uintptr_t bare_rtl8125_base(BarePci pci, bool high_mmio)
{
    if (!is_rtl8125_id(bare_pci_read(pci, 0)))
        return 0;
    return bare_pci_mmio(pci, 0x18, BARE_RTL8125_MMIO_BYTES, high_mmio);
}

static bool rtl8125_mapping_valid(BarePci pci)
{
    return bare_rtl8125_base(pci, saved_high_mmio) == mmio_base;
}

static bool rtl8125_sleep_drain(void) { w32(REG_RXCONFIG, 0u); return true; }
static bool rtl8125_sleep_stop(void)  { w32(REG_IMR, 0u); w8(REG_CHIPCMD, 0u); return true; }
static bool rtl8125_sleep_restart(BarePci pci) { uint8_t mac[6]; return rtl8125_init_hw(pci, mmio_base, mac, saved_mac); }

static const BareEthernetSleepOps rtl8125_sleep_ops = {
    .bar_offset = 0x18, .decode = 0x0002u,
    .mapping_valid = rtl8125_mapping_valid, .drain = rtl8125_sleep_drain,
    .stop = rtl8125_sleep_stop, .restart = rtl8125_sleep_restart,
};

bool bare_rtl8125_attach(BarePci pci, NE2000State *card, bool high_mmio)
{
    uintptr_t base = bare_rtl8125_base(pci, high_mmio);
    if (!base) return false;
    uint8_t mac[6];
    if (!rtl8125_init_hw(pci, base, mac, NULL)) return false;
    saved_high_mmio = high_mmio;
    memcpy(saved_mac, mac, sizeof(saved_mac));
    const NE2000Host adapter = {.send = rtl8125_send, .poll = rtl8125_poll};
    ne2000_set_mac(card, mac);
    ne2000_set_host(&adapter);
    bare_ethernet_set_sleep_ops(pci, &rtl8125_sleep_ops);
    bare_serial("Fenix86: Realtek RTL8125/8126 Ethernet attached\n");
    return true;
}
