/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "suspend.h"
#include "events.h"
#include "acpi_platform.h"
#include "../framebuffer.h"
#include "../display.h"
#include "../media.h"
#include "../floppy_host.h"
#include "../render_virgl.h"
#include "../render_universal.h"
#include "payload.h"
#include "../settings.h"
#include "pci_host.h"
#include "smp.h"
#include "x86.h"
#include <uacpi/acpi.h>
#include <uacpi/tables.h>
#include <uacpi/uacpi.h>

extern int bare_s3_switch(uintptr_t *stack, uint16_t port, uint16_t control);
extern void bare_s3_wake(void *stack);

static uintptr_t saved_stack;
static _Alignas(16) uint8_t scratch_stack[4096];

static bool stage_trampoline(const BareBoot *boot)
{
    const uint64_t page = boot->wake_page.base;
    const BareSpan ap = boot->ap_pages;
    if (boot->wake_page.size != 4096 || page < 0x1000 || page > 0x9f000 || (page & 4095) ||
        (ap.size && page < ap.base + ap.size && page + 4096 > ap.base))
        return false;
    if (!bare_prepare_trampoline((uintptr_t)page, (uintptr_t)(scratch_stack + sizeof(scratch_stack)),
                                 bare_s3_wake, &saved_stack))
        return false;
    return true;
}

static uint16_t word_io(struct acpi_gas gas, uint32_t legacy, unsigned length)
{
    uint64_t port = legacy;
    if (gas.address) {
        if (gas.address_space_id != ACPI_AS_ID_SYS_IO || gas.register_bit_offset ||
            gas.register_bit_width != length * 8 || (gas.access_size && gas.access_size != ACPI_ACCESS_WORD))
            return 0;
        port = gas.address;
    }
    return port >= 0x100 && port <= UINT16_MAX - length + 1 && !(port & 1) ? (uint16_t)port : 0;
}

static bool sleep_type(const char *name, uacpi_u64 *type)
{
    uacpi_object *result;
    if (uacpi_eval_package(NULL, name, NULL, &result) != UACPI_STATUS_OK)
        return false;
    uacpi_object_array values;
    const bool ok = uacpi_object_get_package(result, &values) == UACPI_STATUS_OK && values.count >= 2 &&
                    uacpi_object_get_integer(values.objects[0], type) == UACPI_STATUS_OK && *type <= 7;
    uacpi_object_unref(result);
    return ok;
}

static bool firmware_method(const char *method, unsigned sleep_state)
{
    uacpi_object *state = uacpi_object_create_integer(sleep_state);
    if (!state)
        return false;
    const uacpi_object_array args = {.objects = &state, .count = 1};
    const uacpi_status status = uacpi_execute(NULL, method, &args);
    uacpi_object_unref(state);
    if (status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND) {
        bare_serial("Fenix86: ACPI method error ");
        bare_serial(method);
        bare_serial("\n");
        return false;
    }
    return true;
}

static bool prepare_sleep(unsigned state)
{
    bare_laptop_power_sample(true);
    const bool prepared = firmware_method("\\_PTS", state);
    bare_laptop_power_sample(false);
    return prepared;
}

/* Returning means firmware declined the transition. Only use the single
 * PM1a system-I/O bank handled by the host SCI path. Never guess SLP_TYP. */
