/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "bios.h"
#include "computer_info.h"
#include "display.h"
#include "gpu_fw_loader.h"
#include "payload.h"
#include "render_universal.h"
#include <string.h>

static BareBoot boot;
static _Alignas(16) uint8_t stack[64 * 1024];

static void add_range(uint64_t base, uint64_t end, unsigned kind)
{
    if (end <= base)
        return;
    if (boot.range_count == BARE_MAX_RANGES)
        bare_halt();
    boot.ranges[boot.range_count++] = (BareRange){{base, end - base}, kind, 0};
}

static void copy_e820(const BiosInfo *info)
{
    const E820Range *map = (const void *)(uintptr_t)BIOS_E820;
    uint64_t occupied_end = (uint64_t)info->heap_base + info->heap_size;
    for (unsigned i = 0; i < info->e820_count; ++i) {
        const E820Range *range = &map[i];
        uint64_t base = range->base, end = base + range->size;
        if (end <= base)
            continue;
        if (range->type == 1) {
            if (base < 0x100000) {
                add_range(base, end < 0x100000 ? end : 0x100000, BARE_RESERVED);
                base = 0x100000;
            }
            if (base < occupied_end && end > BIOS_IMAGE) {
                add_range(base, BIOS_IMAGE, BARE_USABLE);
                add_range(base < BIOS_IMAGE ? BIOS_IMAGE : base,
                          end < occupied_end ? end : occupied_end, BARE_RESERVED);
                base = occupied_end;
            }
            add_range(base, end, BARE_USABLE);
        } else {
            unsigned kind = range->type == 3 ? BARE_ACPI_RECLAIM :
                            range->type == 4 ? BARE_ACPI_NVS : BARE_RESERVED;
            add_range(base, end, kind);
        }
    }
}

static BareSpan reserve_low_ram(const BiosInfo *info, uint64_t base, uint64_t size)
{
    const E820Range *map = (const void *)(uintptr_t)BIOS_E820;
    bool contained = false;
    for (unsigned i = 0; i < info->e820_count; ++i) {
        const E820Range *range = &map[i];
        if (!range->size || (base < range->base ? range->base - base >= size
                                               : base - range->base >= range->size))
            continue;
        if (range->type != 1)
            return (BareSpan){0};
        contained |= base >= range->base && size <= range->size - (base - range->base);
    }
    return contained ? (BareSpan){base, size} : (BareSpan){0};
}

static uintptr_t scan_rsdp(uintptr_t start, uintptr_t bytes)
{
    for (uintptr_t address = start; address + 20 <= start + bytes; address += 16) {
        const uint8_t *entry = (const void *)address;
        if (__builtin_memcmp(entry, "RSD PTR ", 8) != 0)
            continue;
        uint8_t checksum = 0;
        for (unsigned i = 0; i < 20; ++i)
            checksum += entry[i];
        if (!checksum)
            return address;
    }
    return 0;
}

static uintptr_t find_rsdp(void)
{
    uintptr_t ebda = (uintptr_t)*(volatile uint16_t *)0x40e << 4;
    uintptr_t rsdp = ebda >= 0x80000 && ebda < 0xa0000 ? scan_rsdp(ebda, 1024) : 0;
    return rsdp ? rsdp : scan_rsdp(0xe0000, 0x20000);
}

static void bind_bios_gpu_firmware(const BiosInfo *info)
{
    if (!info->payload_size || !info->payload_base || info->payload_base >= info->heap_base)
        return;
    const BarePayload *payload = (const void *)(uintptr_t)info->payload_base;
    const size_t used = bare_payload_bytes(payload);
    if (!used || used >= info->payload_size)
        return;
    const size_t tail_off = (used + 15u) & ~(size_t)15u;
    if (tail_off >= info->payload_size)
        return;
    const uint64_t fw_base = (uint64_t)info->payload_base + tail_off;
    const size_t tail_size = (size_t)info->payload_size - tail_off;
    if (fw_base >= info->heap_base || tail_size > (size_t)(info->heap_base - fw_base))
        return;
    if (tail_size < sizeof(BareGpuFwBundleHeader))
        return;

    const BareGpuFwBundleHeader *hdr = (const void *)(uintptr_t)fw_base;
    if (hdr->magic != BARE_GPU_FW_BUNDLE_MAGIC)
        return;

    /* Enforce strict BIOS memory ceiling BEFORE passing span to runtime/driver. */
    if (hdr->total_bytes > BARE_GPU_FW_BIOS_MAX_BYTES) {
        bare_serial_init();
        bare_serial("Fenix86: BIOS rejected oversized GPUFW.PAK (CPU fallback)\n");
        return;
    }
    const size_t fw_bytes = bare_gpu_fw_bundle_bytes(hdr);
    if (fw_bytes == 0u) {
        bare_serial_init();
        bare_serial("Fenix86: BIOS rejected invalid GPUFW.PAK header (CPU fallback)\n");
        return;
    }
    if (fw_bytes > tail_size || fw_bytes > (size_t)(info->heap_base - fw_base)) {
        bare_serial_init();
        bare_serial("Fenix86: BIOS rejected truncated/out-of-bounds GPUFW.PAK (CPU fallback)\n");
        return;
    }
    bare_gpu_driver_set_fw_bundle((BareSpan){fw_base, fw_bytes});
}

