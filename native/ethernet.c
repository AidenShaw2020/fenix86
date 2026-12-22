/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ethernet.h"
#include "laptop/suspend.h"
#include "x86.h"
#include <string.h>

enum {
    CTRL = 0x0000, STATUS = 0x0008, EECD = 0x0010, MDIC = 0x0020, IMC = 0x00d8, RCTL = 0x0100,
    TCTL = 0x0400, TIPG = 0x0410, RDBAL = 0x2800, RDLEN = 0x2808,
    RDH = 0x2810, RDT = 0x2818, TDBAL = 0x3800, TDLEN = 0x3808,
    TDH = 0x3810, TDT = 0x3818, RFCTL = 0x5008, MTA = 0x5200, RAL = 0x5400, RAH = 0x5404,
    SRRCTL = 0x0c00c, RXDCTL = 0x0c028, TXDCTL = 0x0e028,
    I210_SRRCTL = 0x280c, I210_RXDCTL = 0x2828, TXDCTL_LOW_QUEUE0 = 0x3828,
    CTRL_EXT = 0x0018, EIMC = 0x1528, WUC = 0x5800, MRQC = 0x5818,
    SWSM = 0x5b50, DISCRETE_FWSM = 0x5b54, PCH_H2ME = 0x5b50, SW_FW_SYNC = 0x5b5c,
    PCH_EXTCNF = 0x0f00, PCH_IOSFPC = 0x0f28, PCH_PBECCSTS = 0x100c,
    PCH_RXCSUM = 0x5000, PCH_GCR = 0x5b00, PCH_FWSM = 0x5b54,
    PCH_CTRL_SWFLAG = 1u << 5, PCH_NO_SNOOP_MASK = 0x3f,
    PCH_TARC0 = 0x3840, PCH_TARC1 = 0x3940, PCH_TXDCTL1 = 0x3928,
    PCH_RX_EXTENDED = 1u << 15, PCH_RX_DISABLE_NFS_FILTERS = 3u << 6,
    PCH_FWSM_PHY_RESET_ALLOWED = 1u << 6, PCH_FWSM_ULP_ACTIVE = 1u << 10,
    PCH_FWSM_VALID = 1u << 15, PCH_H2ME_ULP = 1u << 11, PCH_H2ME_ENFORCE = 1u << 12,
    PCH_FORCE_SMBUS = 1u << 11, PCH_PHY_ADDRESS = 2,
    PCH_FEXTNVM = 0x0028, PCH_FEXTNVM3 = 0x003c, PCH_FEXTNVM7 = 0x00e4,
    PCH_EXTCNF_SIZE = 0x0f08, PCH_PHY_CTRL = 0x0f10,
    PCH_SW_PHY_CONFIG = 1u << 27, PCH_EXTENDED_CONFIG_LENGTH = 0xffu << 16,
    PCH_LAN_INIT_DONE = 1u << 9, PCH_PHY_RESET_ASSERTED = 1u << 10,
    PCH_HOST_WAKE_REG = 17, PCH_HOST_WAKE = 1u << 4,
    PCH_OEM_REG = 25,
    PCH_OEM_LPLU = 1u << 2, PCH_OEM_GBE_DISABLE = 1u << 6, PCH_OEM_RESTART = 1u << 10,
    PCH_PHY_CTRL_D0_LPLU = 1u << 1, PCH_PHY_CTRL_GBE_DISABLE = 1u << 6,
    PCH_PHY_CFG_DELAY_MASK = 15u << 22, PCH_PHY_CFG_DELAY_50MS = 2u << 22,
    PCH_LANPHYPC_OVERRIDE = 1u << 16, PCH_LANPHYPC_VALUE = 1u << 17,
    PCH_LANPHYPC_DONE = 1u << 2, PCH_DISABLE_SMB_PERST = 1u << 5,
    PCH_PAGE_PHY = 1, PCH_PAGE_SELECT = 31, PCH_PAGE_SHIFT = 5, MDIC_REG_SHIFT = 16,
    PCH_SMB_PAGE = 769, PCH_SMB_CTRL = 23, PCH_PHY_FORCE_SMBUS = 1u,
    PCH_PM_PAGE = 770, PCH_PM_CTRL = 17, PCH_PHY_K1_ENABLE = 1u << 14,
    PCH_ULP_PAGE = 779, PCH_ULP_CONFIG = 16, PCH_ULP_START = 1u,
    PCH_ULP_SLEEP_BITS = 0x1d74u, PCH_PHY_ID1 = 2, PCH_PHY_ID2 = 3,
    PCH_TX_WRITEBACK = (1u << 24) | (1u << 22) | (1u << 16) | 31u,
    PCH_IOSFPC_TX_FIX = 1u << 16,
    PCH_TARC_REQUEST_MASK = 3u << 28, PCH_TARC_TWO_REQUESTS = 2u << 28,
    PCH_ECC_ENABLE = 1u << 16, PCH_CTRL_MEMORY_ERROR_ENABLE = 1u << 19,
    CTRL_MASTER_DISABLE = 1u << 2, CTRL_RESET = 1u << 26,
    STATUS_MASTER_ACTIVE = 1u << 19, STATUS_RESET_DONE = 1u << 21,
    EECD_AUTO_READ = 1u << 9, CTRL_EXT_LINK_MODE = 3u << 22,
    I211_FW_ERROR_SHIFT = 19, I211_FW_ERROR_MASK = 0x3f,
    I211_FW_NO_MANAGEABILITY = 0x21,
    SWSM_SOFTWARE = 1u << 0, SWSM_FIRMWARE = 1u << 1,
    SYNC_PHY_SOFTWARE = 1u << 1, SYNC_PHY_FIRMWARE = 1u << 17,
    PCI_COMMAND_MEMORY = 1u << 1, PCI_COMMAND_MASTER = 1u << 2,
    MDIC_PHY_SHIFT = 21, MDIC_WRITE = 1u << 26, MDIC_READ = 2u << 26,
    MDIC_READY = 1u << 28, MDIC_ERROR = 1u << 30,
    BMCR_ISOLATE = 1u << 10, BMCR_POWER_DOWN = 1u << 11,
    BMCR_RESTART = 1u << 9, BMCR_AUTONEG = 1u << 12,
    QUEUE_ENABLE = 1u << 25, RX_ADV_ONE_BUFFER = 1u << 25,
    TX_ADV_DATA = (1u << 29) | (3u << 20), TX_END_FCS_REPORT = (1u << 24) | (1u << 25) | (1u << 27),
    ENGINE_ENABLE = 1u << 1,
    STATUS_LINK_UP = 1u << 1, RING = 16, CAPACITY = 2048, MAX_FRAME = 1518,
};

static const uint32_t RX_FRAME_ERRORS = UINT32_C(0x97000000);

typedef struct {
    uint64_t address;
    uint16_t length, checksum;
    uint8_t status, errors;
    uint16_t special;
} RxDescriptor;

typedef struct {
    uint64_t address;
    uint16_t length;
    uint8_t checksum_offset, command, status, checksum_start;
    uint16_t special;
} TxDescriptor;

_Static_assert(sizeof(RxDescriptor) == 16, "receive DMA ABI");
_Static_assert(sizeof(TxDescriptor) == 16, "transmit DMA ABI");

