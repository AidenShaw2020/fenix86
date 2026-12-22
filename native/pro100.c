/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ethernet.h"
#include "x86.h"
#include <stddef.h>
#include <string.h>

enum {
    IO_BAR = 0x14, PCI_IO = 1,
    SCB_STATE = 0, SCB_ACK = 1, SCB_CMD = 2, SCB_MASK = 3, SCB_PTR = 4,
    SCB_PORT = 8, SCB_EEPROM = 14, SCB_MDI = 16,
    CU_START = 0x10, CU_BASE = 0x60, CU_STATE = 0xc0,
    RU_START = 1, RU_ABORT = 4, RU_BASE = 6, RU_STATE = 0x3c,
    SELECTIVE_RESET = 2,
    CB_ADDRESS = 1, CB_CONFIGURE = 2, CB_TRANSMIT = 4, CB_FLEXIBLE = 8,
    END_OF_LIST = 0x8000, COMPLETE = 0x8000, SUCCESS = 0x2000,
    EE_SELECT = 2, EE_CLOCK = 1, EE_IN = 4, EE_OUT = 8,
    MDI_READ = 2u << 26, MDI_WRITE = 1u << 26, MDI_READY = 1u << 28,
    PHY_CONTROL = 0, PHY_STATUS = 1, PHY_LINK = 4,
    PHY_ISOLATE = 1u << 10, PHY_POWER_DOWN = 1u << 11,
    PHY_AUTONEG = 1u << 12, PHY_RESTART = 1u << 9,
    RX_COUNT = 32, RX_CAPACITY = 1536, MAX_FRAME = 1518, MIN_FRAME = 60,
};

typedef struct {
    uint16_t status, command;
    uint32_t next;
} Command;

typedef struct {
    Command header;
    uint32_t tbd;
    uint16_t count;
    uint8_t threshold, num_buffers;
    struct { uint32_t address; uint16_t length, last; } buffer;
    uint8_t data[RX_CAPACITY];
} TxFrame;

typedef struct {
    Command header;
    uint32_t rbd;
    uint16_t count, capacity;
    uint8_t data[RX_CAPACITY];
} RxFrame;

_Static_assert(offsetof(TxFrame, buffer) == 16 && offsetof(RxFrame, data) == 16,
               "Intel 8255x inline descriptor ABI");

static _Alignas(16) union {
    Command header;
    struct { Command header; uint8_t bytes[24]; } setup;
    TxFrame tx;
} work;
static _Alignas(16) RxFrame rx[RX_COUNT];
static uint16_t ports;
static uint8_t station[6];
static unsigned rx_next, phy_address;

static void delay_us(unsigned us)
{
    uint64_t deadline = bare_time_us() + us;
    while (bare_time_us() < deadline)
        cpu_pause();
}

static bool issue(uint8_t command, const void *address, unsigned timeout)
{
    uint64_t deadline = bare_time_us() + timeout;
    while (in8(ports + SCB_CMD)) {
        if (bare_time_us() >= deadline)
            return false;
        cpu_pause();
    }
    out32(ports + SCB_PTR, (uint32_t)(uintptr_t)address);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    out8(ports + SCB_CMD, command);
    return true;
}

