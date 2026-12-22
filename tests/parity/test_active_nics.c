/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Direct hosted verifier compiled against ACTIVE native/igc.c, native/rtl8125.c, native/tg3.c.
 * Exercises real PCI ID acceptance/rejection, MMIO init, MAC read, TX/RX ring wrap (20 frames),
 * 60-byte min frame padding, link-down refusal, and BareEthernetSleepOps S3 lifecycle. */
#include "ethernet.h"
#include "usb_rndis.h"
#include "usb_asix.h"
#include "usb_ax88179.h"
#include "pci_host.h"
#include "boot.h"
#include <string.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned int code);
static void fail(unsigned int code) { ExitProcess(code); }

void *memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = (uint8_t)c;
    return dst;
}
void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}
void *memmove(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) { for (size_t i = 0; i < n; ++i) d[i] = s[i]; }
    else if (d > s) { for (size_t i = n; i > 0; --i) d[i - 1] = s[i - 1]; }
    return dst;
}
int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i) if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}

static _Alignas(4096) uint8_t fake_mmio[128 * 1024];
static uint32_t fake_pci_id;
static uint8_t captured_mac[6];
static NE2000Host captured_host;
static const BareEthernetSleepOps *captured_sleep;
static uint64_t fake_clock_us;
static bool stuck_reset;
static unsigned dma_enable_calls;
static bool dma_enabled_after_rings;

void bare_serial(const char *s) { (void)s; }
uint64_t bare_time_us(void)
{
    if (!stuck_reset) {
        /* Simulate hardware self-clearing software reset bits on IGC CTRL and RTL8125 CHIPCMD */
        if ((fake_pci_id & 0xFFFFu) == 0x8086u)
            *(volatile uint32_t *)(fake_mmio + 0x0000u) &= ~(1u << 26);
        else if ((fake_pci_id & 0xFFFFu) == 0x10ecu)
            *(volatile uint8_t *)(fake_mmio + 0x0037u) &= (uint8_t)~0x10u;
    }
    return fake_clock_us += 1000u;
}
uint32_t bare_pci_read(BarePci dev, unsigned off) { (void)dev; return (off == 0u) ? fake_pci_id : 0u; }
void bare_pci_enable_dma(BarePci dev)
{
    (void)dev;
    dma_enable_calls++;
    /* Verify ring base registers are already programmed before Bus Mastering is enabled (P103c)! */
    if ((fake_pci_id & 0xFFFFu) == 0x8086u)
        dma_enabled_after_rings = (*(volatile uint32_t *)(fake_mmio + 0xC000u) != 0u &&
                                   *(volatile uint32_t *)(fake_mmio + 0xE000u) != 0u);
    else if ((fake_pci_id & 0xFFFFu) == 0x10ecu)
        dma_enabled_after_rings = (*(volatile uint32_t *)(fake_mmio + 0x0020u) != 0u &&
                                   *(volatile uint32_t *)(fake_mmio + 0x00E4u) != 0u);
    else
        dma_enabled_after_rings = true;
}
uintptr_t bare_pci_mmio(BarePci dev, unsigned off, unsigned bytes, bool high_mmio)
{
    (void)dev; (void)off; (void)high_mmio;
    return (bytes <= sizeof(fake_mmio)) ? (uintptr_t)fake_mmio : 0u;
}
void ne2000_set_mac(NE2000State *card, const uint8_t mac[6])
{
    (void)card;
    memcpy(captured_mac, mac, 6);
}
void ne2000_set_host(const NE2000Host *host) { captured_host = *host; }
void bare_ethernet_set_sleep_ops(BarePci dev, const BareEthernetSleepOps *ops)
{
    (void)dev;
    captured_sleep = ops;
}

static void write32(uint32_t off, uint32_t v) { *(volatile uint32_t *)(fake_mmio + off) = v; }
static uint32_t read32(uint32_t off) { return *(volatile uint32_t *)(fake_mmio + off); }

static void clear_mmio(void)
{
    memset(fake_mmio, 0, sizeof(fake_mmio));
    memset(captured_mac, 0, 6);
    memset(&captured_host, 0, sizeof(captured_host));
    captured_sleep = NULL;
    stuck_reset = false;
    dma_enable_calls = 0u;
    dma_enabled_after_rings = false;
}

