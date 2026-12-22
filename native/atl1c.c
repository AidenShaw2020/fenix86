/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Atheros AR8132 / L2C, PCI 1969:1062. One polled queue in each direction.
 * Register and descriptor reference: Linux drivers/net/ethernet/atheros/atl1c.
 * The L1E page RX format is not used by this controller. */
#include "ethernet.h"
#include "x86.h"
#include <string.h>

enum {
    BAR = 0x10, MEM = 2, MASTERING = 4,
    MASTER = 0x1400, PHY = 0x140c, IDLE = 0x1410, MDIO = 0x1414,
    MAC = 0x1480, ADDR_LO = 0x1488, ADDR_HI = 0x148c, MTU = 0x149c,
    WAKE = 0x14a0, LOAD = 0x1534, RX_HI = 0x1540, TX_HI = 0x1544,
    RX_FREE = 0x1550, FREE_SIZE = 0x1560, BUFFER_SIZE = 0x1564,
    RX_RETURN = 0x1568, RETURN_SIZE = 0x1578, TX_HIGH = 0x157c,
    TX_NORMAL = 0x1580, TX_SIZE = 0x1584, TXQ = 0x1590, RXQ = 0x15a0,
    DMA = 0x15c0, FREE_TAIL = 0x15e0, TX_TAIL = 0x15f2, TX_HEAD = 0x15f6,
    IRQ = 0x1600, MASK = 0x1604, CLOCK_GATE = 0x1814,
    TX_RUN = 1u << 5, RX_RUN = 1u << 31, MDIO_RUN = 1u << 23, MDIO_BUSY = 1u << 27,
    N = 64, BYTES = 1536, MAX_FRAME = 1518, FCS = 4,
};

typedef struct { uint16_t len, vlan; uint32_t flags; uint64_t address; } Tx;
typedef struct { uint32_t info, hash, tags, status; } Return;
_Static_assert(sizeof(Tx) == 16 && sizeof(Return) == 16, "L2C descriptor size");
static _Alignas(128) Tx tx[2][N];
static _Alignas(128) uint64_t free_rx[N];
static _Alignas(128) Return completed[N];
static _Alignas(128) uint8_t input[N][BYTES], output[N][BYTES];
static uintptr_t base;
static unsigned producer, rx_head, rx_tail;
static uint32_t station_lo, station_hi, link_mac;
static uint64_t check_link_at;
static bool ready, high_bar;
static uint32_t rd(unsigned reg) { return *(volatile uint32_t *)(base + reg); }
static void wr(unsigned reg, uint32_t value) { *(volatile uint32_t *)(base + reg) = value; }
static unsigned tx_head(void) { return *(volatile uint16_t *)(base + TX_HEAD); }

static void delay_us(unsigned us)
{
    uint64_t until = bare_time_us() + us;
    while (bare_time_us() < until) cpu_pause();
}

static bool wait_idle(unsigned reg, uint32_t bits, unsigned us)
{
    uint64_t until = bare_time_us() + us;
    do {
        if (!(rd(reg) & bits)) return true;
        cpu_pause();
    } while (bare_time_us() < until);
    return false;
}

static bool phy_reg(unsigned reg, bool read, uint16_t *value)
{
    if (!wait_idle(MDIO, MDIO_RUN | MDIO_BUSY, 2000)) return false;
    wr(MDIO, MDIO_RUN | (1u << 22) | (reg << 16) | (read ? (1u << 21) : *value));
    if (!wait_idle(MDIO, MDIO_RUN | MDIO_BUSY, 2000)) return false;
    if (read) *value = (uint16_t)rd(MDIO);
    return true;
}

static bool stop(void)
{
    ready = false;
    wr(MASK, 0);
    wr(RXQ, rd(RXQ) & ~RX_RUN);
    wr(TXQ, rd(TXQ) & ~TX_RUN);
    if (!wait_idle(IDLE, 12, 20000)) return false;
    wr(MAC, rd(MAC) & ~3u);
    return wait_idle(IDLE, 15, 20000);
}

