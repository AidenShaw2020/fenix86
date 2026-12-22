/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Independent behavioral & negative tests for ACTIVE native/usb_ncm.c & native/usb_storage.c. */
#include "usb_ncm.h"
#include "usb_storage.h"
#include "ehci.h"
#include "ohci.h"
#include "uhci.h"
#include "xhci.h"
#include "boot.h"
#include "storage_pci.h"
#include "upgrade-hash.h"
#include "floppy_geometry.h"
#include "laptop/suspend.h"
#include <stdint.h>
#include <stddef.h>
#include <string.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);

void *memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i)
        p[i] = (uint8_t)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i)
        if (x[i] != y[i])
            return (int)x[i] - (int)y[i];
    return 0;
}

#if defined(__i386__)
uint64_t __udivdi3(uint64_t n, uint64_t d)
{
    uint64_t q = 0, r = 0;
    if (!d) return 0;
    for (int i = 63; i >= 0; --i) {
        r = (r << 1) | ((n >> i) & 1u);
        if (r >= d) { r -= d; q |= (uint64_t)1u << i; }
    }
    return q;
}
#endif

/* Minimal stubs for native/usb_storage.c external symbols */
void *malloc(size_t n) { (void)n; return NULL; }
void *calloc(size_t a, size_t b) { (void)a; (void)b; return NULL; }
void free(void *p) { (void)p; }
void bare_serial(const char *s) { (void)s; }
void bare_halt(void) { ExitProcess(99); for (;;) {} }

bool bare_pci_next(uint16_t cc, unsigned *cur, BarePci *out) { (void)cc; (void)cur; (void)out; return false; }
bool bare_storage_read_page(BareStoragePage *p, uint32_t lba, unsigned s, uint8_t *o)
{ (void)p; (void)lba; (void)s; (void)o; return false; }
bool bare_storage_persistent_identity(const uint8_t *b, unsigned n, uint64_t sz)
{ (void)b; (void)n; (void)sz; return false; }
void upgrade_hash_init(UpgradeHash *h) { (void)h; }
void upgrade_hash_add(UpgradeHash *h, const uint8_t *d, unsigned n) { (void)h; (void)d; (void)n; }
void upgrade_hash_finish(UpgradeHash *h, uint8_t out[32]) { (void)h; memset(out, 0, 32); }

#define STUB_HC(prefix) \
    BareUsbBulkResult bare_##prefix##_bulk(unsigned i, bool in, void *d, unsigned l, unsigned *a) \
    { (void)i; (void)in; (void)d; (void)l; (void)a; return BARE_USB_BULK_ERROR; } \
    bool bare_##prefix##_storage_ready(unsigned i) { (void)i; return false; } \
    bool bare_##prefix##_storage_recover(unsigned i) { (void)i; return false; } \
    bool bare_##prefix##_storage_clear_halt(unsigned i, bool in) { (void)i; (void)in; return false; } \
    unsigned bare_##prefix##_storage_max_lun(unsigned i) { (void)i; return 0; } \
    uint32_t bare_##prefix##_storage_generation(unsigned i) { (void)i; return 0; } \
    bool bare_##prefix##_storage_ufi(unsigned i) { (void)i; return false; } \
    bool bare_##prefix##_storage_cbi(unsigned i) { (void)i; return false; } \
    BareUsbBulkResult bare_##prefix##_cbi_command(unsigned i, const uint8_t *c) \
    { (void)i; (void)c; return BARE_USB_BULK_ERROR; } \
    bool bare_##prefix##_cbi_status(unsigned i, uint8_t *s) { (void)i; (void)s; return false; } \
    void bare_##prefix##_storage_pin(unsigned i) { (void)i; } \
    bool bare_s3_##prefix##_identity(unsigned i, uint8_t *d, uint8_t *s, unsigned *l, uint32_t *r) \
    { (void)i; (void)d; (void)s; (void)l; (void)r; return false; }

STUB_HC(xhci)
STUB_HC(ehci)
STUB_HC(ohci)
STUB_HC(uhci)

unsigned bare_xhci_storage_transfer_limit(unsigned i) { (void)i; return 4096; }
uintptr_t bare_xhci_base(BarePci p, bool h) { (void)p; (void)h; return 0; }
void bare_xhci_start(bool a, bool b, bool c, unsigned d, bool e, bool f, bool g, bool h)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; }
bool bare_ehci_storage_start(unsigned i, bool h, bool f) { (void)i; (void)h; (void)f; return false; }
bool bare_ohci_storage_start(unsigned i, bool h, bool f) { (void)i; (void)h; (void)f; return false; }
bool bare_uhci_storage_start(unsigned i, bool f) { (void)i; (void)f; return false; }
bool bare_ohci_storage_revalidate(unsigned i) { (void)i; return false; }
bool bare_uhci_storage_revalidate(unsigned i) { (void)i; return false; }
BareUsbBulkResult bare_uhci_read(unsigned i, const uint8_t *cbw, void *d, unsigned l, unsigned *a,
                                 uint8_t *csw, BareUsbBulkResult *st)
{ (void)i; (void)cbw; (void)d; (void)l; (void)a; (void)csw; (void)st; return BARE_USB_BULK_ERROR; }
BareUsbBulkResult bare_ohci_read(unsigned i, const uint8_t *cbw, void *d, unsigned l, unsigned *a,
                                 uint8_t *csw, BareUsbBulkResult *st)
{ (void)i; (void)cbw; (void)d; (void)l; (void)a; (void)csw; (void)st; return BARE_USB_BULK_ERROR; }

