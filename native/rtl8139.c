/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ethernet.h"
#include "x86.h"
#include <string.h>

enum {
    CMD = 0x37, CAPR = 0x38, ISR = 0x3e, RX_BASE = 0x30, RX_CONFIG = 0x44,
    TX_CONFIG = 0x40, TX_STATUS = 0x10, TX_ADDRESS = 0x20, MEDIA_STATUS = 0x58, LINK_DOWN = 1u << 2,
    CPLUS_TX_POLL = 0xd9, CPLUS_COMMAND = 0xe0, CPLUS_RX_DESC = 0xe4, EARLY_TX = 0xec,
    CPLUS_DMA_ENABLE = 3, CPLUS_NORMAL_TX = 1u << 6, CPLUS_REVISION = 0x20,
    CPLUS_RX_ERROR = 1u << 20, CPLUS_RX_LENGTH = 0x1fff,
    RX_BYTES = 8192, TX_COUNT = 4, MAX_FRAME = 1518,
    DESC_RX_COUNT = 32, DESC_TX_COUNT = 16, DESC_RX_BYTES = 2048,
};
enum {
    DESC_OWN = UINT32_C(1) << 31, DESC_END = 1u << 30,
    DESC_FIRST = 1u << 29, DESC_LAST = 1u << 28,
};

static uint16_t ports;
static unsigned read_offset, tx_slot;
static _Alignas(256) uint8_t ring[RX_BYTES + 16 + 2048];
static _Alignas(16) uint8_t tx_data[TX_COUNT][1536];

typedef struct {
    uint32_t status, options, buffer_low, buffer_high;
} Descriptor;

_Static_assert(sizeof(Descriptor) == 16, "RTL8139C+ descriptor stride");
static _Alignas(256) Descriptor rx_desc[DESC_RX_COUNT], tx_desc[DESC_TX_COUNT];
static _Alignas(16) uint8_t desc_rx_data[DESC_RX_COUNT][DESC_RX_BYTES];
static _Alignas(16) uint8_t desc_tx_data[DESC_TX_COUNT][1536];
static unsigned rx_index, tx_index;

static bool reset_mac(void)
{
    out8(ports + CMD, 0x10);
    uint64_t until = bare_time_us() + 10000;
    while (in8(ports + CMD) & 0x10) {
        if (bare_time_us() >= until)
            return false;
        cpu_pause();
    }
    return true;
}

static unsigned prepare_frame(uint8_t *data, const uint8_t *frame, unsigned length)
{
    memcpy(data, frame, length);
    if (length < 60) {
        memset(data + length, 0, 60 - length);
        return 60;
    }
    return length;
}

static void start_rx(void)
{
    read_offset = 0;
    out32(ports + RX_BASE, (uint32_t)(uintptr_t)ring);
    out8(ports + CMD, 0x0c);
    /* 8 KiB ring with linear wrap padding, broadcast, multicast and own MAC. */
    out32(ports + RX_CONFIG, (7u << 13) | (7u << 8) | 0x8e);
    out16(ports + CAPR, 0xfff0);
    out16(ports + ISR, 0xffff);
}

static int send_frame(void *ctx, const uint8_t *frame, int length)
{
    (void)ctx;
    if (length < 14 || length > MAX_FRAME)
        return NE2000_TX_REJECTED;
    if (in8(ports + MEDIA_STATUS) & LINK_DOWN)
        return NE2000_TX_NO_CARRIER;
    unsigned offset = tx_slot * 4;
    if (!(in32(ports + TX_STATUS + offset) & (1u << 13)))
        return NE2000_TX_REJECTED;
    uint8_t *data = tx_data[tx_slot];
    length = (int)prepare_frame(data, frame, (unsigned)length);
    out32(ports + TX_ADDRESS + offset, (uint32_t)(uintptr_t)data);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    out32(ports + TX_STATUS + offset, (8u << 16) | (unsigned)length);
    tx_slot = (tx_slot + 1) % TX_COUNT;
    return NE2000_TX_ACCEPTED;
}

static int poll_frame(void *ctx, uint8_t *frame, int capacity)
{
    (void)ctx;
    uint16_t interrupts = in16(ports + ISR);
    if (interrupts & 0x50) {
        out8(ports + CMD, 4);
        start_rx();
        return 0;
    }
    if (in8(ports + CMD) & 1)
        return 0;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const uint8_t *packet = ring + read_offset;
    unsigned raw = packet[2] | (unsigned)packet[3] << 8;
    if (raw == 0xfff0)
        return 0;
    if (raw < 4 || raw > MAX_FRAME + 4) {
        out8(ports + CMD, 4);
        start_rx();
        return 0;
    }
    unsigned bytes = raw - 4;
    if ((packet[0] & 1) && bytes >= 14 && (int)bytes <= capacity)
        memcpy(frame, packet + 4, bytes);
    else
        bytes = 0;
    read_offset = ((read_offset + raw + 7) & ~3u) % RX_BYTES;
    out16(ports + CAPR, (uint16_t)(read_offset - 16));
    out16(ports + ISR, interrupts & 3);
    return (int)bytes;
}