static bool start_phy(void)
{
    uint32_t v = rd(PHY);
    v &= ~((1u << 17) | (1u << 14) | (1u << 13) | (3u << 10) | 0xa5u);
    wr(PHY, v | (1u << 12));
    (void)rd(PHY);
    delay_us(20);
    wr(PHY, v | (1u << 12) | 1);
    (void)rd(PHY);
    delay_us(1000);
    uint16_t id = 0, ctrl = 0x1200;
    return phy_reg(2, true, &id) && id && id != 0xffff && phy_reg(0, false, &ctrl);
}

static bool link_ready(void)
{
    uint64_t now = bare_time_us();
    if (now < check_link_at) return link_mac != 0;
    check_link_at = now + 100000;
    uint16_t state = 0, details = 0;
    uint32_t mode = 0;
    if (phy_reg(1, true, &state) && phy_reg(1, true, &state) && (state & 4) &&
        phy_reg(17, true, &details) && (details & 0x800) && !(details & 0x8000)) {
        /* Software speed control, 10/100, preamble, padding and CRC. */
        mode = (1u << 30) | (1u << 29) | (1u << 28) | (3u << 25) |
               (1u << 20) | (7u << 10) | 0xc3u;
        if (details & 0x2000) mode |= 1u << 5;
    }
    if (mode != link_mac) {
        wr(MAC, 0);
        wr(MAC, mode);
        link_mac = mode;
    }
    return mode != 0;
}

uintptr_t bare_atl1c_base(BarePci pci, bool high)
{
    return bare_pci_read(pci, 0) == 0x10621969 ?
           bare_pci_mmio(pci, BAR, BARE_ATL1C_MMIO_BYTES, high) : 0;
}

static bool mapping(BarePci pci)
{
    return base && bare_atl1c_base(pci, high_bar) == base;
}

#define DMA32(a) ((uint64_t)(uintptr_t)(a) <= UINT32_MAX - (sizeof(a) - 1))
static bool restart(BarePci pci)
{
    if (!mapping(pci) || (bare_pci_read(pci, 4) & (MEM | MASTERING)) != MEM ||
        !stop()) return false;
    uint32_t master = rd(MASTER) | (1u << 6);
    wr(MASTER, master | 1);
    (void)rd(MASTER);
    delay_us(10000);
    if (!wait_idle(MASTER, 1, 20000) || !wait_idle(IDLE, 15, 20000)) return false;
    wr(MASTER, master & ~1u);
    wr(MASK, 0);
    wr(IRQ, 0x7fffffffu);
    wr(CLOCK_GATE, 0);
    wr(WAKE, 0);
    wr(ADDR_LO, station_lo);
    wr(ADDR_HI, station_hi);
    if (!start_phy()) return false;

    memset(tx, 0, sizeof(tx));
    memset(completed, 0, sizeof(completed));
    for (unsigned i = 0; i < N; i++) free_rx[i] = (uintptr_t)input[i];
    producer = rx_head = 0;
    rx_tail = N - 1;
    link_mac = 0;
    check_link_at = 0;
    wr(MTU, MAX_FRAME + FCS);
    wr(RX_HI, 0);
    wr(TX_HI, 0);
    wr(TX_NORMAL, (uint32_t)(uintptr_t)tx[0]);
    wr(TX_HIGH, (uint32_t)(uintptr_t)tx[1]);
    wr(TX_SIZE, N);
    wr(RX_FREE, (uint32_t)(uintptr_t)free_rx);
    wr(RX_RETURN, (uint32_t)(uintptr_t)completed);
    wr(FREE_SIZE, N);
    wr(RETURN_SIZE, N);
    wr(BUFFER_SIZE, BYTES);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    wr(LOAD, 1);
    wr(FREE_TAIL, rx_tail);
    wr(DMA, (4u << 16) | (15u << 11) | (1u << 10) | 4u);
    if (rd(TX_NORMAL) != (uint32_t)(uintptr_t)tx[0] ||
        rd(RX_FREE) != (uint32_t)(uintptr_t)free_rx ||
        rd(RX_RETURN) != (uint32_t)(uintptr_t)completed) return false;
    bare_pci_enable_dma(pci);
    if ((bare_pci_read(pci, 4) & (MEM | MASTERING)) != (MEM | MASTERING))
        return false;
    wr(TXQ, (0x200u << 16) | 0xd5u | TX_RUN);
    wr(RXQ, (8u << 20) | RX_RUN);
    ready = true;
    (void)link_ready();
    return true;
}

