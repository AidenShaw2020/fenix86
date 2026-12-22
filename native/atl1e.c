/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ethernet.h"
#include "x86.h"
#include <string.h>

/* AR8121/AR8113/AR8114 share the L1E register and descriptor format. */
enum {
    MMIO_BAR = 0x10, PCI_MMIO = 2, PCI_BUS_MASTER = 4,
    TWSI_CONTROL = 0x218, TWSI_LOAD = 1 << 11, TWSI_PRESENT = 1 << 22,
    MASTER = 0x1400, CMB_TIMER = 0x140e, PHY_CONTROL = 0x140c, IDLE = 0x1410, MDIO = 0x1414,
    MAC_CONTROL = 0x1480, STATION_LOW = 0x1488, STATION_HIGH = 0x148c,
    MTU = 0x149c, WAKE_CONTROL = 0x14a0, LOAD_POINTERS = 0x1534,
    DESC_HIGH = 0x1540, RX_PAGE_BASE = 0x1544, TX_RING_BASE = 0x154c,
    RX_PAGE_SIZE = 0x1558, TX_RING_SIZE = 0x155c, TX_QUEUE = 0x1580,
    TX_THRESHOLD = 0x1584, RX_QUEUE = 0x15a0,
    DMA_CONTROL = 0x15c0, RX_COMPLETION_THRESHOLD = 0x15ca, RX_COMPLETION_TIMER = 0x15ce,
    TX_PRODUCER = 0x15f0, RX_PAGE_VALID = 0x15f4,
    INT_STATUS = 0x1600, INT_MASK = 0x1604, TX_CONSUMER = 0x1804,
    RX_COMPLETION_BASE = 0x1820,
    RESET = 1, PHY_POWER = 0x3c00, PHY_RELEASE = 1,
    MDIO_READ = 1 << 21, MDIO_PREAMBLE = 1 << 22, MDIO_START = 1 << 23, MDIO_BUSY = 1 << 27,
    PHY_BMSR = 1, PHY_LINK = 4, PHY_SPECIFIC_STATUS = 17, PHY_RESOLVED = 1 << 11,
    PHY_FULL_DUPLEX = 1 << 13, PHY_SPEED_MASK = 3 << 14, PHY_GIGABIT = 2 << 14,
    MAC_ENABLE = 3, MAC_FULL_DUPLEX = 1 << 5, MAC_CRC_PAD = 3 << 6,
    MAC_10_100 = 1 << 20, MAC_GIGABIT = 2 << 20, MAC_MULTICAST_BROADCAST = 3 << 25,
    DMA_TIMEOUT = 3 << 10, RX_ERRORS = 0x33f,
    TX_COUNT = 32, RX_BYTES = 8192, FRAME_MAX = 1518, FCS = 4, RX_ALIGN = 32,
    RX_ALLOCATION = RX_BYTES + 2048, /* The final record can cross the page boundary. */
};

typedef struct {
    uint64_t address;
    uint32_t length, flags;
} TxDescriptor;

typedef struct {
    uint16_t sequence, hash_low;
    uint32_t length;
    uint16_t flags, errors, hash_high, vlan;
} RxStatus;

_Static_assert(sizeof(TxDescriptor) == 16 && sizeof(RxStatus) == 16, "L1E DMA layout");
static _Alignas(32) TxDescriptor tx[TX_COUNT];
static _Alignas(32) uint8_t packets[TX_COUNT][1536];
static _Alignas(32) uint8_t pages[2][RX_ALLOCATION];
static _Alignas(32) uint32_t written[2];

static uintptr_t registers;
static unsigned producer, page, position;
static uint16_t sequence;
static uint32_t mac_low, mac_high, link_mac;
static uint64_t next_link_check;
static bool ready;

static uint32_t read32(unsigned offset)
{
    return *(volatile uint32_t *)(registers + offset);
}

static uint16_t read16(unsigned offset)
{
    return *(volatile uint16_t *)(registers + offset);
}

static void write32(unsigned offset, uint32_t value)
{
    *(volatile uint32_t *)(registers + offset) = value;
}

