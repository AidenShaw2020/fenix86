/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ata.h"
#include "display.h"
#include "edid.h"
#include "framebuffer.h"
#include "gpu_universal/gpu_esp_loader.h"
#include "payload.h"
#include "pci_host.h"
#include "render_universal.h"
#include "storage_pci.h"
#include "svm.h"
#include "x86.h"

enum { COM1 = 0x3f8 };
static bool serial_ready;

void bare_serial_init(void)
{
    out8(COM1 + 1, 0);
    out8(COM1 + 3, 0x80);
    out8(COM1, 1);
    out8(COM1 + 1, 0);
    out8(COM1 + 3, 3);
    out8(COM1 + 2, 0xc7);
    out8(COM1 + 4, 3);
    /* Unimplemented legacy I/O may read as all ones or never assert
     * THRE. A failed debug sink must not stall each subsequent byte. */
    serial_ready = in8(COM1 + 5) != 0xff;
}

static void serial_char(char ch)
{
    if (!serial_ready)
        return;
    for (unsigned wait = 0; wait < 65536; ++wait) {
        if (in8(COM1 + 5) & 0x20) {
            out8(COM1, (uint8_t)ch);
            return;
        }
        cpu_pause();
    }
    serial_ready = false;
}

void bare_serial(const char *line)
{
    if (!line)
        return;
    while (*line) {
        if (*line == '\n')
            serial_char('\r');
        serial_char(*line++);
    }
}

void bare_serial_hex(uint64_t value)
{
    char digits[17];
    for (unsigned i = 16; i != 0; value >>= 4)
        digits[--i] = "0123456789abcdef"[value & 15];
    digits[16] = 0;
    bare_serial(digits);
}

typedef struct __attribute__((packed)) {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t zero;
    uint8_t type;
    uint16_t offset_middle;
#if UINTPTR_MAX > UINT32_MAX
    uint32_t offset_high;
    uint32_t unused;
#endif
} IdtGate;

static IdtGate idt[256];

static void set_interrupt_gate(unsigned vector, uintptr_t address)
{
    idt[vector].offset_low = (uint16_t)address;
    idt[vector].selector = 8;
    idt[vector].type = 0x8e;
    idt[vector].offset_middle = (uint16_t)(address >> 16);
#if UINTPTR_MAX > UINT32_MAX
    idt[vector].offset_high = (uint32_t)(address >> 32);
#endif
}

void bare_set_interrupt_gate(uint8_t vector, void (*handler)(void))
{
    set_interrupt_gate(vector, (uintptr_t)handler);
}

static void initialize_idt(void)
{
    for (unsigned i = 0; i < 256; ++i)
        set_interrupt_gate(i, (uintptr_t)bare_fault);
    bare_load_idt();
}

void bare_load_idt(void)
{
    const struct __attribute__((packed)) {
        uint16_t limit;
        uintptr_t base;
    } idtr = {sizeof(idt) - 1, (uintptr_t)idt};

    __asm__ volatile("lidt %0" :: "m"(idtr) : "memory");
}

_Noreturn void bare_halt(void)
{
    for (;;)
        __asm__ volatile("cli; hlt");
}

bool bare_framebuffer_valid(const BareFramebuffer *fb)
{
    if (!fb)
        return false;
    const unsigned bytes = bare_pixel_bytes(fb->format);
    return bytes && fb->span.base != 0 && (fb->span.base & (bytes - 1)) == 0 &&
           fb->span.base <= UINTPTR_MAX && fb->span.size <= UINTPTR_MAX - fb->span.base &&
           fb->width && fb->height && (fb->stride_bytes & (bytes - 1)) == 0 &&
           fb->width <= fb->stride_bytes / bytes &&
           (uint64_t)fb->height * fb->stride_bytes <= fb->span.size;
}

static void paint_marker(const BareFramebuffer *fb)
{
    unsigned width = fb->width < 128 ? fb->width : 128;
    unsigned height = fb->height < 64 ? fb->height : 64;
    const unsigned bytes = bare_pixel_bytes(fb->format);
    const uint32_t green = bare_pack_color(fb->format, 0x0000ff00);
    volatile uint8_t *line = (void *)(uintptr_t)fb->span.base;
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x)
            bare_store_pixel(line, x, bytes, ((x ^ y) & 16) ? green : 0);
        line += fb->stride_bytes;
    }
}

static bool bios_esp_ata_read(void *ctx, uint32_t lba, unsigned sectors, uint8_t *buf)
{
    return bare_ata_read_run((const BareAta *)ctx, lba, sectors, buf);
}

