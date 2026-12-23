/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display.h"
#include "pci_host.h"

enum {
    QEMU_VGA_ID = 0x11111234, INTEL_945GM_ID = 0x27a28086, INTEL_945GME_ID = 0x27ae8086,
    I945_ASLS = 0xfc, I945_MSAC_DWORD = 0x60,
    I945_MMADR = 0x10, I945_GMADR = 0x18, I945_GTTADR = 0x1c, I945_PMCS = 0xd4,
    I945_PGETBL_CTL = 0x2020, I945_PGETBL_ENABLED = 1, I945_PTE_VALID = 1,
    I945_PAGE_BYTES = 4096,
    BOCHS_MMIO_BYTES = 4096, I945_MMIO_BYTES = 512 * 1024,
    DDI_MMIO_ALIGN = 16 * 1024 * 1024, DDI_DISPLAY_BYTES = 1024 * 1024,
    SKL_GGC = 0x50, SKL_PMCAP = 0xd0, SKL_PMCSR = 0xd4,
    SKL_GTT_OFFSET = 8 * 1024 * 1024,
    I945_APERTURE_BYTES = 256 * 1024 * 1024,
    DCE_APERTURE_BYTES = 256 * 1024 * 1024, DCE_MMIO_BYTES = 128 * 1024,
    BOCHS_ID = 0, BOCHS_WIDTH, BOCHS_HEIGHT, BOCHS_DEPTH, BOCHS_ENABLE, BOCHS_BANK,
    BOCHS_PITCH, BOCHS_ROWS, BOCHS_X_OFFSET, BOCHS_Y_OFFSET,
    BOCHS_ACTIVE = 1, BOCHS_LINEAR = 0x40, BOCHS_KEEP_VRAM = 0x80,
    BOCHS_APERTURE_REGS = 0x500,
};

typedef struct {
    uint16_t width, height, depth, enable, pitch, x_offset, y_offset;
} BochsMode;

static BochsMode bochs_read(volatile uint16_t *regs)
{
    return (BochsMode){regs[BOCHS_WIDTH], regs[BOCHS_HEIGHT], regs[BOCHS_DEPTH],
                       regs[BOCHS_ENABLE], regs[BOCHS_PITCH], regs[BOCHS_X_OFFSET],
                       regs[BOCHS_Y_OFFSET]};
}

static void bochs_write(volatile uint16_t *regs, BochsMode mode)
{
    regs[BOCHS_ENABLE] = 0;
    regs[BOCHS_DEPTH] = mode.depth;
    regs[BOCHS_WIDTH] = mode.width;
    regs[BOCHS_HEIGHT] = mode.height;
    regs[BOCHS_ENABLE] = mode.enable | BOCHS_KEEP_VRAM;
    regs[BOCHS_PITCH] = mode.pitch;
    regs[BOCHS_X_OFFSET] = mode.x_offset;
    regs[BOCHS_Y_OFFSET] = mode.y_offset;
}

static bool bochs_matches(BochsMode expected, BochsMode observed)
{
    return expected.width == observed.width && expected.height == observed.height &&
           expected.depth == observed.depth && expected.pitch == observed.pitch &&
           ((expected.enable ^ observed.enable) & ~BOCHS_KEEP_VRAM) == 0 &&
           expected.x_offset == observed.x_offset && expected.y_offset == observed.y_offset;
}

#define SKL_BDF UINT32_C(0x80001000)

static bool i945_id(uint32_t id)
{
    return id == INTEL_945GM_ID || id == INTEL_945GME_ID;
}

static uintptr_t i945_gtt_base(BarePci device, uint64_t registers, uint64_t aperture)
{
    const uint32_t base = bare_pci_read(device, I945_GTTADR);
    if ((device.address & 0x700) || base < 0x100000 || (base & (BARE_I945_GTT_BYTES - 1)) ||
        (base < registers + I945_MMIO_BYTES && registers < (uint64_t)base + BARE_I945_GTT_BYTES) ||
        (base < aperture + I945_APERTURE_BYTES && aperture < (uint64_t)base + BARE_I945_GTT_BYTES))
        return 0;
    return base;
}