typedef union {
    struct { uint64_t packet, header; } read;
    struct { uint64_t info; uint32_t status_error; uint16_t length, vlan; } writeback;
} ExtendedRx;

typedef struct {
    uint64_t address;
    uint32_t command_length, payload_status;
} AdvancedTx;

_Static_assert(sizeof(ExtendedRx) == 16 && sizeof(AdvancedTx) == 16, "advanced DMA ABI");

/* PCI is configured by firmware. Keep DMA buffers in the reserved runtime image. */
static _Alignas(128) union { RxDescriptor legacy[RING]; ExtendedRx extended[RING]; } rx;
static _Alignas(128) union { TxDescriptor legacy[RING]; AdvancedTx advanced[RING]; } tx;
static _Alignas(16) uint8_t rx_data[RING][CAPACITY], tx_data[RING][CAPACITY];
static volatile uint32_t *mmio;
static unsigned rx_next, tx_next;
static bool advanced_tx, extended_rx;

#define REG(offset) mmio[(offset) / 4]

typedef enum {
    E1000_PCI, E1000_PCIE, E1000_82576, E1000_I210, E1000_I211, E1000_I219_SPT,
} E1000Hardware;

typedef struct {
    uint32_t pci_id;
    E1000Hardware hardware;
    const char *attached;
} E1000Model;

static const E1000Model *e1000_model(BarePci pci)
{
    static const E1000Model models[] = {
        {0x100c8086, E1000_PCI, "Fenix86: Intel 82544GC Ethernet attached\n"},
        {0x100e8086, E1000_PCI, "Fenix86: Intel 82540EM Ethernet attached\n"},
        {0x100f8086, E1000_PCI, "Fenix86: Intel 82545EM Ethernet attached\n"},
        {0x10c98086, E1000_82576, "Fenix86: Intel 82576 Ethernet attached\n"},
        {0x10d38086, E1000_PCIE, "Fenix86: Intel 82574L Ethernet attached\n"},
        {0x15338086, E1000_I210, "Fenix86: Intel I210 Ethernet attached\n"},
        {0x15398086, E1000_I211, "Fenix86: Intel I211 Ethernet attached\n"},
        {0x156f8086, E1000_I219_SPT, "Fenix86: Intel I219-LM Ethernet attached\n"},
        {0x15708086, E1000_I219_SPT, "Fenix86: Intel I219-V Ethernet attached\n"},
        {0x15b78086, E1000_I219_SPT, "Fenix86: Intel I219-LM Ethernet attached\n"},
        {0x15b88086, E1000_I219_SPT, "Fenix86: Intel I219-V Ethernet attached\n"},
        {0x15b98086, E1000_I219_SPT, "Fenix86: Intel I219-LM Ethernet attached\n"},
        {0x15d78086, E1000_I219_SPT, "Fenix86: Intel I219-LM Ethernet attached\n"},
        {0x15d88086, E1000_I219_SPT, "Fenix86: Intel I219-V Ethernet attached\n"},
        {0x15e38086, E1000_I219_SPT, "Fenix86: Intel I219-LM Ethernet attached\n"},
        {0x15d68086, E1000_I219_SPT, "Fenix86: Intel I219-V Ethernet attached\n"},
        {0x0d538086, E1000_I219_SPT, "Fenix86: Intel I219-LM Ethernet attached\n"},
        {0x0d558086, E1000_I219_SPT, "Fenix86: Intel I219-V Ethernet attached\n"},
    };
    uint32_t id = bare_pci_read(pci, 0);
    for (unsigned i = 0; i < sizeof(models) / sizeof(models[0]); ++i) {
        if (models[i].pci_id == id)
            return &models[i];
    }
    return NULL;
}

static bool discrete_i21x(const E1000Model *model)
{
    return model->hardware == E1000_I210 || model->hardware == E1000_I211;
}

static uintptr_t model_base(BarePci pci, const E1000Model *model, bool high_mmio)
{
    if (!model) return 0;
    return bare_pci_mmio(pci, 0x10, BARE_E1000_MMIO_BYTES,
                        high_mmio && discrete_i21x(model));
}

uintptr_t bare_e1000_base(BarePci pci, bool high_mmio)
{
    return model_base(pci, e1000_model(pci), high_mmio);
}

static void write_address(unsigned reg, uintptr_t address)
{
    REG(reg) = (uint32_t)address;
    REG(reg + 4) = (uint32_t)((uint64_t)address >> 32);
}

static int transmit(void *ctx, const uint8_t *frame, int length)
{
    (void)ctx;
    if (!frame || length < 14 || length > MAX_FRAME)
        return NE2000_TX_REJECTED;
    if (!(REG(STATUS) & STATUS_LINK_UP))
        return NE2000_TX_NO_CARRIER;
    unsigned i = tx_next;
    unsigned next = (i + 1) % RING;
    if (next == REG(TDH))
        return NE2000_TX_REJECTED;
    uint32_t status = advanced_tx ?
        __atomic_load_n(&tx.advanced[i].payload_status, __ATOMIC_ACQUIRE) :
        __atomic_load_n(&tx.legacy[i].status, __ATOMIC_ACQUIRE);
    if (!(status & 1))
        return NE2000_TX_REJECTED;

    memcpy(tx_data[i], frame, (size_t)length);
    if (advanced_tx) {
        tx.advanced[i].address = (uintptr_t)tx_data[i];
        tx.advanced[i].command_length = TX_ADV_DATA | TX_END_FCS_REPORT | (uint32_t)length;
        __atomic_store_n(&tx.advanced[i].payload_status, (uint32_t)length << 14, __ATOMIC_RELEASE);
    } else {
        tx.legacy[i].length = (uint16_t)length;
        tx.legacy[i].command = 0x0b; /* EOP, insert FCS, report status. */
        __atomic_store_n(&tx.legacy[i].status, 0, __ATOMIC_RELEASE);
    }
    tx_next = next;
    REG(TDT) = next;
    return NE2000_TX_ACCEPTED;
}

static int receive(void *ctx, uint8_t *frame, int capacity)
{
    (void)ctx;
    if (!frame || capacity <= 0)
        return 0;
    unsigned i = rx_next;
    uint32_t status = extended_rx ?
        __atomic_load_n(&rx.extended[i].writeback.status_error, __ATOMIC_ACQUIRE) :
        __atomic_load_n(&rx.legacy[i].status, __ATOMIC_ACQUIRE);
    if (!(status & 1))
        return 0;
    unsigned length = extended_rx ? rx.extended[i].writeback.length : rx.legacy[i].length;
    bool error = extended_rx ? (status & RX_FRAME_ERRORS) != 0 : rx.legacy[i].errors != 0;
    if ((status & 2) && !error && length >= 14 && length <= MAX_FRAME &&
        (int)length <= capacity)
        memcpy(frame, rx_data[i], length);
    else
        length = 0;
    if (extended_rx) {
        /* The writeback overwrites the buffer address and status. Rearm both. */
        rx.extended[i].read.packet = (uintptr_t)rx_data[i];
        rx.extended[i].read.header = 0;
        __atomic_thread_fence(__ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&rx.legacy[i].status, 0, __ATOMIC_RELEASE);
    }
    REG(RDT) = i;
    rx_next = (i + 1) % RING;
    return (int)length;
}