static uint64_t bios_esp_carve_base;
static size_t   bios_esp_carve_avail;

static void *bios_esp_alloc(size_t bytes)
{
    const size_t aligned = (bytes + 4095u) & ~(size_t)4095u;
    if (aligned == 0u || aligned > bios_esp_carve_avail)
        return NULL;
    const uint64_t addr = bios_esp_carve_base + (bios_esp_carve_avail - aligned);
    if (addr > UINTPTR_MAX || aligned > UINTPTR_MAX - (uintptr_t)addr)
        return NULL;
    return (void *)(uintptr_t)addr;
}

static void bios_esp_free(void *ptr)
{
    (void)ptr;
}

static bool detect_pci_gpu_profile(BareGpuProfile *out)
{
    static const uint16_t classes[3] = {0x0380u, 0x0300u, 0x0302u};
    for (unsigned c = 0u; c < 3u; ++c) {
        BarePci dev;
        unsigned cursor = 0u;
        while (bare_pci_next(classes[c], &cursor, &dev)) {
            const uint32_t id = bare_pci_read(dev, 0u);
            const uint16_t vid = (uint16_t)(id & 0xFFFFu);
            const uint16_t did = (uint16_t)((id >> 16) & 0xFFFFu);
            if (vid != 0u && vid != 0xFFFFu && bare_gpu_classify(vid, did, out))
                return true;
        }
    }
    return false;
}

typedef struct {
    uint64_t top_end;
    uint64_t spare;
    bool has_subdir;
    char subdir_83[11];
    char file_83[11];
    const char *bus_label;
} BiosEspProbeCtx;

static bool bios_esp_visit_disk(BareEspBlockRead read_fn, void *read_ctx, void *user_ctx)
{
    BiosEspProbeCtx *ctx = (BiosEspProbeCtx *)user_ctx;
    bios_esp_carve_base  = ctx->top_end - ctx->spare;
    bios_esp_carve_avail = (size_t)ctx->spare;

    uint8_t *buf = NULL;
    size_t bytes = 0u;
    BareEspFwStatus st = bare_gpu_esp_load_pak(
        read_fn, read_ctx, bios_esp_alloc, bios_esp_free,
        ctx->has_subdir, ctx->subdir_83, ctx->file_83, (size_t)ctx->spare, &buf, &bytes);
    if (st == BARE_ESP_FW_OK && buf && bytes) {
        bare_gpu_driver_set_fw_bundle((BareSpan){(uint64_t)(uintptr_t)buf, bytes});
        if (bare_gpu_driver_load_boot_fw_bundle() > 0u) {
            bare_serial("Fenix86: BIOS loaded SHA-256 verified GPUFW from ESP (");
            bare_serial(ctx->bus_label);
            bare_serial(")\n");
            return true;
        }
        bare_gpu_driver_set_fw_bundle((BareSpan){0u, 0u});
        bare_serial("Fenix86: BIOS rejected corrupt ESP GPUFW (CPU fallback)\n");
        return true;
    }
    if (st == BARE_ESP_FW_OVER_RAM_LIMIT) {
        bare_serial("Fenix86: BIOS skipped ESP GPUFW (insufficient RAM, CPU fallback)\n");
        return true;
    }
    if (st == BARE_ESP_FW_BAD_HEADER || st == BARE_ESP_FW_TRUNCATED) {
        bare_serial("Fenix86: BIOS rejected invalid/truncated ESP GPUFW (CPU fallback)\n");
        return true;
    }
    return false;
}

