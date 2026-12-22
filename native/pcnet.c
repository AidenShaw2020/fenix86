/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ethernet.h"
#include "x86.h"
#include <stddef.h>
#include <string.h>

enum {
    IO_BAR = 0x10, PCI_IO = 1,
    RDP = 0x10, RAP = 0x12, RESET16 = 0x14, BDP = 0x16, RESET32 = 0x18,
    CSR_STATUS = 0, CSR_INIT_LOW = 1, CSR_INIT_HIGH = 2,
    BCR_LINK = 4, BCR_STYLE = 20,
    INIT = 1u << 0, START = 1u << 1, STOP = 1u << 2, DEMAND = 1u << 3,
    TX_ON = 1u << 4, RX_ON = 1u << 5,
    INIT_DONE = 1u << 8, DMA_ERROR = 1u << 11,
    LINK_SIGNAL = 1u << 6, LED_STATUS = 1u << 15,
    RING_ORDER = 4, RING = 1u << RING_ORDER, BUFFER_BYTES = 2048,
    MAX_FRAME = 1518, MIN_FRAME = 60, FCS_BYTES = 4,
};

#define OWN UINT32_C(0x80000000)
#define DESC_ERROR UINT32_C(0x40000000)
#define DESC_PACKET UINT32_C(0x03000000)

typedef struct {
    uint32_t address, control, result, reserved;
} PcnetDescriptor;

typedef struct {
    uint16_t mode;
    uint8_t rx_order, tx_order;
    uint8_t mac[6];
    uint16_t reserved;
    uint32_t multicast[2], rx_ring, tx_ring;
} PcnetInit;

_Static_assert(sizeof(PcnetDescriptor) == 16, "PCnet descriptor ABI");
_Static_assert(sizeof(PcnetInit) == 28 && offsetof(PcnetInit, rx_ring) == 20,
               "PCnet init block ABI");

static struct {
    _Alignas(16) PcnetInit config;
    _Alignas(16) PcnetDescriptor rx[RING], tx[RING];
    uint8_t rx_data[RING][BUFFER_BYTES], tx_data[RING][BUFFER_BYTES];
} dma;

static uint16_t ports;
static uint8_t station[6];
static unsigned rx_next, tx_next;

static uint16_t read_register(unsigned port, unsigned index)
{
    out16(ports + RAP, index);
    return in16(ports + port);
}

static void write_register(unsigned port, unsigned index, uint16_t value)
{
    out16(ports + RAP, index);
    out16(ports + port, value);
}

static uint32_t buffer_count(unsigned length)
{
    /* The low 12 bits hold the negated count and bits 12 through 15 are ones. */
    return (uint16_t)(0xf000u | (0x1000u - length));
}

static int send_frame(void *ctx, const uint8_t *frame, int length)
{
    (void)ctx;
    if (length < 14 || length > MAX_FRAME)
        return NE2000_TX_REJECTED;
    if (!(read_register(BDP, BCR_LINK) & LED_STATUS))
        return NE2000_TX_NO_CARRIER;
    unsigned slot = tx_next;
    PcnetDescriptor *desc = &dma.tx[slot];
    if (__atomic_load_n(&desc->control, __ATOMIC_ACQUIRE) & OWN)
        return NE2000_TX_REJECTED;
    uint8_t *buffer = dma.tx_data[slot];
    memcpy(buffer, frame, (size_t)length);
    if (length < MIN_FRAME) {
        memset(buffer + length, 0, MIN_FRAME - (size_t)length);
        length = MIN_FRAME;
    }
    desc->result = 0;
    __atomic_store_n(&desc->control, OWN | DESC_PACKET | buffer_count((unsigned)length),
                     __ATOMIC_RELEASE);
    tx_next = (slot + 1) % RING;
    write_register(RDP, CSR_STATUS, DEMAND);
    return NE2000_TX_ACCEPTED;
}

static int poll_frame(void *ctx, uint8_t *frame, int capacity)
{
    (void)ctx;
    unsigned slot = rx_next;
    PcnetDescriptor *desc = &dma.rx[slot];
    uint32_t control = __atomic_load_n(&desc->control, __ATOMIC_ACQUIRE);
    if (control & OWN)
        return 0;
    unsigned count = desc->result & 0xfff;
    unsigned length = 0;
    if ((control & (DESC_ERROR | DESC_PACKET)) == DESC_PACKET &&
        count >= 14 + FCS_BYTES && count <= MAX_FRAME + FCS_BYTES &&
        (int)(count - FCS_BYTES) <= capacity) {
        length = count - FCS_BYTES;
        memcpy(frame, dma.rx_data[slot], length);
    }
    desc->result = 0;
    __atomic_store_n(&desc->control, OWN | buffer_count(BUFFER_BYTES), __ATOMIC_RELEASE);
    rx_next = (slot + 1) % RING;
    return (int)length;
}

static uint16_t pcnet_ports(BarePci pci)
{
    const uint32_t bar = bare_pci_read(pci, IO_BAR), base = bar & ~3u;
    return (bar & 1) && base && base <= 0xffe0 && !(base & 31) ? (uint16_t)base : 0;
}

