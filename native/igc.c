/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Intel I225 / I226 (IGC 2.5GbE) native Ethernet driver with S3 lifecycle. */
#include "ethernet.h"
#include "x86.h"
#include <string.h>

enum {
    IGC_CTRL       = 0x0000u,
    IGC_STATUS     = 0x0008u,
    IGC_IMC        = 0x150Cu,
    IGC_RCTL       = 0x0100u,
    IGC_TCTL       = 0x0400u,
    IGC_RDBAL0     = 0xC000u,
    IGC_RDBAH0     = 0xC004u,
    IGC_RDLEN0     = 0xC008u,
    IGC_SRRCTL0    = 0xC00Cu,
    IGC_RDH0       = 0xC010u,
    IGC_RDT0       = 0xC018u,
    IGC_RXDCTL0    = 0xC028u,
    IGC_TDBAL0     = 0xE000u,
    IGC_TDBAH0     = 0xE004u,
    IGC_TDLEN0     = 0xE008u,
    IGC_TDH0       = 0xE010u,
    IGC_TDT0       = 0xE018u,
    IGC_TXDCTL0    = 0xE028u,
    IGC_RAL0       = 0x5400u,
    IGC_RAH0       = 0x5404u,

    IGC_CTRL_SLU       = 1u << 6,
    IGC_CTRL_RST       = 1u << 26,
    IGC_STATUS_LU      = 1u << 1,
    IGC_RCTL_EN        = 1u << 1,
    IGC_RCTL_BAM       = 1u << 15,
    IGC_RCTL_SECRC     = 1u << 26,
    IGC_TCTL_EN        = 1u << 1,
    IGC_TCTL_PSP       = 1u << 3,
    IGC_QUEUE_ENABLE   = 1u << 25,
    IGC_TX_CMD_EOP     = 1u << 0,
    IGC_TX_CMD_IFCS    = 1u << 1,
    IGC_TX_CMD_RS      = 1u << 3,
    IGC_TX_STAT_DD     = 1u << 0,
    IGC_RX_STAT_DD     = 1u << 0,
    IGC_RX_STAT_EOP    = 1u << 1,

    RING_COUNT = 16u,
    BUF_BYTES  = 2048u,
    MAX_FRAME  = 1518u,
};

typedef struct {
    uint64_t addr;
    uint16_t length;
    uint8_t  cso, cmd, status, css;
    uint16_t special;
} IgcTxDesc;

typedef struct {
    uint64_t addr;
    uint16_t length;
    uint16_t checksum;
    uint8_t  status, errors;
    uint16_t special;
} IgcRxDesc;

_Static_assert(sizeof(IgcTxDesc) == 16 && sizeof(IgcRxDesc) == 16, "IGC descriptor size");

static uintptr_t mmio_base;
static bool saved_high_mmio;
static uint8_t saved_mac[6];
static unsigned tx_tail, rx_tail;
static _Alignas(128) IgcTxDesc tx_ring[RING_COUNT];
static _Alignas(128) IgcRxDesc rx_ring[RING_COUNT];
static _Alignas(64) uint8_t tx_buf[RING_COUNT][BUF_BYTES];
static _Alignas(64) uint8_t rx_buf[RING_COUNT][BUF_BYTES];

static uint32_t reg_read(uint32_t off)
{
    return *(volatile uint32_t *)(mmio_base + off);
}

static void reg_write(uint32_t off, uint32_t val)
{
    *(volatile uint32_t *)(mmio_base + off) = val;
}

static bool is_igc_id(uint32_t id)
{
    if ((id & 0xFFFFu) != 0x8086u) return false;
    switch ((id >> 16) & 0xFFFFu) {
    case 0x15f2u: /* I225-LM */
    case 0x15f3u: /* I225-V */
    case 0x0d9fu: /* I225-IT */
    case 0x3100u: /* I225-K */
    case 0x3101u: /* I225-K2 */
    case 0x125bu: /* I226-LM */
    case 0x125cu: /* I226-V */
    case 0x125du: /* I226-IT */
    case 0x125eu: /* I226-K */
    case 0x125fu: /* I226-LMvP */
        return true;
    default:
        return false;
    }
}