/* Controllable S3 hooks for xHCI/EHCI/OHCI/UHCI */
static bool g_fail_xhci, g_fail_ehci, g_fail_ohci, g_fail_uhci;
static unsigned g_xhci_res, g_ehci_res, g_ohci_res, g_uhci_res;
static unsigned g_xhci_abt, g_ehci_abt, g_ohci_abt, g_uhci_abt;

static void reset_s3_mock(void)
{
    g_fail_xhci = g_fail_ehci = g_fail_ohci = g_fail_uhci = false;
    g_xhci_res = g_ehci_res = g_ohci_res = g_uhci_res = 0;
    g_xhci_abt = g_ehci_abt = g_ohci_abt = g_uhci_abt = 0;
}

bool bare_s3_xhci_suspend(void) { return !g_fail_xhci; }
bool bare_s3_ehci_suspend(void) { return !g_fail_ehci; }
bool bare_s3_ohci_suspend(void) { return !g_fail_ohci; }
bool bare_s3_uhci_suspend(void) { return !g_fail_uhci; }
bool bare_s3_xhci_resume(void) { ++g_xhci_res; return true; }
bool bare_s3_ehci_resume(void) { ++g_ehci_res; return true; }
bool bare_s3_ohci_resume(void) { ++g_ohci_res; return true; }
bool bare_s3_uhci_resume(void) { ++g_uhci_res; return true; }
void bare_s3_xhci_abort(void) { ++g_xhci_abt; }
void bare_s3_ehci_abort(void) { ++g_ehci_abt; }
void bare_s3_ohci_abort(void) { ++g_ohci_abt; }
void bare_s3_uhci_abort(void) { ++g_uhci_abt; }

static void fail(unsigned code) { ExitProcess(code); }

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void test_usb_ncm(void)
{
    BareNcm ncm;
    uint8_t params[28];
    memset(params, 0, sizeof(params));
    put16(params + 0, 28);
    put16(params + 2, 3);      /* NTB-16 | NTB-32 -> select_ntb16 = true */
    put32(params + 4, 16384);  /* dwNtbInMaxSize */
    put16(params + 12, 4);     /* wNdpInAlignment */
    put32(params + 16, 16384); /* dwNtbOutMaxSize */
    put16(params + 20, 4);     /* wNdpOutDivisor */
    put16(params + 22, 2);     /* wNdpOutPayloadRemainder */
    put16(params + 24, 4);     /* wNdpOutAlignment */

    /* NULL guards */
    if (bare_ncm_parameters(NULL, params, 1514)) fail(10);
    if (bare_ncm_parameters(&ncm, NULL, 1514)) fail(11);

    /* Valid parameters */
    if (!bare_ncm_parameters(&ncm, params, 1514)) fail(12);
    if (!ncm.select_ntb16 || ncm.in_bytes != 16384 || ncm.out_bytes != 16384 ||
        ncm.in_align != 4 || ncm.ndp_out != 12 || ncm.frame_out != 28)
        fail(13);

    /* Invalid parameters */
    uint8_t bad[28];
    memcpy(bad, params, sizeof(bad));
    put16(bad + 0, 26);
    if (bare_ncm_parameters(&ncm, bad, 1514)) fail(14);
    memcpy(bad, params, sizeof(bad));
    put16(bad + 12, 3); /* non-pow2 in_align */
    if (bare_ncm_parameters(&ncm, bad, 1514)) fail(15);
    memcpy(bad, params, sizeof(bad));
    put16(bad + 22, 4); /* remainder >= divisor */
    if (bare_ncm_parameters(&ncm, bad, 1514)) fail(16);

    /* Transmit round-trip + padding to 60B */
    static uint8_t ntb[BARE_NCM_NTB_BYTES];
    uint8_t frame[20];
    for (unsigned i = 0; i < sizeof(frame); ++i) frame[i] = (uint8_t)(0xA0u + i);
    unsigned end = bare_ncm_transmit(&ncm, ntb, frame, sizeof(frame));
    if (end != ncm.frame_out + 60u) fail(17);

    BareUsbNetRx rx;
    if (!bare_ncm_receive(&ncm, &rx, ntb, end, 1514)) fail(18);
    if (rx.count != 1 || rx.frame[0].offset != ncm.frame_out || rx.frame[0].length != 60u)
        fail(19);
    if (memcmp(ntb + rx.frame[0].offset, frame, sizeof(frame)) != 0) fail(20);

    /* Transmit negative: NULL, zero length, and 32-bit integer overflow length! */
    if (bare_ncm_transmit(NULL, ntb, frame, 60) != 0) fail(21);
    if (bare_ncm_transmit(&ncm, NULL, frame, 60) != 0) fail(22);
    if (bare_ncm_transmit(&ncm, ntb, NULL, 60) != 0) fail(23);
    if (bare_ncm_transmit(&ncm, ntb, frame, 0) != 0) fail(24);
    if (bare_ncm_transmit(&ncm, ntb, frame, 0xFFFFFFF0u) != 0) fail(25);
    if (bare_ncm_transmit(&ncm, ntb, frame, ncm.out_bytes - ncm.frame_out + 1u) != 0) fail(26);

    /* Receive negative: NULL, zero in_align (formerly div-by-zero!), oversized in_bytes */
    if (bare_ncm_receive(&ncm, NULL, ntb, end, 1514)) fail(27);
    if (bare_ncm_receive(NULL, &rx, ntb, end, 1514)) fail(28);
    if (bare_ncm_receive(&ncm, &rx, NULL, end, 1514)) fail(29);
    BareNcm zero_align = ncm;
    zero_align.in_align = 0;
    if (bare_ncm_receive(&zero_align, &rx, ntb, end, 1514)) fail(30);
    BareNcm huge_in = ncm;
    huge_in.in_bytes = 70000;
    if (bare_ncm_receive(&huge_in, &rx, ntb, end, 1514)) fail(31);

    /* Corrupt NDP cycle (wNextNdpIndex pointing back to itself) must be rejected */
    uint8_t cyc[128];
    memcpy(cyc, ntb, end);
    put16(cyc + ncm.ndp_out + 6, (uint16_t)ncm.ndp_out);
    if (bare_ncm_receive(&ncm, &rx, cyc, end, 1514)) fail(32);
}

