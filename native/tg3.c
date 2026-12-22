/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Broadcom NetXtreme BCM57xx (tg3) native Ethernet driver with real RCBs, status block & S3 lifecycle.
 * Register offsets and descriptor layouts verified against Linux drivers/net/ethernet/broadcom/tg3.h. */
#include "ethernet.h"
#include "x86.h"
#include <string.h>

enum {
    REG_RX_STD_PROD_LO     = 0x026Cu, /* MAILBOX_RCV_STD_PROD_IDX + TG3_64BIT_REG_LOW */
    REG_RX_RET_CONS_LO     = 0x0284u, /* MAILBOX_RCVRET_CON_IDX_0 + TG3_64BIT_REG_LOW */
    REG_TX_PROD_LO         = 0x0304u, /* MAILBOX_SNDHOST_PROD_IDX_0 + TG3_64BIT_REG_LOW */
    REG_MAC_MODE           = 0x0400u,
    REG_MAC_STAT           = 0x0404u,
    REG_MAC_ADDR0          = 0x0410u,
    REG_MAC_ADDR1          = 0x0414u,
    REG_TX_MODE            = 0x045Cu,
    REG_RX_MODE            = 0x0468u,
    REG_RCVDBDI_JUMBO_BD   = 0x2440u,
    REG_RCVDBDI_STD_BD     = 0x2450u,
    REG_RCVDBDI_MINI_BD    = 0x2460u,
    REG_HOSTCC_MODE        = 0x3C00u,
    REG_HOSTCC_STATUS_HI   = 0x3C38u, /* HOSTCC_STATUS_BLK_HOST_ADDR + HIGH */
    REG_HOSTCC_STATUS_LO   = 0x3C3Cu, /* HOSTCC_STATUS_BLK_HOST_ADDR + LOW */
    REG_GRC_MODE           = 0x6800u,
    REG_SRAM_SEND_RCB0     = 0x8100u, /* NIC_SRAM_WIN_BASE (0x8000) + NIC_SRAM_SEND_RCB (0x100) */
    REG_SRAM_RCV_RET_RCB0  = 0x8200u, /* NIC_SRAM_WIN_BASE (0x8000) + NIC_SRAM_RCV_RET_RCB (0x200) */

    NIC_SRAM_TX_BD         = 0x4000u,
    NIC_SRAM_RX_BD         = 0x6000u,
    BDINFO_FLAGS_DISABLED  = 0x00000002u,
    GRC_MODE_BYTE_SWAP_NF  = 0x00000002u,
    GRC_MODE_HOST_STACKUP  = 0x00010000u,
    GRC_MODE_HOST_SENDBDS  = 0x00020000u,
    HOSTCC_MODE_ENABLE     = 0x00000002u,
    MAC_STAT_LINK          = 1u << 12,
    TXD_FLAG_END           = 0x0004u,
    RXD_FLAG_END           = 0x0004u,
    RXD_FLAG_ERROR         = 0x0400u,

    RING_COUNT             = 16u,
    BUF_BYTES              = 2048u,
    MAX_FRAME              = 1518u,
};

typedef struct {
    uint32_t addr_hi, addr_lo, len_flags, vlan_tag;
} Tg3TxDesc;

typedef struct {
    uint32_t addr_hi, addr_lo, idx_len, type_flags;
    uint32_t ip_tcp_csum, err_vlan, reserved, opaque;
} Tg3RxDesc;

typedef struct {
    uint32_t status, status_tag;
    uint16_t rx_jumbo_consumer, rx_consumer;
    uint16_t rx_mini_consumer, reserved;
    struct {
        uint16_t rx_producer, tx_consumer;
    } idx[16];
} Tg3HwStatus;

_Static_assert(sizeof(Tg3TxDesc) == 16, "tg3 tx descriptor size");
_Static_assert(sizeof(Tg3RxDesc) == 32, "tg3 rx descriptor size");
_Static_assert(sizeof(Tg3HwStatus) == 80, "tg3 hw status block size");