static bool igc_init_hw(BarePci pci, uintptr_t base, uint8_t mac[6], const uint8_t *restore_mac)
{
    mmio_base = base;
    reg_write(IGC_IMC, 0xFFFFFFFFu);
    reg_write(IGC_CTRL, reg_read(IGC_CTRL) | IGC_CTRL_RST);
    uint64_t deadline = bare_time_us() + 50000u;
    while (reg_read(IGC_CTRL) & IGC_CTRL_RST) {
        if (bare_time_us() >= deadline) return false;
        cpu_pause();
    }
    reg_write(IGC_IMC, 0xFFFFFFFFu);
    reg_write(IGC_CTRL, reg_read(IGC_CTRL) | IGC_CTRL_SLU); /* Set Link Up */
    /* Per Linux igc_main.c: disable RX/TX queues BEFORE modifying RDBAL/TDBAL/RDLEN/TDLEN! */
    reg_write(IGC_RXDCTL0, 0u);
    reg_write(IGC_TXDCTL0, 0u);

    uint32_t ral = reg_read(IGC_RAL0);
    uint32_t rah = reg_read(IGC_RAH0);
    mac[0] = (uint8_t)(ral & 0xFFu);
    mac[1] = (uint8_t)((ral >> 8) & 0xFFu);
    mac[2] = (uint8_t)((ral >> 16) & 0xFFu);
    mac[3] = (uint8_t)((ral >> 24) & 0xFFu);
    mac[4] = (uint8_t)(rah & 0xFFu);
    mac[5] = (uint8_t)((rah >> 8) & 0xFFu);
    if (restore_mac) {
        memcpy(mac, restore_mac, 6);
        reg_write(IGC_RAL0, (uint32_t)mac[0] | ((uint32_t)mac[1] << 8) | ((uint32_t)mac[2] << 16) | ((uint32_t)mac[3] << 24));
        reg_write(IGC_RAH0, (uint32_t)mac[4] | ((uint32_t)mac[5] << 8) | (1u << 31));
    } else if ((mac[0] == 0 && mac[1] == 0 && mac[2] == 0 && mac[3] == 0 && mac[4] == 0 && mac[5] == 0) ||
               (mac[0] & 1u)) {
        mac[0] = 0x52; mac[1] = 0x54; mac[2] = 0x00; mac[3] = 0x12; mac[4] = 0x25; mac[5] = 0x01;
        reg_write(IGC_RAL0, (uint32_t)mac[0] | ((uint32_t)mac[1] << 8) | ((uint32_t)mac[2] << 16) | ((uint32_t)mac[3] << 24));
        reg_write(IGC_RAH0, (uint32_t)mac[4] | ((uint32_t)mac[5] << 8) | (1u << 31));
    }

    memset(tx_ring, 0, sizeof(tx_ring));
    memset(rx_ring, 0, sizeof(rx_ring));
    for (unsigned i = 0; i < RING_COUNT; ++i) {
        tx_ring[i].addr = (uint64_t)(uintptr_t)tx_buf[i];
        tx_ring[i].status = IGC_TX_STAT_DD;
        rx_ring[i].addr = (uint64_t)(uintptr_t)rx_buf[i];
    }
    tx_tail = 0;
    rx_tail = 0;

    uint64_t rba = (uint64_t)(uintptr_t)rx_ring;
    uint64_t tba = (uint64_t)(uintptr_t)tx_ring;
    reg_write(IGC_RDBAL0, (uint32_t)rba);
    reg_write(IGC_RDBAH0, (uint32_t)(rba >> 32));
    reg_write(IGC_RDLEN0, (uint32_t)sizeof(rx_ring));
    reg_write(IGC_SRRCTL0, 2u); /* 2 KiB buffers */
    reg_write(IGC_RDH0, 0u);
    reg_write(IGC_RDT0, 0u); /* Tail = 0 until QUEUE_ENABLE is confirmed per Linux igc_main.c */
    reg_write(IGC_RXDCTL0, IGC_QUEUE_ENABLE);
    deadline = bare_time_us() + 50000u;
    while (!(reg_read(IGC_RXDCTL0) & IGC_QUEUE_ENABLE)) {
        if (bare_time_us() >= deadline) return false;
        cpu_pause();
    }

    reg_write(IGC_TDBAL0, (uint32_t)tba);
    reg_write(IGC_TDBAH0, (uint32_t)(tba >> 32));
    reg_write(IGC_TDLEN0, (uint32_t)sizeof(tx_ring));
    reg_write(IGC_TDH0, 0u);
    reg_write(IGC_TDT0, 0u);
    reg_write(IGC_TXDCTL0, IGC_QUEUE_ENABLE);
    deadline = bare_time_us() + 50000u;
    while (!(reg_read(IGC_TXDCTL0) & IGC_QUEUE_ENABLE)) {
        if (bare_time_us() >= deadline) return false;
        cpu_pause();
    }

    bare_pci_enable_dma(pci);
    reg_write(IGC_RCTL, IGC_RCTL_EN | IGC_RCTL_BAM | IGC_RCTL_SECRC);
    reg_write(IGC_TCTL, IGC_TCTL_EN | IGC_TCTL_PSP);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    reg_write(IGC_RDT0, RING_COUNT - 1u); /* Publish RX descriptors ONLY after queue & RCTL are active! */
    return true;
}