const char *bare_host_power_off(const BareBoot *boot)
{
    struct acpi_fadt *f;
    uacpi_u64 type;
    const char *error = "Firmware power off unavailable.";
    if (uacpi_table_fadt(&f) != UACPI_STATUS_OK || (f->flags & ACPI_HW_REDUCED_ACPI) ||
        f->pm1b_cnt_blk || f->x_pm1b_cnt_blk.address || f->pm1_cnt_len != 2 ||
        !sleep_type("\\_S5", &type))
        return error;
    uint16_t port = word_io(f->x_pm1a_cnt_blk, f->pm1a_cnt_blk, 2);
    if (!port || port != f->pm1a_cnt_blk || !bare_s3_park_workers())
        return error;

    /* S5 does not use a wake trampoline. Quiesce bus masters using the
     * reversible device paths before asking firmware to cut power. */
    unsigned audio_port = boot->display_kind == BARE_DISPLAY_INTEL_DDI ?
                          bare_display_ddi_s3_port() : 0;
    if (!bare_s5_audio_stop(audio_port)) {
        error = "Audio controller busy.";
        goto done;
    }
    if (!bare_s3_ahci_suspend()) {
        error = "SATA controller busy.";
        goto audio;
    }
    if (!bare_s3_nvme_suspend()) {
        error = "NVMe controller busy.";
        goto sata;
    }
    /* Keep input and network available until firmware accepts _PTS.
     * If preparation fails, the user must still be able to retry. */
    bool usb_stopped = false, usb_network = false;
    enum { SLEEP_ENABLE = 1u << 13, SLEEP_TYPE = 7u << 10 };
    uint16_t initial = in16(port);
    if (initial == UINT16_MAX || (initial & SLEEP_ENABLE)) goto nvme;
    const bool change_mode = !(initial & 1);
    if (change_mode && !bare_events_off_mode(port, true)) {
        error = "Cannot enter ACPI mode for shutdown.";
        goto nvme;
    }
    bare_s5_pci_begin();
    const bool prepared = prepare_sleep(5);
    bare_s5_pci_end();
    if (!prepared) {
        error = "ACPI _PTS failed during shutdown.";
        goto restore_mode;
    }
    /* Leave the keyboard available on a failed PCI NIC drain. */
    if ((boot->flags & BARE_ETHERNET) && !bare_s5_ethernet_suspend(&usb_network)) {
        error = "Network controller busy.";
        goto cancel;
    }
    if (!bare_s3_usb_suspend(boot->persistent_disk)) {
        error = "USB controller busy.";
        goto cancel;
    }
    usb_stopped = true;
    if (usb_network && !bare_s3_xhci_network_suspended()) {
        error = "Network controller busy.";
        goto cancel;
    }
    bare_events_prepare_off();
    uint16_t control = in16(port);
    if (control != UINT16_MAX && (control & 1) && !(control & SLEEP_ENABLE)) {
        uint16_t off = (control & ~(SLEEP_TYPE | (1u << 2))) | (uint16_t)(type << 10);
        bare_serial("Fenix86: entering host S5\n");
        out16(port, off);
        __asm__ volatile ("wbinvd" ::: "memory");
        out16(port, off | SLEEP_ENABLE);
        uint64_t start = bare_time_us();
        while (bare_time_us() - start < 2000000)
            cpu_pause();
        out16(port, control);
        error = "Firmware did not turn off this computer.";
    }
    bare_events_cancel_off();
cancel:
    firmware_method("\\_WAK", 5);
restore_mode:
    bare_s5_pci_cancel();
    if (change_mode && !bare_events_off_mode(port, false))
        error = "Could not restore firmware power mode.";
    if (usb_stopped && !bare_s3_usb_resume()) bare_halt();
    if (boot->flags & BARE_ETHERNET) bare_s3_ethernet_resume();
nvme:
    if (!bare_s3_nvme_resume()) bare_halt();
sata:
    if (!bare_s3_ahci_resume()) bare_halt();
audio:
    if (!bare_s5_audio_restart()) bare_halt();
done:
    bare_s3_unpark_workers();
    return error;
}

enum {
    S3_VGA_STD = 0x11111234u, S3_VGA_VIRTIO = 0x10501af4u,
    S3_VBE_ENABLED = 1, S3_VBE_LINEAR = 0x40, S3_VBE_KEEP_MEMORY = 0x80,
};

typedef struct {
    BarePci device;
    uint32_t id, vram_bar, registers_bar;
    uint16_t command;
    uint8_t attribute_address;
    volatile uint16_t *regs;
    uint16_t mode[10];
} S3DisplayState;