static void refill_rx(unsigned index)
{
    Descriptor *entry = &rx_desc[index];
    entry->options = 0;
    entry->buffer_low = (uint32_t)(uintptr_t)desc_rx_data[index];
    entry->buffer_high = 0;
    const uint32_t end = index == DESC_RX_COUNT - 1 ? DESC_END : 0;
    __atomic_store_n(&entry->status, DESC_OWN | end | DESC_RX_BYTES, __ATOMIC_RELEASE);
}

static int send_cplus(void *ctx, const uint8_t *frame, int length)
{
    (void)ctx;
    if (length < 14 || length > MAX_FRAME)
        return NE2000_TX_REJECTED;
    if (in8(ports + MEDIA_STATUS) & LINK_DOWN)
        return NE2000_TX_NO_CARRIER;
    Descriptor *entry = &tx_desc[tx_index];
    if (__atomic_load_n(&entry->status, __ATOMIC_ACQUIRE) & DESC_OWN)
        return NE2000_TX_REJECTED;

    unsigned bytes = prepare_frame(desc_tx_data[tx_index], frame, (unsigned)length);
    entry->options = 0;
    const uint32_t end = tx_index == DESC_TX_COUNT - 1 ? DESC_END : 0;
    __atomic_store_n(&entry->status, DESC_OWN | end | DESC_FIRST | DESC_LAST | bytes, __ATOMIC_RELEASE);
    out8(ports + CPLUS_TX_POLL, CPLUS_NORMAL_TX);
    tx_index = (tx_index + 1) % DESC_TX_COUNT;
    return NE2000_TX_ACCEPTED;
}

static int poll_cplus(void *ctx, uint8_t *frame, int capacity)
{
    (void)ctx;
    const uint32_t status = __atomic_load_n(&rx_desc[rx_index].status, __ATOMIC_ACQUIRE);
    if (status & DESC_OWN)
        return 0;
    const unsigned raw = status & CPLUS_RX_LENGTH;
    int bytes = 0;
    /* The guest accepts whole Ethernet frames and generates its own FCS. */
    if ((status & (DESC_FIRST | DESC_LAST | CPLUS_RX_ERROR)) == (DESC_FIRST | DESC_LAST) &&
        raw >= 18 && raw <= MAX_FRAME + 4 && (int)raw - 4 <= capacity) {
        bytes = (int)raw - 4;
        memcpy(frame, desc_rx_data[rx_index], (size_t)bytes);
    }
    refill_rx(rx_index);
    rx_index = (rx_index + 1) % DESC_RX_COUNT;
    out16(ports + ISR, 0x0053); /* RX OK, error, descriptor unavailable, or FIFO overflow. */
    return bytes;
}

static bool start_cplus(void)
{
    const uint64_t limit = UINT64_C(0x100000000);
    if ((uint64_t)(uintptr_t)rx_desc + sizeof(rx_desc) > limit ||
        (uint64_t)(uintptr_t)tx_desc + sizeof(tx_desc) > limit ||
        (uint64_t)(uintptr_t)desc_rx_data + sizeof(desc_rx_data) > limit ||
        (uint64_t)(uintptr_t)desc_tx_data + sizeof(desc_tx_data) > limit)
        return false;

    rx_index = tx_index = 0;
    for (unsigned i = 0; i < DESC_RX_COUNT; ++i)
        refill_rx(i);
    for (unsigned i = 0; i < DESC_TX_COUNT; ++i)
        tx_desc[i] = (Descriptor){.status = i == DESC_TX_COUNT - 1 ? DESC_END : 0,
                                  .buffer_low = (uint32_t)(uintptr_t)desc_tx_data[i]};

    /* The C+ enable bits must be set before the descriptor base registers. */
    out16(ports + CPLUS_COMMAND, CPLUS_DMA_ENABLE);
    if ((in16(ports + CPLUS_COMMAND) & CPLUS_DMA_ENABLE) != CPLUS_DMA_ENABLE)
        return false;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    out32(ports + TX_ADDRESS + 4, 0);
    out32(ports + TX_ADDRESS, (uint32_t)(uintptr_t)tx_desc);
    out32(ports + CPLUS_RX_DESC + 4, 0);
    out32(ports + CPLUS_RX_DESC, (uint32_t)(uintptr_t)rx_desc);
    out8(ports + CMD, 0x0c);
    out32(ports + TX_CONFIG, (6u << 8) | (3u << 24));
    out32(ports + RX_CONFIG, (7u << 13) | (7u << 8) | 0x0e);
    out8(ports + EARLY_TX, 0x3f);
    out16(ports + ISR, 0xffff);
    return true;
}