static bool mdic_access(unsigned phy, uint32_t command, uint16_t *data)
{
    REG(MDIC) = command | (phy << MDIC_PHY_SHIFT);
    uint64_t deadline = bare_time_us() + 10000;
    for (;;) {
        uint32_t result = REG(MDIC);
        if (result & MDIC_READY) {
            *data = (uint16_t)result;
            return !(result & MDIC_ERROR);
        }
        if (bare_time_us() >= deadline)
            return false;
        cpu_pause();
    }
}

static bool start_copper_link(unsigned phy)
{
    uint16_t control;
    if (!mdic_access(phy, MDIC_READ, &control))
        return false;
    control &= ~(BMCR_POWER_DOWN | BMCR_ISOLATE);
    return mdic_access(phy, MDIC_WRITE | control | BMCR_AUTONEG | BMCR_RESTART, &control);
}

static bool wait_register(unsigned reg, uint32_t mask, uint32_t value, uint64_t deadline)
{
    while ((REG(reg) & mask) != value) {
        if (bare_time_us() >= deadline) return false;
        cpu_pause();
    }
    return true;
}

/* SWSM.SMBI is acquired by reading it while it is clear. SWESMBI
 * protects accesses to the firmware synchronization register. */
static bool i210_lock_sync(uint64_t deadline)
{
    if (!wait_register(SWSM, SWSM_SOFTWARE, 0, deadline))
        return false;
    do {
        REG(SWSM) |= SWSM_FIRMWARE;
        if (REG(SWSM) & SWSM_FIRMWARE) return true;
        cpu_pause();
    } while (bare_time_us() < deadline);
    REG(SWSM) &= ~(SWSM_SOFTWARE | SWSM_FIRMWARE);
    return false;
}

static void i210_unlock_sync(void)
{
    REG(SWSM) &= ~(SWSM_SOFTWARE | SWSM_FIRMWARE);
}

static bool i210_start_copper_link(void)
{
    const uint64_t deadline = bare_time_us() + 20000;
    for (;;) {
        if (!i210_lock_sync(deadline)) return false;
        const uint32_t owners = REG(SW_FW_SYNC);
        if (!(owners & (SYNC_PHY_SOFTWARE | SYNC_PHY_FIRMWARE))) {
            REG(SW_FW_SYNC) = owners | SYNC_PHY_SOFTWARE;
            i210_unlock_sync();
            break;
        }
        i210_unlock_sync();
        if (bare_time_us() >= deadline) return false;
        cpu_pause();
    }
    const bool ready = start_copper_link(1);
    if (!i210_lock_sync(bare_time_us() + 20000)) return false;
    REG(SW_FW_SYNC) &= ~SYNC_PHY_SOFTWARE;
    i210_unlock_sync();
    return ready;
}

static bool i21x_reset(BarePci pci, uint16_t command, bool i211)
{
    REG(IMC) = UINT32_MAX;
    REG(EIMC) = UINT32_MAX;
    REG(CTRL) |= CTRL_MASTER_DISABLE;
    const bool drained = wait_register(STATUS, STATUS_MASTER_ACTIVE, 0,
                                       bare_time_us() + 20000);
    /* Keep DMA disabled until new rings are ready, including on failure. */
    bare_pci_set_command(pci, command & ~PCI_COMMAND_MASTER);
    if (!drained) return false;
    REG(CTRL) |= CTRL_RESET;
    const uint64_t settle = bare_time_us() + 3000;
    while (bare_time_us() < settle) cpu_pause();
    const uint64_t deadline = bare_time_us() + 20000;
    if (!wait_register(EECD, EECD_AUTO_READ, EECD_AUTO_READ, deadline) ||
        !wait_register(STATUS, STATUS_RESET_DONE, STATUS_RESET_DONE, deadline))
        return false;
    if (i211) {
        const unsigned status = (REG(DISCRETE_FWSM) >> I211_FW_ERROR_SHIFT) & I211_FW_ERROR_MASK;
        if (status && status != I211_FW_NO_MANAGEABILITY) {
            bare_serial("Fenix86: Intel I211 firmware reset reported an error\n");
            return false;
        }
    }
    return true;
}

static bool i219_lock_phy(void)
{
    const uint64_t deadline = bare_time_us() + 20000;
    if (!wait_register(PCH_EXTCNF, PCH_CTRL_SWFLAG, 0, deadline))
        return false;
    REG(PCH_EXTCNF) |= PCH_CTRL_SWFLAG;
    return wait_register(PCH_EXTCNF, PCH_CTRL_SWFLAG, PCH_CTRL_SWFLAG, deadline);
}

static bool i219_phy_software_owned(void)
{
    const uint32_t mask = PCH_FWSM_VALID | PCH_FWSM_PHY_RESET_ALLOWED;
    return (REG(PCH_FWSM) & mask) == PCH_FWSM_PHY_RESET_ALLOWED;
}

static bool i219_owned_mdic(unsigned phy, uint32_t command, uint16_t *value)
{
    return i219_phy_software_owned() && mdic_access(phy, command, value) &&
           i219_phy_software_owned();
}

static bool i219_phy_page(unsigned page)
{
    uint16_t ignored;
    return i219_owned_mdic(PCH_PAGE_PHY, MDIC_WRITE | (PCH_PAGE_SELECT << MDIC_REG_SHIFT) |
                       (page << PCH_PAGE_SHIFT), &ignored);
}

static bool i219_phy_read(unsigned reg, uint16_t *value)
{
    return i219_owned_mdic(PCH_PAGE_PHY, MDIC_READ | (reg << MDIC_REG_SHIFT), value);
}

static bool i219_phy_write(unsigned reg, uint16_t value)
{
    uint16_t ignored;
    return i219_owned_mdic(PCH_PAGE_PHY, MDIC_WRITE | (reg << MDIC_REG_SHIFT) | value, &ignored);
}

static void i219_delay(unsigned us)
{
    const uint64_t deadline = bare_time_us() + us;
    while (bare_time_us() < deadline) cpu_pause();
}

/* The caller holds SWFLAG and has checked the firmware's reset policy. */
static bool i219_cycle_lanphy(void)
{
    REG(PCH_FEXTNVM3) = (REG(PCH_FEXTNVM3) & ~PCH_PHY_CFG_DELAY_MASK) |
                       PCH_PHY_CFG_DELAY_50MS;
    const uint32_t control = REG(CTRL) & ~(PCH_LANPHYPC_OVERRIDE | PCH_LANPHYPC_VALUE);
    REG(CTRL) = control | PCH_LANPHYPC_OVERRIDE;
    (void)REG(STATUS); /* Flush the pin write before timing the pulse. */
    i219_delay(10);
    REG(CTRL) = control;
    (void)REG(STATUS);
    i219_delay(5000);
    if (!wait_register(CTRL_EXT, PCH_LANPHYPC_DONE, PCH_LANPHYPC_DONE, bare_time_us() + 110000))
        return false;
    i219_delay(30000);
    return i219_phy_software_owned();
}