static bool pcnet_reset(void)
{
    /* Either firmware I/O mode is reset to the 16-bit register interface. */
    (void)in32(ports + RESET32);
    (void)in16(ports + RESET16);
    return read_register(RDP, CSR_STATUS) == STOP;
}

static bool pcnet_initialize(BarePci pci, bool read_station)
{
    if (!pcnet_reset())
        return false;

    memset(&dma, 0, sizeof(dma));
    if (read_station) {
        uint8_t nonzero = 0;
        for (unsigned i = 0; i < sizeof(station); ++i) {
            station[i] = in8(ports + i);
            nonzero |= station[i];
        }
        if (!nonzero || (station[0] & 1))
            return false;
    }
    write_register(BDP, BCR_STYLE, 2);
    if ((read_register(BDP, BCR_STYLE) & 0x01ff) != 0x0102)
        return false;
    uint16_t led = read_register(BDP, BCR_LINK);
    write_register(BDP, BCR_LINK, (led & 0x7e80) | LINK_SIGNAL);

    dma.config.rx_order = RING_ORDER << 4;
    dma.config.tx_order = RING_ORDER << 4;
    memcpy(dma.config.mac, station, sizeof(station));
    dma.config.multicast[0] = dma.config.multicast[1] = UINT32_MAX;
    dma.config.rx_ring = (uint32_t)(uintptr_t)dma.rx;
    dma.config.tx_ring = (uint32_t)(uintptr_t)dma.tx;
    for (unsigned i = 0; i < RING; ++i) {
        dma.rx[i].address = (uint32_t)(uintptr_t)dma.rx_data[i];
        dma.rx[i].control = OWN | buffer_count(BUFFER_BYTES);
        dma.tx[i].address = (uint32_t)(uintptr_t)dma.tx_data[i];
    }
    rx_next = tx_next = 0;

    uintptr_t address = (uintptr_t)&dma.config;
    write_register(RDP, CSR_INIT_LOW, (uint16_t)address);
    write_register(RDP, CSR_INIT_HIGH, (uint16_t)(address >> 16));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    bare_pci_enable_io_dma(pci);
    write_register(RDP, CSR_STATUS, INIT);
    uint64_t deadline = bare_time_us() + 10000;
    for (;;) {
        uint16_t status = read_register(RDP, CSR_STATUS);
        if ((status & DMA_ERROR) || bare_time_us() >= deadline) {
            write_register(RDP, CSR_STATUS, STOP);
            return false;
        }
        if (status & INIT_DONE)
            break;
        cpu_pause();
    }
    write_register(RDP, CSR_STATUS, START | INIT_DONE);
    const uint16_t state = read_register(RDP, CSR_STATUS);
    if ((state & (DMA_ERROR | STOP | TX_ON | RX_ON)) == (TX_ON | RX_ON))
        return true;
    write_register(RDP, CSR_STATUS, STOP);
    return false;
}

static bool pcnet_mapping_valid(BarePci pci)
{
    return ports && pcnet_ports(pci) == ports;
}

static bool pcnet_tx_idle(void)
{
    for (unsigned i = 0; i < RING; ++i)
        if (__atomic_load_n(&dma.tx[i].control, __ATOMIC_ACQUIRE) & OWN)
            return false;
    return true;
}

static bool pcnet_sleep_drain(void)
{
    const uint64_t deadline = bare_time_us() + 20000;
    do {
        if (pcnet_tx_idle())
            return true;
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static bool pcnet_sleep_stop(void)
{
    write_register(RDP, CSR_STATUS, STOP);
    const uint64_t deadline = bare_time_us() + 10000;
    do {
        const uint16_t status = read_register(RDP, CSR_STATUS);
        if (status != UINT16_MAX && (status & STOP))
            return pcnet_reset();
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static bool pcnet_sleep_restart(BarePci pci)
{
    return pcnet_initialize(pci, false);
}

static const BareEthernetSleepOps pcnet_sleep_ops = {
    .bar_offset = IO_BAR, .decode = PCI_IO,
    .mapping_valid = pcnet_mapping_valid, .drain = pcnet_sleep_drain,
    .stop = pcnet_sleep_stop, .restart = pcnet_sleep_restart,
};

bool bare_pcnet_attach(BarePci pci, NE2000State *card)
{
    if (bare_pci_read(pci, 0) != UINT32_C(0x20001022) ||
        (uint64_t)(uintptr_t)&dma + sizeof(dma) > UINT64_C(0x100000000))
        return false;
    ports = pcnet_ports(pci);
    if (!ports)
        return false;
    const uint16_t command = (uint16_t)bare_pci_read(pci, 4);
    bare_pci_set_command(pci, command | PCI_IO);
    if (!pcnet_initialize(pci, true)) {
        bare_pci_set_command(pci, command);
        return false;
    }
    const NE2000Host adapter = {.send = send_frame, .poll = poll_frame};
    ne2000_set_mac(card, station);
    ne2000_set_host(&adapter);
    bare_ethernet_set_sleep_ops(pci, &pcnet_sleep_ops);
    bare_serial("Fenix86: AMD PCnet Ethernet attached\n");
    return true;
}
