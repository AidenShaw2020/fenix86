/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Behavioral fault-injection test for actual production native/laptop/suspend.c (P102a).
 * Compiles & links directly against unmodified native/laptop/suspend.c on IA-32 and x64. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "laptop/suspend.h"
#include "laptop/acpi_platform.h"
#include "framebuffer.h"
#include "display.h"
#include "media.h"
#include "floppy_host.h"
#include "render_virgl.h"
#include "render_universal.h"
#include "payload.h"
#include "settings.h"
#include "pci_host.h"
#include "smp.h"
#include <uacpi/acpi.h>
#include <uacpi/tables.h>
#include <uacpi/uacpi.h>

enum {
    EV_PATA_DISKS_SUSP = 1,
    EV_PATA_DISKS_RES  = 2,
    EV_VIRGL_SUSP      = 3,
    EV_VIRGL_RES       = 4,
    EV_GPU_SUSP        = 5,
    EV_GPU_RES         = 6,
    EV_PATA_SET_SUSP   = 7,
    EV_PATA_SET_RES    = 8,
    EV_PATA_OPT_SUSP   = 9,
    EV_PATA_OPT_RES    = 10,
    EV_FDC_SUSP        = 11,
    EV_FDC_RES         = 12,
    EV_FDC_CANCEL      = 13,
    EV_AUDIO_SUSP      = 14,
    EV_AUDIO_RES       = 15,
    EV_AHCI_SUSP       = 16,
    EV_AHCI_RES        = 17,
    EV_NVME_SUSP       = 18,
    EV_NVME_RES        = 19,
    EV_USB_SUSP        = 20,
    EV_USB_RES         = 21,
    EV_ETH_SUSP        = 22,
    EV_ETH_RES         = 23,
    EV_PTS             = 24,
    EV_WAK             = 25,
    EV_SWITCH          = 26,
    EV_RESTART_WORKERS = 27,
    EV_UNPARK_WORKERS  = 28,
};

typedef struct {
    bool fail_pata_disks;
    bool fail_audio;
    bool fail_ahci;
    bool fail_nvme;
    bool fail_usb;
    bool fail_eth;
    bool fail_pts;
    int  switch_return; /* 1 = resumed, 0 = aborted */

    int      events[64];
    unsigned n_events;
    unsigned pata_opt_susp_cnt;
    unsigned pata_opt_res_cnt;
    unsigned pata_disks_res_cnt;
    unsigned gpu_res_cnt;
    unsigned halt_cnt;
    uint16_t pm1_status;
    uint16_t pm1_control;
} S3Mock;

static S3Mock g;
static struct acpi_fadt g_fadt;
static struct acpi_facs g_facs;

static void rec(int ev)
{
    if (g.n_events < 64u)
        g.events[g.n_events++] = ev;
}

static void reset_s3(void)
{
    memset(&g, 0, sizeof(g));
    memset(&g_fadt, 0, sizeof(g_fadt));
    memset(&g_facs, 0, sizeof(g_facs));
    g.switch_return = 1;
    g.pm1_status = 0x8000u; /* WAKE_STATUS */
    g_fadt.pm1a_evt_blk = 0x0600u;
    g_fadt.pm1a_cnt_blk = 0x0604u;
    g_fadt.pm1_evt_len = 4u;
    g_fadt.pm1_cnt_len = 2u;
    g_fadt.x_firmware_ctrl = (uint64_t)(uintptr_t)&g_facs;
}

/* ---- Shadow x86 I/O ---- */
uint8_t  mock_in8(uint16_t port)              { (void)port; return 0u; }
void     mock_out8(uint16_t port, uint8_t v)  { (void)port; (void)v; }
uint16_t mock_in16(uint16_t port)             { return (port == 0x0600u) ? g.pm1_status : g.pm1_control; }
void     mock_out16(uint16_t port, uint16_t v)
{
    if (port == 0x0600u) g.pm1_status &= (uint16_t)~v;
    else if (port == 0x0604u) g.pm1_control = v;
}

