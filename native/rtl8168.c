/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ethernet.h"
#include "x86.h"
#include <string.h>

/* MAC/PHY profiles for RTL8111B, RTL8111CP, RTL8111C, RTL8111D, RTL8111E, RTL8111F, RTL8111G and RTL8111H.
 * Register layout and revision tuning reference: Linux r8169. */
enum {
    PCI_COMMAND = 4, PCI_MMIO = 2, PCI_BUS_MASTER = 4,
    MMIO_BAR = 0x18,
    MAC = 0, MULTICAST = 8, EEE_LED = 0x1b, TX_BASE = 0x20, CHIP_CMD = 0x37, TX_POLL = 0x38,
    INT_MASK = 0x3c, INT_STATUS = 0x3e, TX_CONFIG = 0x40, RX_CONFIG = 0x44,
    CONFIG_LOCK = 0x50, CONFIG1 = 0x52, CONFIG3 = 0x54, CONFIG4 = 0x55, CONFIG5 = 0x56,
    PHY_ACCESS = 0x60, CSI_DATA = 0x64, CSI_ACCESS = 0x68, PHY_STATUS = 0x6c,
    MAC_OCP = 0xb0, PHY_OCP = 0xb8, OCP_STD_BASE = 0xa400,
    ERI_DATA = 0x70, ERI_ACCESS = 0x74, EPHY_ACCESS = 0x80,
    DLL_POWER = 0xd0, MCU = 0xd3, MISC = 0xf0, DEBUG_REG = 0xd1, RX_LIMIT = 0xda, EFUSE_ACCESS = 0xdc,
    CPLUS_CMD = 0xe0, INT_COALESCE = 0xe2,
    RX_BASE = 0xe4, TX_PACKET_SIZE = 0xec,
    XID_EXACT = 0xfcf, XID_FAMILY = 0xfc8,
    PCI_STATUS_CAPS = 1u << 20, PCI_CAP_POINTER = 0x34, PCIE_CAP_ID = 0x10,
    PCIE_LINK_CONTROL = 0x10, PCIE_CLKREQ = 1u << 8,
    CFG1_SPEED_DOWN = 1u << 4, CFG3_BEACON = 1, CFG3_JUMBO = 1u << 2,
    CFG4_JUMBO = 1u << 1, DEBUG_FIX_NAK = 0x1e,
    RX_DMA_BURST = 7u << 8, RX_FIFO_THRESHOLD = 7u << 13,
    RX_128_INT = 1u << 15, RX_MULTIPLE = 1u << 14,
    TX_AUTO_FIFO = 1u << 7, TX_FIFO_RESET = 1u << 29, PWM_ENABLE = 1u << 22,
    SPI_ENABLE = 1u << 3, MCU_OOB = 1u << 7, PFM_ENABLE = 1u << 6,
    RXDV_GATE = 1u << 19, TX_FIFO_EMPTY = 1u << 11, MCU_FIFOS_EMPTY = (1u << 5) | (1u << 4),
    CSI_ASPM_CONFIG = 0x70c, CSI_ENABLE_BYTES = 0xf000,
    CMD_RESET = 0x10, CMD_RX_TX = 0x0c, PHY_LINK = 2, TX_POLL_NORMAL = 0x40,
    PHY_CONTROL = 0, PHY_ADVERTISE = 4, PHY_GIGABIT = 9, PHY_PAGE = 31,
    PHY_RESET = 0x8000, PHY_AUTONEG = 0x1000, PHY_RESTART = 0x0200,
    PHY_ADV_10_100 = 0x01e1, PHY_ADV_1000_FULL = 0x0200,
    RX_COUNT = 32, TX_COUNT = 16, RX_BYTES = 2048, MAX_FRAME = 1518, MIN_FRAME = 14, FCS = 4,
};

enum {
    DESC_END = 1u << 30, DESC_FIRST = 1u << 29, DESC_LAST = 1u << 28,
    RX_ERRORS = 15u << 19, RX_LENGTH = 0x3fff,
};

#define DESC_OWN UINT32_C(0x80000000)
#define PHY_BUSY UINT32_C(0x80000000)
#define VENDOR_DEVICE UINT32_C(0x816810ec)

typedef struct {
    uint32_t status, options, address, address_high;
} Descriptor;

_Static_assert(sizeof(Descriptor) == 16, "RTL8168 descriptor stride");
static _Alignas(256) Descriptor rx[RX_COUNT], tx[TX_COUNT];
static _Alignas(16) uint8_t rx_data[RX_COUNT][RX_BYTES], tx_data[TX_COUNT][1536];
static uintptr_t registers;
static unsigned rx_index, tx_index;
static bool attached;
static bool ocp_phy, ocp_mcu;
static unsigned ocp_base;

static uint8_t read8(unsigned offset)
{
    return *(volatile uint8_t *)(registers + offset);
}

static uint32_t read32(unsigned offset)
{
    return *(volatile uint32_t *)(registers + offset);
}

static void write8(unsigned offset, uint8_t value)
{
    *(volatile uint8_t *)(registers + offset) = value;
}

static void write16(unsigned offset, uint16_t value)
{
    *(volatile uint16_t *)(registers + offset) = value;
}

static void write32(unsigned offset, uint32_t value)
{
    *(volatile uint32_t *)(registers + offset) = value;
}

static bool reset_mac(void)
{
    write8(CHIP_CMD, CMD_RESET);
    const uint64_t deadline = bare_time_us() + 20000;
    while (read8(CHIP_CMD) & CMD_RESET) {
        if (bare_time_us() >= deadline) return false;
        cpu_pause();
    }
    return true;
}