static bool i219_restore_inband_phy(bool *switched)
{
    uint16_t smbus;
    if (!i219_phy_page(PCH_SMB_PAGE) || !i219_phy_read(PCH_SMB_CTRL, &smbus)) {
        if (!i219_phy_software_owned() || (REG(CTRL_EXT) & PCH_FORCE_SMBUS)) return false;
        REG(CTRL_EXT) |= PCH_FORCE_SMBUS;
        (void)REG(STATUS);
        i219_delay(50000);
        if (!i219_phy_software_owned() || !i219_phy_page(PCH_SMB_PAGE) ||
            !i219_phy_read(PCH_SMB_CTRL, &smbus))
            return false;
    }

    /* Switching the PHY transport can report an MDIC error for the handoff
     * write itself. Verify the transition by reading the bit in in-band mode. */
    if (smbus == UINT16_MAX || !i219_phy_software_owned()) return false;
    if (smbus & PCH_PHY_FORCE_SMBUS)
        (void)i219_phy_write(PCH_SMB_CTRL, smbus & ~PCH_PHY_FORCE_SMBUS);
    if (!i219_phy_software_owned()) return false;
    REG(CTRL_EXT) &= ~PCH_FORCE_SMBUS;
    *switched = true;
    (void)REG(STATUS);
    return i219_phy_page(PCH_SMB_PAGE) && i219_phy_read(PCH_SMB_CTRL, &smbus) &&
           !(smbus & PCH_PHY_FORCE_SMBUS);
}