static void try_bios_esp_gpu_firmware(BareBoot *runtime_boot)
{
    if (runtime_boot->firmware != BARE_BIOS)
        return;
    BareGpuProfile prof;
    const bool have_prof = detect_pci_gpu_profile(&prof);
    const BareGpuArch arch = have_prof ? prof.arch : BARE_GPU_ARCH_UNKNOWN;
    const bool needs_large_esp = (arch == BARE_GPU_NV_TURING ||
                                  arch == BARE_GPU_NV_AMPERE ||
                                  arch == BARE_GPU_NV_ADA ||
                                  arch == BARE_GPU_NV_BLACKWELL ||
                                  arch == BARE_GPU_AMD_RDNA1 ||
                                  arch == BARE_GPU_AMD_RDNA2 ||
                                  arch == BARE_GPU_AMD_RDNA3 ||
                                  arch == BARE_GPU_AMD_RDNA4);
    /* If BIOS payload already supplied a verified GPUFW.PAK and GPU doesn't need >16 MiB GSP, keep it. */
    if (bare_gpu_driver_has_fw_bundle() && !needs_large_esp)
        return;

    /* Find the largest BARE_USABLE high-RAM E820 range below 3 GiB (identity-mapped on IA-32 & x64)
     * without touching boot->memory (the guest heap). */
    uint64_t best_base = 0u, best_size = 0u;
    for (unsigned r = 0u; r < runtime_boot->range_count; ++r) {
        if (runtime_boot->ranges[r].kind != BARE_USABLE)
            continue;
        uint64_t rbase = runtime_boot->ranges[r].span.base;
        uint64_t rsize = runtime_boot->ranges[r].span.size;
        if (rbase >= UINT64_C(0xC0000000) || rsize == 0u)
            continue;
        if (rbase + rsize > UINT64_C(0xC0000000))
            rsize = UINT64_C(0xC0000000) - rbase;
        if (rbase < UINT64_C(0x00400000)) {
            if (rbase + rsize <= UINT64_C(0x00400000))
                continue;
            rsize -= (UINT64_C(0x00400000) - rbase);
            rbase = UINT64_C(0x00400000);
        }
        if (rsize > best_size) {
            best_base = rbase;
            best_size = rsize;
        }
    }
    if (best_size < 4096u)
        return;
    uint64_t spare = best_size;
    if (spare > BARE_GPU_FW_BUNDLE_MAX_BYTES)
        spare = BARE_GPU_FW_BUNDLE_MAX_BYTES;

    BiosEspProbeCtx ctx;
    ctx.top_end = best_base + best_size;
    ctx.spare = spare;
    ctx.has_subdir = false;
    bare_gpu_fw_esp_path_for_profile(have_prof ? &prof : NULL, &ctx.has_subdir, ctx.subdir_83, ctx.file_83);

    /* 1. Legacy ATA/IDE primary master boot disk (avoid probing absent slave / ATAPI slots
     * whose 200ms IDENTIFY timeouts stall BIOS IA-32 startup and perturb AC97 refill timing). */
    ctx.bus_label = "ATA";
    {
        BareAta ata;
        if (bare_ata_open_primary_master(&ata) &&
            bios_esp_visit_disk(bios_esp_ata_read, &ata, &ctx))
            return;
    }

    /* 2. PCI SATA AHCI (P48: no legacy IDE assumption, supports 512B & 4Kn) */
    ctx.bus_label = "AHCI";
    if (bare_ahci_probe_esp(bios_esp_visit_disk, &ctx))
        return;

    /* 3. PCIe NVMe (P48: supports 512B & 4Kn namespaces; BIOS uses 32-bit identity MMIO) */
    ctx.bus_label = "NVMe";
    if (bare_nvme_probe_esp(false, bios_esp_visit_disk, &ctx))
        return;

    /* 4. USB Mass Storage across xHCI/EHCI/UHCI/OHCI (P49: pure USB-stick BIOS boot) */
    ctx.bus_label = "USB";
    (void)bare_usb_storage_probe_esp(false, bios_esp_visit_disk, &ctx);
}

uintptr_t bare_scanout_root;

/* PAT is per logical CPU. Only the private x64 layout uses slot 4,
 * and only for validated scanout pages. Never change firmware page tables. */
void bare_scanout_cache_init(void)
{
#if UINTPTR_MAX > UINT32_MAX
    if (!bare_scanout_root || bare_page_root() != bare_scanout_root) return;
    uint64_t pat = rdmsr(0x277);
    if (((pat >> 32) & 255) == 1) return;
    __asm__ volatile("mfence" ::: "memory");
    wrmsr(0x277, (pat & ~(255ull << 32)) | (1ull << 32));
    __asm__ volatile("mov %0, %%cr3" :: "r"(bare_scanout_root) : "memory");
#endif
}

#if UINTPTR_MAX > UINT32_MAX
#include "bios.h"
#include "bios_scanout.h"

