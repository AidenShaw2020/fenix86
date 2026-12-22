/* Independent hosted positive & negative test for native/ohci.c bare_ohci_read() pipelined BOT. */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* Stubs required by native/ohci.c */
#include "../../native/pci_host.h"
#include "../../native/usb_hid.h"
#include "../../native/usb_storage.h"
#include "../../native/ohci.h"

void bare_serial(const char *s) { (void)s; }
void bare_serial_hex(uint64_t v) { (void)v; }
bool bare_pci_next(uint16_t cls, unsigned *cur, BarePci *out) { (void)cls; (void)cur; (void)out; return false; }
uint32_t bare_pci_read(BarePci d, unsigned off) { (void)d; (void)off; return 0; }
void bare_pci_write(BarePci d, unsigned off, uint32_t v) { (void)d; (void)off; (void)v; }
uintptr_t bare_pci_mmio(BarePci d, unsigned off, unsigned bytes, bool high) { (void)d; (void)off; (void)bytes; (void)high; return 0; }
bool bare_usb_boot_hid(const uint8_t *c, unsigned t, unsigned p, unsigned r, BareUsbBootHid *h) { (void)c; (void)t; (void)p; (void)r; (void)h; return false; }
bool bare_usb_mouse_layout(const uint8_t *r, unsigned l, unsigned p, BareUsbMouseLayout *o) { (void)r; (void)l; (void)p; (void)o; return false; }
bool bare_usb_decode_mouse(const BareUsbMouseLayout *l, const uint8_t *r, unsigned n, BareUsbMouse *e) { (void)l; (void)r; (void)n; (void)e; return false; }
bool bare_usb_bot_endpoints(const uint8_t *c, unsigned t, unsigned s, bool u, BareUsbBot *b) { (void)c; (void)t; (void)s; (void)u; (void)b; return false; }

static uint64_t g_now_us = 100000;
static volatile uint32_t g_mmio[64];

typedef enum {
    SIM_OK_3TD = 0,
    SIM_DATA_STALL,
    SIM_DATA_SHORT,
    SIM_CSW_STALL,
    SIM_CBW_STALL,
    SIM_TIMEOUT,
    SIM_CHUNK2_SHORT,
    SIM_CHUNK2_STALL
} SimMode;

static SimMode g_mode = SIM_OK_3TD;
static bool g_hc_ran = false;
static uint8_t g_fake_data[BARE_OHCI_STORAGE_BYTES];
static uint8_t g_fake_csw[13];
static unsigned g_short_len = 128;
static unsigned g_data_offset = 0;

static void sim_ohci_step(void);

uint64_t bare_time_us(void)
{
    sim_ohci_step();
    g_now_us += 200;
    return g_now_us;
}

#include "../../native/ohci.c"