static unsigned vbe_read(const S3DisplayState *saved, unsigned index)
{
    if (saved->regs)
        return saved->regs[index];
    out16(0x1ce, index);
    return in16(0x1cf);
}

static void vbe_write(const S3DisplayState *saved, unsigned index, uint16_t value)
{
    if (saved->regs) {
        saved->regs[index] = value;
    } else {
        out16(0x1ce, index);
        out16(0x1cf, value);
    }
}

static void vga_attribute_address_phase(void)
{
    /* Reading Input Status 1 puts the attribute controller in address phase. */
    (void)in8((in8(0x3cc) & 1) ? 0x3da : 0x3ba);
}

static bool exclusive_legacy_vga(BarePci selected)
{
    unsigned cursor = 0;
    BarePci device;
    while (bare_pci_next(0x0300, &cursor, &device)) {
        if (device.address != selected.address && (bare_pci_read(device, 4) & 1))
            return false;
    }
    return true;
}

static S3DisplayState save_display(const BareFramebuffer *framebuffer)
{
    S3DisplayState saved = {0};
    if (!bare_framebuffer_valid(framebuffer))
        return saved;
    const unsigned pixel_bytes = bare_pixel_bytes(framebuffer->format);
    BarePci dev;
    unsigned cursor = 0;
    while (bare_pci_next(0x0300, &cursor, &dev)) {
        const uint32_t id = bare_pci_read(dev, 0);
        if ((id != S3_VGA_STD && id != S3_VGA_VIRTIO) ||
            bare_pci_mmio32(dev, 0x10, 4096) != framebuffer->span.base)
            continue;
        const uint16_t command = (uint16_t)bare_pci_read(dev, 4);
        const uintptr_t registers = id == S3_VGA_STD ? bare_pci_mmio32(dev, 0x18, 4096) : 0;
        if (!(command & 2) || (id == S3_VGA_STD && !registers))
            break;
        if (id == S3_VGA_VIRTIO && (!(command & 1) || !exclusive_legacy_vga(dev)))
            break;
        S3DisplayState found = {.device = dev, .id = id, .vram_bar = bare_pci_read(dev, 0x10),
                                .registers_bar = registers ? bare_pci_read(dev, 0x18) : 0,
                                .command = command,
                                .regs = registers ? (void *)(registers + 0x500) : NULL};
        const unsigned enabled = S3_VBE_ENABLED | S3_VBE_LINEAR;
        if (vbe_read(&found, 0) != 0xb0c5)
            break;
        for (unsigned r = 1; r < 10; ++r)
            found.mode[r] = vbe_read(&found, r);
        if ((found.mode[4] & enabled) != enabled || found.mode[1] != framebuffer->width ||
            found.mode[2] != framebuffer->height || found.mode[3] != pixel_bytes * 8 ||
            found.mode[6] * pixel_bytes != framebuffer->stride_bytes ||
            found.mode[5] || found.mode[8] || found.mode[9])
            break;
        if (id == S3_VGA_VIRTIO) {
            vga_attribute_address_phase();
            found.attribute_address = in8(0x3c0) & 0x3f;
            bare_serial("Fenix86: S3 primary VirtIO VGA VBE qualified\n");
        }
        saved = found;
        break;
    }
    return saved;
}

static bool display_mode_matches(const S3DisplayState *saved, bool report)
{
    for (unsigned index = 1; index < 10; ++index) {
        if (index == 7) /* Virtual height is derived from pitch and VRAM size. */
            continue;
        const uint16_t observed = vbe_read(saved, index), expected = saved->mode[index];
        const unsigned mask = index == 4 ? ~(unsigned)S3_VBE_KEEP_MEMORY : ~0u;
        if (!((observed ^ expected) & mask))
            continue;
        if (report) {
            bare_serial("Fenix86: S3 vga mode mismatch reg ");
            bare_serial_hex(index);
            bare_serial(" expected ");
            bare_serial_hex(expected);
            bare_serial(" read ");
            bare_serial_hex(observed);
            bare_serial("\n");
        }
        return false;
    }
    return true;
}