static int igc_send(void *opaque, const uint8_t *frame, int len_in)
{
    (void)opaque;
    if (!mmio_base || !frame || len_in <= 0 || (unsigned)len_in > MAX_FRAME) return 0;
    if (!(reg_read(IGC_STATUS) & IGC_STATUS_LU)) return 0;
    IgcTxDesc *d = &tx_ring[tx_tail];
    if (!(__atomic_load_n(&d->status, __ATOMIC_ACQUIRE) & IGC_TX_STAT_DD)) return 0;
    unsigned length = (unsigned)len_in;
    unsigned n = length < 60u ? 60u : length;
    memcpy(tx_buf[tx_tail], frame, length);
    if (n > length) memset(tx_buf[tx_tail] + length, 0, n - length);
    d->length = (uint16_t)n;
    d->cmd = IGC_TX_CMD_EOP | IGC_TX_CMD_IFCS | IGC_TX_CMD_RS;
    __atomic_store_n(&d->status, 0u, __ATOMIC_RELEASE);
    tx_tail = (tx_tail + 1u) % RING_COUNT;
    reg_write(IGC_TDT0, tx_tail);
    return 1;
}

static int igc_poll(void *opaque, uint8_t *frame, int cap_in)
{
    (void)opaque;
    if (!mmio_base || !frame || cap_in <= 0) return 0;
    IgcRxDesc *d = &rx_ring[rx_tail];
    const uint8_t st = __atomic_load_n(&d->status, __ATOMIC_ACQUIRE);
    if (!(st & IGC_RX_STAT_DD)) return 0;
    unsigned len = 0;
    if ((st & IGC_RX_STAT_EOP) && d->errors == 0 &&
        d->length > 0u && d->length <= BUF_BYTES && d->length <= (unsigned)cap_in) {
        len = d->length;
        memcpy(frame, rx_buf[rx_tail], len);
    }
    __atomic_store_n(&d->status, 0u, __ATOMIC_RELEASE);
    unsigned prev = rx_tail;
    rx_tail = (rx_tail + 1u) % RING_COUNT;
    reg_write(IGC_RDT0, prev);
    return (int)len;
}

uintptr_t bare_igc_base(BarePci pci, bool high_mmio)
{
    if (!is_igc_id(bare_pci_read(pci, 0)))
        return 0;
    return bare_pci_mmio(pci, 0x10, BARE_IGC_MMIO_BYTES, high_mmio);
}

static bool igc_mapping_valid(BarePci pci)
{
    return bare_igc_base(pci, saved_high_mmio) == mmio_base;
}

static bool igc_sleep_drain(void)
{
    reg_write(IGC_RCTL, 0u);
    reg_write(IGC_TCTL, 0u);
    return true;
}

static bool igc_sleep_stop(void)
{
    reg_write(IGC_IMC, 0xFFFFFFFFu);
    reg_write(IGC_RXDCTL0, 0u);
    reg_write(IGC_TXDCTL0, 0u);
    uint64_t deadline = bare_time_us() + 50000u;
    while ((reg_read(IGC_RXDCTL0) | reg_read(IGC_TXDCTL0)) & IGC_QUEUE_ENABLE) {
        if (bare_time_us() >= deadline) return false;
        cpu_pause();
    }
    return true;
}

static bool igc_sleep_restart(BarePci pci)
{
    uint8_t mac[6];
    return igc_init_hw(pci, mmio_base, mac, saved_mac);
}

static const BareEthernetSleepOps igc_sleep_ops = {
    .bar_offset = 0x10, .decode = 0x0002u,
    .mapping_valid = igc_mapping_valid, .drain = igc_sleep_drain,
    .stop = igc_sleep_stop, .restart = igc_sleep_restart,
};

bool bare_igc_attach(BarePci pci, NE2000State *card, bool high_mmio)
{
    uintptr_t base = bare_igc_base(pci, high_mmio);
    if (!base) return false;
    uint8_t mac[6];
    if (!igc_init_hw(pci, base, mac, NULL)) return false;
    saved_high_mmio = high_mmio;
    memcpy(saved_mac, mac, sizeof(saved_mac));
    const NE2000Host adapter = {.send = igc_send, .poll = igc_poll};
    ne2000_set_mac(card, mac);
    ne2000_set_host(&adapter);
    bare_ethernet_set_sleep_ops(pci, &igc_sleep_ops);
    bare_serial("Fenix86: Intel I225/I226 Ethernet attached\n");
    return true;
}
