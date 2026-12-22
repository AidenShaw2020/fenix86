/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Independent behavioral & negative tests for ACTIVE native/atl1e.c (IA-32 & x64). */
#include "ethernet.h"
#include <stdint.h>
#include <stddef.h>
#include <string.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);

void *memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = (uint8_t)c;
    return dst;
}
void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}
int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i) if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}

void bare_serial(const char *s) { (void)s; }
static uint64_t g_time = 1000;
uint64_t bare_time_us(void) { g_time += 2000; return g_time; }

static _Alignas(4096) uint8_t g_mmio[0x2000];
static uint16_t g_pci_cmd;
static unsigned g_pci_cmd_writes;
static uint16_t g_first_cmd_written;
static bool g_bm_enabled;
static uint8_t g_mac_set[6];
static NE2000Host g_host;

uint32_t bare_pci_read(BarePci pci, unsigned offset)
{
    (void)pci;
    if (offset == 0) return UINT32_C(0x10261969);
    if (offset == 4) return g_pci_cmd;
    return 0;
}
void bare_pci_set_command(BarePci pci, uint16_t cmd)
{
    (void)pci;
    if (g_pci_cmd_writes == 0)
        g_first_cmd_written = cmd;
    g_pci_cmd = cmd;
    ++g_pci_cmd_writes;
}
void bare_pci_enable_dma(BarePci pci)
{
    (void)pci;
    g_pci_cmd |= 6u;
    g_bm_enabled = true;
}
uintptr_t bare_pci_mmio32(BarePci pci, unsigned bar, unsigned bytes)
{
    (void)pci; (void)bar; (void)bytes;
    return (uintptr_t)g_mmio;
}
void ne2000_set_mac(NE2000State *card, const uint8_t mac[6])
{
    (void)card;
    memcpy(g_mac_set, mac, 6);
}
void ne2000_set_host(const NE2000Host *host)
{
    if (host) g_host = *host;
}
void bare_ethernet_set_sleep_ops(BarePci pci, const BareEthernetSleepOps *ops)
{
    (void)pci; (void)ops;
}

static void fail(unsigned code) { ExitProcess(code); }

void start(void)
{
    BarePci pci = {0};
    uint8_t dummy_card[16] = {0};

    /* 1. NULL card rejected before any PCI write */
    g_pci_cmd = 0;
    g_pci_cmd_writes = 0;
    if (bare_atl1e_attach(pci, NULL)) fail(10);
    if (g_pci_cmd_writes != 0) fail(11);

    /* 2. Failed attach (zero MAC, TWSI absent) must enable MMIO first, then restore original PCI command */
    memset(g_mmio, 0, sizeof(g_mmio));
    g_pci_cmd = 0x0001; /* I/O only, MMIO=0, BM=0 */
    g_pci_cmd_writes = 0;
    g_first_cmd_written = 0;
    g_bm_enabled = false;
    if (bare_atl1e_attach(pci, (NE2000State *)dummy_card)) fail(12);
    /* Must have enabled PCI_MMIO (2) with PCI_BUS_MASTER (4) cleared before reading MMIO */
    if ((g_first_cmd_written & 6u) != 2u) fail(13);
    /* Must have restored original PCI command (0x0001) on failure */
    if (g_pci_cmd != 0x0001 || g_bm_enabled) fail(14);

    /* 3. Valid MAC attach (note: on x64 skip if static DMA buffers happen to be >4GiB) */
    uintptr_t mmio_addr = (uintptr_t)g_mmio;
    if ((uint64_t)mmio_addr < UINT64_C(0xF0000000)) {
        memset(g_mmio, 0, sizeof(g_mmio));
        /* STATION_LOW @ 0x1488 = 0x22334455, STATION_HIGH @ 0x148c = 0x00000211 -> MAC 02:11:22:33:44:55 */
        uint32_t mac_lo = 0x22334455u, mac_hi = 0x00000211u;
        memcpy(g_mmio + 0x1488, &mac_lo, 4);
        memcpy(g_mmio + 0x148c, &mac_hi, 4);
        /* MDIO (0x1414), MASTER (0x1400), IDLE (0x1410) all read 0 -> wait_clear succeeds immediately */
        g_pci_cmd = 0x0000;
        g_pci_cmd_writes = 0;
        g_first_cmd_written = 0;
        g_bm_enabled = false;
        memset(&g_host, 0, sizeof(g_host));
        if (bare_atl1e_attach(pci, (NE2000State *)dummy_card)) {
            if (!g_bm_enabled || (g_first_cmd_written & 6u) != 2u) fail(15);
            if (g_mac_set[0] != 0x02 || g_mac_set[5] != 0x55) fail(16);
            if (!g_host.send || !g_host.poll) fail(17);
            if (g_host.send(NULL, NULL, 60) != NE2000_TX_REJECTED) fail(18);
            if (g_host.poll(NULL, NULL, 1518) != 0) fail(19);
        }
    }

    ExitProcess(0);
}