static bool cplus;
static uint8_t resume_mac[6];

static uint16_t io_base(BarePci pci)
{
    const uint32_t bar = bare_pci_read(pci, 0x10);
    const uint32_t base = bar & ~3u;
    return (bar & 1) && base && base <= 0xff00 ? (uint16_t)base : 0;
}

static void init_filters(void)
{
    out16(ports + 0x3c, 0);
    out32(ports + 8, UINT32_MAX);
    out32(ports + 12, UINT32_MAX);
}

static bool initialize(BarePci pci, uint8_t mac[6], const uint8_t expected[6])
{
    const uint16_t command = (uint16_t)bare_pci_read(pci, 4);
    bare_pci_set_command(pci, (command | 1u) & ~4u);
    out8(ports + 0x52, 0);
    if (!reset_mac())
        return false;
    for (unsigned i = 0; i < 6; ++i)
        mac[i] = in8(ports + i);
    if ((mac[0] & 1) || !(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) ||
        (expected && memcmp(mac, expected, 6)))
        return false;
    init_filters();
    const bool revision_cplus = (bare_pci_read(pci, 8) & 255) == CPLUS_REVISION;
    const bool use_cplus = revision_cplus && (!expected || cplus) && start_cplus();
    if (expected && use_cplus != cplus)
        return false;
    if (!use_cplus) {
        if (revision_cplus && !expected) {
            if (!reset_mac())
                return false;
            out16(ports + CPLUS_COMMAND, 0);
            init_filters();
        }
        out8(ports + CMD, 0x0c);
        out32(ports + TX_CONFIG, (6u << 8) | (3u << 24));
        tx_slot = 0;
        start_rx();
    }
    cplus = use_cplus;
    bare_pci_enable_io_dma(pci);
    return true;
}

static bool rtl8139_mapping_valid(BarePci pci)
{
    return ports && io_base(pci) == ports;
}

static bool rtl8139_tx_finished(void)
{
    const unsigned count = cplus ? DESC_TX_COUNT : TX_COUNT;
    for (unsigned i = 0; i < count; ++i) {
        if (cplus ? (__atomic_load_n(&tx_desc[i].status, __ATOMIC_ACQUIRE) & DESC_OWN) != 0 :
                    !(in32(ports + TX_STATUS + i * 4) & (1u << 13)))
            return false;
    }
    return true;
}

static bool rtl8139_sleep_drain(void)
{
    const uint64_t deadline = bare_time_us() + 20000;
    do {
        if (rtl8139_tx_finished())
            return true;
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static bool rtl8139_sleep_stop(void)
{
    out16(ports + 0x3c, 0);
    out8(ports + CMD, 0);
    if (cplus)
        out16(ports + CPLUS_COMMAND, 0);
    out16(ports + ISR, 0xffff);
    return !(in8(ports + CMD) & 0x0c) &&
           (!cplus || !(in16(ports + CPLUS_COMMAND) & CPLUS_DMA_ENABLE));
}

static bool rtl8139_sleep_restart(BarePci pci)
{
    uint8_t mac[6];
    return initialize(pci, mac, resume_mac);
}

static const BareEthernetSleepOps rtl8139_sleep_ops = {
    .bar_offset = 0x10, .decode = 1u,
    .mapping_valid = rtl8139_mapping_valid, .drain = rtl8139_sleep_drain,
    .stop = rtl8139_sleep_stop, .restart = rtl8139_sleep_restart,
};

bool bare_rtl8139_attach(BarePci pci, NE2000State *card)
{
    if (bare_pci_read(pci, 0) != 0x813910ec ||
        ((uint64_t)(uintptr_t)tx_data + sizeof(tx_data) > UINT64_C(0x100000000)) ||
        ((uint64_t)(uintptr_t)ring + sizeof(ring) > UINT64_C(0x100000000)))
        return false;
    ports = io_base(pci);
    uint8_t mac[6];
    if (!ports || !initialize(pci, mac, NULL))
        return false;
    const NE2000Host adapter = {.send = cplus ? send_cplus : send_frame,
                                .poll = cplus ? poll_cplus : poll_frame};
    ne2000_set_mac(card, mac);
    ne2000_set_host(&adapter);
    memcpy(resume_mac, mac, sizeof(resume_mac));
    bare_ethernet_set_sleep_ops(pci, &rtl8139_sleep_ops);
    bare_serial(cplus ? "Fenix86: Realtek RTL8139 Ethernet attached via C+ descriptors\n" :
                       "Fenix86: Realtek RTL8139 Ethernet attached\n");
    return true;
}