static bool wait_management(unsigned port, bool ready, uint32_t *value)
{
    const uint64_t deadline = bare_time_us() + 2500;
    do {
        *value = read32(port);
        if (*value != UINT32_MAX && !!(*value & PHY_BUSY) == ready) return true;
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static bool ocp_access(unsigned port, unsigned address, bool write, uint16_t *value)
{
    if (address > 0xfffe || (address & 1)) return false;
    write32(port, (address << 15) | (write ? PHY_BUSY | *value : 0));
    uint32_t status;
    if (port == PHY_OCP) {
        if (!wait_management(port, !write, &status)) return false;
    } else {
        if (write) return true;
        status = read32(port);
        if (status == UINT32_MAX) return false;
    }
    if (!write) *value = (uint16_t)status;
    return true;
}

static bool phy_access(unsigned port, unsigned reg, bool write, uint16_t *value)
{
    if (port == PHY_ACCESS && ocp_phy) {
        if (reg == PHY_PAGE) {
            if (write) {
                if (*value > 0xfff) return false;
                ocp_base = *value || ocp_mcu ? (unsigned)*value << 4 : OCP_STD_BASE;
            } else {
                *value = !ocp_mcu && ocp_base == OCP_STD_BASE ? 0 : ocp_base >> 4;
            }
            return true;
        }
        if (!ocp_mcu && reg > 31) return false;
        const unsigned offset = ocp_mcu ? reg : 2 * reg;
        const unsigned adjust = !ocp_mcu && ocp_base != OCP_STD_BASE ? 32 : 0;
        if (ocp_base + offset < adjust) return false;
        return ocp_access(ocp_mcu ? MAC_OCP : PHY_OCP, ocp_base + offset - adjust, write, value);
    }
    write32(port, (write ? PHY_BUSY | *value : 0) | (reg << 16));
    uint32_t state;
    if (!wait_management(port, !write, &state)) return false;
    if (!write) *value = (uint16_t)state;
    /* Leave the PHY management interface idle between accesses. */
    const uint64_t delay = bare_time_us() + 20;
    while (bare_time_us() < delay) cpu_pause();
    return true;
}

static bool phy_write(unsigned reg, uint16_t value)
{
    return phy_access(PHY_ACCESS, reg, true, &value);
}

static bool phy_modify(unsigned reg, uint16_t clear, uint16_t set)
{
    uint16_t value;
    return phy_access(PHY_ACCESS, reg, false, &value) && phy_write(reg, (value & ~clear) | set);
}

static bool phy_set(unsigned reg, uint16_t bits)
{
    return phy_modify(reg, 0, bits);
}

typedef struct { uint8_t reg; uint16_t value; } PhySetting;
typedef struct { uint8_t reg; uint16_t clear, set; } EphySetting;

enum {
    OLD_RX_FIFO = 1u << 0,
    SPEED_DOWN_AND_CLKREQ = 1u << 1,
    PHY_FIX_COMMON = 1u << 2,
    PHY_FIX_REG16 = 1u << 3,
    PHY_D25 = 1u << 4,
    PHY_D26 = 1u << 5,
    PHY_E = 1u << 6,
    AUTO_FIFO = 1u << 7,
    PHY_F = 1u << 8,
    PHY_G = 1u << 9,
    PHY_H = 1u << 10,
};

typedef struct {
    uint16_t xid, mask;
    const PhySetting *phy;
    unsigned phy_count;
    const EphySetting *ephy;
    unsigned ephy_count;
    uint16_t flags;
    uint8_t debug;
    const char *message;
} Revision;

static const PhySetting phy_b[] = {{PHY_PAGE, 1}, {0x10, 0xf41b}};
static const PhySetting phy_cp18[] = {{0x1d, 0x0f00}, {PHY_PAGE, 2}, {0x0c, 0x1ec8}};
static const PhySetting phy_cp23_24[] = {{PHY_PAGE, 1}, {0x1d, 0x3d98}, {PHY_PAGE, 0}};
static const PhySetting phy_c19[] = {
    {PHY_PAGE, 1}, {0x12, 0x2300},
    {PHY_PAGE, 2}, {0x00, 0x88d4}, {0x01, 0x82b1}, {0x03, 0x7002},
    {0x08, 0x9e30}, {0x09, 0x01f0}, {0x0a, 0x5500}, {0x0c, 0x00c8},
    {PHY_PAGE, 3}, {0x12, 0xc096}, {0x16, 0x000a},
    {PHY_PAGE, 0}, {0x09, 0x2000}, {0x09, 0x0000},
};
static const PhySetting phy_c20[] = {
    {PHY_PAGE, 1}, {0x12, 0x2300}, {0x03, 0x802f}, {0x02, 0x4f02},
    {0x01, 0x0409}, {0x00, 0xf099}, {0x04, 0x9800}, {0x04, 0x9000}, {0x1d, 0x3d98},
    {PHY_PAGE, 2}, {0x0c, 0x7eb8}, {0x06, 0x0761},
    {PHY_PAGE, 3}, {0x16, 0x0f0a}, {PHY_PAGE, 0},
};
static const PhySetting phy_c21_22[] = {
    {PHY_PAGE, 1}, {0x12, 0x2300}, {0x1d, 0x3d98},
    {PHY_PAGE, 2}, {0x0c, 0x7eb8}, {0x06, 0x5461},
    {PHY_PAGE, 3}, {0x16, 0x0f0a}, {PHY_PAGE, 0},
};

static const PhySetting phy_d[] = {
    {PHY_PAGE, 1}, {0x06, 0x4064}, {0x07, 0x2863}, {0x08, 0x059c}, {0x09, 0x26b4},
    {0x0a, 0x6a19}, {0x0b, 0xdcc8}, {0x10, 0xf06d}, {0x14, 0x7f68},
    {0x18, 0x7fd9}, {0x1c, 0xf0ff}, {0x1d, 0x3d9c},
    {PHY_PAGE, 3}, {0x12, 0xf49f}, {0x13, 0x070b}, {0x1a, 0x05ad}, {0x14, 0x94c0},
    {PHY_PAGE, 2}, {0x06, 0x5561}, {PHY_PAGE, 5}, {0x05, 0x8332}, {0x06, 0x5561},
    {PHY_PAGE, 1}, {0x17, 0x0cc0}, {PHY_PAGE, 0}, {0x0d, 0xf880},
};

static const EphySetting ephy_cp18[] = {
    {1, 0, 0x0001}, {2, 0x0800, 0x1000}, {3, 0, 0x0042},
    {6, 0x0080, 0}, {7, 0, 0x2000},
};
static const EphySetting ephy_c19[] = {
    {2, 0x0800, 0x1000}, {3, 0, 0x0002}, {6, 0x0080, 0},
};
static const EphySetting ephy_c20_21[] = {{1, 0, 0x0001}, {3, 0x0400, 0x0020}};

static const EphySetting ephy_e[] = {
    {0, 0x0200, 0x0100}, {0, 0, 0x0004}, {6, 2, 1}, {6, 0, 0x0030},
    {7, 0, 0x2000}, {0, 0, 0x0020}, {3, 0x5800, 0x2000}, {3, 0, 1},
    {1, 0x0800, 0x1000}, {7, 0, 0x4000}, {0x1e, 0, 0x2000},
    {0x19, 0xffff, 0xfe6c}, {0x0a, 0, 0x0040},
};
static const EphySetting ephy_e_vl[] = {
    {9, 0, 0x0080}, {0x19, 0, 0x0224}, {0, 0, 4}, {0x0c, 0x3df0, 0x0200},
};

static const EphySetting ephy_f[] = {
    {6, 0x00c0, 0x0020}, {8, 1, 2}, {9, 0, 0x0080},
    {0x19, 0, 0x0224}, {0, 0, 8}, {0x0c, 0x3df0, 0x0200},
};

static const EphySetting ephy_g40[] = {{0, 8, 0}, {0x0c, 0x3ff0, 0x0820},
                                      {0x1e, 0, 1}, {0x19, 0x8000, 0}};
static const EphySetting ephy_g42[] = {{0, 8, 0}, {0x0c, 0x3ff0, 0x0820},
    {0x19, 0xffff, 0x7c00}, {0x1e, 0xffff, 0x20eb}, {0x0d, 0xffff, 0x1666},
    {0, 0xffff, 0x10a3}, {6, 0xffff, 0xf050}, {4, 0, 0x10}, {0x1d, 0x4000, 0}};
static const EphySetting ephy_h46[] = {{0x1e, 0x0800, 1}, {0x1d, 0, 0x0800},
    {5, 0xffff, 0x2089}, {6, 0xffff, 0x5881}, {4, 0xffff, 0x854a}, {1, 0xffff, 0x068b}};

static const char name_g[] = "Fenix86: Realtek RTL8111G/8168G Ethernet attached\n";
static const char name_h[] = "Fenix86: Realtek RTL8111H/8168H Ethernet attached\n";
extern const uint8_t bare_rtl8168g_2[], bare_rtl8168g_2_end[];
extern const uint8_t bare_rtl8168g_3[], bare_rtl8168g_3_end[];
extern const uint8_t bare_rtl8168h_2[], bare_rtl8168h_2_end[];

static const char name_b[] = "Fenix86: Realtek RTL8111B/8168B Ethernet attached\n";
static const char name_c[] = "Fenix86: Realtek RTL8111C/8168C Ethernet attached\n";
static const char name_cp[] = "Fenix86: Realtek RTL8111CP/8168CP Ethernet attached\n";
static const char name_d[] = "Fenix86: Realtek RTL8111D/8168D Ethernet attached\n";

static const char name_e[] = "Fenix86: Realtek RTL8111E/8168E Ethernet attached\n";
static const char name_f[] = "Fenix86: Realtek RTL8111F/8168F Ethernet attached\n";
extern const uint8_t bare_rtl8168f_1[], bare_rtl8168f_1_end[];
extern const uint8_t bare_rtl8168f_2[], bare_rtl8168f_2_end[];

extern const uint8_t bare_rtl8168e_1[], bare_rtl8168e_1_end[];
extern const uint8_t bare_rtl8168e_2[], bare_rtl8168e_2_end[];
extern const uint8_t bare_rtl8168e_3[], bare_rtl8168e_3_end[];

extern const uint8_t bare_rtl8168d_1[], bare_rtl8168d_1_end[];
extern const uint8_t bare_rtl8168d_2[], bare_rtl8168d_2_end[];

/* Exact steppings precede the fallback for their XID family. */
#define SEQUENCE(a) a, sizeof(a) / sizeof((a)[0])
static const Revision revisions[] = {
    {0x4c0, XID_EXACT, NULL, 0, SEQUENCE(ephy_g40), PHY_G | AUTO_FIFO, 0, name_g},
    {0x509, XID_EXACT, NULL, 0, SEQUENCE(ephy_g42), PHY_G | AUTO_FIFO, 0, name_g},
    {0x541, XID_EXACT, NULL, 0, SEQUENCE(ephy_h46), PHY_H | AUTO_FIFO, 0, name_h},
    {0x480, XID_EXACT, NULL, 0, SEQUENCE(ephy_f), PHY_F | AUTO_FIFO, 0, name_f},
    {0x481, XID_EXACT, NULL, 0, SEQUENCE(ephy_f), PHY_F | AUTO_FIFO, 0, name_f},
    {0x2c1, XID_EXACT, NULL, 0, SEQUENCE(ephy_e), PHY_E, 0, name_e},
    {0x2c0, XID_FAMILY, NULL, 0, SEQUENCE(ephy_e), PHY_E, 0, name_e},
    {0x2c8, XID_FAMILY, NULL, 0, SEQUENCE(ephy_e_vl), PHY_E | AUTO_FIFO, 0, name_e},
    {0x281, XID_EXACT, SEQUENCE(phy_d), NULL, 0, PHY_D25, 0, name_d},
    {0x280, XID_FAMILY, SEQUENCE(phy_d), NULL, 0, PHY_D26, 0, name_d},
    {0x380, XID_FAMILY, SEQUENCE(phy_b), NULL, 0, OLD_RX_FIFO, 0, name_b},
    {0x3c8, XID_EXACT, SEQUENCE(phy_cp18), SEQUENCE(ephy_cp18), SPEED_DOWN_AND_CLKREQ, 0, name_cp},
    {0x3c9, XID_EXACT, SEQUENCE(phy_cp23_24), NULL, 0, PHY_FIX_COMMON, 0, name_cp},
    {0x3c8, XID_FAMILY, SEQUENCE(phy_cp23_24), NULL, 0, PHY_FIX_COMMON, 0x20, name_cp},
    {0x3c0, XID_EXACT, SEQUENCE(phy_c19), SEQUENCE(ephy_c19),
     SPEED_DOWN_AND_CLKREQ | PHY_FIX_COMMON, DEBUG_FIX_NAK, name_c},
    {0x3c2, XID_EXACT, SEQUENCE(phy_c20), SEQUENCE(ephy_c20_21),
     SPEED_DOWN_AND_CLKREQ | PHY_FIX_COMMON | PHY_FIX_REG16, 0, name_c},
    {0x3c3, XID_EXACT, SEQUENCE(phy_c21_22), SEQUENCE(ephy_c20_21),
     SPEED_DOWN_AND_CLKREQ | PHY_FIX_COMMON | PHY_FIX_REG16, 0, name_c},
    {0x3c0, XID_FAMILY, SEQUENCE(phy_c21_22), NULL, 0,
     SPEED_DOWN_AND_CLKREQ | PHY_FIX_COMMON | PHY_FIX_REG16, 0, name_c},
};
#undef SEQUENCE

static const Revision *find_revision(uint32_t tx_config)
{
    const unsigned xid = tx_config >> 20;
    for (unsigned i = 0; i < sizeof(revisions) / sizeof(revisions[0]); ++i)
        if ((xid & revisions[i].mask) == revisions[i].xid) return &revisions[i];
    return NULL;
}

static bool upload_d_firmware(const uint8_t *program, const uint8_t *end)
{
    const size_t size = (uintptr_t)end - (uintptr_t)program;
    /* Both bundled D programs are straight-line Clause 22 writes. */
    if (!size || size > 2048 || (size & 3)) return false;
    for (size_t i = 0; i < size; i += 4)
        if (program[i + 3] != 0x80 || program[i + 2] >= 32) return false;
    for (size_t i = 0; i < size; i += 4)
        if (!phy_write(program[i + 2], program[i] | (uint16_t)program[i + 1] << 8)) return false;
    return true;
}

static bool tune_d_phy(bool first)
{
    uint16_t value;
    uint32_t efuse;
    write32(EFUSE_ACCESS, 1u << 8);
    const uint64_t deadline = bare_time_us() + 30000;
    for (;;) {
        efuse = read32(EFUSE_ACCESS);
        if (efuse != UINT32_MAX && (efuse & PHY_BUSY)) break;
        if (bare_time_us() >= deadline) return false;
        cpu_pause();
    }
    const bool calibrated = (uint8_t)efuse == 0xb1;
    const uint16_t parameter = calibrated ? 0x669a : first ? 0x6662 : 0x2642;
    if (!phy_write(PHY_PAGE, 2)) return false;
    if (first && (!phy_modify(0x0b, 0x00ef, 0x0010) || !phy_modify(0x0c, 0x5d00, 0xa200)))
        return false;
    if (!phy_write(0x05, parameter) || !phy_write(PHY_PAGE, 5) ||
        !phy_write(0x05, 0x8330) || !phy_write(0x06, parameter) || !phy_write(PHY_PAGE, 2))
        return false;
    if (calibrated) {
        if (!phy_access(PHY_ACCESS, 0x0d, false, &value)) return false;
        if ((uint8_t)value != 0x6c)
            for (unsigned low = 0x65; low <= 0x6c; ++low)
                if (!phy_write(0x0d, (value & 0xff00) | low)) return false;
    }
    if (first && (!phy_set(0x0d, 0x0300) || !phy_set(0x0f, 0x0010))) return false;
    if (!phy_modify(0x02, 0x0600, 0x0100) || !phy_modify(0x03, 0xe000, 0)) return false;
    if (!first && !phy_set(0x0f, 0x0017)) return false;

    if (!phy_write(PHY_PAGE, 5) || !phy_write(0x05, 0x001b) ||
        !phy_access(PHY_ACCESS, 0x06, false, &value) || !phy_write(PHY_PAGE, 0))
        return false;
    if (value != (first ? 0xbf00 : 0xb300)) return true;
    return first ? upload_d_firmware(bare_rtl8168d_1, bare_rtl8168d_1_end) :
                   upload_d_firmware(bare_rtl8168d_2, bare_rtl8168d_2_end);
}

/* Clause 22 operations used by the bundled Realtek E and F programs. */
enum {
    FW_READ = 0, FW_OR = 1, FW_AND = 2, FW_BACK = 3, FW_SELECT_OCP = 4, FW_CLEAR_COUNT = 7,
    FW_WRITE = 8, FW_COUNT_SKIP = 9, FW_EQUAL_SKIP = 10, FW_WRITE_LAST = 12,
    FW_DELAY = 14, FW_HEADER_BYTES = 45, FW_MAX_BYTES = 8192, FW_MAX_STEPS = 4096,
    FW_MAX_DELAY_MS = 200,
};

static uint32_t fw_word(const uint8_t *bytes)
{
    return bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static bool run_phy_firmware(const uint8_t *data, size_t size)
{
    if (size < 4 || size > FW_MAX_BYTES || (size & 3)) return false;
    unsigned words = size / 4;
    if (!fw_word(data)) {
        if (size < FW_HEADER_BYTES) return false;
        uint8_t sum = 0;
        for (size_t i = 0; i < size; ++i) sum += data[i];
        const unsigned offset = fw_word(data + 36);
        words = fw_word(data + 40);
        if (sum || offset < FW_HEADER_BYTES || (offset & 3) || offset > size ||
            !words || words > (size - offset) / 4) return false;
        data += offset;
    }

    for (unsigned pc = 0; pc < words; ++pc) {
        const uint32_t word = fw_word(data + 4 * pc);
        const unsigned argument = word >> 16 & 0xfff;
        switch (word >> 28) {
        case FW_READ: case FW_WRITE: case FW_WRITE_LAST:
            if (argument > 31 && !ocp_phy) return false;
            break;
        case FW_SELECT_OCP:
            if (!ocp_phy || (uint16_t)word > 1) return false;
            break;
        case FW_BACK:
            if (!argument || argument > pc) return false;
            break;
        case FW_COUNT_SKIP:
            if (pc + 2 >= words) return false;
            break;
        case FW_EQUAL_SKIP:
            if (argument >= words - pc - 1) return false;
            break;
        case FW_DELAY:
            if ((uint16_t)word > FW_MAX_DELAY_MS) return false;
            break;
        case FW_OR: case FW_AND: case FW_CLEAR_COUNT:
            break;
        default:
            return false;
        }
    }

    const uint64_t deadline = bare_time_us() + 1000000;
    unsigned reads = 0, steps = 0, delay_ms = 0;
    uint16_t last = 0;
    for (unsigned pc = 0; pc < words;) {
        if (++steps > FW_MAX_STEPS || bare_time_us() >= deadline) return false;
        const uint32_t word = fw_word(data + 4 * pc);
        const unsigned reg = word >> 16 & 0xfff;
        const uint16_t value = word;
        unsigned next = pc + 1;
        switch (word >> 28) {
        case FW_READ:
            if (!phy_access(PHY_ACCESS, reg, false, &last)) return false;
            ++reads;
            break;
        case FW_OR: last |= value; break;
        case FW_AND: last &= value; break;
        case FW_BACK: next = pc - reg; break;
        case FW_SELECT_OCP: ocp_mcu = value != 0; break;
        case FW_CLEAR_COUNT: reads = 0; break;
        case FW_WRITE: case FW_WRITE_LAST:
            if (!phy_write(reg, word >> 28 == FW_WRITE ? value : last)) return false;
            break;
        case FW_COUNT_SKIP: next += reads == value; break;
        case FW_EQUAL_SKIP: if (last == value) next += reg; break;
        case FW_DELAY: {
            delay_ms += value;
            if (delay_ms > FW_MAX_DELAY_MS) return false;
            const uint64_t until = bare_time_us() + 1000u * value;
            if (until >= deadline) return false;
            while (bare_time_us() < until) cpu_pause();
            break;
        }
        }
        pc = next;
    }
    return !ocp_mcu;
}

static bool phy_parameter(uint16_t index, uint16_t clear, uint16_t set)
{
    return phy_write(PHY_PAGE, 5) && phy_write(5, index) && phy_modify(6, clear, set);
}

static bool phy_extended(uint16_t page, unsigned reg, uint16_t clear, uint16_t set)
{
    return phy_write(PHY_PAGE, 7) && phy_write(0x1e, page) && phy_modify(reg, clear, set);
}

static bool tune_e_phy(const Revision *revision)
{
    const bool later = (revision->flags & AUTO_FIFO) != 0;
    const bool first = revision->xid == 0x2c1;
    const uint8_t *program = later ? bare_rtl8168e_3 : first ? bare_rtl8168e_1 : bare_rtl8168e_2;
    const uint8_t *end = later ? bare_rtl8168e_3_end : first ? bare_rtl8168e_1_end : bare_rtl8168e_2_end;
    if (!run_phy_firmware(program, (uintptr_t)end - (uintptr_t)program)) return false;

    if (later) {
        return phy_extended(0xac, 0x18, 0xffff, 6) &&
               phy_write(PHY_PAGE, 3) && phy_write(9, 0xa20f) &&
               phy_parameter(0x8b5b, 0xffff, 0x9222) && phy_parameter(0x8b6d, 0xffff, 0x8000) &&
               phy_parameter(0x8b76, 0xffff, 0x8000) && phy_write(5, 0x8b80) && phy_set(0x17, 6) &&
               phy_extended(0x2d, 0x18, 0, 0x10) && phy_write(PHY_PAGE, 0) && phy_set(0x14, 0x8000) &&
               phy_parameter(0x8b86, 0, 1) && phy_parameter(0x8b85, 0, 0x4000) &&
               phy_extended(0x20, 0x15, 0, 0x0100) && phy_parameter(0x8b85, 0, 0x2000) &&
               phy_write(PHY_PAGE, 3) && phy_set(0x19, 1) && phy_set(0x10, 0x0400) &&
               phy_write(PHY_PAGE, 5) && phy_set(1, 0x0100);
    }
    return phy_parameter(0x8b80, 0xffff, 0xc896) && phy_write(PHY_PAGE, 1) &&
           phy_write(0x0b, 0x6c20) && phy_write(7, 0x2872) && phy_write(0x1c, 0xefff) &&
           phy_write(PHY_PAGE, 3) && phy_write(0x14, 0x6420) &&
           phy_extended(0x2f, 0x15, 0xffff, 0x1919) && phy_extended(0xac, 0x18, 0xffff, 6) &&
           phy_extended(0x23, 0x17, 0, 6) && phy_write(PHY_PAGE, 2) && phy_modify(8, 0x7f00, 0x8000) &&
           phy_extended(0x2d, 0x18, 0, 0x50) && phy_write(PHY_PAGE, 0) && phy_set(0x14, 0x8000) &&
           phy_parameter(0x8b86, 0, 1) && phy_parameter(0x8b85, 0x2000, 0) &&
           phy_extended(0x20, 0x15, 0x1100, 0) && phy_write(PHY_PAGE, 6) && phy_write(0, 0x5a00) &&
           phy_write(PHY_PAGE, 0) && phy_write(13, 7) && phy_write(14, 0x3c) &&
           phy_write(13, 0x4007) && phy_write(14, 0) && phy_write(13, 0);
}

static bool tune_f_phy(bool first)
{
    const uint8_t *program = first ? bare_rtl8168f_1 : bare_rtl8168f_2;
    const uint8_t *end = first ? bare_rtl8168f_1_end : bare_rtl8168f_2_end;
    if (!run_phy_firmware(program, (uintptr_t)end - (uintptr_t)program)) return false;

    if (first) {
        if (!phy_write(PHY_PAGE, 3) || !phy_write(9, 0xa20f)) return false;
        for (unsigned index = 0x8b55; index <= 0x8b70; index += 9)
            if (!phy_parameter(index, 0xffff, 0)) return false;
        if (!phy_extended(0x78, 0x17, 0xffff, 0) || !phy_extended(0x78, 0x19, 0xffff, 0xfb) ||
            !phy_parameter(0x8b79, 0xffff, 0xaa00) || !phy_write(PHY_PAGE, 3) || !phy_write(1, 0x328a))
            return false;
    }
    if (!phy_parameter(0x8b80, 0, 6) || !phy_extended(0x2d, 0x18, 0, 0x10) ||
        !phy_write(PHY_PAGE, 0) || !phy_set(0x14, 0x8000) || !phy_parameter(0x8b86, 0, 1) ||
        !phy_extended(0x20, 0x15, 0, 0x0100) || !phy_parameter(0x8b85, 0, 0x2000))
        return false;
    return !first || phy_parameter(0x8b85, 0, 0x4000);
}

static bool ocp_paged_read(unsigned page, unsigned reg, uint16_t *value)
{
    return phy_write(PHY_PAGE, page) && phy_access(PHY_ACCESS, reg, false, value);
}

static bool ocp_paged_modify(unsigned page, unsigned reg, uint16_t clear, uint16_t set)
{
    return phy_write(PHY_PAGE, page) && phy_modify(reg, clear, set);
}

static bool ocp_parameter(uint16_t index, uint16_t clear, uint16_t set)
{
    return phy_write(PHY_PAGE, 0x0a43) && phy_write(0x13, index) && phy_modify(0x14, clear, set);
}

static bool tune_g40_phy(void)
{
    uint16_t value;
    if (!ocp_paged_read(0x0a46, 0x10, &value) ||
        !ocp_paged_modify(0x0bcc, 0x12, 0x8000, (value & 0x0100) ? 0 : 0x8000) ||
        !ocp_paged_read(0x0a46, 0x13, &value) ||
        !ocp_paged_modify(0x0c41, 0x15, 2, (value & 0x0100) ? 2 : 0))
        return false;
    return ocp_paged_modify(0x0a44, 0x11, 0, 0x00cc) &&
           ocp_paged_modify(0x0bcc, 0x14, 0x0100, 0) && ocp_parameter(0x8084, 0x6000, 0) &&
           ocp_paged_modify(0x0a43, 0x10, 0, 0x1003) && ocp_paged_modify(0x0a4b, 0x11, 0, 4) &&
           ocp_parameter(0x8012, 0, 0x8000) && ocp_paged_modify(0x0c42, 0x11, 0x2000, 0x4000) &&
           phy_write(PHY_PAGE, 0x0bcd) && phy_write(0x14, 0x5065) && phy_write(0x14, 0xd065) &&
           phy_write(PHY_PAGE, 0x0bc8) && phy_write(0x11, 0x5655) && phy_write(PHY_PAGE, 0x0bcd) &&
           phy_write(0x14, 0x1065) && phy_write(0x14, 0x9065) && phy_write(0x14, 0x1065) &&
           ocp_paged_modify(0x0a43, 0x10, 4, 0);
}

static bool mac_ocp_write(unsigned address, uint16_t value)
{
    return ocp_access(MAC_OCP, address, true, &value);
}

static bool mac_ocp_modify(unsigned address, uint16_t clear, uint16_t set)
{
    uint16_t value;
    return ocp_access(MAC_OCP, address, false, &value) && mac_ocp_write(address, (value & ~clear) | set);
}

static bool tune_h46_phy(void)
{
    uint16_t adc_status, adc_data, value;
    if (!ocp_parameter(0x808a, 0x003f, 0x000a) || !ocp_parameter(0x0811, 0, 0x0800) ||
        !ocp_paged_modify(0x0a42, 0x16, 0, 2) || !ocp_paged_modify(0x0a44, 0x11, 0, 0x0800) ||
        !mac_ocp_write(0xdd02, 0x807d) || !ocp_access(MAC_OCP, 0xdd02, false, &adc_status) ||
        !ocp_access(MAC_OCP, 0xdd00, false, &adc_data)) return false;
    const uint16_t offset = ((adc_data >> 1) & 0x7ff8) | (adc_data & 7) | ((adc_status & 0x80) << 8);
    if (offset != UINT16_MAX && (!phy_write(PHY_PAGE, 0x0bcf) || !phy_write(0x16, offset))) return false;
    if (!ocp_paged_read(0x0bcd, 0x16, &value)) return false;
    unsigned length = value & 15;
    length = length > 3 ? length - 3 : 0;
    return phy_write(0x17, length * 0x1111) && ocp_paged_modify(0x0a44, 0x11, 0x80, 0) &&
           ocp_paged_modify(0x0a43, 0x10, 5, 0) && ocp_paged_modify(0x0a4a, 0x11, 0, 0x0200) &&
           ocp_paged_modify(0x0a42, 0x14, 0, 0x0080);
}

static bool tune_gh_phy(const Revision *revision)
{
    const bool h = (revision->flags & PHY_H) != 0;
    const bool g40 = revision->xid == 0x4c0;
    const uint8_t *program = h ? bare_rtl8168h_2 : g40 ? bare_rtl8168g_2 : bare_rtl8168g_3;
    const uint8_t *end = h ? bare_rtl8168h_2_end : g40 ? bare_rtl8168g_2_end : bare_rtl8168g_3_end;
    if (!run_phy_firmware(program, (uintptr_t)end - (uintptr_t)program)) return false;
    if (h && !tune_h46_phy()) return false;
    if (g40 && !tune_g40_phy()) return false;
    return ocp_paged_modify(0x0a43, 0x11, 0, 0x0010);
}

static bool tune_phy(const Revision *revision)
{
    for (unsigned i = 0; i < revision->phy_count; ++i)
        if (!phy_write(revision->phy[i].reg, revision->phy[i].value)) return false;
    if (revision->flags & (PHY_G | PHY_H)) return tune_gh_phy(revision);
    if (revision->flags & PHY_F) return tune_f_phy(revision->xid == 0x480);
    if (revision->flags & PHY_E) return tune_e_phy(revision);
    if (revision->flags & (PHY_D25 | PHY_D26)) return tune_d_phy(revision->flags & PHY_D25);
    if ((revision->flags & PHY_FIX_REG16) && !phy_set(0x16, 1)) return false;
    return !(revision->flags & PHY_FIX_COMMON) || (phy_set(0x14, 1u << 5) && phy_set(0x0d, 1u << 5));
}

static bool eri_modify(unsigned offset, uint32_t clear, uint32_t set);

static bool start_phy(const Revision *revision)
{
    ocp_phy = (revision->flags & (PHY_G | PHY_H)) != 0;
    ocp_mcu = false;
    ocp_base = OCP_STD_BASE;
    if (revision->xid == 0x4c0 && !eri_modify(0x1a8, 0, 0xfc000000)) return false;
    if (!phy_write(PHY_PAGE, 0) || !phy_write(PHY_CONTROL, PHY_RESET))
        return false;
    const uint64_t deadline = bare_time_us() + 500000;
    uint16_t control;
    do {
        if (!phy_access(PHY_ACCESS, PHY_CONTROL, false, &control) || bare_time_us() >= deadline)
            return false;
    } while (control & PHY_RESET);

    const bool tuned = tune_phy(revision);
    ocp_mcu = false;
    const bool page_zero = phy_write(PHY_PAGE, 0);
    return tuned && page_zero && phy_write(PHY_ADVERTISE, PHY_ADV_10_100) &&
        phy_write(PHY_GIGABIT, PHY_ADV_1000_FULL) &&
        phy_write(PHY_CONTROL, PHY_AUTONEG | PHY_RESTART);
}

static void disable_clock_request(BarePci pci)
{
    if (!(bare_pci_read(pci, PCI_COMMAND) & PCI_STATUS_CAPS)) return;
    unsigned offset = bare_pci_read(pci, PCI_CAP_POINTER) & 0xfc;
    for (unsigned count = 0; count < 48 && offset >= 0x40; ++count) {
        const uint32_t cap = bare_pci_read(pci, offset);
        if (cap == UINT32_MAX) break;
        if ((uint8_t)cap == PCIE_CAP_ID && offset <= 0xec) {
            const unsigned link = offset + PCIE_LINK_CONTROL;
            const uint16_t control = (uint16_t)bare_pci_read(pci, link);
            if (control & PCIE_CLKREQ)
                out16(0xcfc, control & ~PCIE_CLKREQ);
            break;
        }
        offset = (cap >> 8) & 0xfc;
    }
}

static bool eri_write(unsigned offset, unsigned lanes, uint32_t value)
{
    uint32_t status;
    write32(ERI_DATA, value);
    write32(ERI_ACCESS, PHY_BUSY | (lanes << 12) | offset);
    return wait_management(ERI_ACCESS, false, &status);
}

static bool eri_modify(unsigned offset, uint32_t clear, uint32_t set)
{
    uint32_t status;
    write32(ERI_ACCESS, 0xf000 | offset);
    if (!wait_management(ERI_ACCESS, true, &status)) return false;
    return eri_write(offset, 15, (read32(ERI_DATA) & ~clear) | set);
}

static bool start_e_f_mac(BarePci pci, const Revision *revision)
{
    const bool f = (revision->flags & PHY_F) != 0;
    if (revision->flags & AUTO_FIFO) {
        if (!eri_write(0xc0, 3, 0) || !eri_write(0xb8, 15, 0) ||
            !eri_write(0xc8, 15, 0x00100002) || !eri_write(0xe8, 15, 0x00100006) ||
            !eri_modify(0xdc, 1, 0) || !eri_modify(0xdc, 0, 1) ||
            !eri_modify(0x1b0, 0, 0x10) || !eri_modify(0x1d0, 0, f ? 0x12 : 2) ||
            !eri_write(0xcc, 15, 0x50) || !eri_write(0xd0, 15, f ? 0x60 : 0x07ff0060))
            return false;
        if (f) disable_clock_request(pci);
        write8(MCU, read8(MCU) & ~MCU_OOB);
        write8(DLL_POWER, read8(DLL_POWER) | PFM_ENABLE);
        write32(MISC, read32(MISC) | PWM_ENABLE);
    } else {
        const uint32_t misc = read32(MISC);
        write32(MISC, misc | TX_FIFO_RESET);
        write32(MISC, read32(MISC) & ~TX_FIFO_RESET);
    }
    write8(CONFIG5, read8(CONFIG5) & ~SPI_ENABLE);
    if (!f) return true;
    write8(EEE_LED, read8(EEE_LED) & ~7u);
    return eri_modify(0x1b0, 0, 3);
}

static bool tune_ephy(const Revision *revision)
{
    for (unsigned i = 0; i < revision->ephy_count; ++i) {
        const EphySetting *setting = &revision->ephy[i];
        uint16_t value;
        if (!phy_access(EPHY_ACCESS, setting->reg, false, &value)) return false;
        value = (value & ~setting->clear) | setting->set;
        if (!phy_access(EPHY_ACCESS, setting->reg, true, &value)) return false;
    }
    return true;
}

static bool start_gh_mac(const Revision *revision)
{
    const bool h = (revision->flags & PHY_H) != 0;
    if (!eri_write(0xc8, 15, 0x00080002) || !eri_write(0xe8, 15, 0x00100006) ||
        !eri_write(0xcc, 1, 0x38) || !eri_write(0xd0, 1, 0x48) ||
        !eri_modify(0xdc, 1, 0) || !eri_modify(0xdc, 0, h ? 0x1d : 1) ||
        !eri_write(h ? 0x5f0 : 0x2f8, 3, h ? 0x4f87 : 0x1d8f)) return false;
    write32(MISC, read32(MISC) & ~RXDV_GATE);
    if (!eri_write(0xc0, 3, 0) || !eri_write(0xb8, 3, 0)) return false;
    write8(EEE_LED, read8(EEE_LED) & ~7u);
    if (!eri_modify(0x1b0, 1u << 12, 3)) return false;
    write8(CONFIG3, read8(CONFIG3) & ~2u);
    if (!h) return eri_modify(0x2fc, 6, 1) && tune_ephy(revision);

    write8(DLL_POWER, read8(DLL_POWER) & ~0xc0u);
    write8(MISC + 2, read8(MISC + 2) & ~0x40u);
    uint16_t clock;
    if (!ocp_paged_read(0x0c42, 0x13, &clock) || !phy_write(PHY_PAGE, 0)) return false;
    clock &= 0x3fff;
    if (clock && !mac_ocp_modify(0xd412, 0x0fff, (16000000u / clock) & 0x0fff)) return false;
    return mac_ocp_modify(0xe056, 0x00f0, 0) && mac_ocp_modify(0xe052, 0x6000, 0x8008) &&
           mac_ocp_modify(0xe0d6, 0x01ff, 0x017f) && mac_ocp_modify(0xd420, 0x0fff, 0x047f) &&
           mac_ocp_write(0xe63e, 1) && mac_ocp_write(0xe63e, 0) &&
           mac_ocp_write(0xc094, 0) && mac_ocp_write(0xc09e, 0);
}

static bool start_pcie_mac(BarePci pci, const Revision *revision)
{
    /* Program the vendor ASPM entry latency via the controller's internal PCI access. */
    const uint32_t csi = CSI_ENABLE_BYTES | CSI_ASPM_CONFIG | (((pci.address >> 8) & 7) << 16);
    uint32_t status;
    write32(CSI_ACCESS, csi);
    if (!wait_management(CSI_ACCESS, true, &status)) return false;
    write32(CSI_DATA, (read32(CSI_DATA) & 0x00ffffff) | 0x27000000);
    write32(CSI_ACCESS, csi | PHY_BUSY);
    if (!wait_management(CSI_ACCESS, false, &status)) return false;

    if (revision->debug) write8(DEBUG_REG, revision->debug);
    if (!(revision->flags & (PHY_F | PHY_G)) && !tune_ephy(revision)) return false;
    write8(CONFIG3, read8(CONFIG3) & ~(CFG3_BEACON | CFG3_JUMBO));
    write8(CONFIG4, read8(CONFIG4) & ~CFG4_JUMBO);
    if (revision->flags & SPEED_DOWN_AND_CLKREQ)
        write8(CONFIG1, read8(CONFIG1) | CFG1_SPEED_DOWN);
    if (revision->flags & (SPEED_DOWN_AND_CLKREQ | PHY_D25 | PHY_D26 | PHY_E))
        disable_clock_request(pci);
    if (revision->flags & (PHY_G | PHY_H)) return start_gh_mac(revision);
    if ((revision->flags & (PHY_E | PHY_F)) && !start_e_f_mac(pci, revision)) return false;
    return !(revision->flags & PHY_F) || tune_ephy(revision);
}

static bool dma32(const void *start, size_t bytes)
{
    return (uint64_t)(uintptr_t)start + bytes <= UINT64_C(0x100000000);
}

static void refill(unsigned index)
{
    Descriptor *entry = &rx[index];
    entry->options = 0;
    entry->address = (uint32_t)(uintptr_t)rx_data[index];
    entry->address_high = 0;
    const uint32_t end = index == RX_COUNT - 1 ? DESC_END : 0;
    __atomic_store_n(&entry->status, DESC_OWN | end | RX_BYTES, __ATOMIC_RELEASE);
}

static int send_frame(void *ctx, const uint8_t *frame, int length)
{
    (void)ctx;
    if (!frame || length < MIN_FRAME || length > MAX_FRAME) return NE2000_TX_REJECTED;
    const uint8_t medium = read8(PHY_STATUS);
    if (medium == UINT8_MAX || !(medium & PHY_LINK)) return NE2000_TX_NO_CARRIER;
    Descriptor *entry = &tx[tx_index];
    if (__atomic_load_n(&entry->status, __ATOMIC_ACQUIRE) & DESC_OWN) {
        write8(TX_POLL, TX_POLL_NORMAL);
        return NE2000_TX_REJECTED;
    }
    unsigned bytes = (unsigned)length;
    memcpy(tx_data[tx_index], frame, bytes);
    if (bytes < 60) {
        memset(tx_data[tx_index] + bytes, 0, 60 - bytes);
        bytes = 60;
    }
    entry->options = 0;
    const uint32_t end = tx_index == TX_COUNT - 1 ? DESC_END : 0;
    __atomic_store_n(&entry->status, DESC_OWN | end | DESC_FIRST | DESC_LAST | bytes, __ATOMIC_RELEASE);
    write8(TX_POLL, TX_POLL_NORMAL);
    tx_index = (tx_index + 1) % TX_COUNT;
    return NE2000_TX_ACCEPTED;
}

static int poll_frame(void *ctx, uint8_t *frame, int capacity)
{
    (void)ctx;
    if (!frame || capacity <= 0) return 0;
    const uint32_t state = __atomic_load_n(&rx[rx_index].status, __ATOMIC_ACQUIRE);
    if (state & DESC_OWN) return 0;
    const unsigned raw = state & RX_LENGTH;
    int bytes = 0;
    if ((state & (DESC_FIRST | DESC_LAST | RX_ERRORS)) == (DESC_FIRST | DESC_LAST) &&
        raw >= MIN_FRAME + FCS && raw <= MAX_FRAME + FCS && (int)raw - FCS <= capacity) {
        bytes = (int)raw - FCS;
        memcpy(frame, rx_data[rx_index], (size_t)bytes);
    }
    refill(rx_index);
    rx_index = (rx_index + 1) % RX_COUNT;
    write16(INT_STATUS, 0x0053); /* RX OK, error, descriptor unavailable, or FIFO overflow. */
    return bytes;
}

uintptr_t bare_rtl8168_base(BarePci pci, bool high_mmio)
{
    return bare_pci_read(pci, 0) == VENDOR_DEVICE ?
        bare_pci_mmio(pci, MMIO_BAR, BARE_RTL8168_MMIO_BYTES, high_mmio) : 0;
}

static bool initialize(BarePci pci, const Revision *revision, uint8_t mac[6],
                       const uint8_t expected[6])
{
    const uint16_t saved_command = (uint16_t)bare_pci_read(pci, PCI_COMMAND);
    /* Hold bus mastering off from reset until the new ring bases are ready. */
    const uint16_t setup_command = (saved_command | PCI_MMIO) & ~PCI_BUS_MASTER;
    bare_pci_set_command(pci, setup_command);
    write16(INT_MASK, 0);
    if (!reset_mac()) return false;

    uint8_t combined = 0;
    for (unsigned i = 0; i < 6; ++i) {
        mac[i] = read8(MAC + i);
        combined |= mac[i];
    }
    if (!combined || (mac[0] & 1) || (expected && memcmp(mac, expected, 6)) ||
        !start_phy(revision))
        return false;

    rx_index = tx_index = 0;
    for (unsigned i = 0; i < RX_COUNT; ++i) refill(i);
    for (unsigned i = 0; i < TX_COUNT; ++i)
        tx[i] = (Descriptor){.status = i == TX_COUNT - 1 ? DESC_END : 0,
                             .address = (uint32_t)(uintptr_t)tx_data[i]};

    write8(CONFIG_LOCK, 0xc0);
    if (revision->flags & OLD_RX_FIFO) {
        write8(CONFIG3, read8(CONFIG3) & ~CFG3_BEACON);
        write8(CONFIG4, read8(CONFIG4) & ~1u);
    } else if (!start_pcie_mac(pci, revision)) {
        write8(CONFIG_LOCK, 0);
        return false;
    }
    write16(INT_MASK, 0);
    write16(CPLUS_CMD, 0);
    write16(INT_COALESCE, 0);
    write8(TX_PACKET_SIZE, 63); /* 128-byte units on this MAC. */
    write16(RX_LIMIT, RX_BYTES + 1);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    write32(TX_BASE + 4, 0);
    write32(TX_BASE, (uint32_t)(uintptr_t)tx);
    write32(RX_BASE + 4, 0);
    write32(RX_BASE, (uint32_t)(uintptr_t)rx);
    write8(CONFIG_LOCK, 0);
    write16(INT_STATUS, UINT16_MAX);
    (void)read8(CHIP_CMD);
    bare_pci_enable_dma(pci);
    write8(CHIP_CMD, CMD_RX_TX);
    write32(TX_CONFIG, (7u << 8) | (3u << 24) | ((revision->flags & AUTO_FIFO) ? TX_AUTO_FIFO : 0));
    write32(MULTICAST, UINT32_MAX);
    write32(MULTICAST + 4, UINT32_MAX);
    uint32_t rx_mode = RX_128_INT | RX_MULTIPLE;
    if ((revision->flags & (PHY_D25 | PHY_D26 | PHY_E)) && !(revision->flags & AUTO_FIFO))
        rx_mode = RX_128_INT;
    if (revision->flags & OLD_RX_FIFO) rx_mode = RX_FIFO_THRESHOLD;
    if (revision->flags & (PHY_G | PHY_H)) rx_mode |= 1u << 11;
    write32(RX_CONFIG, rx_mode | RX_DMA_BURST | 0x0e);
    if ((read8(CHIP_CMD) & (CMD_RESET | CMD_RX_TX)) != CMD_RX_TX) {
        bare_pci_set_command(pci, setup_command);
        return false;
    }
    return true;
}

static uint8_t resume_mac[6];
static const Revision *resume_revision;

static bool rtl8168_mapping_valid(BarePci pci)
{
    return registers && bare_rtl8168_base(pci, true) == registers;
}

static bool rtl8168_tx_finished(void)
{
    for (unsigned i = 0; i < TX_COUNT; ++i) {
        if (__atomic_load_n(&tx[i].status, __ATOMIC_ACQUIRE) & DESC_OWN)
            return false;
    }
    return true;
}

static bool rtl8168_drain_fifos(void)
{
    const uint32_t misc = read32(MISC);
    if (misc == UINT32_MAX || (misc & RXDV_GATE))
        return false;

    write32(MISC, misc | RXDV_GATE);
    const uint32_t gated = read32(MISC);
    if (gated != UINT32_MAX && (gated & RXDV_GATE)) {
        /* G/H need the RX data-valid gate to settle before the FIFO flags are valid. */
        const uint64_t settled = bare_time_us() + 2000;
        const uint64_t deadline = settled + 10000;
        while (bare_time_us() < settled)
            cpu_pause();
        do {
            const uint32_t tx_config = read32(TX_CONFIG);
            const uint8_t mcu = read8(MCU);
            if (tx_config != UINT32_MAX && mcu != UINT8_MAX &&
                (tx_config & TX_FIFO_EMPTY) && (mcu & MCU_FIFOS_EMPTY) == MCU_FIFOS_EMPTY)
                return true;
            cpu_pause();
        } while (bare_time_us() < deadline);
    }

    write32(MISC, misc);
    (void)read32(MISC);
    bare_serial("Fenix86: RTL8168 FIFOs did not quiesce\n");
    return false;
}

static bool rtl8168_sleep_drain(void)
{
    const uint64_t deadline = bare_time_us() + 20000;
    do {
        if (rtl8168_tx_finished())
            return resume_revision && (!(resume_revision->flags & (PHY_G | PHY_H)) || rtl8168_drain_fifos());
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static bool rtl8168_sleep_stop(void)
{
    write16(INT_MASK, 0);
    return reset_mac() && !(read8(CHIP_CMD) & CMD_RX_TX);
}

static bool rtl8168_sleep_restart(BarePci pci)
{
    const Revision *revision = find_revision(read32(TX_CONFIG));
    uint8_t mac[6];
    return revision == resume_revision && initialize(pci, revision, mac, resume_mac);
}

static const BareEthernetSleepOps rtl8168_sleep_ops = {
    .bar_offset = MMIO_BAR, .decode = PCI_MMIO,
    .mapping_valid = rtl8168_mapping_valid, .drain = rtl8168_sleep_drain,
    .stop = rtl8168_sleep_stop, .restart = rtl8168_sleep_restart,
};

bool bare_rtl8168_attach(BarePci pci, NE2000State *card, bool high_mmio)
{
    if (!card || attached ||
        !dma32(rx, sizeof(rx)) || !dma32(tx, sizeof(tx)) ||
        !dma32(rx_data, sizeof(rx_data)) || !dma32(tx_data, sizeof(tx_data)))
        return false;
    registers = bare_rtl8168_base(pci, high_mmio);
    if (!registers)
        return false;
    const uint16_t command = (uint16_t)bare_pci_read(pci, PCI_COMMAND);
    bare_pci_set_command(pci, command | PCI_MMIO);
    const Revision *revision = find_revision(read32(TX_CONFIG));
    if (!revision) {
        bare_pci_set_command(pci, command);
        registers = 0;
        return false;
    }
    uint8_t mac[6];
    if (!initialize(pci, revision, mac, NULL)) {
        bare_pci_set_command(pci, command);
        registers = 0;
        return false;
    }
    const NE2000Host adapter = {.send = send_frame, .poll = poll_frame};
    attached = true;
    ne2000_set_mac(card, mac);
    ne2000_set_host(&adapter);
    if (revision->flags & (OLD_RX_FIFO | PHY_G | PHY_H)) {
        resume_revision = revision;
        memcpy(resume_mac, mac, sizeof(resume_mac));
        bare_ethernet_set_sleep_ops(pci, &rtl8168_sleep_ops);
    }
    bare_serial(revision->message);
    return true;
}