static uintptr_t intel_ddi_ggtt(BarePci pci, uint32_t id, uintptr_t regs, uint64_t aperture)
{
    /* Skylake and UHD 630 (3e92) share the 8 MiB GGTT offset.
     * Sleep/resume qualification is checked separately in laptop/suspend.c. */
    if (pci.address != SKL_BDF || !bare_display_ddi_id(id) ||
        ((id & 0xff00ffff) != 0x19008086 && id != 0x3e928086u) ||
        !(bare_pci_read(pci, 4) & 2) || (bare_pci_read(pci, SKL_PMCAP) & 0xff) != 1 ||
        (bare_pci_read(pci, SKL_PMCSR) & 3) || !(bare_pci_read(pci, SKL_GGC) & 0xc0) ||
        !regs || !aperture ||
        (regs < aperture + BARE_DDI_APERTURE_BYTES && aperture < (uint64_t)regs + DDI_MMIO_ALIGN))
        return 0;
    return regs + SKL_GTT_OFFSET;
}

BareDisplayAdapter bare_display_probe(const BareFramebuffer *framebuffer)
{
    if (!bare_framebuffer_valid(framebuffer))
        return (BareDisplayAdapter){0};

    BarePci device;
    unsigned cursor = 0;
    while (bare_pci_next(0x0300, &cursor, &device)) {
        const uint32_t id = bare_pci_read(device, 0);
        if (!(bare_pci_read(device, 4) & 2))
            continue;

        if (id == QEMU_VGA_ID && framebuffer->format == BARE_PIXELS_BGRX &&
            bare_pci_mmio32(device, 0x10, BOCHS_MMIO_BYTES) == framebuffer->span.base) {
            const uintptr_t registers = bare_pci_mmio32(device, 0x18, BOCHS_MMIO_BYTES);
            if (registers)
                return (BareDisplayAdapter){.registers = registers, .bytes = BOCHS_MMIO_BYTES, .kind = BARE_DISPLAY_BOCHS};
        }

        if (bare_display_ddi_id(id)) {
            const uintptr_t aperture = bare_pci_mmio(device, 0x18, BARE_DDI_APERTURE_BYTES, true);
            const uintptr_t regs = bare_pci_mmio32(device, 0x10, DDI_MMIO_ALIGN);
            if (!aperture || !regs || framebuffer->span.base < aperture)
                continue;
            const uint64_t offset = framebuffer->span.base - aperture;
            if (offset >= BARE_DDI_APERTURE_BYTES || framebuffer->span.size > BARE_DDI_APERTURE_BYTES - offset)
                continue;
            return (BareDisplayAdapter){
                .registers = regs, .bytes = DDI_DISPLAY_BYTES, .kind = BARE_DISPLAY_INTEL_DDI,
                .pci_id = id, .pci_address = device.address, .opregion = bare_pci_read(device, I945_ASLS),
                .framebuffer_offset = (uint32_t)offset,
                .ddi_ggtt = intel_ddi_ggtt(device, id, regs, aperture),
            };
        }

        if (bare_display_dce_id(id) && !(device.address & 0x700)) {
            const uintptr_t aperture = bare_pci_mmio(device, 0x10, DCE_APERTURE_BYTES, true);
            const uintptr_t regs = bare_pci_mmio32(device, 0x24, DCE_MMIO_BYTES);
            if (!aperture || !regs || framebuffer->span.base < aperture)
                continue;
            const uint64_t offset = framebuffer->span.base - aperture;
            if (offset >= DCE_APERTURE_BYTES || framebuffer->span.size > DCE_APERTURE_BYTES - offset)
                continue;
            return (BareDisplayAdapter){
                .registers = regs, .bytes = DCE_MMIO_BYTES, .kind = BARE_DISPLAY_AMD_DCE,
                .pci_id = id, .pci_address = device.address, .framebuffer_offset = (uint32_t)offset,
            };
        }

        if (i945_id(id)) {
            /* Mobile 945 defines only the 256 MiB aperture encoding. */
            if (((bare_pci_read(device, I945_MSAC_DWORD) >> 16) & 3) != 2)
                continue;
            const uintptr_t aperture = bare_pci_mmio32(device, I945_GMADR, I945_APERTURE_BYTES);
            if (!aperture || (aperture & (I945_APERTURE_BYTES - 1)) || framebuffer->span.base < aperture)
                continue;
            const uint64_t offset = framebuffer->span.base - aperture;
            if (offset >= I945_APERTURE_BYTES || framebuffer->span.size > I945_APERTURE_BYTES - offset)
                continue;

            const uintptr_t registers = bare_pci_mmio32(device, I945_MMADR, I945_MMIO_BYTES);
            if (registers)
                return (BareDisplayAdapter){
                    .registers = registers, .bytes = I945_MMIO_BYTES, .kind = BARE_DISPLAY_I945,
                    .pci_id = id, .pci_address = device.address,
                    .opregion = bare_pci_read(device, I945_ASLS),
                    .framebuffer_offset = (uint32_t)offset,
                    .i945_gtt = i945_gtt_base(device, registers, aperture),
                };
        }
    }
    return (BareDisplayAdapter){0};
}