static void write16(unsigned offset, uint16_t value)
{
    *(volatile uint16_t *)(registers + offset) = value;
}

static void write8(unsigned offset, uint8_t value)
{
    *(volatile uint8_t *)(registers + offset) = value;
}

static void delay_us(unsigned us)
{
    const uint64_t limit = bare_time_us() + us;
    while (bare_time_us() < limit)
        cpu_pause();
}

static bool wait_clear(unsigned offset, uint32_t mask, unsigned us)
{
    const uint64_t limit = bare_time_us() + us;
    do {
        if (!(read32(offset) & mask))
            return true;
        cpu_pause();
    } while (bare_time_us() < limit);
    return false;
}

static bool mdio(unsigned reg, bool reading, uint16_t *value)
{
    write32(MDIO, MDIO_PREAMBLE | MDIO_START | reg << 16 | (reading ? MDIO_READ : *value));
    if (!wait_clear(MDIO, MDIO_START | MDIO_BUSY, 1000))
        return false;
    if (reading)
        *value = (uint16_t)read32(MDIO);
    return true;
}

static bool phy_start(void)
{
    write16(PHY_CONTROL, PHY_POWER);
    delay_us(1000);
    write16(PHY_CONTROL, PHY_POWER | PHY_RELEASE);
    delay_us(1000);

    /* Apply the analog calibration used by the L1E family. */
    static const uint16_t tuning[][2] = {
        {0x0b, 0xbc00}, {0x00, 0x02ef}, {0x12, 0x4c04}, {0x04, 0x8bbb}, {0x05, 0x2c46},
    };
    for (unsigned i = 0; i < sizeof(tuning) / sizeof(tuning[0]); ++i) {
        uint16_t index = tuning[i][0], data = tuning[i][1];
        if (!mdio(0x1d, false, &index) || !mdio(0x1e, false, &data))
            return false;
    }
    /* Restore automatic link negotiation. Leave the factory advertisements intact. */
    uint16_t control = 0x1200;
    return mdio(0, false, &control);
}

static bool reset_mac(void)
{
    write32(INT_MASK, 0);
    write32(MASTER, RESET);
    delay_us(1000);
    return wait_clear(MASTER, RESET, 10000) && wait_clear(IDLE, 0xff, 10000);
}

static bool start_queues(void)
{
    ready = false;
    link_mac = 0;
    if (!reset_mac())
        return false;
    write32(INT_MASK, 0);
    write32(INT_STATUS, 0x7fffffff);
    write32(WAKE_CONTROL, 0);
    write32(MAC_CONTROL, 0);
    write32(STATION_LOW, mac_low);
    write32(STATION_HIGH, mac_high);
    memset(tx, 0, sizeof(tx));
    written[0] = written[1] = 0;
    producer = page = position = sequence = 0;
    write32(DESC_HIGH, 0);
    write32(TX_RING_BASE, (uint32_t)(uintptr_t)tx);
    write32(TX_RING_SIZE, TX_COUNT);
    for (unsigned i = 0; i < 2; ++i) {
        write32(RX_PAGE_BASE + 4*i, (uint32_t)(uintptr_t)pages[i]);
        write32(RX_COMPLETION_BASE + 4*i, (uint32_t)(uintptr_t)&written[i]);
        write8(RX_PAGE_VALID + i, 1);
    }
    write32(RX_PAGE_SIZE, RX_BYTES);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    write32(LOAD_POINTERS, 1);
    write32(MTU, FRAME_MAX + FCS);
    write16(TX_THRESHOLD, (FRAME_MAX + FCS + 7) / 8);
    write16(RX_COMPLETION_THRESHOLD, 1);
    write16(RX_COMPLETION_TIMER, 4);
    write16(CMB_TIMER, 500);
    write16(TX_QUEUE + 2, 128);
    write16(TX_QUEUE, 0x65);
    write32(RX_QUEUE, (1u << 31) | (1u << 30));
    /* Use receive push completions and the PCIe minimum 128-byte DMA bursts. */
    write32(DMA_CONTROL, (1u << 21) | (4u << 16) | (15u << 11) | (1u << 10) | 4);
    next_link_check = 0;
    ready = true;
    return true;
}