static void sim_ohci_step(void)
{
    if (!(g_mmio[COMMAND / 4] & BULK_FILLED) || !(g_mmio[CONTROL / 4] & BULK_ENABLE))
        return;
    g_mmio[COMMAND / 4] &= ~(uint32_t)BULK_FILLED;
    if (g_mode == SIM_TIMEOUT)
        return;

    Schedule *dma = &schedules[0];

    /* Stage 2/3: bulk_td fetch via bare_ohci_bulk()/ohci_bulk_chunk() (BULK_HEAD == &dma->bulk[0]) */
    if (g_mmio[BULK_HEAD / 4] == address(&dma->bulk[0])) {
        const unsigned req = dma->bulk_td[0].end - dma->bulk_td[0].cursor + 1u;
        if (req == 13u) {
            if (g_mode == SIM_CSW_STALL) {
                dma->bulk_td[0].flags = (dma->bulk_td[0].flags & 0x0FFFFFFFu) | ((uint32_t)TD_STALL << TD_CC_SHIFT);
                dma->bulk_td[0].next = 0;
                dma->bulk[0].head = dma->bulk[0].tail | ED_HALTED;
                dma->area.done = address(&dma->bulk_td[0]);
                g_mmio[STATUS / 4] |= DONE_WRITTEN;
                return;
            }
            memcpy(dma->bulk_data, g_fake_csw, 13);
            dma->bulk_td[0].flags &= 0x0FFFFFFFu;
            dma->bulk_td[0].cursor = 0;
            dma->bulk_td[0].next = 0;
            dma->bulk[0].head = dma->bulk[0].tail | ((dma->bulk[0].head & ED_CARRY) ^ ED_CARRY);
            dma->area.done = address(&dma->bulk_td[0]);
            g_mmio[STATUS / 4] |= DONE_WRITTEN;
            return;
        }
        /* Second 8 KiB data chunk */
        if (g_mode == SIM_CHUNK2_STALL) {
            dma->bulk_td[0].flags = (dma->bulk_td[0].flags & 0x0FFFFFFFu) | ((uint32_t)TD_STALL << TD_CC_SHIFT);
            dma->bulk_td[0].next = 0;
            dma->bulk[0].head = dma->bulk[0].tail | ED_HALTED;
            dma->area.done = address(&dma->bulk_td[0]);
            g_mmio[STATUS / 4] |= DONE_WRITTEN;
            return;
        }
        if (g_mode == SIM_CHUNK2_SHORT) {
            memcpy(dma->bulk_data, g_fake_data + g_data_offset, g_short_len);
            dma->bulk_td[0].flags &= 0x0FFFFFFFu; /* TD_ROUND allows short read with CC=0 */
            dma->bulk_td[0].cursor = address(dma->bulk_data) + g_short_len;
            dma->bulk_td[0].next = 0;
            dma->bulk[0].head = dma->bulk[0].tail | (dma->bulk[0].head & ED_CARRY);
            dma->area.done = address(&dma->bulk_td[0]);
            g_mmio[STATUS / 4] |= DONE_WRITTEN;
            return;
        }
        memcpy(dma->bulk_data, g_fake_data + g_data_offset, req);
        g_data_offset += req;
        dma->bulk_td[0].flags &= 0x0FFFFFFFu;
        dma->bulk_td[0].cursor = 0;
        dma->bulk_td[0].next = 0;
        dma->bulk[0].head = dma->bulk[0].tail | (dma->bulk[0].head & ED_CARRY);
        dma->area.done = address(&dma->bulk_td[0]);
        g_mmio[STATUS / 4] |= DONE_WRITTEN;
        return;
    }

    if (g_hc_ran)
        return;
    g_hc_ran = true;
    /* Stage 1: Linked bulk ED list: BULK_HEAD == &bulk_cbw_ed && bulk_cbw_ed.next == &bulk_in_ed */
    if (g_mmio[BULK_HEAD / 4] != address(&dma->bulk_cbw_ed) ||
        dma->bulk_cbw_ed.next != address(&dma->bulk_in_ed))
        return;

    /* 1. Execute CBW OUT TD */
    if (g_mode == SIM_CBW_STALL) {
        dma->bulk_cbw_td[0].flags = (dma->bulk_cbw_td[0].flags & 0x0FFFFFFFu) | ((uint32_t)TD_STALL << TD_CC_SHIFT);
        dma->bulk_cbw_td[0].next = 0;
        dma->bulk_cbw_ed.head |= ED_HALTED;
        dma->area.done = address(&dma->bulk_cbw_td[0]);
        g_mmio[STATUS / 4] |= DONE_WRITTEN;
        return;
    }
    dma->bulk_cbw_td[0].flags &= 0x0FFFFFFFu;
    dma->bulk_cbw_td[0].cursor = 0;
    dma->bulk_cbw_td[0].next = 0;
    dma->bulk_cbw_ed.head = dma->bulk_cbw_ed.tail | ((dma->bulk_cbw_ed.head & ED_CARRY) ^ ED_CARRY);
    uint32_t done_head = address(&dma->bulk_cbw_td[0]);

    /* 2. Execute DATA IN TD (bulk_in_td[0]) in the SAME OHCI frame! */
    if (g_mode == SIM_DATA_STALL) {
        dma->bulk_in_td[0].flags = (dma->bulk_in_td[0].flags & 0x0FFFFFFFu) | ((uint32_t)TD_STALL << TD_CC_SHIFT);
        dma->bulk_in_td[0].next = done_head;
        dma->bulk_in_ed.head |= ED_HALTED;
        dma->area.done = address(&dma->bulk_in_td[0]);
        g_mmio[STATUS / 4] |= DONE_WRITTEN;
        return;
    }
    if (g_mode == SIM_DATA_SHORT) {
        memcpy(dma->bulk_data, g_fake_data, g_short_len);
        dma->bulk_in_td[0].flags = (dma->bulk_in_td[0].flags & 0x0FFFFFFFu) | ((uint32_t)TD_DATA_UNDERRUN << TD_CC_SHIFT);
        dma->bulk_in_td[0].cursor = address(dma->bulk_data) + g_short_len;
        dma->bulk_in_td[0].next = done_head;
        dma->bulk_in_ed.head = address(&dma->bulk_in_td[1]) | ED_HALTED | ((dma->bulk_in_ed.head & ED_CARRY) ^ ED_CARRY);
        dma->area.done = address(&dma->bulk_in_td[0]);
        g_mmio[STATUS / 4] |= DONE_WRITTEN;
        return;
    }
    const unsigned req1 = dma->bulk_in_td[0].end - dma->bulk_in_td[0].cursor + 1u;
    memcpy(dma->bulk_data, g_fake_data, req1);
    g_data_offset = req1;
    dma->bulk_in_td[0].flags &= 0x0FFFFFFFu;
    dma->bulk_in_td[0].cursor = 0;
    dma->bulk_in_td[0].next = done_head;
    dma->bulk_in_ed.head = dma->bulk_in_ed.tail | (dma->bulk_in_ed.head & ED_CARRY); /* multiple of 128B = even 64B packets */
    dma->area.done = address(&dma->bulk_in_td[0]);
    g_mmio[STATUS / 4] |= DONE_WRITTEN;
}