static void test_usb_bot_and_s3(void)
{
    BareUsbBot bot;
    /* NULL guards */
    if (bare_usb_bot_endpoints(NULL, 32, BARE_BOT_HIGH_SPEED, false, &bot)) fail(40);
    static const uint8_t hs_cfg[32] = {
        9, 2, 32, 0, 1, 1, 0, 0x80, 50,
        9, 4, 0, 0, 2, 8, 6, 0x50, 0,
        7, 5, 0x81, 2, 0x00, 0x02, 0, /* Bulk IN 512 */
        7, 5, 0x02, 2, 0x00, 0x02, 0, /* Bulk OUT 512 */
    };
    if (bare_usb_bot_endpoints(hs_cfg, sizeof(hs_cfg), BARE_BOT_HIGH_SPEED, false, NULL)) fail(41);
    if (!bare_usb_bot_endpoints(hs_cfg, sizeof(hs_cfg), BARE_BOT_HIGH_SPEED, false, &bot)) fail(42);
    if (bot.endpoints[0].number != 2 || bot.endpoints[1].number != 1 ||
        bot.endpoints[0].packet != 512 || bot.endpoints[1].packet != 512)
        fail(43);

    /* Wrong packet size for Full Speed (512 invalid at FS) */
    if (bare_usb_bot_endpoints(hs_cfg, sizeof(hs_cfg), BARE_BOT_FULL_SPEED, false, &bot)) fail(44);

    /* S3 rollback test A: EHCI suspend fails -> xHCI resumed once, EHCI resumed 0 times! */
    reset_s3_mock();
    g_fail_ehci = true;
    if (bare_s3_usb_suspend(false)) fail(50);
    if (g_xhci_res != 1 || g_ehci_res != 0 || g_ohci_res != 0 || g_uhci_res != 0)
        fail(51);

    /* S3 rollback test B: OHCI suspend fails -> xHCI + EHCI resumed once, OHCI/UHCI 0 times */
    reset_s3_mock();
    g_fail_ohci = true;
    if (bare_s3_usb_suspend(false)) fail(52);
    if (g_xhci_res != 1 || g_ehci_res != 1 || g_ohci_res != 0 || g_uhci_res != 0)
        fail(53);

    /* S3 rollback test C: UHCI suspend fails -> xHCI + EHCI + OHCI resumed once, UHCI 0 times */
    reset_s3_mock();
    g_fail_uhci = true;
    if (bare_s3_usb_suspend(false)) fail(54);
    if (g_xhci_res != 1 || g_ehci_res != 1 || g_ohci_res != 1 || g_uhci_res != 0)
        fail(55);

    /* S3 abort when only xHCI suspended (after EHCI failure) must NOT abort EHCI/OHCI/UHCI */
    reset_s3_mock();
    g_fail_ehci = true;
    (void)bare_s3_usb_suspend(false);
    bare_s3_usb_abort();
    if (g_xhci_abt != 1 || g_ehci_abt != 0 || g_ohci_abt != 0 || g_uhci_abt != 0)
        fail(59);

    /* S3 success + resume: all 4 suspended and resumed once */
    reset_s3_mock();
    if (!bare_s3_usb_suspend(false)) fail(56);
    if (!bare_s3_usb_resume()) fail(57);
    if (g_xhci_res != 1 || g_ehci_res != 1 || g_ohci_res != 1 || g_uhci_res != 1)
        fail(58);
}

void start(void)
{
    test_usb_ncm();
    test_usb_bot_and_s3();
    ExitProcess(0);
}