/* Return -1 on a management error and 0 for absent or unresolved carrier. */
static int refresh_link(void)
{
    uint16_t status = 0, media = 0;
    if (!mdio(PHY_BMSR, true, &status) || !mdio(PHY_BMSR, true, &status) || status == UINT16_MAX)
        return -1;
    uint32_t mode = 0;
    if (status & PHY_LINK) {
        if (!mdio(PHY_SPECIFIC_STATUS, true, &media) || media == UINT16_MAX)
            return -1;
        if ((media & PHY_RESOLVED) && (media & PHY_SPEED_MASK) != PHY_SPEED_MASK) {
            mode = MAC_ENABLE | MAC_CRC_PAD | MAC_MULTICAST_BROADCAST | (7u << 10);
            mode |= (media & PHY_SPEED_MASK) == PHY_GIGABIT ? MAC_GIGABIT : MAC_10_100;
            if (media & PHY_FULL_DUPLEX)
                mode |= MAC_FULL_DUPLEX;
        }
    }
    if (link_mac != mode) {
        if (link_mac && mode)
            write32(MAC_CONTROL, 0);
        write32(MAC_CONTROL, mode);
        link_mac = mode;
    }
    return mode != 0;
}

static int send_frame(void *context, const uint8_t *frame, int length)
{
    (void)context;
    if (!ready || !frame || length < 14 || length > FRAME_MAX)
        return NE2000_TX_REJECTED;
    int carrier = refresh_link();
    if (carrier <= 0)
        return carrier == 0 ? NE2000_TX_NO_CARRIER : NE2000_TX_REJECTED;
    unsigned next = (producer + 1) % TX_COUNT;
    unsigned consumer = read16(TX_CONSUMER);
    if (consumer >= TX_COUNT || next == consumer)
        return NE2000_TX_REJECTED;

    memcpy(packets[producer], frame, (size_t)length);
    tx[producer] = (TxDescriptor){(uintptr_t)packets[producer], (uint32_t)length, 1};
    __atomic_thread_fence(__ATOMIC_RELEASE);
    producer = next;
    write16(TX_PRODUCER, (uint16_t)next);
    return NE2000_TX_ACCEPTED;
}

static int poll_frame(void *context, uint8_t *frame, int capacity)
{
    (void)context;
    if (!ready || !frame || capacity <= 0)
        return 0;
    if (read32(INT_STATUS) & DMA_TIMEOUT) {
        start_queues();
        return 0;
    }
    uint64_t now = bare_time_us();
    if (now >= next_link_check) {
        refresh_link();
        next_link_check = now + 100000;
    }
    for (unsigned budget = 0; budget < 8; ++budget) {
        unsigned end = __atomic_load_n(&written[page], __ATOMIC_ACQUIRE);
        if (position == end)
            return 0;
        if (end > RX_ALLOCATION || (end & (RX_ALIGN - 1)) || end < position + sizeof(RxStatus)) {
            start_queues();
            return 0;
        }
        RxStatus status;
        memcpy(&status, pages[page] + position, sizeof(status));
        unsigned bytes = (status.length >> 16) & 0x3fff;
        unsigned span = (sizeof(status) + bytes + RX_ALIGN - 1) & ~(RX_ALIGN - 1);
        if (status.sequence != sequence || span > end - position) {
            start_queues();
            return 0;
        }
        ++sequence;
        unsigned length = 0;
        if (!(status.errors & RX_ERRORS) && bytes >= 14 + FCS && bytes <= FRAME_MAX + FCS &&
            capacity >= (int)(bytes - FCS)) {
            length = bytes - FCS;
            memcpy(frame, pages[page] + position + sizeof(status), length);
        }
        position += span;
        if (position >= RX_BYTES) {
            __atomic_store_n(&written[page], 0, __ATOMIC_RELEASE);
            write8(RX_PAGE_VALID + page, 1);
            page ^= 1;
            position = 0;
        }
        if (length)
            return (int)length;
    }
    return 0;
}

