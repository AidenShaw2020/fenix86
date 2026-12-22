/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_INTEL_965_H
#define FENIX86_INTEL_965_H

#include <stdbool.h>
#include <stdint.h>

/* Mobile 965 has a 1 MiB GTTMMADR. Only the upper half can contain
 * 32-bit PTEs. Do not apply the G4x 2 MiB offset to this controller.
 * PGETBL_CTL bits 3:1 encode table size, bit 0 enables translation. */
enum {
    I965_BAR_BYTES = 0x100000,
    I965_GTT_OFFSET = 0x80000,
    I965_PGETBL_CTL = 0x2020,
    I965_PGTBL_ER = 0x2024,
    I965_RING_TAIL = 0x2030,
    I965_RING_HEAD = 0x2034,
    I965_RING_START = 0x2038,
    I965_RING_CONTROL = 0x203c,
    I965_HWS_PGA = 0x2080
};

static inline uint32_t i965_gtt_entries(uint32_t pci, uint32_t control)
{
    if (pci != 0x2a028086u || !(control & 1u) || !(control & 0xfffff000u))
        return 0;
    unsigned size = (control >> 1) & 7u;
    return size <= 2 ? (I965_GTT_OFFSET / sizeof(uint32_t)) >> size : 0;
}

/* Return a BAR-relative byte offset only for a complete in-range span.
 * Bounds alone do not confer ownership of any firmware mappings. */
static inline bool i965_gtt_span(uint32_t pci, uint32_t control, uint32_t bar_bytes,
                                 uint32_t first, uint32_t count, uint32_t *offset)
{
    uint32_t entries = i965_gtt_entries(pci, control);
    if (!offset || !count || first >= entries || count > entries - first ||
        bar_bytes < I965_GTT_OFFSET + (first + count) * sizeof(uint32_t))
        return false;
    *offset = I965_GTT_OFFSET + first * sizeof(uint32_t);
    return true;
}
/* Intel 965 PRM vol. 1, sections 8.2.1.4 and 8.8.1. The physical
 * status page has the same address bits as a PTE, without the mapping
 * type or valid bit. Never interpret a status page as a GGTT offset. */
static inline bool i965_page_address(uint32_t value, bool status, uint64_t *address)
{
    if (!address || (value & 0xf08u))
        return false;
    unsigned flags = value & 7u;
    if (status ? flags != 0 : (flags != 1 && flags != 7))
        return false;
    *address = (value & 0xfffff000u) | ((uint64_t)(value & 0xf0u) << 28);
    return true;
}

/* Diagnostic snapshot only. A disabled ring can still have pending
 * commands (PRM 8.5). Never infer ownership from this result. */
typedef struct {
    uint32_t control, errors, tail, head, start, ring, status;
} I965Snapshot;

static inline bool i965_snapshot(uint32_t pci, const volatile uint32_t *bar,
                                uint32_t bytes, I965Snapshot *result)
{
    if (pci != 0x2a028086u || !bar || !result || bytes < I965_BAR_BYTES)
        return false;
    I965Snapshot s;
    s.control = bar[I965_PGETBL_CTL / 4];
    if (!i965_gtt_entries(pci, s.control))
        return false;
    s.errors = bar[I965_PGTBL_ER / 4];
    s.ring = bar[I965_RING_CONTROL / 4];
    s.tail = bar[I965_RING_TAIL / 4];
    s.head = bar[I965_RING_HEAD / 4];
    s.start = bar[I965_RING_START / 4];
    s.status = bar[I965_HWS_PGA / 4];
    if (s.control != bar[I965_PGETBL_CTL / 4] || s.ring != bar[I965_RING_CONTROL / 4] ||
        s.errors == UINT32_MAX || s.ring == UINT32_MAX || s.head == UINT32_MAX ||
        s.tail == UINT32_MAX || s.start == UINT32_MAX || s.status == UINT32_MAX)
        return false;
    *result = s;
    return true;
}

/* GM965 display inventory. DISPBASE is a linear offset on this generation,
 * and the surface address is a separate register. No modesetting here. */
typedef struct {
    uint32_t vga, lvds, panel, power;
    struct {
        uint32_t config, source, plane, stride, surface, offset;
    } pipe[2];
} I965Display;