/* ---- Platform / uACPI / device hooks required by native/laptop/suspend.c ---- */
void bare_serial(const char *s) { (void)s; }
void bare_serial_hex(uint64_t v) { (void)v; }
void bare_serial_init(void) {}
void bare_scanout_cache_init(void) {}
/* The S3 model has no event source for host shutdown. */
bool bare_events_prepare_off(void) { return false; }
void bare_events_cancel_off(void) {}
uint64_t bare_time_us(void) { static uint64_t now; return now += 1000; }
void bare_timer_after_s3(void) {}
void bare_halt(void) { g.halt_cnt++; exit(99); }

bool bare_prepare_trampoline(uintptr_t page, uintptr_t stack, void (*entry)(void *), void *saved)
{
    (void)page; (void)stack; (void)entry; (void)saved;
    return true;
}
int bare_s3_switch(uintptr_t *stack, uint16_t port, uint16_t control)
{
    (void)stack; (void)port; (void)control;
    rec(EV_SWITCH);
    if (g.switch_return)
        g.pm1_status = 0x8000u; /* WAKE_STATUS set on hardware wake */
    return g.switch_return;
}
void bare_s3_wake(void *stack) { (void)stack; }

bool bare_laptop_acpi_has_global_lock(void) { return true; }
bool bare_framebuffer_valid(const BareFramebuffer *fb) { (void)fb; return false; }
bool bare_pci_next(uint16_t cls, unsigned *cursor, BarePci *out) { (void)cls; (void)cursor; (void)out; return false; }
uint32_t bare_pci_read(BarePci d, unsigned off) { (void)d; (void)off; return 0u; }
void bare_pci_write(BarePci d, unsigned off, uint32_t v) { (void)d; (void)off; (void)v; }
void bare_pci_set_command(BarePci d, uint16_t v) { (void)d; (void)v; }
uintptr_t bare_pci_mmio32(BarePci d, unsigned off, unsigned len) { (void)d; (void)off; (void)len; return 0u; }

bool bare_display_i945_lvds_s3_capture(const BareBoot *b, const BareFramebuffer *f) { (void)b; (void)f; return true; }
bool bare_display_i945_lvds_s3_resume(const BareBoot *b) { (void)b; return true; }
bool bare_display_i945_vga_s3_capture(const BareBoot *b, const BareFramebuffer *f) { (void)b; (void)f; return false; }
bool bare_display_i945_vga_s3_resume(const BareBoot *b) { (void)b; return true; }
bool bare_display_ddi_s3_capture(const BareBoot *b, const BareFramebuffer *f) { (void)b; (void)f; return false; }
bool bare_display_ddi_s3_resume(const BareBoot *b) { (void)b; return true; }
unsigned bare_display_ddi_s3_port(void) { return 0u; }

bool bare_s3_ehci_owns(BarePci d) { (void)d; return false; }
bool bare_s3_ohci_owns(BarePci d) { (void)d; return false; }
bool bare_s3_uhci_owns(BarePci d) { (void)d; return false; }
bool bare_s3_park_workers(void) { return true; }
void bare_s3_unpark_workers(void) { rec(EV_UNPARK_WORKERS); }
bool bare_s3_restart_workers(const BareBoot *b) { (void)b; rec(EV_RESTART_WORKERS); return true; }

bool bare_virgl_s3_ready(void) { return true; }
bool bare_virgl_s3_suspend(void) { rec(EV_VIRGL_SUSP); return true; }
bool bare_virgl_s3_resume(bool ok) { (void)ok; rec(EV_VIRGL_RES); return true; }
bool bare_gpu_driver_s3_suspend(void) { rec(EV_GPU_SUSP); return true; }
bool bare_gpu_driver_s3_resume(void) { rec(EV_GPU_RES); g.gpu_res_cnt++; return true; }