static bool setup_command(unsigned opcode)
{
    work.header = (Command){.command = END_OF_LIST | opcode};
    if (!issue(CU_START, &work, 10000))
        return false;
    uint64_t deadline = bare_time_us() + 10000;
    do {
        uint16_t status = __atomic_load_n(&work.header.status, __ATOMIC_ACQUIRE);
        if ((status & COMPLETE) && !(in8(ports + SCB_STATE) & CU_STATE))
            return (status & SUCCESS) != 0;
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static bool eeprom_bit(bool bit)
{
    uint8_t control = EE_SELECT | (bit ? EE_IN : 0);
    out8(ports + SCB_EEPROM, control);
    delay_us(4);
    out8(ports + SCB_EEPROM, control | EE_CLOCK);
    delay_us(4);
    return (in8(ports + SCB_EEPROM) & EE_OUT) != 0;
}

static void eeprom_start(void)
{
    out8(ports + SCB_EEPROM, EE_SELECT);
    delay_us(4);
    eeprom_bit(true);
    eeprom_bit(true);
    eeprom_bit(false);
}

static unsigned eeprom_address_bits(void)
{
    unsigned bits = 0;
    eeprom_start();
    for (unsigned i = 1; i <= 8; ++i) {
        if (!eeprom_bit(false)) {
            bits = i;
            break;
        }
    }
    out8(ports + SCB_EEPROM, 0);
    delay_us(4);
    return bits;
}

static uint16_t eeprom_word(unsigned address, unsigned bits)
{
    eeprom_start();
    while (bits)
        eeprom_bit((address >> --bits) & 1);
    uint16_t word = 0;
    for (unsigned i = 0; i < 16; ++i)
        word = (word << 1) | eeprom_bit(false);
    out8(ports + SCB_EEPROM, 0);
    delay_us(4);
    return word;
}

static bool read_mac(uint8_t mac[6])
{
    unsigned bits = eeprom_address_bits();
    if (bits < 6)
        return false;
    uint8_t any = 0;
    for (unsigned i = 0; i < 3; ++i) {
        uint16_t part = eeprom_word(i, bits);
        mac[2 * i] = (uint8_t)part;
        mac[2 * i + 1] = (uint8_t)(part >> 8);
        any |= mac[2 * i] | mac[2 * i + 1];
    }
    return any && !(mac[0] & 1);
}

static bool mdi(unsigned address, unsigned reg, unsigned opcode, uint16_t *value)
{
    out32(ports + SCB_MDI, opcode | (address << 21) | (reg << 16) | *value);
    uint64_t deadline = bare_time_us() + 200;
    do {
        uint32_t result = in32(ports + SCB_MDI);
        if (result & MDI_READY) {
            *value = (uint16_t)result;
            return true;
        }
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static bool find_phy(void)
{
    for (unsigned i = 0; i < 32; ++i) {
        unsigned address = (i + 1) % 32;
        uint16_t status = 0;
        if (!mdi(address, PHY_STATUS, MDI_READ, &status) || !status || status == UINT16_MAX)
            continue;
        uint16_t control = 0;
        if (!mdi(address, PHY_CONTROL, MDI_READ, &control) || control == UINT16_MAX)
            continue;
        if (control & (PHY_POWER_DOWN | PHY_ISOLATE)) {
            control &= ~(PHY_POWER_DOWN | PHY_ISOLATE);
            if (control & PHY_AUTONEG)
                control |= PHY_RESTART;
            if (!mdi(address, PHY_CONTROL, MDI_WRITE, &control))
                continue;
        }
        phy_address = address;
        return true;
    }
    return false;
}

static int send_frame(void *ctx, const uint8_t *frame, int length)
{
    (void)ctx;
    if (length < 14 || length > MAX_FRAME || (in8(ports + SCB_STATE) & CU_STATE) ||
        !(__atomic_load_n(&work.header.status, __ATOMIC_ACQUIRE) & COMPLETE))
        return NE2000_TX_REJECTED;
    uint16_t status = 0;
    if (!mdi(phy_address, PHY_STATUS, MDI_READ, &status))
        return NE2000_TX_REJECTED;
    /* BMSR link status is latch-low. */
    if (!(status & PHY_LINK)) {
        status = 0;
        if (!mdi(phy_address, PHY_STATUS, MDI_READ, &status))
            return NE2000_TX_REJECTED;
        if (!(status & PHY_LINK))
            return NE2000_TX_NO_CARRIER;
    }
    work.tx.header = (Command){.command = END_OF_LIST | CB_TRANSMIT | CB_FLEXIBLE};
    work.tx.tbd = (uint32_t)(uintptr_t)&work.tx.buffer;
    work.tx.count = 0;
    work.tx.threshold = 0xe0;
    work.tx.num_buffers = 1;
    work.tx.buffer.address = (uint32_t)(uintptr_t)work.tx.data;
    work.tx.buffer.last = 1;
    memcpy(work.tx.data, frame, (size_t)length);
    if (length < MIN_FRAME) {
        memset(work.tx.data + length, 0, MIN_FRAME - (size_t)length);
        length = MIN_FRAME;
    }
    work.tx.buffer.length = (uint16_t)length;
    if (!issue(CU_START, &work, 100)) {
        work.tx.header.status = COMPLETE; /* The command was not submitted. */
        return NE2000_TX_REJECTED;
    }
    return NE2000_TX_ACCEPTED;
}

static bool arm_rx(void)
{
    /* The hardware stopped on the last buffer. Restart from idle once drained. */
    if (!issue(RU_ABORT, NULL, 100))
        return false;
    if (!issue(RU_START, rx, 100))
        return false;
    rx_next = 0;
    return true;
}

static int poll_frame(void *ctx, uint8_t *frame, int capacity)
{
    (void)ctx;
    if (rx_next == RX_COUNT && !arm_rx())
        return 0;
    RxFrame *entry = &rx[rx_next];
    uint16_t status = __atomic_load_n(&entry->header.status, __ATOMIC_ACQUIRE);
    if (!(status & COMPLETE))
        return 0;
    unsigned count = entry->count & 0x3fff;
    unsigned length = 0;
    if ((status & SUCCESS) && count >= 14 && count <= MAX_FRAME && (int)count <= capacity) {
        length = count;
        memcpy(frame, entry->data, length);
    }
    entry->count = 0;
    __atomic_store_n(&entry->header.status, 0, __ATOMIC_RELEASE);
    ++rx_next;
    return (int)length;
}

static uint16_t pro100_ports(BarePci pci)
{
    const uint32_t bar = bare_pci_read(pci, IO_BAR), base = bar & ~3u;
    return (bar & 1) && base && base <= 0xffc0 && !(base & 31) ? (uint16_t)base : 0;
}

static bool pro100_reset(void)
{
    /* Stop both engines before the full reset, then read back the idle state. */
    out8(ports + SCB_MASK, 1);
    out32(ports + SCB_PORT, SELECTIVE_RESET);
    (void)in8(ports + SCB_STATE);
    delay_us(100);
    out32(ports + SCB_PORT, 0);
    (void)in8(ports + SCB_STATE);
    delay_us(100);
    out8(ports + SCB_MASK, 1);
    out8(ports + SCB_ACK, 0xff);
    return !in8(ports + SCB_CMD) && !(in8(ports + SCB_STATE) & (CU_STATE | RU_STATE));
}

static bool pro100_initialize(BarePci pci, bool read_station)
{
    if (!pro100_reset() || (read_station && !read_mac(station)) || !find_phy())
        return false;
    bare_pci_enable_io_dma(pci);
    if (!issue(CU_BASE, NULL, 10000) || !issue(RU_BASE, NULL, 10000))
        goto fail;
    /* Intel SDM section 6.4.2: standard descriptors, MII, no RX FCS,
       padded TX, hardware duplex, broadcast and all multicast. */
    const uint8_t config[] = {
        0x16, 0x08, 0, 0, 0, 0, 0x32, 0x07, 0x01, 0, 0x2e,
        0, 0x60, 0, 0xf2, 0x48, 0, 0x40, 0xfa, 0x82, 0x3f, 0x0d
    };
    memset(&work, 0, sizeof(work));
    memcpy(work.setup.bytes, config, sizeof(config));
    if (!setup_command(CB_CONFIGURE))
        goto fail;
    memcpy(work.setup.bytes, station, sizeof(station));
    if (!setup_command(CB_ADDRESS))
        goto fail;

    memset(rx, 0, sizeof(rx));
    for (unsigned i = 0; i < RX_COUNT; ++i) {
        rx[i].header.command = i == RX_COUNT - 1 ? END_OF_LIST : 0;
        rx[i].header.next = (uint32_t)(uintptr_t)&rx[(i + 1) % RX_COUNT];
        rx[i].rbd = UINT32_MAX;
        rx[i].capacity = RX_CAPACITY;
    }
    rx_next = 0;
    if (!issue(RU_START, rx, 10000))
        goto fail;
    return true;

fail:
    pro100_reset();
    return false;
}

static bool pro100_mapping_valid(BarePci pci)
{
    return ports && pro100_ports(pci) == ports;
}

static bool pro100_sleep_drain(void)
{
    const uint64_t deadline = bare_time_us() + 20000;
    do {
        if ((__atomic_load_n(&work.header.status, __ATOMIC_ACQUIRE) & COMPLETE) &&
            !in8(ports + SCB_CMD) && !(in8(ports + SCB_STATE) & CU_STATE))
            return true;
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static bool pro100_sleep_restart(BarePci pci)
{
    return pro100_initialize(pci, false);
}

static const BareEthernetSleepOps pro100_sleep_ops = {
    .bar_offset = IO_BAR, .decode = PCI_IO,
    .mapping_valid = pro100_mapping_valid, .drain = pro100_sleep_drain,
    .stop = pro100_reset, .restart = pro100_sleep_restart,
};

bool bare_pro100_attach(BarePci pci, NE2000State *card)
{
    const uint32_t device = bare_pci_read(pci, 0);
    if ((device != UINT32_C(0x12298086) && device != UINT32_C(0x12098086) &&
         device != UINT32_C(0x24498086) && device != UINT32_C(0x10598086)) ||
        (uint64_t)(uintptr_t)&work + sizeof(work) > UINT64_C(0x100000000) ||
        (uint64_t)(uintptr_t)rx + sizeof(rx) > UINT64_C(0x100000000))
        return false;
    ports = pro100_ports(pci);
    if (!ports)
        return false;
    const uint16_t command = (uint16_t)bare_pci_read(pci, 4);
    bare_pci_set_command(pci, command | PCI_IO);
    if (!pro100_initialize(pci, true)) {
        bare_pci_set_command(pci, command);
        return false;
    }
    const NE2000Host adapter = {.send = send_frame, .poll = poll_frame};
    ne2000_set_mac(card, station);
    ne2000_set_host(&adapter);
    bare_ethernet_set_sleep_ops(pci, &pro100_sleep_ops);
    bare_serial("Fenix86: Intel PRO/100 Ethernet attached\n");
    return true;
}