/* Only the BSP compares these entries, with the guest and its display worker stopped. */
static struct {
    uint32_t pci_id, ggc;
    unsigned first, count;
    uint64_t entries[BARE_DDI_GGTT_BYTES / sizeof(uint64_t)];
} ddi_snapshot;

static bool ddi_mapping(const BareBoot *boot, uint32_t id, uint32_t ggc)
{
    const BarePci pci = {boot->display_pci};
    if (boot->display_kind != BARE_DISPLAY_INTEL_DDI || pci.address != SKL_BDF ||
        !boot->display_ddi_ggtt || boot->framebuffer.span.base < boot->display_fb_offset ||
        bare_pci_read(pci, 0) != id || (bare_pci_read(pci, SKL_GGC) & 0xffff) != ggc)
        return false;
    const uintptr_t regs = bare_pci_mmio32(pci, 0x10, DDI_MMIO_ALIGN);
    const uint64_t aperture = boot->framebuffer.span.base - boot->display_fb_offset;
    return regs == boot->display_mmio &&
           bare_pci_mmio(pci, 0x18, BARE_DDI_APERTURE_BYTES, true) == aperture &&
           intel_ddi_ggtt(pci, id, regs, aperture) == boot->display_ddi_ggtt;
}

bool bare_display_ddi_ggtt_retained(const BareBoot *boot)
{
    if (!ddi_snapshot.count || !ddi_mapping(boot, ddi_snapshot.pci_id, ddi_snapshot.ggc))
        return false;
    const volatile uint64_t *table = (const void *)(uintptr_t)boot->display_ddi_ggtt;
    for (unsigned i = 0; i < ddi_snapshot.count; ++i)
        if (table[ddi_snapshot.first + i] != ddi_snapshot.entries[i])
            return false;
    return ddi_mapping(boot, ddi_snapshot.pci_id, ddi_snapshot.ggc);
}