bool bare_s3_pata_disks_suspend(void) { rec(EV_PATA_DISKS_SUSP); return !g.fail_pata_disks; }
bool bare_s3_pata_disks_resume(void)  { rec(EV_PATA_DISKS_RES); g.pata_disks_res_cnt++; return true; }
void bare_s3_pata_settings_suspend(void) { rec(EV_PATA_SET_SUSP); }
void bare_s3_pata_settings_resume(void)  { rec(EV_PATA_SET_RES); }
void bare_s3_pata_optical_suspend(void)  { rec(EV_PATA_OPT_SUSP); g.pata_opt_susp_cnt++; }
void bare_s3_pata_optical_resume(void)   { rec(EV_PATA_OPT_RES); g.pata_opt_res_cnt++; }
void bare_fdc_s3_suspend(void) { rec(EV_FDC_SUSP); }
void bare_fdc_s3_resume(void)  { rec(EV_FDC_RES); }
void bare_fdc_s3_cancel(void)  { rec(EV_FDC_CANCEL); }

bool bare_s3_audio_ready(unsigned p) { (void)p; return true; }
bool bare_s3_audio_suspend(unsigned p) { (void)p; rec(EV_AUDIO_SUSP); return !g.fail_audio; }
bool bare_s3_audio_resume(void) { rec(EV_AUDIO_RES); return true; }
bool bare_s3_ahci_suspend(void) { rec(EV_AHCI_SUSP); return !g.fail_ahci; }
bool bare_s3_ahci_resume(void)  { rec(EV_AHCI_RES); return true; }
bool bare_s3_nvme_suspend(void) { rec(EV_NVME_SUSP); return !g.fail_nvme; }
bool bare_s3_nvme_resume(void)  { rec(EV_NVME_RES); return true; }
void bare_s3_nvme_abort(void) {}
bool bare_s3_usb_suspend(bool p) { (void)p; rec(EV_USB_SUSP); return !g.fail_usb; }
bool bare_s3_usb_resume(void)    { rec(EV_USB_RES); return true; }
void bare_s3_usb_abort(void) {}
bool bare_s3_ethernet_ready(void)   { return true; }
bool bare_s3_ethernet_suspend(void) { rec(EV_ETH_SUSP); return !g.fail_eth; }
void bare_s3_ethernet_resume(void)  { rec(EV_ETH_RES); }