static void prepare_bios_scanout(const BareBoot *boot)
{
    static _Alignas(4096) uint64_t pt[6][512];
    const BarePci gpu = {0x80000800u};
    if (boot->firmware != BARE_BIOS || bare_page_root() != BIOS_PAGE_ROOT ||
        !bare_framebuffer_valid(&boot->framebuffer) ||
        bare_pci_read(gpu, 0) != 0x98371002u ||
        !(bare_pci_read(gpu, 4) & 2) || !(bare_pci_read(gpu, 0x10) & 8))
        return;
    uint32_t cpu[4];
    cpuid(1, 0, cpu);
    if (!(cpu[3] & (1u << 16))) return;
    const uint64_t aperture = bare_pci_mmio32(gpu, 0x10, 256u << 20);
    volatile uint64_t *root = (void *)BIOS_PAGE_ROOT;
    if ((root[0] & ~0x20ull) != BIOS_PAGE_ROOT + 0x1003 ||
        (root[512 + 3] & ~0x20ull) != BIOS_PAGE_ROOT + 0x5003)
        return;
    if (!bios_scanout_pages(&boot->framebuffer, aperture, pt, 6, root + 1024)) return;
    bare_scanout_root = BIOS_PAGE_ROOT;
    bare_scanout_cache_init();
    /* Flush stale large translations even when PAT slot 4 was already WC. */
    __asm__ volatile("mov %0, %%cr3" :: "r"(bare_scanout_root) : "memory");
}
#endif