static void setup_controller_and_disk(void)
{
    memset(schedules, 0, sizeof(schedules));
    memset(controllers, 0, sizeof(controllers));
    memset(storage, 0, sizeof(storage));
    memset((void *)g_mmio, 0, sizeof(g_mmio));
    g_mmio[CONTROL / 4] = OPERATIONAL;
    g_mmio[PORT_STATUS / 4] = CONNECTED | ENABLED;
    controllers[0].dma = &schedules[0];
    controllers[0].reg = g_mmio;
    controllers[0].port_count = 1;
    storage[0].host = &controllers[0];
    storage[0].port = 1;
    storage[0].address = 5;
    storage[0].bot.endpoints[0] = (BareUsbBulkEndpoint){ .number = 2, .packet = 64 };
    storage[0].bot.endpoints[1] = (BareUsbBulkEndpoint){ .number = 1, .packet = 64 };
    storage[0].toggle[0] = false;
    storage[0].toggle[1] = true;
    for (unsigned i = 0; i < sizeof(g_fake_data); ++i)
        g_fake_data[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
    memcpy(g_fake_csw, "USBS\x01\x00\x00\x00\x00\x00\x00\x00\x00", 13);
}

int main(void)
{
    uint8_t cbw[31] = { 'U', 'S', 'B', 'C', 1, 0, 0, 0 };
    uint8_t out_data[512];
    uint8_t out_csw[13];
    unsigned actual = 999;
    BareUsbBulkResult csw_res = BARE_USB_BULK_OK;

    /* 1. Positive: 3-TD chained CBW -> DATA -> CSW completes in 1 frame with exact data, CSW, toggles */
    setup_controller_and_disk();
    g_mode = SIM_OK_3TD; g_hc_ran = false;
    memset(out_data, 0, sizeof(out_data)); memset(out_csw, 0, sizeof(out_csw));
    if (bare_ohci_read(0, cbw, out_data, 512, &actual, out_csw, &csw_res) != BARE_USB_BULK_OK ||
        actual != 512 || csw_res != BARE_USB_BULK_OK ||
        memcmp(out_data, g_fake_data, 512) != 0 || memcmp(out_csw, g_fake_csw, 13) != 0 ||
        storage[0].toggle[0] != true || storage[0].toggle[1] != false ||
        g_mmio[BULK_CURRENT / 4] != 0) {
        fprintf(stderr, "FAIL 1: positive 3-TD OHCI pipelined read\n");
        return 1;
    }

    /* 2. Negative: DATA STALL -> returns STALL, actual=0, CSW not executed */
    setup_controller_and_disk();
    g_mode = SIM_DATA_STALL; g_hc_ran = false;
    if (bare_ohci_read(0, cbw, out_data, 512, &actual, out_csw, &csw_res) != BARE_USB_BULK_STALL ||
        actual != 0 || csw_res != BARE_USB_BULK_ERROR || storage[0].failed) {
        fprintf(stderr, "FAIL 2: DATA STALL handling\n");
        return 2;
    }

    /* 3. Negative: DATA short read (DataUnderrun) -> returns OK with actual=128, csw_res=ERROR so caller fetches CSW */
    setup_controller_and_disk();
    g_mode = SIM_DATA_SHORT; g_hc_ran = false;
    memset(out_data, 0, sizeof(out_data));
    if (bare_ohci_read(0, cbw, out_data, 512, &actual, out_csw, &csw_res) != BARE_USB_BULK_OK ||
        actual != g_short_len || csw_res != BARE_USB_BULK_ERROR ||
        memcmp(out_data, g_fake_data, g_short_len) != 0 || storage[0].failed) {
        fprintf(stderr, "FAIL 3: DATA short read (DataUnderrun)\n");
        return 3;
    }

    /* 4. Negative: CSW STALL -> DATA returned OK, csw_res=STALL so caller clears halt & retries CSW */
    setup_controller_and_disk();
    g_mode = SIM_CSW_STALL; g_hc_ran = false;
    if (bare_ohci_read(0, cbw, out_data, 512, &actual, out_csw, &csw_res) != BARE_USB_BULK_OK ||
        actual != 512 || csw_res != BARE_USB_BULK_STALL || storage[0].failed) {
        fprintf(stderr, "FAIL 4: CSW STALL handling\n");
        return 4;
    }

    /* 5. Negative: CBW STALL -> returns ERROR cleanly without permanent disk->failed so usb_storage recovers */
    setup_controller_and_disk();
    g_mode = SIM_CBW_STALL; g_hc_ran = false;
    if (bare_ohci_read(0, cbw, out_data, 512, &actual, out_csw, &csw_res) != BARE_USB_BULK_ERROR ||
        actual != 0 || csw_res != BARE_USB_BULK_ERROR || storage[0].failed) {
        fprintf(stderr, "FAIL 5: CBW STALL recovery eligibility\n");
        return 5;
    }

    /* 6. Negative: Invalid args (length 0, length > max, NULL ptr) fail closed */
    setup_controller_and_disk();
    if (bare_ohci_read(0, cbw, out_data, 0, &actual, out_csw, &csw_res) != BARE_USB_BULK_ERROR ||
        bare_ohci_read(0, cbw, out_data, BARE_OHCI_STORAGE_BYTES + 1, &actual, out_csw, &csw_res) != BARE_USB_BULK_ERROR ||
        bare_ohci_read(0, NULL, out_data, 512, &actual, out_csw, &csw_res) != BARE_USB_BULK_ERROR) {
        fprintf(stderr, "FAIL 6: invalid arg fail-closed\n");
        return 6;
    }

    /* 7. Negative: Hardware timeout quiesces DMA and marks disk failed */
    setup_controller_and_disk();
    g_mode = SIM_TIMEOUT; g_hc_ran = false;
    if (bare_ohci_read(0, cbw, out_data, 512, &actual, out_csw, &csw_res) != BARE_USB_BULK_ERROR ||
        !storage[0].failed || !(schedules[0].bulk_cbw_ed.flags & SKIP) || !(schedules[0].bulk_in_ed.flags & SKIP)) {
        fprintf(stderr, "FAIL 7: timeout DMA quiesce\n");
        return 7;
    }

    /* 8. Positive: 32 KiB (4x 8 KiB OHCI TD chunks) read returns exact 32 KiB + CSW + toggles */
    static uint8_t big_out[BARE_OHCI_STORAGE_BYTES];
    setup_controller_and_disk();
    g_mode = SIM_OK_3TD; g_hc_ran = false; g_data_offset = 0;
    memset(big_out, 0, sizeof(big_out)); memset(out_csw, 0, sizeof(out_csw));
    if (bare_ohci_read(0, cbw, big_out, BARE_OHCI_STORAGE_BYTES, &actual, out_csw, &csw_res) != BARE_USB_BULK_OK ||
        actual != BARE_OHCI_STORAGE_BYTES || csw_res != BARE_USB_BULK_OK ||
        memcmp(big_out, g_fake_data, BARE_OHCI_STORAGE_BYTES) != 0 ||
        memcmp(out_csw, g_fake_csw, 13) != 0 ||
        storage[0].toggle[0] != true || storage[0].toggle[1] != false) {
        fprintf(stderr, "FAIL 8: 32 KiB multi-chunk OHCI pipelined read\n");
        return 8;
    }

    /* 9. Negative: 32 KiB read with short 2nd chunk stops early with actual=8192+128 and csw_res=ERROR */
    setup_controller_and_disk();
    g_mode = SIM_CHUNK2_SHORT; g_hc_ran = false; g_data_offset = 0;
    memset(big_out, 0, sizeof(big_out));
    if (bare_ohci_read(0, cbw, big_out, BARE_OHCI_STORAGE_BYTES, &actual, out_csw, &csw_res) != BARE_USB_BULK_OK ||
        actual != OHCI_TD_MAX_BYTES + g_short_len || csw_res != BARE_USB_BULK_ERROR ||
        memcmp(big_out, g_fake_data, OHCI_TD_MAX_BYTES + g_short_len) != 0 || storage[0].failed) {
        fprintf(stderr, "FAIL 9: 32 KiB mid-2nd-chunk short read\n");
        return 9;
    }

    /* 10. Negative: 32 KiB read with STALL on 2nd chunk returns STALL without marking disk permanently failed */
    setup_controller_and_disk();
    g_mode = SIM_CHUNK2_STALL; g_hc_ran = false; g_data_offset = 0;
    if (bare_ohci_read(0, cbw, big_out, BARE_OHCI_STORAGE_BYTES, &actual, out_csw, &csw_res) != BARE_USB_BULK_STALL ||
        csw_res != BARE_USB_BULK_ERROR || storage[0].failed) {
        fprintf(stderr, "FAIL 10: 32 KiB mid-2nd-chunk STALL\n");
        return 10;
    }

    printf("PASS OHCI PIPELINED BOT READ (10/10 positive & negative checks, max=%u B)\n",
           (unsigned)BARE_OHCI_STORAGE_BYTES);
    return 0;
}