static uintptr_t mmio_base;
static bool saved_high_mmio;
static unsigned tx_prod, rx_std_prod, rx_ret_cons;
static _Alignas(256) Tg3TxDesc tx_ring[RING_COUNT];
static _Alignas(256) Tg3RxDesc rx_std_ring[RING_COUNT];
static _Alignas(256) Tg3RxDesc rx_ret_ring[RING_COUNT];
static _Alignas(64)  Tg3HwStatus hw_status;
static _Alignas(64)  uint8_t tx_buf[RING_COUNT][BUF_BYTES];
static _Alignas(64)  uint8_t rx_buf[RING_COUNT][BUF_BYTES];
static uint8_t saved_mac[6];

static uint32_t r32(uint32_t off) { return *(volatile uint32_t *)(mmio_base + off); }
static void w32(uint32_t off, uint32_t v) { *(volatile uint32_t *)(mmio_base + off) = v; }

static void write_rcb(uint32_t off, uint64_t host_addr, uint32_t maxlen_flags, uint32_t nic_addr)
{
    w32(off + 0x0u, (uint32_t)(host_addr >> 32));
    w32(off + 0x4u, (uint32_t)host_addr);
    w32(off + 0x8u, maxlen_flags);
    w32(off + 0xCu, nic_addr);
}

static bool is_tg3_id(uint32_t id)
{
    if ((id & 0xFFFFu) != 0x14e4u) return false;
    switch ((id >> 16) & 0xFFFFu) {
    case 0x165fu: /* BCM5720 */
    case 0x1677u: /* BCM5751 */
    case 0x1681u: /* BCM5761 */
    case 0x1682u: /* BCM5762 */
    case 0x1692u: /* BCM57780 */
    case 0x16b1u: /* BCM57781 */
    case 0x16b4u: /* BCM57765 */
    case 0x16b5u: /* BCM57785 */
        return true;
    default:
        return false;
    }
}