static void test_igc(void)
{
    BarePci pci = {0x80002000u};
    NE2000State *card = (NE2000State *)0x1234u;

    /* Reject non-IGC ID */
    clear_mmio();
    fake_pci_id = 0x100e8086u;
    if (bare_igc_attach(pci, card, true)) fail(1);

    /* P103c negative: stuck reset bit -> attach MUST fail without enabling Bus Mastering! */
    clear_mmio();
    fake_pci_id = 0x125c8086u;
    stuck_reset = true;
    if (bare_igc_attach(pci, card, true) || dma_enable_calls != 0u) fail(101);

    /* Attach Intel I226-V (8086:125c) */
    clear_mmio();
    fake_pci_id = 0x125c8086u;
    write32(0x5400u, 0x44332210u); /* RAL0 (unicast bit 0 clear) */
    write32(0x5404u, 0x80006655u); /* RAH0 */
    write32(0x0008u, 1u << 1);     /* STATUS_LU = link up */
    if (!bare_igc_attach(pci, card, true) || !dma_enabled_after_rings) fail(2);
    if (captured_mac[0] != 0x10u || captured_mac[5] != 0x66u) fail(3);
    if (!captured_sleep || !captured_sleep->mapping_valid(pci)) fail(4);

    /* Send 20 frames across 16-entry ring (tests wrap + 60B padding) */
    uint8_t pkt[64];
    for (unsigned i = 0; i < 64u; ++i) pkt[i] = (uint8_t)(0xA0u + i);
    uint64_t tba = (uint64_t)read32(0xE000u) | ((uint64_t)read32(0xE004u) << 32);
    volatile uint8_t *tx_ring = (volatile uint8_t *)(uintptr_t)tba;
    for (unsigned i = 0; i < 20u; ++i) {
        if (captured_host.send(NULL, pkt, 42) != 1) fail(10u + i);
        /* Simulate hardware setting DD bit on submitted descriptor */
        tx_ring[(i % 16u) * 16u + 12u] = 1u;
    }

    /* Link drop -> TX must refuse */
    write32(0x0008u, 0u);
    if (captured_host.send(NULL, pkt, 60) != 0) fail(35);
    write32(0x0008u, 1u << 1);

    /* Simulate RX frame completion */
    uint64_t rba = (uint64_t)read32(0xC000u) | ((uint64_t)read32(0xC004u) << 32);
    volatile uint8_t *rx_ring = (volatile uint8_t *)(uintptr_t)rba;
    uint64_t rx_buf_addr = *(const volatile uint64_t *)(rx_ring + 0);
    memcpy((void *)(uintptr_t)rx_buf_addr, pkt, 64);
    *(volatile uint16_t *)(rx_ring + 8) = 64u;
    rx_ring[12] = 0x03u; /* DD | EOP */
    rx_ring[13] = 0u;
    uint8_t rx_out[128];
    if (captured_host.poll(NULL, rx_out, 128) != 64 || rx_out[0] != 0xA0u) fail(36);

    /* P103b negative: oversized RX length > BUF_BYTES (3000) MUST be dropped (no buffer over-read)! */
    *(volatile uint16_t *)(rx_ring + 16 + 8) = 3000u;
    rx_ring[16 + 12] = 0x03u; /* DD | EOP */
    rx_ring[16 + 13] = 0u;
    if (captured_host.poll(NULL, rx_out, 4096) != 0) fail(102);

    /* S3 drain -> stop -> D3cold MAC wipe -> restart MUST restore saved_mac into RAL0/RAH0! */
    if (!captured_sleep->drain() || !captured_sleep->stop()) fail(37);
    write32(0x5400u, 0u); write32(0x5404u, 0u);
    if (!captured_sleep->restart(pci)) fail(37);
    if (read32(0x5400u) != 0x44332210u || read32(0x5404u) != 0x80006655u) fail(103);
}