static bool restore_display(const S3DisplayState *saved)
{
    if (!saved->id || bare_pci_read(saved->device, 0) != saved->id)
        return false;

    const uint16_t expected = saved->id == S3_VGA_VIRTIO ? saved->command & ~4u : saved->command;
    const uint16_t after = (uint16_t)bare_pci_read(saved->device, 4);
    if (after != expected || bare_pci_read(saved->device, 0x10) != saved->vram_bar ||
        (saved->regs && bare_pci_read(saved->device, 0x18) != saved->registers_bar)) {
        bare_pci_set_command(saved->device, after & ~7u);
        bare_pci_write(saved->device, 0x10, saved->vram_bar);
        if (saved->regs)
            bare_pci_write(saved->device, 0x18, saved->registers_bar);
        bare_pci_set_command(saved->device, expected);
        if (bare_pci_read(saved->device, 0x10) != saved->vram_bar ||
            ((uint16_t)bare_pci_read(saved->device, 4) & 7) != (expected & 7))
            return false;
        bare_serial("Fenix86: S3 vga pci restored\n");
    }
    /* A full virtual VGA reset can leave the Bochs interface in ID0. */
    if (vbe_read(saved, 0) == 0xb0c0) {
        vbe_write(saved, 0, 0xb0c5);
        if (vbe_read(saved, 0) == 0xb0c5)
            bare_serial("Fenix86: S3 Bochs VBE revision restored\n");
    }
    if (vbe_read(saved, 0) != 0xb0c5) {
        bare_serial("Fenix86: S3 vga not found\n");
        return false;
    }
    if (!display_mode_matches(saved, false)) {
        vbe_write(saved, 4, 0);
        vbe_write(saved, 3, saved->mode[3]);
        vbe_write(saved, 1, saved->mode[1]);
        vbe_write(saved, 2, saved->mode[2]);
        vbe_write(saved, 4, saved->mode[4] | S3_VBE_KEEP_MEMORY);
        vbe_write(saved, 5, saved->mode[5]);
        vbe_write(saved, 6, saved->mode[6]);
        vbe_write(saved, 8, saved->mode[8]);
        vbe_write(saved, 9, saved->mode[9]);
        if (!display_mode_matches(saved, true))
            return false;
        bare_serial("Fenix86: S3 vga mode restored\n");
    } else {
        bare_serial("Fenix86: S3 vga mode retained\n");
    }
    if (saved->id == S3_VGA_VIRTIO) {
        /* The VBE mode registers do not restore the VGA display-enable bit. */
        vga_attribute_address_phase();
        out8(0x3c0, saved->attribute_address);
        vga_attribute_address_phase();
        if ((in8(0x3c0) & 0x3f) != saved->attribute_address)
            return false;
        bare_serial("Fenix86: S3 primary VGA attribute address restored\n");
    }
    return true;
}


typedef struct {
    struct acpi_facs *facs;
    uint16_t status, control, type;
    S3DisplayState display;
    bool i945_panel, i945_vga, ddi;
    unsigned audio_port;
} S3Plan;