static bool drain(void)
{
    if (!ready) return false;
    uint64_t until = bare_time_us() + 20000;
    do {
        if (tx_head() == producer) return true;
        cpu_pause();
    } while (bare_time_us() < until);
    return false;
}

static bool online(void)
{
    if (!ready) return false;
    if (rd(IRQ) & 0x600) {
        stop();
        return false;
    }
    return link_ready();
}

static int send_frame(void *context, const uint8_t *frame, int length)
{
    (void)context;
    if (!frame || length < 14 || (unsigned)length > MAX_FRAME || !online())
        return NE2000_TX_REJECTED;
    unsigned next = (producer + 1) % N, head = tx_head();
    if (head >= N || next == head) return NE2000_TX_REJECTED;
    memcpy(output[producer], frame, (size_t)length);
    tx[0][producer] = (Tx){(uint16_t)length, 0, 1u << 31, (uintptr_t)output[producer]};
    __atomic_thread_fence(__ATOMIC_RELEASE);
    producer = next;
    *(volatile uint16_t *)(base + TX_TAIL) = (uint16_t)producer;
    return NE2000_TX_ACCEPTED;
}

static int poll_frame(void *context, uint8_t *frame, int capacity)
{
    (void)context;
    if (!frame || capacity <= 0 || !online()) return 0;
    Return *r = &completed[rx_head];
    uint32_t status = __atomic_load_n(&r->status, __ATOMIC_ACQUIRE);
    if (!(status & (1u << 31))) return 0;
    unsigned index = r->info >> 20, count = (r->info >> 16) & 15;
    if (count != 1 || index != (rx_tail + 1) % N) {
        stop();
        return 0;
    }
    unsigned bytes = status & 0x3fff;
    int length = 0;
    if (!(status & ((1u << 20) | (1u << 30))) &&
        bytes >= 14 + FCS && bytes <= MAX_FRAME + FCS && bytes - FCS <= (unsigned)capacity) {
        length = (int)(bytes - FCS);
        memcpy(frame, input[index], (size_t)length);
    }
    __atomic_store_n(&r->status, 0, __ATOMIC_RELEASE);
    rx_head = (rx_head + 1) % N;
    rx_tail = index;
    wr(FREE_TAIL, rx_tail);
    return length;
}

static const BareEthernetSleepOps sleep_ops = {
    .bar_offset = BAR, .decode = MEM, .mapping_valid = mapping,
    .drain = drain, .stop = stop, .restart = restart,
};

bool bare_atl1c_attach(BarePci pci, NE2000State *card, bool high)
{
    uintptr_t port = bare_atl1c_base(pci, high);
    if (!card || !port || !DMA32(tx) || !DMA32(free_rx) ||
        !DMA32(completed) || !DMA32(input) || !DMA32(output)) return false;
    uint16_t cmd = (uint16_t)bare_pci_read(pci, 4);
    bare_pci_set_command(pci, (uint16_t)((cmd | MEM) & ~MASTERING));
    if ((bare_pci_read(pci, 4) & (MEM | MASTERING)) != MEM) {
        bare_pci_set_command(pci, cmd);
        return false;
    }
    base = port;
    high_bar = high;
    station_hi = rd(ADDR_HI) & 0xffff;
    station_lo = rd(ADDR_LO);
    uint8_t mac[6] = {station_hi >> 8, station_hi, station_lo >> 24,
                      station_lo >> 16, station_lo >> 8, station_lo};
    if ((mac[0] & 1) || !(station_hi | station_lo) || !restart(pci)) {
        bare_pci_set_command(pci, (uint16_t)(cmd & ~MASTERING));
        base = 0;
        return false;
    }
    const NE2000Host adapter = {.send = send_frame, .poll = poll_frame};
    ne2000_set_mac(card, mac);
    ne2000_set_host(&adapter);
    bare_ethernet_set_sleep_ops(pci, &sleep_ops);
    bare_serial("Fenix86: Atheros AR8132 Ethernet attached\n");
    return true;
}