uintptr_t bare_atl1e_base(BarePci pci)
{
    return bare_pci_read(pci, 0) == 0x10261969 ?
           bare_pci_mmio32(pci, MMIO_BAR, BARE_ATL1E_MMIO_BYTES) : 0;
}

static bool atl1e_mapping_valid(BarePci pci)
{
    return registers && bare_atl1e_base(pci) == registers;
}

static bool atl1e_sleep_drain(void)
{
    if (!ready)
        return false;
    const uint64_t deadline = bare_time_us() + 20000;
    do {
        if (read16(TX_CONSUMER) == producer)
            return true;
        cpu_pause();
    } while (bare_time_us() < deadline);
    bare_serial("Fenix86: Atheros L1E transmit did not drain\n");
    return false;
}

static bool atl1e_sleep_stop(void)
{
    ready = false;
    return reset_mac() && !(read32(MAC_CONTROL) & MAC_ENABLE);
}

static bool atl1e_sleep_restart(BarePci pci)
{
    /* Rebuild the DMA rings while PCI bus mastering is still disabled. */
    if (!phy_start() || !start_queues())
        return false;
    bare_pci_enable_dma(pci);
    const unsigned required = PCI_MMIO | PCI_BUS_MASTER;
    ready = (bare_pci_read(pci, 4) & required) == required;
    return ready;
}

static const BareEthernetSleepOps atl1e_sleep_ops = {
    .bar_offset = MMIO_BAR, .decode = PCI_MMIO,
    .mapping_valid = atl1e_mapping_valid, .drain = atl1e_sleep_drain,
    .stop = atl1e_sleep_stop, .restart = atl1e_sleep_restart,
};

bool bare_atl1e_attach(BarePci pci, NE2000State *card)
{
    if (!card)
        return false;
    uintptr_t base = bare_atl1e_base(pci);
    if (!base || (uint64_t)(uintptr_t)&written[1] > UINT32_MAX - sizeof(written[1]) + 1 ||
        (uint64_t)(uintptr_t)&pages[1][RX_ALLOCATION - 1] > UINT32_MAX ||
        (uint64_t)(uintptr_t)&packets[TX_COUNT - 1][1535] > UINT32_MAX ||
        (uint64_t)(uintptr_t)&tx[TX_COUNT - 1] > UINT32_MAX - sizeof(TxDescriptor) + 1)
        return false;

    const uint16_t command = (uint16_t)bare_pci_read(pci, 4);
    bare_pci_set_command(pci, (uint16_t)((command | PCI_MMIO) & ~PCI_BUS_MASTER));
    registers = base;
    mac_low = read32(STATION_LOW);
    mac_high = read32(STATION_HIGH) & 0xffff;
    if (!(mac_high | mac_low) || (mac_high & 0x100)) {
        uint32_t twsi = read32(TWSI_CONTROL);
        if (!(twsi & TWSI_PRESENT))
            goto fail;
        write32(TWSI_CONTROL, twsi | TWSI_LOAD);
        if (!wait_clear(TWSI_CONTROL, TWSI_LOAD, 100000))
            goto fail;
        mac_low = read32(STATION_LOW);
        mac_high = read32(STATION_HIGH) & 0xffff;
    }
    uint8_t mac[6] = {mac_high >> 8, mac_high, mac_low >> 24, mac_low >> 16, mac_low >> 8, mac_low};
    if ((mac[0] & 1) || !(mac_high | mac_low) || !phy_start() || !start_queues())
        goto fail;
    /* Enable PCI Bus Mastering only after MAC validation, PHY init, and DMA ring setup succeed. */
    bare_pci_enable_dma(pci);
    const NE2000Host adapter = {.send = send_frame, .poll = poll_frame};
    ne2000_set_mac(card, mac);
    ne2000_set_host(&adapter);
    bare_ethernet_set_sleep_ops(pci, &atl1e_sleep_ops);
    bare_serial("Fenix86: Atheros L1E Ethernet attached\n");
    return true;
fail:
    bare_pci_set_command(pci, command);
    registers = 0;
    return false;
}