_Noreturn void bare_runtime(const BareBoot *boot)
{
    initialize_idt();
    bare_scanout_cache_init();
    bare_serial_init();
    if (!boot || boot->magic != BARE_BOOT_MAGIC || boot->version != BARE_BOOT_VERSION ||
        boot->size != sizeof(*boot) || boot->range_count > BARE_MAX_RANGES ||
        boot->cpu_bits != sizeof(uintptr_t) * 8) {
        bare_serial("Fenix86: invalid boot information\n");
        bare_halt();
    }
#if UINTPTR_MAX > UINT32_MAX
    prepare_bios_scanout(boot);
#endif
    bare_serial(boot->firmware == BARE_UEFI ? "Fenix86: after ExitBootServices " :
                                             "Fenix86: after BIOS handoff ");
    bare_serial(boot->cpu_bits == 64 ? "x86-64\n" : "IA-32\n");
    uint32_t cpuid_info[4];
    cpuid(1, 0, cpuid_info);
    bare_serial((cpuid_info[2] & (1u << 5)) ? "Fenix86: host VMX=yes" : "Fenix86: host VMX=no");
    cpuid(0x80000000, 0, cpuid_info);
    bool long_mode = false;
    if (cpuid_info[0] >= 0x80000001) {
        cpuid(0x80000001, 0, cpuid_info);
        long_mode = (cpuid_info[3] & (1u << 29)) != 0;
    }
    bare_serial(long_mode ? ", long mode=yes\n" : ", long mode=no\n");

#if UINTPTR_MAX > UINT32_MAX
    void bare_vmx_probe(void);
    bare_vmx_probe();
#endif

    BareBoot runtime_boot = *boot;
    if (bare_default_host_timing(&runtime_boot))
        runtime_boot.flags |= BARE_FAST_HOST_TIMING;
    bare_timer_init(&runtime_boot);
    bare_gpu_driver_set_boot_info(&runtime_boot);
    if (bare_gpu_driver_load_boot_fw_bundle() > 0u)
        bare_serial("Fenix86: loaded SHA-256 verified GPUFW.PAK bundle\n");
    else if (bare_gpu_driver_has_fw_bundle())
        bare_serial("Fenix86: rejected corrupt GPUFW.PAK bundle (CPU fallback)\n");
    try_bios_esp_gpu_firmware(&runtime_boot);
    bool timer_ok = false;
    for (unsigned i = 0; i < 1000000; ++i) {
        if (bare_time_us() >= 10000) {
            timer_ok = true;
            break;
        }
        cpu_pause();
    }
    bare_serial(timer_ok ? "Fenix86: host time advanced\n" : "Fenix86: host timer unavailable\n");
    BareFramebuffer framebuffer = boot->framebuffer;
    uint8_t native_edid[256];
    unsigned native_edid_bytes = 0;
    BareI945Output edid_source = BARE_I945_NO_OUTPUT;
    bool native_panel = false;
    if (boot->flags & BARE_NATIVE_DISPLAY) {
        const bool i945_gtt_saved = boot->display_kind == BARE_DISPLAY_I945 &&
                                    bare_display_i945_gtt_capture(boot, &framebuffer);
        if (boot->display_kind == BARE_DISPLAY_I945 && boot->display_mmio)
            native_edid_bytes = bare_display_i945_monitor(boot->display_mmio, &framebuffer,
                                                         timer_ok, native_edid, &edid_source, boot->panel_dtd,
                                                         boot->panel_ssc_mhz, &native_panel);
        BareDisplayResult mode = BARE_DISPLAY_UNCHANGED;
        if (boot->display_kind == BARE_DISPLAY_BOCHS)
            mode = bare_display_mode(&framebuffer, boot->display_mmio, 800, 600);
        else if (edid_source == BARE_I945_VGA)
            mode = bare_display_i945_vga_mode(&framebuffer, boot->display_mmio, boot->display_fb_offset,
                                             native_edid, native_edid_bytes);
        else if (native_panel)
            mode = bare_display_i945_lvds_window(&framebuffer, boot->display_mmio,
                                                 boot->display_fb_offset);
        if (mode == BARE_DISPLAY_CHANGED) {
            bare_serial("Fenix86: native host video mode 800x600\n");
        } else if (mode == BARE_DISPLAY_LOST) {
            framebuffer = (BareFramebuffer){0};
            bare_serial("Fenix86: native host video mode restore failed\n");
        } else {
            bare_serial("Fenix86: retaining firmware host video mode\n");
        }
        if (boot->display_kind == BARE_DISPLAY_I945) {
            if (!i945_gtt_saved)
                bare_serial("Fenix86: Intel 945 framebuffer GTT unverified\n");
            else if (bare_display_i945_gtt_retained(boot))
                bare_serial("Fenix86: Intel 945 framebuffer GTT retained\n");
            else
                bare_serial("Fenix86: Intel 945 framebuffer GTT changed\n");
        }
    }
    if (bare_framebuffer_valid(&framebuffer)) {
        paint_marker(&framebuffer);
        bare_serial("Fenix86: framebuffer written\n");
    } else if (boot->firmware == BARE_BIOS && framebuffer.format == BARE_VGA_TEXT) {
        bare_serial("Fenix86: VGA text fallback\n");
    }
    bare_serial("Fenix86: runtime ready\n");
    if (bare_framebuffer_valid(&framebuffer))
        bare_splash(&framebuffer);
    if (boot->rom.size && timer_ok) {
        bare_start_step("Detecting display and audio outputs");
        bool have_edid = false;
        if (boot->flags & (BARE_NATIVE_DISPLAY | BARE_DISPLAY_AUDIO)) {
            bare_display_audio_bind(boot, &framebuffer);
            if (boot->display_kind == BARE_DISPLAY_AMD_DCE) {
                const BareDisplayAudioRoute route = bare_display_audio_route();
                if (route.connector.object_id) {
                    bare_serial("Fenix86: Radeon ATOM connector ");
                    bare_serial_hex(route.connector.object_id);
                    bare_serial(" DDC ");
                    bare_serial_hex(route.connector.ddc);
                    bare_serial("\n");
                }
            }
            if (boot->display_kind == BARE_DISPLAY_AMD_DCE) {
                BareDisplayLink source;
                const unsigned bytes = bare_display_dce_edid(native_edid, &source);
                have_edid = bytes && guest_edid_set(native_edid, bytes);
                if (have_edid)
                    bare_serial(source == BARE_DISPLAY_LINK_HDMI ?
                                "Fenix86: guest monitor EDID from Radeon HDMI DDC\n" :
                                "Fenix86: guest monitor EDID from Radeon DisplayPort AUX\n");
            } else {
                BareDisplayLink source;
                const unsigned bytes = bare_display_ddi_edid(native_edid, &source);
                have_edid = bytes && guest_edid_set(native_edid, bytes);
                if (have_edid)
                    bare_serial(source == BARE_DISPLAY_LINK_HDMI ?
                                "Fenix86: guest monitor EDID from Intel HDMI DDC\n" :
                                "Fenix86: guest monitor EDID from Intel DisplayPort AUX\n");
            }
        }
        if (!have_edid && boot->edid_bytes <= sizeof(boot->edid))
            have_edid = guest_edid_set(boot->edid, boot->edid_bytes);
        if (!have_edid && native_edid_bytes) {
            have_edid = guest_edid_set(native_edid, native_edid_bytes);
            if (have_edid)
                bare_serial(edid_source == BARE_I945_LVDS ? "Fenix86: guest monitor EDID from Intel LVDS DDC\n" :
                                                           "Fenix86: guest monitor EDID from Intel VGA DDC\n");
        }
        if (have_edid)
            bare_serial("Fenix86: guest monitor EDID available\n");
        bare_guest(&runtime_boot, &framebuffer);
    }
#if UINTPTR_MAX > UINT32_MAX
    bare_svm_probe(NULL, NULL, 0);
#endif
    if (bare_start_error(timer_ok ? "Guest BIOS missing" : "Host timer unavailable",
                     "Restart from the installer and run Hardware test."))
        bare_failed_boot_wait();
    bare_halt();
}