static bool platform_plan(const BareBoot *boot, const BareFramebuffer *framebuffer, S3Plan *plan)
{
    /* The portable Voodoo2 and CPU WGPU keep state in RAM. The display
       worker parks between jobs, and the supported framebuffer is restored. */
    /* eMMC relies on the bus setup inherited from UEFI. The controller
     * may lose its mapping and card selection during host sleep. */
    if (bare_laptop_s3_blocked() || boot->emmc_guest ||
        ((boot->flags & BARE_ETHERNET) && !bare_s3_ethernet_ready()) ||
        boot->wake_page.size != 4096 || !bare_laptop_acpi_has_global_lock())
        return false;

    /* An active legacy USB controller must have a runtime recovery path. */
    unsigned cursor = 0;
    BarePci usb;
    while (bare_pci_next(0x0c03, &cursor, &usb)) {
        if (((bare_pci_read(usb, 8) >> 8) & 255) != 0x30 &&
            (bare_pci_read(usb, 4) & 4) && !bare_s3_ehci_owns(usb) &&
            !bare_s3_ohci_owns(usb) && !bare_s3_uhci_owns(usb))
            return false;
    }

    struct acpi_fadt *fadt;
    uacpi_u64 type;
    if (uacpi_table_fadt(&fadt) != UACPI_STATUS_OK || !sleep_type("\\_S3", &type) ||
        fadt->pm1b_evt_blk || fadt->pm1b_cnt_blk || fadt->x_pm1b_evt_blk.address ||
        fadt->x_pm1b_cnt_blk.address || fadt->pm1_evt_len != 4 || fadt->pm1_cnt_len != 2)
        return false;
    const uint16_t status = word_io(fadt->x_pm1a_evt_blk, fadt->pm1a_evt_blk, 4);
    const uint16_t control = word_io(fadt->x_pm1a_cnt_blk, fadt->pm1a_cnt_blk, 2);
    if (!status || !control)
        return false;
    const S3DisplayState display = save_display(framebuffer);
    const bool i945_panel = !display.id && bare_display_i945_lvds_s3_capture(boot, framebuffer);
    const bool i945_vga = !display.id && !i945_panel &&
                          bare_display_i945_vga_s3_capture(boot, framebuffer);
    const bool ddi = !display.id && !i945_panel && !i945_vga &&
                     boot->display_kind == BARE_DISPLAY_INTEL_DDI &&
                     boot->display_pci == 0x80001000u &&
                     (bare_pci_read((BarePci){boot->display_pci}, 0) & 0xff00ffffu) == 0x19008086u &&
                     bare_display_ddi_s3_capture(boot, framebuffer);
    if (!display.id && !i945_panel && !i945_vga && !ddi)
        return false;
    const unsigned audio_port = ddi ? bare_display_ddi_s3_port() : 0;
    if (((boot->flags & BARE_DISPLAY_AUDIO) && !audio_port) || !bare_s3_audio_ready(audio_port))
        return false;

    *plan = (S3Plan){.facs = (void *)(uintptr_t)fadt->x_firmware_ctrl, .status = status,
                    .control = control, .type = (uint16_t)type, .display = display,
                    .i945_panel = i945_panel, .i945_vga = i945_vga, .ddi = ddi,
                    .audio_port = audio_port};
    return true;
}

bool bare_s3_available(const BareBoot *boot, const BareFramebuffer *framebuffer)
{
    S3Plan plan;
    return platform_plan(boot, framebuffer, &plan);
}

static bool restore_devices(void)
{
    if (!bare_s3_usb_resume())
        return false;
    if (!bare_s3_nvme_resume()) {
        bare_s3_usb_abort();
        return false;
    }
    if (!bare_s3_ahci_resume()) {
        bare_s3_nvme_abort();
        bare_s3_usb_abort();
        return false;
    }
    if (!bare_s3_audio_resume())
        return false;
    bare_s3_ethernet_resume();
    return true;
}