bool bare_display_ddi_ggtt_capture(const BareBoot *boot, const BareFramebuffer *framebuffer)
{
    ddi_snapshot.count = 0;
    if (boot->display_pci != SKL_BDF || !bare_framebuffer_valid(framebuffer) ||
        (framebuffer->format != BARE_PIXELS_BGRX && framebuffer->format != BARE_PIXELS_RGBX) ||
        framebuffer->span.base != boot->framebuffer.span.base)
        return false;

    const uint32_t offset = boot->display_fb_offset;
    const uint64_t bytes = (uint64_t)(framebuffer->height - 1) * framebuffer->stride_bytes +
                           (uint64_t)framebuffer->width * 4;
    if ((offset & 4095) || offset >= BARE_DDI_APERTURE_BYTES ||
        bytes > BARE_DDI_APERTURE_BYTES - offset)
        return false;

    const BarePci pci = {boot->display_pci};
    const uint32_t id = bare_pci_read(pci, 0), ggc = bare_pci_read(pci, SKL_GGC) & 0xffff;
    if (!ddi_mapping(boot, id, ggc))
        return false;
    const volatile uint64_t *table = (const void *)(uintptr_t)boot->display_ddi_ggtt;
    const unsigned first = offset / 4096;
    const unsigned last = (unsigned)((offset + bytes - 1) / 4096);
    for (unsigned i = first; i <= last; ++i) {
        const uint64_t entry = table[i];
        if (!(entry & 1) || entry == UINT64_MAX)
            return false;
        ddi_snapshot.entries[i - first] = entry;
    }
    ddi_snapshot.pci_id = id;
    ddi_snapshot.ggc = ggc;
    ddi_snapshot.first = first;
    ddi_snapshot.count = last - first + 1;
    if (bare_display_ddi_ggtt_retained(boot))
        return true;
    ddi_snapshot.count = 0;
    return false;
}

/* Only the BSP accesses this snapshot, with no graphics jobs outstanding. */
static struct {
    uint32_t pci_id, control, first, count;
    uint32_t entries[BARE_I945_GTT_BYTES / sizeof(uint32_t)];
} i945_snapshot;

static uint32_t i945_gtt_control(const BareBoot *boot, uint32_t id)
{
    const BarePci device = {boot->display_pci};
    if (boot->display_kind != BARE_DISPLAY_I945 || !boot->display_mmio ||
        !boot->display_i945_gtt || (device.address & 0xff0007ff) != 0x80000000 ||
        !i945_id(id) || bare_pci_read(device, 0) != id || !(bare_pci_read(device, 4) & 2) ||
        (bare_pci_read(device, I945_PMCS) & 3) ||
        ((bare_pci_read(device, I945_MSAC_DWORD) >> 16) & 3) != 2 ||
        bare_pci_read(device, I945_MMADR) != boot->display_mmio ||
        boot->framebuffer.span.base < boot->display_fb_offset)
        return 0;

    const uint64_t aperture = boot->framebuffer.span.base - boot->display_fb_offset;
    if (!aperture || (aperture & (I945_APERTURE_BYTES - 1)) ||
        bare_pci_mmio32(device, I945_GMADR, I945_APERTURE_BYTES) != aperture ||
        i945_gtt_base(device, boot->display_mmio, aperture) != boot->display_i945_gtt)
        return 0;

    const volatile uint32_t *mmio = (const void *)(uintptr_t)boot->display_mmio;
    const uint32_t control = mmio[I945_PGETBL_CTL / sizeof(uint32_t)];
    return control != UINT32_MAX && (control & I945_PGETBL_ENABLED) &&
           (control & ~(I945_PAGE_BYTES - 1u)) ? control : 0;
}

bool bare_display_i945_gtt_retained(const BareBoot *boot)
{
    if (!i945_snapshot.count || i945_snapshot.control != i945_gtt_control(boot, i945_snapshot.pci_id))
        return false;
    const volatile uint32_t *table = (const void *)(uintptr_t)boot->display_i945_gtt;
    for (unsigned i = 0; i < i945_snapshot.count; ++i)
        if (table[i945_snapshot.first + i] != i945_snapshot.entries[i])
            return false;
    return i945_snapshot.control == i945_gtt_control(boot, i945_snapshot.pci_id);
}