static bool tg3_init_hw(BarePci pci, uintptr_t base, uint8_t mac[6], const uint8_t *restore_mac)
{
    mmio_base = base;
    w32(REG_HOSTCC_MODE, 0u);
    w32(REG_RX_MODE, 0u);
    w32(REG_TX_MODE, 0u);
    w32(REG_GRC_MODE, GRC_MODE_BYTE_SWAP_NF | GRC_MODE_HOST_STACKUP | GRC_MODE_HOST_SENDBDS);

    uint32_t m0 = r32(REG_MAC_ADDR0), m1 = r32(REG_MAC_ADDR1);
    mac[0] = (uint8_t)((m0 >> 8) & 0xFFu);
    mac[1] = (uint8_t)(m0 & 0xFFu);
    mac[2] = (uint8_t)((m1 >> 24) & 0xFFu);
    mac[3] = (uint8_t)((m1 >> 16) & 0xFFu);
    mac[4] = (uint8_t)((m1 >> 8) & 0xFFu);
    mac[5] = (uint8_t)(m1 & 0xFFu);
    if (restore_mac) {
        memcpy(mac, restore_mac, 6);
        w32(REG_MAC_ADDR0, ((uint32_t)mac[0] << 8) | (uint32_t)mac[1]);
        w32(REG_MAC_ADDR1, ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16) | ((uint32_t)mac[4] << 8) | (uint32_t)mac[5]);
    } else if ((mac[0] == 0 && mac[1] == 0 && mac[2] == 0 && mac[3] == 0 && mac[4] == 0 && mac[5] == 0) ||
               (mac[0] & 1u)) {
        mac[0] = 0x52; mac[1] = 0x54; mac[2] = 0x00; mac[3] = 0x12; mac[4] = 0x57; mac[5] = 0x01;
        w32(REG_MAC_ADDR0, ((uint32_t)mac[0] << 8) | (uint32_t)mac[1]);
        w32(REG_MAC_ADDR1, ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16) | ((uint32_t)mac[4] << 8) | (uint32_t)mac[5]);
    }

    memset(&hw_status, 0, sizeof(hw_status));
    memset(tx_ring, 0, sizeof(tx_ring));
    memset(rx_std_ring, 0, sizeof(rx_std_ring));
    memset(rx_ret_ring, 0, sizeof(rx_ret_ring));
    for (unsigned i = 0; i < RING_COUNT; ++i) {
        uint64_t ta = (uint64_t)(uintptr_t)tx_buf[i];
        uint64_t ra = (uint64_t)(uintptr_t)rx_buf[i];
        tx_ring[i].addr_hi = (uint32_t)(ta >> 32);
        tx_ring[i].addr_lo = (uint32_t)ta;
        rx_std_ring[i].addr_hi = (uint32_t)(ra >> 32);
        rx_std_ring[i].addr_lo = (uint32_t)ra;
        rx_std_ring[i].idx_len = (i << 16) | 1536u;
        rx_std_ring[i].opaque  = i;
    }
    tx_prod = 0u;
    rx_std_prod = RING_COUNT - 1u;
    rx_ret_cons = 0u;

    /* Program real BCM57xx Ring Control Blocks (RCBs) & Host Coalescing Status Block per Linux tg3.h */
    write_rcb(REG_SRAM_SEND_RCB0, (uint64_t)(uintptr_t)tx_ring, (RING_COUNT << 16), NIC_SRAM_TX_BD);
    for (unsigned r = 1u; r < 16u; ++r)
        write_rcb(REG_SRAM_SEND_RCB0 + r * 0x10u, 0ull, BDINFO_FLAGS_DISABLED, 0u);

    write_rcb(REG_RCVDBDI_STD_BD, (uint64_t)(uintptr_t)rx_std_ring, (RING_COUNT << 16), NIC_SRAM_RX_BD);
    write_rcb(REG_RCVDBDI_JUMBO_BD, 0ull, BDINFO_FLAGS_DISABLED, 0u);
    write_rcb(REG_RCVDBDI_MINI_BD,  0ull, BDINFO_FLAGS_DISABLED, 0u);

    write_rcb(REG_SRAM_RCV_RET_RCB0, (uint64_t)(uintptr_t)rx_ret_ring, (RING_COUNT << 16), 0u);
    for (unsigned r = 1u; r < 16u; ++r)
        write_rcb(REG_SRAM_RCV_RET_RCB0 + r * 0x10u, 0ull, BDINFO_FLAGS_DISABLED, 0u);

    uint64_t sb = (uint64_t)(uintptr_t)&hw_status;
    w32(REG_HOSTCC_STATUS_HI, (uint32_t)(sb >> 32));
    w32(REG_HOSTCC_STATUS_LO, (uint32_t)sb);
    w32(REG_HOSTCC_MODE, HOSTCC_MODE_ENABLE);

    bare_pci_enable_dma(pci);
    w32(REG_MAC_MODE, 0x00000008u); /* GMII */
    w32(REG_RX_MODE, 0x00000002u);
    w32(REG_TX_MODE, 0x00000002u);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    w32(REG_TX_PROD_LO, 0u);
    w32(REG_RX_RET_CONS_LO, 0u);
    w32(REG_RX_STD_PROD_LO, rx_std_prod);
    return true;
}

static int tg3_send(void *opaque, const uint8_t *frame, int len_in)
{
    (void)opaque;
    if (!mmio_base || !frame || len_in <= 0 || (unsigned)len_in > MAX_FRAME) return 0;
    if (!(r32(REG_MAC_STAT) & MAC_STAT_LINK)) return 0;
    const unsigned tx_cons = __atomic_load_n(&hw_status.idx[0].tx_consumer, __ATOMIC_ACQUIRE) % RING_COUNT;
    const unsigned next = (tx_prod + 1u) % RING_COUNT;
    if (next == tx_cons) return 0; /* TX ring full */
    unsigned length = (unsigned)len_in;
    unsigned n = length < 60u ? 60u : length;
    memcpy(tx_buf[tx_prod], frame, length);
    if (n > length) memset(tx_buf[tx_prod] + length, 0, n - length);
    __atomic_store_n(&tx_ring[tx_prod].len_flags, (n << 16) | TXD_FLAG_END, __ATOMIC_RELEASE);
    tx_prod = next;
    w32(REG_TX_PROD_LO, tx_prod);
    return 1;
}