static bool i219_clear_unmanaged_ulp(void)
{
    uint16_t power, sleep;
    if (!i219_phy_page(PCH_PM_PAGE) || !i219_phy_read(PCH_PM_CTRL, &power) ||
        power == UINT16_MAX || !i219_phy_write(PCH_PM_CTRL, power | PCH_PHY_K1_ENABLE) ||
        !i219_phy_page(PCH_ULP_PAGE) || !i219_phy_read(PCH_ULP_CONFIG, &sleep) ||
        sleep == UINT16_MAX)
        return false;

    sleep &= ~(PCH_ULP_SLEEP_BITS | PCH_ULP_START);
    if (!i219_phy_write(PCH_ULP_CONFIG, sleep) ||
        !i219_phy_write(PCH_ULP_CONFIG, sleep | PCH_ULP_START))
        return false;
    const uint64_t deadline = bare_time_us() + 50000;
    do {
        const uint32_t status = REG(PCH_FWSM);
        if ((status & (PCH_FWSM_VALID | PCH_FWSM_PHY_RESET_ALLOWED)) != PCH_FWSM_PHY_RESET_ALLOWED)
            return false;
        if (!(status & PCH_FWSM_ULP_ACTIVE))
            return true;
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static bool i219_phy_is_awake(void)
{
    uint16_t id1, id2, sleep;
    return !(REG(CTRL_EXT) & PCH_FORCE_SMBUS) && i219_phy_page(0) &&
           i219_owned_mdic(PCH_PHY_ADDRESS, MDIC_READ | (PCH_PHY_ID1 << MDIC_REG_SHIFT), &id1) &&
           i219_owned_mdic(PCH_PHY_ADDRESS, MDIC_READ | (PCH_PHY_ID2 << MDIC_REG_SHIFT), &id2) &&
           id1 && id1 != UINT16_MAX && id2 && id2 != UINT16_MAX &&
           i219_phy_page(PCH_ULP_PAGE) && i219_phy_read(PCH_ULP_CONFIG, &sleep) &&
           sleep != UINT16_MAX && !(sleep & PCH_ULP_SLEEP_BITS);
}

#define PCH_PHY_RESET (UINT32_C(1) << 31)

enum {
    PCH_STRAP = 0x000c, PCH_LEDCTL = 0x0e00,
    SPT_FLASH_CONTROL = 0xe004, SPT_FLASH_ADDRESS = 0xe008, SPT_FLASH_DATA = 0xe010,
    SPT_FLASH_DONE = 1u, SPT_FLASH_ERROR = 6u, SPT_FLASH_BUSY = 1u << 5,
    SPT_FLASH_VALID = 1u << 14, SPT_FLASH_GO = 1u << 16,
    SPT_FLASH_READ_DWORD = 3u << 24,
    SPT_NVM_SIGNATURE_DWORD = 0x24, SPT_NVM_SIGNATURE_MASK = 0xc000u,
    SPT_NVM_SIGNATURE_ACTIVE = 0x8000u, SPT_NVM_WORDS = 2048,
    PCH_INTERNAL_PAGE = 768, PCH_WAKE_PAGE = 800, PCH_DEBUG_ADDRESS = 16,
    PCH_SMB_ADDRESS_REG = 26, PCH_PHY_LED_REG = 30,
    PCH_WAKE_ACCESS_ENABLE = 1u << 2, PCH_MANAGEMENT_WAKE = 1u << 5,
    PCH_WAKE_ADDRESS_OPCODE = 0x11, PCH_WAKE_DATA_OPCODE = 0x12,
};

typedef struct {
    uint16_t data;
    uint16_t address;
} I219PhyConfigEntry;

typedef struct {
    unsigned count;
    I219PhyConfigEntry entries[255];
} I219PhyConfig;

/* This interface can initiate read cycles only. Other control bits and
 * the SPI data register are never written. SWFLAG is held by the caller. */
static bool i219_flash_read_dword(uint32_t address, uint32_t *value)
{
    const uint64_t idle_deadline = bare_time_us() + 2000;
    uint32_t status;
    do {
        if (!i219_phy_software_owned()) return false;
        status = REG(SPT_FLASH_CONTROL);
        if (!(status & SPT_FLASH_VALID)) return false;
        if (!(status & SPT_FLASH_BUSY)) break;
        cpu_pause();
    } while (bare_time_us() < idle_deadline);
    if ((status & SPT_FLASH_BUSY) || !i219_phy_software_owned()) return false;

    REG(SPT_FLASH_CONTROL) = SPT_FLASH_DONE | SPT_FLASH_ERROR;
    REG(SPT_FLASH_ADDRESS) = address;
    if (!i219_phy_software_owned()) return false;
    REG(SPT_FLASH_CONTROL) = SPT_FLASH_READ_DWORD | SPT_FLASH_GO;
    const uint64_t deadline = bare_time_us() + 2000;
    do {
        if (!i219_phy_software_owned()) return false;
        status = REG(SPT_FLASH_CONTROL);
        if (status & SPT_FLASH_ERROR) return false;
        if ((status & (SPT_FLASH_DONE | SPT_FLASH_BUSY)) == SPT_FLASH_DONE) {
            *value = REG(SPT_FLASH_DATA);
            return i219_phy_software_owned();
        }
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static bool i219_load_phy_config(I219PhyConfig *config)
{
    const uint32_t bank_bytes = (((REG(PCH_STRAP) >> 1) & 31u) + 1u) * 2048u;
    const unsigned start = 2 * ((REG(PCH_EXTCNF) >> 16) & 0xfffu);
    const unsigned count = (REG(PCH_EXTCNF_SIZE) & PCH_EXTENDED_CONFIG_LENGTH) >> 16;
    config->count = 0;
    if (!count) return true;
    const unsigned bank_words = bank_bytes / 2;
    const unsigned word_limit = bank_words < SPT_NVM_WORDS ? bank_words : SPT_NVM_WORDS;
    if (start >= word_limit || count > (word_limit - start) / 2)
        return false;

    uint32_t bank = 0;
    uint32_t signature;
    if (!i219_flash_read_dword(SPT_NVM_SIGNATURE_DWORD, &signature)) return false;
    if (((signature >> 16) & SPT_NVM_SIGNATURE_MASK) != SPT_NVM_SIGNATURE_ACTIVE) {
        bank = bank_bytes;
        if (!i219_flash_read_dword(bank + SPT_NVM_SIGNATURE_DWORD, &signature) ||
            ((signature >> 16) & SPT_NVM_SIGNATURE_MASK) != SPT_NVM_SIGNATURE_ACTIVE)
            return false;
    }

    /* Read and validate every pair before modifying the PHY. */
    for (unsigned index = 0; index < count; ++index) {
        uint32_t pair;
        if (!i219_flash_read_dword(bank + 2 * start + 4 * index, &pair)) return false;
        config->entries[index].data = (uint16_t)pair;
        config->entries[index].address = (uint16_t)(pair >> 16);
        if (config->entries[index].address > PCH_PAGE_SELECT) return false;
        if (config->entries[index].address == PCH_PAGE_SELECT && (pair & 31u))
            return false;
    }
    config->count = count;
    return true;
}

static bool i219_write_phy_wake(unsigned reg, uint16_t data)
{
    uint16_t original;
    if (!i219_phy_page(PCH_SMB_PAGE) || !i219_phy_read(PCH_HOST_WAKE_REG, &original) ||
        original == UINT16_MAX)
        return false;

    const uint16_t unlocked = (original | PCH_WAKE_ACCESS_ENABLE) &
                              ~(PCH_MANAGEMENT_WAKE | PCH_HOST_WAKE);
    const bool written = i219_phy_write(PCH_HOST_WAKE_REG, unlocked) && i219_phy_page(PCH_WAKE_PAGE) &&
                         i219_phy_write(PCH_WAKE_ADDRESS_OPCODE, reg) &&
                         i219_phy_write(PCH_WAKE_DATA_OPCODE, data);
    /* Try to restore the enable bits even when the data write failed.
     * Each MDIC call still checks that firmware has not taken ownership. */
    const bool restored = i219_phy_page(PCH_SMB_PAGE) && i219_phy_write(PCH_HOST_WAKE_REG, original);
    return written && restored;
}

static bool i219_apply_phy_config(const I219PhyConfig *config)
{
    if (!config->count) return true;
    uint16_t smbus;
    if (!i219_phy_page(0) || !i219_phy_read(PCH_SMB_ADDRESS_REG, &smbus) || smbus == UINT16_MAX)
        return false;

    const uint32_t strap = REG(PCH_STRAP);
    const unsigned frequency = (strap >> 12) & 3u;
    smbus = (smbus & ~0x7fu) | ((strap >> 17) & 0x7fu) | 0x280u;
    if (frequency) {
        const unsigned encoding = frequency - 1;
        smbus = (smbus & ~0x1100u) | ((encoding & 1u) << 8) | ((encoding & 2u) << 11);
    }
    if (!i219_phy_write(PCH_SMB_ADDRESS_REG, smbus) ||
        !i219_phy_write(PCH_PHY_LED_REG, (uint16_t)REG(PCH_LEDCTL)))
        return false;

    unsigned page = 0;
    for (unsigned index = 0; index < config->count; ++index) {
        const I219PhyConfigEntry entry = config->entries[index];
        const unsigned reg = entry.address & 31u;
        uint16_t ignored;
        if (entry.address == PCH_PAGE_SELECT) {
            page = entry.data >> PCH_PAGE_SHIFT;
        } else if (page == PCH_WAKE_PAGE) {
            if (!i219_write_phy_wake(reg, entry.data)) return false;
        } else if (page && page < PCH_INTERNAL_PAGE) {
            const unsigned offset = ((page << PCH_PAGE_SHIFT) | reg) & 63u;
            if (!i219_owned_mdic(PCH_PHY_ADDRESS,
                                 MDIC_WRITE | (PCH_DEBUG_ADDRESS << MDIC_REG_SHIFT) | offset, &ignored) ||
                !i219_owned_mdic(PCH_PHY_ADDRESS,
                                 MDIC_WRITE | ((PCH_DEBUG_ADDRESS + 1) << MDIC_REG_SHIFT) | entry.data, &ignored))
                return false;
        } else {
            const unsigned phy = page ? PCH_PAGE_PHY : PCH_PHY_ADDRESS;
            if (((reg > 15 || !page) && !i219_phy_page(page == PCH_INTERNAL_PAGE ? 0 : page)) ||
                !i219_owned_mdic(phy, MDIC_WRITE | (reg << MDIC_REG_SHIFT) | entry.data, &ignored))
                return false;
        }
    }
    return true;
}

static bool i219_apply_phy_oem(void)
{
    uint16_t oem;
    const uint32_t policy = REG(PCH_PHY_CTRL);
    /* The PHY exposes the logical internal page 768 as page 0 at address 1. */
    if (!i219_phy_page(0) || !i219_phy_read(PCH_OEM_REG, &oem) || oem == UINT16_MAX)
        return false;
    oem &= ~(PCH_OEM_LPLU | PCH_OEM_GBE_DISABLE);
    if (policy & PCH_PHY_CTRL_D0_LPLU) oem |= PCH_OEM_LPLU;
    if (policy & PCH_PHY_CTRL_GBE_DISABLE) oem |= PCH_OEM_GBE_DISABLE;
    return i219_phy_write(PCH_OEM_REG, oem | PCH_OEM_RESTART);
}

/* SWFLAG stays held while the PHY resets and firmware ownership is checked. */
static bool i219_reset_awakened_phy(bool software_config, const I219PhyConfig *config, bool *page_dirty)
{
    if (!i219_phy_software_owned()) return false;
    const uint32_t control = REG(CTRL) & ~(CTRL_RESET | PCH_PHY_RESET);
    const uint32_t flags = PCH_LAN_INIT_DONE | PCH_PHY_RESET_ASSERTED;
    REG(STATUS) &= ~flags;
    REG(CTRL) = control | PCH_PHY_RESET;
    (void)REG(STATUS);
    i219_delay(100);
    REG(CTRL) = control;
    (void)REG(STATUS);
    *page_dirty = false;
    i219_delay(10000);

    const uint64_t deadline = bare_time_us() + 50000;
    uint32_t status;
    do {
        if (!i219_phy_software_owned()) return false;
        status = REG(STATUS);
        if (status & PCH_LAN_INIT_DONE) break;
        cpu_pause();
    } while (bare_time_us() < deadline);
    if (!(status & PCH_LAN_INIT_DONE) || !i219_phy_software_owned()) return false;
    REG(STATUS) = status & ~flags;
    i219_delay(10000);

    uint16_t wake;
    *page_dirty = true;
    if (!i219_phy_page(PCH_SMB_PAGE) || !i219_phy_read(PCH_HOST_WAKE_REG, &wake) ||
        wake == UINT16_MAX || !i219_phy_write(PCH_HOST_WAKE_REG, wake & ~PCH_HOST_WAKE))
        return false;
    if (!i219_apply_phy_config(config) || (software_config && !i219_apply_phy_oem())) return false;
    i219_delay(50000);
    return i219_phy_is_awake();
}

static bool i219_exit_unmanaged_ulp(bool indicated)
{
    if (!i219_lock_phy())
        return false;
    const uint32_t ext = REG(CTRL_EXT);
    const uint32_t timing = REG(PCH_FEXTNVM3);
    bool switched = false;
    const bool accessible = !indicated && i219_phy_is_awake();
    const bool software_config = (REG(PCH_FEXTNVM) & PCH_SW_PHY_CONFIG) != 0;
    I219PhyConfig config = { .count = 0 };
    const bool config_ready = accessible || !software_config || i219_load_phy_config(&config);
    bool ready = accessible;
    bool page_dirty = true;
    if (!accessible && config_ready && i219_phy_software_owned() &&
        i219_cycle_lanphy() && i219_restore_inband_phy(&switched) && i219_clear_unmanaged_ulp()) {
        REG(PCH_FEXTNVM7) &= ~PCH_DISABLE_SMB_PERST;
        ready = i219_reset_awakened_phy(software_config, &config, &page_dirty);
    }
    /* Leave the page in its reset state before releasing the PHY semaphore. */
    const bool page_restored = !page_dirty || i219_phy_page(0);
    const bool complete = ready && page_restored && i219_phy_software_owned();
    if (!complete && config_ready && i219_phy_software_owned()) {
        /* Once the PHY may have switched channels, re-forcing the MAC to
         * SMBus would strand an in-band PHY. Keep the new transport. */
        if (!switched)
            REG(CTRL_EXT) = (REG(CTRL_EXT) & ~PCH_FORCE_SMBUS) | (ext & PCH_FORCE_SMBUS);
        REG(PCH_FEXTNVM3) = (REG(PCH_FEXTNVM3) & ~PCH_PHY_CFG_DELAY_MASK) |
                           (timing & PCH_PHY_CFG_DELAY_MASK);
    }
    REG(PCH_EXTCNF) &= ~PCH_CTRL_SWFLAG;
    return complete;
}

static bool i219_exit_phy_ulp(void)
{
    const uint32_t status = REG(PCH_FWSM);
    const bool indicated = (status & PCH_FWSM_ULP_ACTIVE) != 0;
    if (!(status & PCH_FWSM_VALID)) {
        if (!(status & PCH_FWSM_PHY_RESET_ALLOWED))
            return !indicated;
        return i219_exit_unmanaged_ulp(indicated);
    }
    if (!indicated) return true;

    const uint32_t request = REG(PCH_H2ME);
    if (request & PCH_H2ME_ENFORCE) return false;

    /* Only the management firmware can bring this PHY out of ULP.
     * Leave unrelated H2ME fields alone, including during timeout cleanup. */
    const uint32_t fields = PCH_H2ME_ULP | PCH_H2ME_ENFORCE;
    REG(PCH_H2ME) = (request & ~PCH_H2ME_ULP) | PCH_H2ME_ENFORCE;
    const bool ready = wait_register(PCH_FWSM, PCH_FWSM_VALID | PCH_FWSM_ULP_ACTIVE,
                                     PCH_FWSM_VALID, bare_time_us() + 2500000);
    REG(PCH_H2ME) = (REG(PCH_H2ME) & ~fields) | (ready ? 0u : (request & fields));
    return ready;
}

static bool i219_reset(BarePci pci, uint16_t command)
{
    REG(IMC) = UINT32_MAX;
    REG(RCTL) = 0;
    REG(TCTL) = 1u << 3; /* Pad short frames, transmitter disabled. */
    REG(CTRL) = (REG(CTRL) & ~(1u << 31)) | CTRL_MASTER_DISABLE;
    const uint64_t quiesce = bare_time_us() + 10000;
    const bool drained = wait_register(STATUS, STATUS_MASTER_ACTIVE, 0, quiesce);
    bare_pci_set_command(pci, command & ~PCI_COMMAND_MASTER);
    if (!drained) return false;
    while (bare_time_us() < quiesce) cpu_pause();
    if (!i219_lock_phy()) return false;
    /* Reset the MAC with the PHY left configured by firmware. Reset releases
     * SWFLAG. A read to flush the reset write can hang this PCH. */
    REG(CTRL) = (REG(CTRL) & ~(1u << 31)) | CTRL_RESET;
    const uint64_t settle = bare_time_us() + 20000;
    while (bare_time_us() < settle) cpu_pause();
    return wait_register(CTRL, CTRL_RESET, 0, bare_time_us() + 20000);
}

static bool i219_start_copper_link(void)
{
    if ((REG(PCH_FWSM) & PCH_FWSM_ULP_ACTIVE) || (REG(CTRL_EXT) & PCH_FORCE_SMBUS))
        return false;
    if (!i219_lock_phy()) return false;
    /* The PHY stays under firmware control when it denies a host reset. */
    const bool ready = !(REG(PCH_FWSM) & PCH_FWSM_PHY_RESET_ALLOWED) ||
                       start_copper_link(PCH_PHY_ADDRESS);
    REG(PCH_EXTCNF) &= ~PCH_CTRL_SWFLAG;
    return ready;
}

static void i219_configure_mac(void)
{
    REG(CTRL_EXT) |= (1u << 22) | (1u << 20) | (1u << 17);
    REG(PCH_PBECCSTS) |= PCH_ECC_ENABLE;
    REG(PCH_GCR) &= ~PCH_NO_SNOOP_MASK;
    REG(PCH_RXCSUM) = 0;
    REG(RFCTL) = PCH_RX_EXTENDED | PCH_RX_DISABLE_NFS_FILTERS;
    REG(MRQC) = 0;
    /* Sunrise Point workarounds for transmit corruption and stalls. */
    REG(PCH_IOSFPC) |= PCH_IOSFPC_TX_FIX;
    REG(PCH_TARC0) = (REG(PCH_TARC0) & ~PCH_TARC_REQUEST_MASK) |
                    PCH_TARC_TWO_REQUESTS | (3u << 23) | (3u << 26);
    REG(PCH_TARC1) |= (1u << 24) | (1u << 26) | (1u << 28) | (1u << 30);
    REG(TXDCTL_LOW_QUEUE0) = PCH_TX_WRITEBACK;
    REG(PCH_TXDCTL1) = PCH_TX_WRITEBACK;
}

static bool initialize(BarePci pci, uintptr_t base, const E1000Model *model, uint8_t mac[6],
                       const uint8_t expected_mac[6])
{
    mmio = (void *)base;
    const bool i21x = discrete_i21x(model);
    const bool i219 = model->hardware == E1000_I219_SPT;
    const bool delayed_dma = i21x || i219;
    const bool pcie = model->hardware != E1000_PCI;
    const unsigned rxdctl = i21x ? I210_RXDCTL : RXDCTL;
    const unsigned txdctl = i21x ? TXDCTL_LOW_QUEUE0 : TXDCTL;
    const unsigned srrctl = i21x ? I210_SRRCTL : SRRCTL;
    uint16_t command = 0;
    uint64_t deadline;
    if (delayed_dma) {
        const uint16_t original_command = (uint16_t)bare_pci_read(pci, 4);
        command = original_command | PCI_COMMAND_MEMORY;
        bare_pci_set_command(pci, command);
        if (i219 && !i219_exit_phy_ulp()) {
            bare_pci_set_command(pci, original_command);
            return false;
        }
        if (i219 ? !i219_reset(pci, command) :
                   (!i21x_reset(pci, command, model->hardware == E1000_I211) ||
                    (REG(CTRL_EXT) & CTRL_EXT_LINK_MODE)))
            return false;
    } else {
        if (!expected_mac)
            bare_pci_enable_dma(pci);
        REG(IMC) = UINT32_MAX;
        REG(CTRL) |= CTRL_RESET;
        if (!wait_register(CTRL, CTRL_RESET, 0, bare_time_us() + 10000))
            return false;
    }

    if (pcie && !delayed_dma) {
        deadline = bare_time_us() + 20000;
        while (!(REG(EECD) & (1u << 9)) && bare_time_us() < deadline)
            cpu_pause();
        /* Some 82576 implementations load RAR0 without reporting AUTO_RD.
         * The receive address still has to pass the validation below. */
        if (!(REG(EECD) & (1u << 9)) && model->hardware != E1000_82576)
            return false;
    }

    uint32_t low = REG(RAL), high = REG(RAH);
    if (!(high & (1u << 31)) || (low & 1) || !(low | (high & 0xffff)))
        return false;
    for (unsigned i = 0; i < 4; ++i)
        mac[i] = (uint8_t)(low >> (i * 8));
    mac[4] = (uint8_t)high;
    mac[5] = (uint8_t)(high >> 8);
    if (expected_mac && memcmp(mac, expected_mac, 6))
        return false;

    REG(IMC) = UINT32_MAX;
    REG(RCTL) = 0;
    REG(TCTL) = 0;
    advanced_tx = i21x || model->hardware == E1000_82576;
    extended_rx = advanced_tx || i219;
    if (advanced_tx) {
        REG(EIMC) = UINT32_MAX;
        REG(MRQC) = 0; /* No queue steering. */
        REG(rxdctl) = 0;
        REG(txdctl) = 0;
        REG(srrctl) = RX_ADV_ONE_BUFFER | (CAPACITY / 1024);
        if (i21x) REG(WUC) = 0;
    } else if (i219) {
        i219_configure_mac();
    } else if (pcie) {
        REG(RFCTL) &= ~PCH_RX_EXTENDED; /* Use legacy receive descriptors. */
    }
    uint32_t ctrl = (REG(CTRL) | (1u << 6) | (1u << 5)) & ~((1u << 30) | (3u << 11));
    if (expected_mac && pcie)
        ctrl &= ~CTRL_MASTER_DISABLE;
    if (i21x)
        ctrl &= ~(CTRL_MASTER_DISABLE | (1u << 5) | (1u << 7) |
                  (3u << 27)); /* Internal PHY resolves speed and duplex. */
    if (i219)
        ctrl = (ctrl | PCH_CTRL_MEMORY_ERROR_ENABLE) &
               ~(CTRL_MASTER_DISABLE | (1u << 3) | (1u << 5) | (1u << 31));
    REG(CTRL) = advanced_tx ? ctrl & ~(1u << 3) : ctrl;
    if (i219 && !i219_start_copper_link())
        return false;
    if (advanced_tx && !(i21x ? i210_start_copper_link() : start_copper_link(1)))
        return false;
    const unsigned mta_registers = i219 ? 32 : 128;
    for (unsigned i = 0; i < mta_registers; ++i)
        REG(MTA + i * 4) = 0;

    for (unsigned i = 0; i < RING; ++i) {
        if (extended_rx)
            rx.extended[i] = (ExtendedRx){.read.packet = (uintptr_t)rx_data[i]};
        else
            rx.legacy[i] = (RxDescriptor){.address = (uintptr_t)rx_data[i]};
        if (advanced_tx)
            tx.advanced[i] = (AdvancedTx){.payload_status = 1};
        else
            tx.legacy[i] = (TxDescriptor){.address = (uintptr_t)tx_data[i], .status = 1};
    }
    rx_next = tx_next = 0;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    write_address(RDBAL, (uintptr_t)&rx);
    REG(RDLEN) = sizeof(rx);
    REG(RDH) = 0;
    write_address(TDBAL, (uintptr_t)&tx);
    REG(TDLEN) = sizeof(tx);
    REG(TDH) = 0;
    REG(TDT) = 0;
    if (!advanced_tx)
        REG(TIPG) = (i219 ? 8u : 10u) | (8u << 10) | (6u << 20);
    if (delayed_dma)
        bare_pci_set_command(pci, command | PCI_COMMAND_MASTER);
    else if (expected_mac)
        bare_pci_enable_dma(pci);
    const uint32_t collision = i219 ? ((1u << 24) | (63u << 12)) : (64u << 12);
    REG(TCTL) = (1u << 1) | (1u << 3) | (15u << 4) | collision;
    if (advanced_tx) {
        REG(txdctl) = QUEUE_ENABLE;
        REG(rxdctl) = QUEUE_ENABLE | (1u << 16);
        deadline = bare_time_us() + 20000;
        if (!wait_register(txdctl, QUEUE_ENABLE, QUEUE_ENABLE, deadline) ||
            !wait_register(rxdctl, QUEUE_ENABLE, QUEUE_ENABLE, deadline)) {
            REG(rxdctl) = 0;
            REG(txdctl) = 0;
            REG(TCTL) = 0;
            if (i21x) bare_pci_set_command(pci, command & ~PCI_COMMAND_MASTER);
            return false;
        }
    }
    REG(RDT) = RING - 1;
    /* Check CRC, strip it from the received frame, accept broadcast and multicast. */
    REG(RCTL) = (1u << 26) | (1u << 15) | (1u << 4) | (1u << 1);
    return true;
}

static struct {
    BarePci device;
    const BareEthernetSleepOps *ops;
    uint32_t identity, bar, bar_high;
    uint16_t command;
    bool suspended;
} resume_nic;

void bare_ethernet_set_sleep_ops(BarePci device, const BareEthernetSleepOps *ops)
{
    resume_nic.device = device;
    resume_nic.identity = bare_pci_read(device, 0);
    resume_nic.ops = ops;
}

bool bare_s3_ethernet_ready(void)
{
    const BarePci device = resume_nic.device;
    const BareEthernetSleepOps *ops = resume_nic.ops;
    if (ops) {
        const uint16_t required = ops->decode | PCI_COMMAND_MASTER;
        if (bare_pci_read(device, 0) != resume_nic.identity || !ops->mapping_valid(device) ||
            (bare_pci_read(device, 4) & required) != required)
            return false;
    } else if (!bare_s3_xhci_network_ready()) {
        return false;
    }

    unsigned cursor = 0;
    BarePci nic;
    while (bare_pci_next(0x0200, &cursor, &nic)) {
        if ((!ops || nic.address != device.address) && (bare_pci_read(nic, 4) & PCI_COMMAND_MASTER))
            return false;
    }
    return true;
}

bool bare_s3_ethernet_suspend(void)
{
    if (!resume_nic.ops)
        return bare_s3_xhci_network_suspended();
    if (!bare_s3_ethernet_ready() || !resume_nic.ops->drain())
        return false;
    const BarePci device = resume_nic.device;
    const unsigned bar_offset = resume_nic.ops->bar_offset;
    resume_nic.bar = bare_pci_read(device, bar_offset);
    resume_nic.bar_high = bare_pci_read(device, bar_offset + 4);
    resume_nic.command = (uint16_t)bare_pci_read(device, 4);
    const bool stopped = resume_nic.ops->stop();
    bare_pci_set_command(device, resume_nic.command & ~PCI_COMMAND_MASTER);
    if (!stopped || (bare_pci_read(device, 4) & PCI_COMMAND_MASTER)) {
        bare_serial("Fenix86: S3 ethernet dma stop unconfirmed\n");
        bare_halt();
    }
    resume_nic.suspended = true;
    bare_serial("Fenix86: S3 ethernet dma stopped\n");
    return true;
}

/* A configured virtual NE2000 need not have a physical link. Check
 * PCI bus masters even when attachment failed. A USB NIC stops with
 * xHCI and must be checked again after the host controller stops. */
bool bare_s5_ethernet_suspend(bool *usb_network)
{
    *usb_network = false;
    if (resume_nic.ops)
        return bare_s3_ethernet_suspend();
    if (ne2000_host_attached()) {
        if (!bare_s3_ethernet_ready())
            return false;
        *usb_network = true;
        return true;
    }
    unsigned cursor = 0;
    BarePci nic;
    while (bare_pci_next(0x0200, &cursor, &nic))
        if (bare_pci_read(nic, 4) & PCI_COMMAND_MASTER)
            return false;
    return true;
}

void bare_s3_ethernet_resume(void)
{
    if (!resume_nic.suspended)
        return;
    resume_nic.suspended = false;
    const BarePci device = resume_nic.device;
    const BareEthernetSleepOps *ops = resume_nic.ops;
    if (bare_pci_read(device, 0) == resume_nic.identity) {
        const uint16_t command = resume_nic.command & ~PCI_COMMAND_MASTER;
        bare_pci_set_command(device, command & ~ops->decode);
        bare_pci_write(device, ops->bar_offset, resume_nic.bar);
        if ((resume_nic.bar & 7) == 4)
            bare_pci_write(device, ops->bar_offset + 4, resume_nic.bar_high);
        bare_pci_set_command(device, command);
        if ((bare_pci_read(device, 4) & (ops->decode | PCI_COMMAND_MASTER)) == ops->decode &&
            ops->mapping_valid(device) && ops->restart(device)) {
            bare_serial("Fenix86: S3 ethernet dma restored\n");
            return;
        }
        bare_pci_set_command(device, command);
        if (bare_pci_read(device, 4) & PCI_COMMAND_MASTER)
            bare_halt();
    }
    ne2000_set_host(NULL);
    resume_nic.ops = NULL;
    bare_serial("Fenix86: S3 ethernet restore unavailable\n");
}

static struct {
    uintptr_t base;
    const E1000Model *model;
    uint8_t mac[6];
    bool high_mmio;
} resume_intel;

static bool e1000_mapping_valid(BarePci device)
{
    return e1000_model(device) == resume_intel.model &&
           model_base(device, resume_intel.model, resume_intel.high_mmio) == resume_intel.base;
}

static bool e1000_sleep_drain(void)
{
    if (!wait_register(TDH, UINT32_MAX, tx_next, bare_time_us() + 10000))
        return false;
    if (resume_intel.model->hardware == E1000_PCI)
        return true;
    const uint32_t ctrl = REG(CTRL);
    REG(CTRL) = ctrl | CTRL_MASTER_DISABLE;
    if (wait_register(STATUS, STATUS_MASTER_ACTIVE, 0, bare_time_us() + 20000))
        return true;
    REG(CTRL) = ctrl;
    return false;
}

static bool e1000_sleep_stop(void)
{
    REG(IMC) = UINT32_MAX;
    if (discrete_i21x(resume_intel.model)) {
        /* GIO is idle. Stop queue zero before the PCI command disables DMA. */
        REG(EIMC) = UINT32_MAX;
        REG(I210_RXDCTL) &= ~QUEUE_ENABLE;
        REG(TXDCTL_LOW_QUEUE0) &= ~QUEUE_ENABLE;
        const uint64_t deadline = bare_time_us() + 20000;
        return wait_register(I210_RXDCTL, QUEUE_ENABLE, 0, deadline) &&
               wait_register(TXDCTL_LOW_QUEUE0, QUEUE_ENABLE, 0, deadline) &&
               !(REG(STATUS) & STATUS_MASTER_ACTIVE);
    }
    if (resume_intel.model->hardware == E1000_I219_SPT) {
        /* GIO master requests have drained. Stop both PCH engines before
         * the shared path removes PCI bus mastering. */
        REG(RCTL) = 0;
        REG(TCTL) = 1u << 3;
        return !((REG(RCTL) | REG(TCTL)) & ENGINE_ENABLE) &&
               !(REG(STATUS) & STATUS_MASTER_ACTIVE);
    }
    if (resume_intel.model->hardware != E1000_PCI) {
        /* 82574 can lose its PCIe link if RX is stopped during packet receive. */
        if (resume_intel.model->hardware == E1000_82576)
            REG(EIMC) = UINT32_MAX;
        return !(REG(STATUS) & STATUS_MASTER_ACTIVE);
    }
    REG(RCTL) &= ~ENGINE_ENABLE;
    REG(TCTL) &= ~ENGINE_ENABLE;
    (void)REG(STATUS);
    const uint64_t deadline = bare_time_us() + 10000;
    while (bare_time_us() < deadline)
        cpu_pause();
    return !((REG(RCTL) | REG(TCTL)) & ENGINE_ENABLE);
}

static bool e1000_sleep_restart(BarePci device)
{
    uint8_t mac[6];
    return initialize(device, resume_intel.base, resume_intel.model, mac, resume_intel.mac);
}

static const BareEthernetSleepOps e1000_sleep_ops = {
    .bar_offset = 0x10, .decode = PCI_COMMAND_MEMORY,
    .mapping_valid = e1000_mapping_valid, .drain = e1000_sleep_drain,
    .stop = e1000_sleep_stop, .restart = e1000_sleep_restart,
};

void bare_ethernet_bind(NE2000State *card, bool uefi)
{
    BarePci device;
    unsigned cursor = 0;
    while (bare_pci_next(0x0200, &cursor, &device)) {
        uint8_t mac[6];
        const E1000Model *model = e1000_model(device);
        uintptr_t base = model_base(device, model, uefi);
        if (base && initialize(device, base, model, mac, NULL)) {
            const NE2000Host adapter = {.send = transmit, .poll = receive};
            ne2000_set_mac(card, mac);
            ne2000_set_host(&adapter);
            if (model->hardware == E1000_PCI || model->hardware == E1000_PCIE ||
                model->hardware == E1000_82576 || model->hardware == E1000_I219_SPT || discrete_i21x(model)) {
                resume_intel.base = base;
                resume_intel.high_mmio = uefi;
                resume_intel.model = model;
                memcpy(resume_intel.mac, mac, sizeof(resume_intel.mac));
                bare_ethernet_set_sleep_ops(device, &e1000_sleep_ops);
            }
            bare_serial(model->attached);
            return;
        }
        if (bare_rtl8139_attach(device, card) || bare_rtl8168_attach(device, card, uefi) ||
            bare_igc_attach(device, card, uefi) || bare_rtl8125_attach(device, card, uefi) ||
            bare_tg3_attach(device, card, uefi) ||
            bare_pcnet_attach(device, card) || bare_pro100_attach(device, card) ||
            bare_atl1e_attach(device, card) || bare_atl1c_attach(device, card, uefi))
            return;
    }
    if (!bare_xhci_network_attach(card))
        bare_serial("Fenix86: supported Ethernet adapter unavailable\n");
}