static void test_rtl8125(void)
{
    BarePci pci = {0x80003000u};
    NE2000State *card = (NE2000State *)0x1234u;

    clear_mmio();
    fake_pci_id = 0x816810ecu;
    if (bare_rtl8125_attach(pci, card, true)) fail(40);

    /* P103c negative: stuck reset bit -> attach MUST fail without enabling Bus Mastering! */
    clear_mmio();
    fake_pci_id = 0x812510ecu;
    stuck_reset = true;
    if (bare_rtl8125_attach(pci, card, true) || dma_enable_calls != 0u) fail(104);

    clear_mmio();
    fake_pci_id = 0x812510ecu;
    write32(0x0000u, 0x44332212u);
    write32(0x0004u, 0x00006655u);
    write32(0x006Cu, 0x0402u); /* link up + 2.5G */
    if (!bare_rtl8125_attach(pci, card, true) || !dma_enabled_after_rings) fail(41);
    if (captured_mac[0] != 0x12u || captured_mac[5] != 0x66u) fail(42);
    if (!captured_sleep || !captured_sleep->mapping_valid(pci)) fail(43);

    uint8_t pkt[64] = {0x55};
    uint64_t tba = (uint64_t)read32(0x0020u) | ((uint64_t)read32(0x0024u) << 32);
    volatile uint32_t *tx_ring = (volatile uint32_t *)(uintptr_t)tba;
    for (unsigned i = 0; i < 20u; ++i) {
        if (captured_host.send(NULL, pkt, 60) != 1) fail(50u + i);
        tx_ring[(i % 16u) * 4u] &= ~(UINT32_C(1) << 31); /* clear OWN */
    }
    write32(0x006Cu, 0u);
    if (captured_host.send(NULL, pkt, 60) != 0) fail(75);
    write32(0x006Cu, 0x0402u);

    /* Simulate valid RX completion (FS|LS, 68 bytes including 4-byte FCS -> returns 64) */
    uint64_t rba = (uint64_t)read32(0x00E4u) | ((uint64_t)read32(0x00E8u) << 32);
    volatile uint32_t *rx_ring = (volatile uint32_t *)(uintptr_t)rba;
    uint64_t rx_buf = *(const volatile uint64_t *)(rx_ring + 2);
    memcpy((void *)(uintptr_t)rx_buf, pkt, 64);
    rx_ring[0] = (1u << 29) | (1u << 28) | 68u; /* FS | LS, OWN cleared, len=68 */
    uint8_t rx_out[128];
    if (captured_host.poll(NULL, rx_out, 128) != 64 || rx_out[0] != 0x55u) fail(76);

    /* P103a negative RX validation: error (RES), fragment (no LS), runt (4B), and oversize (3000B) MUST return 0! */
    rx_ring[4]  = (1u << 29) | (1u << 28) | (1u << 21) | 68u; /* RES error */
    if (captured_host.poll(NULL, rx_out, 128) != 0) fail(105);
    rx_ring[8]  = (1u << 29) | 68u; /* missing LS fragment */
    if (captured_host.poll(NULL, rx_out, 128) != 0) fail(106);
    rx_ring[12] = (1u << 29) | (1u << 28) | 4u; /* 4B runt (only FCS) */
    if (captured_host.poll(NULL, rx_out, 128) != 0) fail(107);
    rx_ring[16] = (1u << 29) | (1u << 28) | 3000u; /* > BUF_BYTES over-read guard */
    if (captured_host.poll(NULL, rx_out, 4096) != 0) fail(108);

    /* S3 drain -> stop -> D3cold MAC wipe -> restart MUST restore saved_mac into REG_MAC0/4! */
    if (!captured_sleep->drain() || !captured_sleep->stop()) fail(77);
    write32(0x0000u, 0u); write32(0x0004u, 0u);
    if (!captured_sleep->restart(pci)) fail(77);
    if (read32(0x0000u) != 0x44332212u || read32(0x0004u) != 0x00006655u) fail(109);
}

static void test_tg3(void)
{
    BarePci pci = {0x80004000u};
    NE2000State *card = (NE2000State *)0x1234u;

    clear_mmio();
    fake_pci_id = 0x100e14e4u;
    if (bare_tg3_attach(pci, card, true)) fail(80);

    clear_mmio();
    fake_pci_id = 0x165f14e4u; /* BCM5720 */
    write32(0x0410u, 0x00001422u);
    write32(0x0414u, 0x33445566u);
    write32(0x0404u, 1u << 12); /* link up */
    if (!bare_tg3_attach(pci, card, true)) fail(81);
    if (captured_mac[0] != 0x14u || captured_mac[5] != 0x66u) fail(82);
    if (!captured_sleep || !captured_sleep->mapping_valid(pci)) fail(83);

    uint8_t pkt[64] = {0x77};
    const uint64_t sb_addr = ((uint64_t)read32(0x3C38u) << 32) | (uint64_t)read32(0x3C3Cu);
    if (!sb_addr) fail(84);
    volatile uint16_t *tx_cons = &((volatile uint16_t *)(uintptr_t)sb_addr)[9];
    for (unsigned i = 0; i < 15u; ++i) {
        if (captured_host.send(NULL, pkt, 60) != 1) fail(90u + i);
    }
    /* Negative: 16th frame without HW tx_consumer advance MUST fail backpressure (0)! */
    if (captured_host.send(NULL, pkt, 60) != 0) fail(114);
    /* Advance HW status-block tx_consumer and verify wrap-around for frames 15..19 */
    for (unsigned i = 15u; i < 20u; ++i) {
        *tx_cons = (uint16_t)((i - 14u) % 16u);
        if (captured_host.send(NULL, pkt, 60) != 1) fail(90u + i);
    }
    write32(0x0404u, 0u);
    if (captured_host.send(NULL, pkt, 60) != 0) fail(115);
    write32(0x0404u, 1u << 12);
    if (!captured_sleep->drain() || !captured_sleep->stop()) fail(116);
    write32(0x0410u, 0u); write32(0x0414u, 0u);
    if (!captured_sleep->restart(pci)) fail(116);
    if (read32(0x0410u) != 0x00001422u || read32(0x0414u) != 0x33445566u) fail(117);
}