static int tg3_poll(void *opaque, uint8_t *frame, int cap_in)
{
    (void)opaque;
    if (!mmio_base || !frame || cap_in <= 0) return 0;
    const unsigned rx_prod = __atomic_load_n(&hw_status.idx[0].rx_producer, __ATOMIC_ACQUIRE) % RING_COUNT;
    if (rx_ret_cons == rx_prod) return 0;
    const Tg3RxDesc *d = &rx_ret_ring[rx_ret_cons];
    const uint32_t idx_len = __atomic_load_n(&d->idx_len, __ATOMIC_ACQUIRE);
    const uint32_t flags   = __atomic_load_n(&d->type_flags, __ATOMIC_ACQUIRE);
    const unsigned buf_idx = (idx_len >> 16) & 0xFFFFu;
    const unsigned raw_len = idx_len & 0xFFFFu;
    unsigned out = 0u;
    if (buf_idx < RING_COUNT && (flags & RXD_FLAG_END) && !(flags & RXD_FLAG_ERROR) && raw_len > 4u) {
        unsigned len = raw_len - 4u; /* strip 4-byte Ethernet FCS */
        if (len <= BUF_BYTES && len <= (unsigned)cap_in) {
            memcpy(frame, rx_buf[buf_idx], len);
            out = len;
        }
    }
    rx_ret_cons = (rx_ret_cons + 1u) % RING_COUNT;
    w32(REG_RX_RET_CONS_LO, rx_ret_cons);
    if (buf_idx < RING_COUNT) {
        rx_std_prod = (rx_std_prod + 1u) % RING_COUNT;
        uint64_t ra = (uint64_t)(uintptr_t)rx_buf[buf_idx];
        rx_std_ring[rx_std_prod].addr_hi = (uint32_t)(ra >> 32);
        rx_std_ring[rx_std_prod].addr_lo = (uint32_t)ra;
        __atomic_store_n(&rx_std_ring[rx_std_prod].idx_len, (buf_idx << 16) | 1536u, __ATOMIC_RELEASE);
        w32(REG_RX_STD_PROD_LO, rx_std_prod);
    }
    return (int)out;
}

uintptr_t bare_tg3_base(BarePci pci, bool high_mmio)
{
    if (!is_tg3_id(bare_pci_read(pci, 0)))
        return 0;
    return bare_pci_mmio(pci, 0x10, BARE_TG3_MMIO_BYTES, high_mmio);
}

static bool tg3_mapping_valid(BarePci pci)
{
    return bare_tg3_base(pci, saved_high_mmio) == mmio_base;
}

static bool tg3_sleep_drain(void) { w32(REG_RX_MODE, 0u); w32(REG_TX_MODE, 0u); return true; }
static bool tg3_sleep_stop(void)  { w32(REG_HOSTCC_MODE, 0u); w32(REG_MAC_MODE, 0u); return true; }
static bool tg3_sleep_restart(BarePci pci) { uint8_t mac[6]; return tg3_init_hw(pci, mmio_base, mac, saved_mac); }

static const BareEthernetSleepOps tg3_sleep_ops = {
    .bar_offset = 0x10, .decode = 0x0002u,
    .mapping_valid = tg3_mapping_valid, .drain = tg3_sleep_drain,
    .stop = tg3_sleep_stop, .restart = tg3_sleep_restart,
};

bool bare_tg3_attach(BarePci pci, NE2000State *card, bool high_mmio)
{
    uintptr_t base = bare_tg3_base(pci, high_mmio);
    if (!base) return false;
    uint8_t mac[6];
    if (!tg3_init_hw(pci, base, mac, NULL)) return false;
    saved_high_mmio = high_mmio;
    memcpy(saved_mac, mac, sizeof(saved_mac));
    const NE2000Host adapter = {.send = tg3_send, .poll = tg3_poll};
    ne2000_set_mac(card, mac);
    ne2000_set_host(&adapter);
    bare_ethernet_set_sleep_ops(pci, &tg3_sleep_ops);
    bare_serial("Fenix86: Broadcom NetXtreme Ethernet attached\n");
    return true;
}