_Noreturn void bios_main(const BiosInfo *info)
{
    if (info->magic != BIOS_MAGIC || info->bits != sizeof(uintptr_t) * 8 ||
        info->e820_count > BIOS_MAX_E820)
        bare_halt();

    boot.magic = BARE_BOOT_MAGIC;
    boot.version = BARE_BOOT_VERSION;
    boot.size = sizeof(boot);
    boot.firmware = BARE_BIOS;
    boot.cpu_bits = info->bits;
    boot.rsdp = find_rsdp();
    boot.image = (BareSpan){BIOS_IMAGE, info->image_size};
    boot.memory = (BareSpan){info->heap_base, info->heap_size};
    boot.ap_pages = reserve_low_ram(info, 0x30000, BARE_AP_PAGES * 4096);
    boot.wake_page = reserve_low_ram(info, 0x30000 + BARE_AP_PAGES * 4096, 4096);
    boot.framebuffer = (BareFramebuffer){
        {info->fb_base, info->fb_size}, info->fb_width, info->fb_height,
        info->fb_stride, info->fb_format,
    };
    if (info->edid_bytes == 128 || info->edid_bytes == sizeof(boot.edid)) {
        memcpy(boot.edid, info->edid, info->edid_bytes);
        boot.edid_bytes = info->edid_bytes;
    }
    copy_e820(info);

    if (info->payload_size &&
        !bare_payload_bind(&boot, (BareSpan){info->payload_base, info->payload_size})) {
        bare_serial_init();
        bare_serial("Fenix86: invalid BIOS payload\n");
        bare_halt();
    }
    /* The MBR remains at 0000:7c00 through the stage-two handoff. */
    if (boot.local_disk)
        boot.volume_id = *(volatile uint32_t *)(uintptr_t)(0x7c00 + 440);
    if (boot.setup_test && *(volatile uint32_t *)0x7c00 == 0x46543842u)
        boot.setup_ftp = true;
    if (boot.setup_test && *(volatile uint32_t *)0x7c00 == 0x44423842u)
        boot.setup_debug = true;
    bind_bios_gpu_firmware(info);
    if (boot.flags & (BARE_NATIVE_DISPLAY | BARE_DISPLAY_AUDIO)) {
        const BareDisplayAdapter adapter = bare_display_probe(&boot.framebuffer);
        /* The BIOS x64 bootstrap maps this window uncached. */
        if (adapter.registers && ((boot.flags & BARE_NATIVE_DISPLAY) || bare_display_routes_audio(adapter.kind)) &&
            (adapter.registers >= 0xc0000000u || sizeof(uintptr_t) == 4)) {
            boot.display_mmio = (uint32_t)adapter.registers;
            boot.display_kind = adapter.kind;
            boot.display_fb_offset = adapter.framebuffer_offset;
            boot.display_pci = adapter.pci_address;
            if (adapter.i945_gtt >= 0xc0000000u || sizeof(uintptr_t) == 4)
                boot.display_i945_gtt = (uint32_t)adapter.i945_gtt;
            if (adapter.ddi_ggtt >= 0xc0000000u || sizeof(uintptr_t) == 4)
                boot.display_ddi_ggtt = (uint32_t)adapter.ddi_ggtt;
            bare_display_firmware_tables(&boot, &adapter);
        }
    }
    if (boot.setup_test)
        bare_info_capture(&boot, 0, 0, 0);
    bare_enter(&boot, sizeof(uintptr_t) == 8 ? BIOS_PAGE_ROOT : 0,
               (uintptr_t)(stack + sizeof(stack)));
}