bool bare_display_i945_gtt_capture(const BareBoot *boot, const BareFramebuffer *framebuffer)
{
    i945_snapshot.count = 0;
    if (!boot->display_i945_gtt || !bare_framebuffer_valid(framebuffer) ||
        framebuffer->format != BARE_PIXELS_BGRX || framebuffer->span.base != boot->framebuffer.span.base)
        return false;

    const uint32_t offset = boot->display_fb_offset;
    const uint64_t bytes = (uint64_t)(framebuffer->height - 1) * framebuffer->stride_bytes +
                           (uint64_t)framebuffer->width * 4;
    if (offset >= I945_APERTURE_BYTES || bytes > I945_APERTURE_BYTES - offset)
        return false;

    if ((boot->display_pci & 0xff0007ff) != 0x80000000)
        return false;
    const uint32_t id = bare_pci_read((BarePci){boot->display_pci}, 0);
    const uint32_t control = i945_gtt_control(boot, id);
    if (!control)
        return false;
    const unsigned first = offset / I945_PAGE_BYTES;
    const unsigned last = (unsigned)((offset + bytes - 1) / I945_PAGE_BYTES);
    const volatile uint32_t *table = (const void *)(uintptr_t)boot->display_i945_gtt;
    for (unsigned i = first; i <= last; ++i) {
        const uint32_t entry = table[i];
        if (entry == UINT32_MAX || !(entry & I945_PTE_VALID))
            return false;
        i945_snapshot.entries[i - first] = entry;
    }

    i945_snapshot.pci_id = id;
    i945_snapshot.control = control;
    i945_snapshot.first = first;
    i945_snapshot.count = last - first + 1;
    if (bare_display_i945_gtt_retained(boot))
        return true;
    i945_snapshot.count = 0;
    return false;
}

static bool dce_audio;

void bare_display_audio_bind(const BareBoot *boot, const BareFramebuffer *framebuffer)
{
    dce_audio = boot->display_kind == BARE_DISPLAY_AMD_DCE && bare_display_dce_bind(boot, framebuffer);
    if (!dce_audio)
        bare_display_intel_bind(boot, framebuffer);
}

BareDisplayAudioRoute bare_display_audio_route(void)
{
    return dce_audio ? bare_display_dce_route() : bare_display_intel_route();
}

BareDisplayResult bare_display_mode(BareFramebuffer *framebuffer, uintptr_t registers,
                                    unsigned width, unsigned height)
{
    if (!registers || !bare_framebuffer_valid(framebuffer) || framebuffer->format != BARE_PIXELS_BGRX ||
        !width || width > UINT16_MAX || !height || height > UINT16_MAX)
        return BARE_DISPLAY_UNCHANGED;

    const BareFramebuffer candidate = {
        .span = framebuffer->span, .width = width, .height = height,
        .stride_bytes = width * 4, .format = BARE_PIXELS_BGRX,
    };
    if (!bare_framebuffer_valid(&candidate))
        return BARE_DISPLAY_UNCHANGED;

    volatile uint16_t *regs = (void *)(registers + BOCHS_APERTURE_REGS);
    if (regs[BOCHS_ID] != 0xb0c5)
        return BARE_DISPLAY_UNCHANGED;
    const BochsMode original = bochs_read(regs);
    const unsigned active = BOCHS_ACTIVE | BOCHS_LINEAR;
    if ((original.enable & active) != active || original.width != framebuffer->width ||
        original.height != framebuffer->height || original.depth != 32 ||
        original.pitch * 4u != framebuffer->stride_bytes || original.x_offset ||
        original.y_offset || regs[BOCHS_BANK])
        return BARE_DISPLAY_UNCHANGED;

    const BochsMode requested = {width, height, 32, active, width, 0, 0};
    bochs_write(regs, requested);
    if (bochs_matches(requested, bochs_read(regs))) {
        *framebuffer = candidate;
        return BARE_DISPLAY_CHANGED;
    }
    bochs_write(regs, original);
    return bochs_matches(original, bochs_read(regs)) ? BARE_DISPLAY_UNCHANGED : BARE_DISPLAY_LOST;
}