/* ---- Minimal uACPI stubs ---- */
uacpi_status uacpi_table_fadt(struct acpi_fadt **out) { *out = &g_fadt; return UACPI_STATUS_OK; }
static uacpi_object *dummy_obj(void) { static int x; return (uacpi_object *)&x; }
uacpi_status uacpi_eval_package(uacpi_namespace_node *p, const uacpi_char *path,
                                const uacpi_object_array *args, uacpi_object **out)
{
    (void)p; (void)path; (void)args;
    *out = dummy_obj();
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_object_get_package(uacpi_object *o, uacpi_object_array *out)
{
    (void)o;
    static uacpi_object *items[2];
    items[0] = dummy_obj(); items[1] = dummy_obj();
    out->objects = items; out->count = 2;
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_object_get_integer(uacpi_object *o, uacpi_u64 *out)
{
    (void)o; *out = 5u; return UACPI_STATUS_OK;
}
uacpi_object *uacpi_object_create_integer(uacpi_u64 v) { (void)v; return dummy_obj(); }
void uacpi_object_unref(uacpi_object *o) { (void)o; }
static bool blocked;
bool bare_laptop_s3_blocked(void) { return blocked; }
static bool sampling;
void bare_laptop_power_sample(bool start)
{
    if (sampling == start) abort();
    sampling = start;
}
uacpi_status uacpi_execute(uacpi_namespace_node *p, const uacpi_char *path, const uacpi_object_array *args)
{
    (void)p; (void)args;
    if (strcmp(path, "\\_PTS") == 0) {
        if (!sampling) abort();
        rec(EV_PTS);
        return g.fail_pts ? UACPI_STATUS_INTERNAL_ERROR : UACPI_STATUS_OK;
    }
    if (strcmp(path, "\\_WAK") == 0) {
        if (sampling) abort();
        rec(EV_WAK);
        return UACPI_STATUS_OK;
    }
    return UACPI_STATUS_NOT_FOUND;
}

static int find_ev(int ev, unsigned start)
{
    for (unsigned i = start; i < g.n_events; ++i)
        if (g.events[i] == ev) return (int)i;
    return -1;
}

int main(void)
{
    BareBoot boot;
    BareFramebuffer fb;
    memset(&boot, 0, sizeof(boot));
    memset(&fb, 0, sizeof(fb));
    boot.flags = BARE_ETHERNET;
    boot.wake_page.base = 0x8000u;
    boot.wake_page.size = 4096u;

    /* Reject both the menu probe and direct requests before parking devices. */
    reset_s3();
    blocked = true;
    if (bare_s3_available(&boot, &fb) || bare_s3_suspend(&boot, &fb) || g.n_events)
        return 8;
    blocked = false;

    /* No S3 restore path for the firmware-initialized SDHCI controller. */
    reset_s3();
    boot.emmc_guest = true;
    if (bare_s3_available(&boot, &fb) || bare_s3_suspend(&boot, &fb) || g.n_events)
        return 9;
    boot.emmc_guest = false;

    /* Scenario 1: PATA disks suspend fails itself -> PATA optical MUST NOT be suspended or resumed! */
    reset_s3(); g.fail_pata_disks = true;
    if (bare_s3_suspend(&boot, &fb)) return 10;
    if (g.pata_opt_susp_cnt != 0u || g.pata_opt_res_cnt != 0u || g.pata_disks_res_cnt != 1u ||
        g.gpu_res_cnt != 1u || find_ev(EV_UNPARK_WORKERS, 0u) < 0)
        return 11;

    /* Scenario 2: Audio suspend fails after PATA optical suspend -> PATA optical resumed EXACTLY ONCE! */
    reset_s3(); g.fail_audio = true;
    if (bare_s3_suspend(&boot, &fb)) return 20;
    if (g.pata_opt_susp_cnt != 1u || g.pata_opt_res_cnt != 1u || g.gpu_res_cnt != 1u)
        return 21;

    /* Scenario 3: AHCI suspend fails -> audio resumed BEFORE cancelled: PATA optical resumed EXACTLY ONCE! */
    reset_s3(); g.fail_ahci = true;
    if (bare_s3_suspend(&boot, &fb)) return 30;
    if (g.pata_opt_susp_cnt != 1u || g.pata_opt_res_cnt != 1u) return 31;
    if (find_ev(EV_AUDIO_RES, 0u) < 0 || find_ev(EV_AUDIO_RES, 0u) > find_ev(EV_PATA_OPT_RES, 0u))
        return 32;

    /* Scenario 4: NVMe suspend fails -> AHCI -> audio -> cancelled: PATA optical resumed EXACTLY ONCE! */
    reset_s3(); g.fail_nvme = true;
    if (bare_s3_suspend(&boot, &fb)) return 40;
    if (g.pata_opt_susp_cnt != 1u || g.pata_opt_res_cnt != 1u) return 41;
    if (find_ev(EV_AHCI_RES, 0u) < 0 || find_ev(EV_AHCI_RES, 0u) > find_ev(EV_AUDIO_RES, 0u) ||
        find_ev(EV_AUDIO_RES, 0u) > find_ev(EV_PATA_OPT_RES, 0u))
        return 42;

    /* Scenario 5: USB suspend fails -> NVMe -> AHCI -> audio -> cancelled: PATA optical resumed EXACTLY ONCE! */
    reset_s3(); g.fail_usb = true;
    if (bare_s3_suspend(&boot, &fb)) return 50;
    if (g.pata_opt_susp_cnt != 1u || g.pata_opt_res_cnt != 1u) return 51;
    if (find_ev(EV_NVME_RES, 0u) < 0 || find_ev(EV_NVME_RES, 0u) > find_ev(EV_AHCI_RES, 0u) ||
        find_ev(EV_AHCI_RES, 0u) > find_ev(EV_AUDIO_RES, 0u) ||
        find_ev(EV_AUDIO_RES, 0u) > find_ev(EV_PATA_OPT_RES, 0u))
        return 52;

    /* Scenario 6: Ethernet suspend fails -> USB -> NVMe -> AHCI -> audio -> eth -> cancelled: PATA optical ONCE! */
    reset_s3(); g.fail_eth = true;
    if (bare_s3_suspend(&boot, &fb)) return 60;
    if (g.pata_opt_susp_cnt != 1u || g.pata_opt_res_cnt != 1u) return 61;
    if (find_ev(EV_USB_RES, 0u) < 0 || find_ev(EV_USB_RES, 0u) > find_ev(EV_NVME_RES, 0u) ||
        find_ev(EV_NVME_RES, 0u) > find_ev(EV_AHCI_RES, 0u) ||
        find_ev(EV_AHCI_RES, 0u) > find_ev(EV_AUDIO_RES, 0u) ||
        find_ev(EV_AUDIO_RES, 0u) > find_ev(EV_ETH_RES, 0u) ||
        find_ev(EV_ETH_RES, 0u) > find_ev(EV_PATA_OPT_RES, 0u))
        return 62;

    /* Scenario 7: \_PTS fails -> restore_devices() -> cancelled: PATA optical resumed EXACTLY ONCE! */
    reset_s3(); g.fail_pts = true;
    if (bare_s3_suspend(&boot, &fb)) return 70;
    if (g.pata_opt_susp_cnt != 1u || g.pata_opt_res_cnt != 1u) return 71;
    if (find_ev(EV_PTS, 0u) < 0 || find_ev(EV_USB_RES, 0u) < find_ev(EV_PTS, 0u) ||
        find_ev(EV_ETH_RES, 0u) > find_ev(EV_PATA_OPT_RES, 0u))
        return 72;

    /* Scenario 8: bare_s3_switch returns 0 (!resumed) -> PATA optical resumed EXACTLY ONCE (no double-resume)! */
    reset_s3(); g.switch_return = 0;
    if (bare_s3_suspend(&boot, &fb)) return 80;
    if (g.pata_opt_susp_cnt != 1u || g.pata_opt_res_cnt != 1u) return 81;
    if (find_ev(EV_FDC_RES, 0u) < 0 || find_ev(EV_UNPARK_WORKERS, 0u) < 0) return 82;

    /* Scenario 9: Full successful S3 suspend -> wake (resumed = 1) -> PATA optical resumed EXACTLY ONCE! */
    reset_s3(); g.switch_return = 1;
    if (!bare_s3_suspend(&boot, &fb)) return 90;
    if (g.pata_opt_susp_cnt != 1u || g.pata_opt_res_cnt != 1u || g.gpu_res_cnt != 1u) return 91;
    if (find_ev(EV_WAK, 0u) < 0 || find_ev(EV_RESTART_WORKERS, 0u) < 0 ||
        find_ev(EV_WAK, 0u) > find_ev(EV_PATA_OPT_RES, 0u) ||
        find_ev(EV_PATA_OPT_RES, 0u) > find_ev(EV_RESTART_WORKERS, 0u))
        return 92;

    if (sampling) abort();
    printf("PASS S3 SUSPEND/ROLLBACK BEHAVIORAL SUITE (10/10 scenarios on real native/laptop/suspend.c)\n");
    return 0;
}

/* The linked translation unit also implements S5. None of these shutdown
 * operations may run while suspending or rolling back an S3 transition. */
bool bare_s5_audio_stop(unsigned port) { (void)port; abort(); }
bool bare_s5_ethernet_suspend(bool *usb) { (void)usb; abort(); }
bool bare_s3_xhci_network_suspended(void) { abort(); }
bool bare_events_off_mode(uint16_t port, bool enable) { (void)port; (void)enable; abort(); }
bool bare_s5_audio_restart(void) { abort(); }