bool bare_s3_suspend(const BareBoot *boot, const BareFramebuffer *framebuffer)
{
    S3Plan plan;
    if (!bare_virgl_s3_ready() || !platform_plan(boot, framebuffer, &plan) ||
        !stage_trampoline(boot) || !bare_s3_park_workers())
        return false;

    bool pata_optical_suspended = false;
    if (!bare_s3_pata_disks_suspend() || !bare_virgl_s3_suspend() || !bare_gpu_driver_s3_suspend())
        goto cancelled;
    bare_s3_pata_settings_suspend();
    bare_s3_pata_optical_suspend();
    pata_optical_suspended = true;
    bare_fdc_s3_suspend();
    if (!bare_s3_audio_suspend(plan.audio_port))
        goto cancelled;
    if (!bare_s3_ahci_suspend()) {
        if (!bare_s3_audio_resume())
            bare_halt();
        goto cancelled;
    }
    if (!bare_s3_nvme_suspend()) {
        if (!bare_s3_ahci_resume() || !bare_s3_audio_resume())
            bare_halt();
        goto cancelled;
    }
    if (!bare_s3_usb_suspend(boot->persistent_disk)) {
        if (!bare_s3_nvme_resume() || !bare_s3_ahci_resume() || !bare_s3_audio_resume())
            bare_halt();
        goto cancelled;
    }
    if (((boot->flags & BARE_ETHERNET) && !bare_s3_ethernet_suspend()) ||
        !prepare_sleep(3)) {
        if (!restore_devices())
            bare_halt();
        goto cancelled;
    }

    enum { WAKE_STATUS = 1u << 15, SLEEP_ENABLE = 1u << 13, SLEEP_TYPE = 7u << 10 };
    struct acpi_facs *facs = plan.facs;
    const uint32_t old_vector = facs->firmware_waking_vector;
    const uint64_t old_extended = facs->x_firmware_waking_vector;
    const uint32_t old_flags = facs->ospm_flags;
    facs->x_firmware_waking_vector = 0;
    facs->ospm_flags &= ~ACPI_64BIT_WAKE_F;
    facs->firmware_waking_vector = (uint32_t)boot->wake_page.base;
    out16(plan.status, WAKE_STATUS);
    const uint16_t control = in16(plan.control) & ~(SLEEP_TYPE | SLEEP_ENABLE | (1u << 2));
    const uint16_t sleep_control = control | (plan.type << 10);
    bare_serial("Fenix86: entering host S3\n");
    out16(plan.control, sleep_control);
    const int resumed = bare_s3_switch(&saved_stack, plan.control, sleep_control | SLEEP_ENABLE);

    bare_serial_init();
    if (resumed) {
        bare_scanout_cache_init();
        bare_timer_after_s3();
    }
    facs->firmware_waking_vector = old_vector;
    facs->x_firmware_waking_vector = old_extended;
    facs->ospm_flags = old_flags;
    if (!resumed) {
        out16(plan.control, control);
        bare_s3_pata_optical_resume();
        pata_optical_suspended = false;
        bare_fdc_s3_resume();
        if (!restore_devices())
            bare_halt();
        goto cancelled;
    }

    if ((plan.display.id && !restore_display(&plan.display)) || !(in16(plan.status) & WAKE_STATUS)) {
        bare_serial("Fenix86: host S3 platform restore incomplete\n");
        bare_halt();
    }
    out16(plan.status, WAKE_STATUS);
    if (!firmware_method("\\_WAK", 3) ||
        (plan.i945_panel && !bare_display_i945_lvds_s3_resume(boot)) ||
        (plan.i945_vga && !bare_display_i945_vga_s3_resume(boot)) ||
        (plan.ddi && !bare_display_ddi_s3_resume(boot)) ||
        !restore_devices()) {
        bare_serial("Fenix86: host S3 device restore incomplete\n");
        bare_halt();
    }
    if (!bare_s3_pata_disks_resume() || !bare_virgl_s3_resume(plan.display.id == S3_VGA_VIRTIO))
        bare_halt();
    (void)bare_gpu_driver_s3_resume();
    bare_s3_pata_settings_resume();
    bare_s3_pata_optical_resume();
    bare_fdc_s3_resume();
    if (!bare_s3_restart_workers(boot)) {
        bare_serial("Fenix86: host S3 worker restore incomplete\n");
        bare_halt();
    }
    bare_serial("Fenix86: resumed from host S3\n");
    return true;

cancelled:
    if (!bare_s3_pata_disks_resume() || !bare_virgl_s3_resume(false))
        bare_halt();
    (void)bare_gpu_driver_s3_resume();
    bare_s3_pata_settings_resume();
    if (pata_optical_suspended)
        bare_s3_pata_optical_resume();
    bare_fdc_s3_cancel();
    bare_s3_unpark_workers();
    bare_serial("Fenix86: host S3 cancelled\n");
    return false;
}