static inline bool i965_display_snapshot(uint32_t pci, const volatile uint32_t *bar,
                                          uint32_t bytes, I965Display *result)
{
    if (pci != 0x2a028086u || !bar || !result || bytes < I965_BAR_BYTES)
        return false;
    I965Display s;
    s.vga = bar[0x61100 / 4];
    s.lvds = bar[0x61180 / 4];
    s.panel = bar[0x61200 / 4];
    s.power = bar[0x61204 / 4];
    if (s.vga == UINT32_MAX || s.lvds == UINT32_MAX ||
        s.panel == UINT32_MAX || s.power == UINT32_MAX)
        return false;
    for (unsigned i = 0; i < 2; ++i) {
        const volatile uint32_t *p = bar + i * (0x1000 / 4);
        s.pipe[i].config = p[0x70008 / 4];
        s.pipe[i].source = p[0x6001c / 4];
        s.pipe[i].plane = p[0x70180 / 4];
        s.pipe[i].stride = p[0x70188 / 4];
        s.pipe[i].surface = p[0x7019c / 4];
        s.pipe[i].offset = p[0x70184 / 4];
        if (s.pipe[i].config == UINT32_MAX || s.pipe[i].source == UINT32_MAX ||
            s.pipe[i].plane == UINT32_MAX || s.pipe[i].stride == UINT32_MAX ||
            s.pipe[i].surface == UINT32_MAX || s.pipe[i].offset == UINT32_MAX ||
            s.pipe[i].config != p[0x70008 / 4] || s.pipe[i].plane != p[0x70180 / 4])
            return false;
    }
    if (s.vga != bar[0x61100 / 4] || s.lvds != bar[0x61180 / 4])
        return false;
    *result = s;
    return true;
}

/* Decode programmed linear primary planes only. Port selection, plane
 * selection and pipe index are independent. This cannot prove a sink is
 * physically connected or that its panel backlight is on. */
typedef struct {
    uint32_t width, height, pitch, start;
    unsigned pipe;
} I965Scanout;

static inline bool i965_scanout(const I965Display *s, bool panel, I965Scanout *out)
{
    if (!s || !out)
        return false;
    const uint32_t port = panel ? s->lvds : s->vga;
    const unsigned pipe = (port >> 30) & 1;
    if (!(port & 0x80000000u) ||
        (s->pipe[pipe].config & 0xc0000000u) != 0xc0000000u)
        return false;
    if (panel) {
        if (!pipe || (port & 0x300u) != 0x300u ||
            (s->panel & 0xb0000000u) != 0x80000000u || !(s->power & 1u))
            return false;
    } else if (port & 0xc00u) {
        return false;
    }
    const uint32_t source = s->pipe[pipe].source;
    I965Scanout result = { (source >> 16) + 1, (source & 0xffffu) + 1, 0, 0, pipe };
    if (result.width > 4096 || result.height > 4096)
        return false;
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t plane = s->pipe[i].plane;
        if (!(plane & 0x80000000u) || ((plane >> 24) & 3u) != pipe)
            continue;
        const uint32_t pitch = s->pipe[i].stride;
        const uint32_t base = s->pipe[i].surface, offset = s->pipe[i].offset;
        /* BGRX8888, linear, no 180-degree rotation. */
        if (result.pitch || (plane & 0x3c008400u) != 0x18000000u ||
            (base & 4095u) || (offset & 3u) || (pitch & 63u) ||
            pitch < result.width * 4 || pitch > 16384 ||
            (uint64_t)base + offset + (uint64_t)(result.height - 1) * pitch +
                result.width * 4 > (UINT64_C(1) << 32))
            return false;
        result.pitch = pitch;
        result.start = base + offset;
    }
    if (!result.pitch)
        return false;
    *out = result;
    return true;
}

static inline bool i965_shared_scanout(const I965Display *s)
{
    I965Scanout panel, vga;
    return i965_scanout(s, true, &panel) && i965_scanout(s, false, &vga) &&
           panel.width == vga.width && panel.height == vga.height &&
           panel.pitch == vga.pitch && panel.start == vga.start;
}
#endif