static void test_usb_rndis_and_asix(void)
{
    /* P169: Positive & negative tests for active native/usb_rndis.c and native/usb_asix.c */
    uint8_t frame[64], tx[2048];
    for (unsigned i = 0; i < sizeof(frame); ++i) frame[i] = (uint8_t)(0x20u + i);

    /* RNDIS negative: packet==0 (div-by-zero), NULL ptr, runt < 14, oversize > 1518 */
    if (bare_rndis_transmit(tx, frame, 60u, 0u) != 0u) fail(120);
    if (bare_rndis_transmit(NULL, frame, 60u, 512u) != 0u) fail(121);
    if (bare_rndis_transmit(tx, frame, 10u, 512u) != 0u) fail(122);
    if (bare_rndis_transmit(tx, frame, 2000u, 512u) != 0u) fail(123);
    /* RNDIS positive round-trip: transmit -> receive */
    unsigned n = bare_rndis_transmit(tx, frame, 60u, 512u);
    if (n != BARE_RNDIS_HEADER + 60u) fail(124);
    BareUsbNetRx rx;
    if (!bare_rndis_receive(&rx, tx, n, 1518u) || rx.count != 1u ||
        rx.frame[0].length != 60u || tx[rx.frame[0].offset] != 0x20u) fail(125);

    /* ASIX negative: NULL ptr, packet==0, corrupt state->tail_bytes overflow */
    if (bare_asix_transmit(NULL, frame, 60u, 512u) != 0u) fail(126);
    if (bare_asix_transmit(tx, frame, 60u, 0u) != 0u) fail(127);
    static BareAsixRx asix_st;
    memset(&asix_st, 0, sizeof(asix_st));
    asix_st.tail_bytes = sizeof(asix_st.bytes) - 10u;
    if (bare_asix_receive(&asix_st, &rx, frame, 64u) || asix_st.tail_bytes != 0u) fail(128);
    /* ASIX positive round-trip: transmit -> receive */
    n = bare_asix_transmit(tx, frame, 60u, 512u);
    if (n != 64u) fail(129);
    if (!bare_asix_receive(&asix_st, &rx, tx, n) || rx.count != 1u ||
        rx.frame[0].length != 60u || asix_st.bytes[rx.frame[0].offset] != 0x20u) fail(130);

    /* P171: Positive & negative tests for active native/usb_ax88179.c */
    if (bare_ax88179_transmit(NULL, frame, 60u, 512u) != 0u) fail(131);
    if (bare_ax88179_transmit(tx, NULL, 60u, 512u) != 0u) fail(132);
    if (bare_ax88179_transmit(tx, frame, 10u, 512u) != 0u) fail(133);
    if (bare_ax88179_transmit(tx, frame, 60u, 128u) != 0u) fail(134);
    n = bare_ax88179_transmit(tx, frame, 60u, 512u);
    if (n != 68u) fail(135);
    if (bare_ax88179_receive(NULL, tx, 68u)) fail(136);
    if (bare_ax88179_receive(&rx, NULL, 68u)) fail(137);
    /* Build valid AX88179 RX aggregate: 2B prefix + 60B frame = 62B -> 8B aligned = 64B,
       1 entry metadata at offset 64 (4B: len=62 in status word), 4B footer (entries=1, meta=64) */
    uint8_t ax_rx[72];
    memset(ax_rx, 0, sizeof(ax_rx));
    memcpy(ax_rx + 2, frame, 60u);
    ax_rx[64 + 2] = 62u; ax_rx[64 + 3] = 0u; /* status: length=62, no error bits */
    ax_rx[68 + 0] = 1u;  ax_rx[68 + 1] = 0u; /* entries = 1 */
    ax_rx[68 + 2] = 64u; ax_rx[68 + 3] = 0u; /* metadata offset = 64 */
    if (!bare_ax88179_receive(&rx, ax_rx, sizeof(ax_rx)) || rx.count != 1u ||
        rx.frame[0].offset != 2u || rx.frame[0].length != 60u) fail(138);
    /* Negative: corrupt metadata offset > footer */
    ax_rx[68 + 2] = 200u;
    if (bare_ax88179_receive(&rx, ax_rx, sizeof(ax_rx))) fail(139);
}

void start(void)
{
    test_igc();
    test_rtl8125();
    test_tg3();
    test_usb_rndis_and_asix();
    ExitProcess(0);
}
