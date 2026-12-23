/*
 * The wyseDOS GPU render channel; see wgpu.h. This file is the PCI device and
 * its registers, independent of the GPU: the platform's WgpuBackend does the
 * engine work.
 */
#include "wgpu.h"
#include <stdlib.h>
#include <string.h>

void *pcmalloc(long size);

#define REG_BYTES 4096u

struct WgpuState {
    PCIDevice *pci;
    WgpuBackend be;
    uint32_t bar0, bar2;                /* 0: unmapped */
    bool opened, open_failed;
    WgpuInfo info;
    uint32_t fence_offset, submit_result, submitted, submits;
    uint32_t resets_seen, resets_acked;
    uint32_t user_3d_submits;
    bool resident_active;
    WgpuColorWindow resident_window;
    WgpuColorWindow parked_window;
    bool parked_valid;
};

/* BAR0 always contains device registers. BAR2 may only be exposed as
 * ordinary guest memory when the backend explicitly owns a private,
 * CPU-coherent allocation and has no special store or mapping hooks. */
bool wgpu_overlaps(const WgpuState *s, uint32_t base, uint64_t end)
{
    return s && ((s->bar0 && base < (uint64_t)s->bar0 + REG_BYTES && s->bar0 < end) ||
                 (s->bar2 && base < (uint64_t)s->bar2 + s->be.aperture_size && s->bar2 < end));
}

bool wgpu_register_dword(const WgpuState *s, uint32_t addr)
{
    return s && s->bar0 && !(addr & 3u) && addr - s->bar0 <= REG_BYTES - 4u;
}

static bool private_commands(const WgpuState *s)
{
    if (!s || !s->be.private_ram || s->be.write || s->be.map_aperture || s->be.submit)
        return false;
    return !s->be.resident_begin || (s->be.isolated_commands && s->be.aperture &&
        s->be.aperture_size && !((uintptr_t)s->be.aperture & 4095u) &&
        !(s->be.aperture_size & 4095u));
}

bool wgpu_ram_window(const WgpuState *s, uint32_t *base, uint32_t *size, uint8_t **ram)
{
    if (!private_commands(s) || !s->bar2 ||
        (s->bar0 && (uint64_t)s->bar0 + REG_BYTES > s->bar2 &&
         s->bar0 < (uint64_t)s->bar2 + s->be.aperture_size))
        return false;
    *base = s->bar2;
    *size = s->be.aperture_size;
    *ram = s->be.aperture;
    return true;
}

#if defined(FENIX86_BUILD)
bool wgpu_private_bar(const WgpuState *s, const PCIBus *bus, uint32_t *base, uint32_t *size, uint8_t **ram)
{
    return wgpu_ram_window(s, base, size, ram) &&
           bare_pci_bar_is_exclusive(bus, s->pci, 2, *base, *size);
}
#endif

static void set_bar(void *opaque, int bar, uint32_t addr, bool enabled)
{
    WgpuState *s = opaque;
    if (bar == 0) {
        s->bar0 = enabled ? addr : 0;
    } else if (bar == 2) {
        s->bar2 = enabled ? addr : 0;
        if (s->be.map_aperture) s->be.map_aperture(s->be.opaque, addr, enabled);
    }
}

WgpuState *wgpu_init(PCIBus *bus, const WgpuBackend *backend)
{
    if (!backend || !backend->aperture || backend->aperture_size < (1u << 20) ||
        (backend->aperture_size & (backend->aperture_size - 1)))
        return NULL;
    WgpuState *s = pcmalloc(sizeof *s);
    if (!s) return NULL;
    memset(s, 0, sizeof *s);
    s->be = *backend;
    s->pci = pci_register_device(bus, "F86GCU", -1, 0x8086, 0x22b0, 0x00, 0x0b40);
    if (!s->pci) return NULL;
    pci_device_set_config16(s->pci, PCI_SUBSYSTEM_VENDOR_ID, WGPU_SUBSYSTEM_VENDOR);
    pci_device_set_config16(s->pci, PCI_SUBSYSTEM_ID, WGPU_SUBSYSTEM_ID);
    pci_register_bar(s->pci, 0, REG_BYTES, PCI_ADDRESS_SPACE_MEM, s, set_bar);
    pci_register_bar(s->pci, 2, s->be.aperture_size, PCI_ADDRESS_SPACE_MEM_PREFETCH, s, set_bar);
    return s;
}

bool wgpu_select_cpu_batches(WgpuState *s)
{
    if (!s || s->opened || s->open_failed || s->resident_active || s->parked_valid ||
        s->submits || !s->be.isolated_commands || !private_commands(s) ||
        !s->be.resident_begin || !s->be.texture_batch || s->be.stage_color_copy ||
        s->be.resident_present || s->be.resident_release)
        return false;
    /* CPU batches write the LFB directly. Keep individual triangle callbacks,
     * but never leave a second, GPU-resident copy of the same surface. */
    s->be.resident_begin = NULL;
    s->be.resident_switch = NULL;
    s->be.resident_draw = NULL;
    s->be.resident_end = NULL;
    s->be.resident_flat = NULL;
    s->be.resident_fill = NULL;
    s->be.resident_disjoint_fill = NULL;
    s->be.resident_fog = false;
    s->be.flat_batch = true;
    return true;
}

static bool ensure_open(WgpuState *s)
{
    if (s->opened) return true;
    if (s->open_failed) return false;
    WgpuInfo info = { 0 };
    if (!s->be.open || !s->be.open(s->be.opaque, &info)) {
        s->open_failed = true;
        return false;
    }
    s->info = info;
    s->opened = true;
    s->resets_seen = s->resets_acked = s->be.resets ? s->be.resets(s->be.opaque) : 0;
    return true;
}

static uint32_t aperture_word(WgpuState *s, uint32_t offset)
{
    uint32_t v;
    s->be.sync(s->be.opaque, s->be.aperture + offset, 4);
    memcpy(&v, s->be.aperture + offset, 4);
    return v;
}

/* Every store of the monitor's into the aperture: see WgpuBackend.write. */
static void aperture_store(WgpuState *s, uint8_t *p, const void *src, uint32_t bytes)
{
    if (s->be.write) {
        s->be.write(s->be.opaque, p, src, bytes);
        return;
    }
    memcpy(p, src, bytes);
    s->be.sync(s->be.opaque, p, bytes);
}

static void set_aperture_word(WgpuState *s, uint32_t offset, uint32_t v)
{
    aperture_store(s, s->be.aperture + offset, &v, 4);
}

static bool fence_offset_valid(const WgpuState *s)
{
    return !(s->fence_offset & 7) && s->fence_offset <= s->be.aperture_size - 8;
}

/* After an engine reset nothing will write the fences still owed: write the
 * last one so that waiters wake, and report ERROR. */
static void notice_resets(WgpuState *s)
{
    if (!s->opened || !s->be.resets) return;
    uint32_t resets = s->be.resets(s->be.opaque);
    if (resets == s->resets_seen) return;
    s->resets_seen = resets;
    if (s->submits && fence_offset_valid(s)) set_aperture_word(s, s->fence_offset, s->submitted);
}

static uint32_t status(WgpuState *s)
{
    if (!ensure_open(s)) return 0;
    uint32_t engine = s->be.status ? s->be.status(s->be.opaque) : 0;
    notice_resets(s);
    return (engine & (WGPU_STATUS_READY | WGPU_STATUS_BUSY)) |
           (s->resets_seen != s->resets_acked ? WGPU_STATUS_ERROR : 0);
}

_Static_assert(sizeof(WgpuRectCommand) == 64, "F86GCU rectangle ABI");

static bool rect_span(const WgpuRectLocation *loc, const WgpuRectCommand *cmd,
                      uint32_t limit, uint64_t *first, uint64_t *end)
{
    uint32_t pixel = cmd->pixel_bytes;
    uint64_t right = ((uint64_t)loc->x + cmd->width) * pixel;
    if (right > loc->pitch || (loc->offset | loc->pitch) % pixel)
        return false;
    /* Bound the row index before multiplication, even for near-4GiB locations. */
    uint64_t last_y = (uint64_t)loc->y + cmd->height - 1;
    if (last_y > limit / loc->pitch)
        return false;
    *first = loc->offset + (uint64_t)loc->y * loc->pitch + (uint64_t)loc->x * pixel;
    *end = loc->offset + last_y * loc->pitch + right;
    return *end <= limit;
}

static void resident_range(const WgpuColorWindow *w, uint64_t *first, uint64_t *end)
{
    *first = w->color_offset + (uint64_t)w->y * w->color_pitch + 2u * w->x;
    *end = w->color_offset + ((uint64_t)w->y + w->height - 1) * w->color_pitch +
           2u * (w->x + w->width);
}

static bool range_overlaps_window(const WgpuColorWindow *window, uint64_t begin, uint64_t end)
{
    uint64_t window_begin, window_end;
    resident_range(window, &window_begin, &window_end);
    return begin < window_end && window_begin < end;
}

static int submit_rectangle(WgpuState *s, uint32_t at, uint32_t bytes, uint32_t fence, bool resident)
{
    if (resident ? !s->be.resident_fill : !s->be.rectangle)
        return WGPU_SUBMIT_BAD_DESCRIPTOR;
    WgpuRectCommand cmd;
    if (bytes != sizeof(cmd))
        return WGPU_SUBMIT_BAD_DESCRIPTOR;
    s->be.sync(s->be.opaque, s->be.aperture + at, sizeof(cmd));
    memcpy(&cmd, s->be.aperture + at, sizeof(cmd));
    uint64_t dst, dst_end, src, src_end;
    if (!cmd.width || !cmd.height || (cmd.pixel_bytes != 2 && cmd.pixel_bytes != 4) ||
        cmd.reserved[0] || cmd.reserved[1] || cmd.reserved[2] ||
        !rect_span(&cmd.dst, &cmd, s->be.lfb_size, &dst, &dst_end))
        return WGPU_SUBMIT_BAD_DESCRIPTOR;
    if (resident && (cmd.op != WGPU_RECT_FILL || cmd.pixel_bytes != 2))
        return WGPU_SUBMIT_BAD_DESCRIPTOR;
    switch (cmd.op) {
    case WGPU_RECT_FILL:
        if (cmd.src.offset || cmd.src.pitch || cmd.src.x || cmd.src.y ||
            (cmd.pixel_bytes == 2 && cmd.color > 0xffff))
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
        break;
    case WGPU_RECT_COPY:
        if (cmd.color || !rect_span(&cmd.src, &cmd, s->be.lfb_size, &src, &src_end) ||
            (src < dst_end && dst < src_end))
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
        break;
    default:
        return WGPU_SUBMIT_BAD_DESCRIPTOR;
    }
    if (status(s) & WGPU_STATUS_BUSY)
        return WGPU_SUBMIT_RING_FULL;
    if (resident) {
        if (s->parked_valid && range_overlaps_window(&s->parked_window, dst, dst_end))
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
        /* Bounding spans are deliberately conservative around row padding. */
        if (s->be.resident_disjoint_fill &&
            !range_overlaps_window(&s->resident_window, dst, dst_end))
            return s->be.resident_disjoint_fill(s->be.opaque, &cmd);
        return s->be.resident_fill(s->be.opaque, &cmd) ? WGPU_SUBMIT_OK : WGPU_SUBMIT_NO_ENGINE;
    }
    /* Advance the fence only after the complete rectangle is observable. */
    int result = s->be.rectangle(s->be.opaque, &cmd);
    if (result == WGPU_SUBMIT_OK)
        set_aperture_word(s, s->fence_offset, fence);
    return result;
}

_Static_assert(sizeof(WgpuTriangleCommand) == 80, "F86GCU triangle ABI");
_Static_assert(sizeof(WgpuTextureTriangleCommand) == 140, "F86GCU textured triangle ABI");

static bool triangle_surface_fits(uint32_t offset, uint32_t pitch, uint32_t width,
                                  uint32_t height, uint32_t pixel, uint32_t limit)
{
    const uint32_t row = width * pixel;
    const uint64_t end = offset + (uint64_t)(height - 1) * pitch + row;
    return row <= pitch && (offset | pitch) % pixel == 0 && end <= limit;
}

static bool texture_valid(const WgpuTriangleTexture *texture, uint32_t limit,
                          const WgpuTriangleCommand *cmd, const WgpuBackend *backend)
{
    const uint32_t packed_formats = WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444;
    const uint32_t packed = texture->flags & packed_formats;
    const bool repeat = (texture->flags & WGPU_TEXTURE_REPEAT) != 0;
    const uint32_t mixed = texture->flags & WGPU_TEXTURE_MIXED_AXES;
    const uint32_t mirror = texture->flags & WGPU_TEXTURE_MIRROR_AXES;
    if (!texture->width || !texture->height || texture->width > WGPU_TRIANGLE_MAX_DIMENSION ||
        texture->height > WGPU_TRIANGLE_MAX_DIMENSION ||
        (texture->pixel_bytes != 2 && texture->pixel_bytes != 4) ||
        (texture->flags & ~(WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_MODULATE |
                            WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA |
                            WGPU_TEXTURE_REPEAT | WGPU_TEXTURE_MIXED_AXES |
                            WGPU_TEXTURE_MIRROR_AXES | packed_formats)) ||
        (packed && (packed == packed_formats || texture->pixel_bytes != 2 || !backend->texture_packed16)) ||
        ((repeat || mixed) && !backend->texture_repeat) ||
        (mixed && (!backend->texture_address_uv || repeat || mixed == WGPU_TEXTURE_MIXED_AXES)) ||
        (mirror && (!backend->texture_mirror || repeat ||
                    ((mirror & WGPU_TEXTURE_MIRROR_U) && (mixed & WGPU_TEXTURE_REPEAT_U)) ||
                    ((mirror & WGPU_TEXTURE_MIRROR_V) && (mixed & WGPU_TEXTURE_REPEAT_V)))) ||
        ((texture->flags & (WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA)) &&
         (!backend->texture_alpha || (texture->pixel_bytes != 4 && !packed))) ||
        !triangle_surface_fits(texture->offset, texture->pitch, texture->width,
                              texture->height, texture->pixel_bytes, limit) ||
        !wgpu_triangle_surfaces_disjoint(texture->offset, texture->pitch,
            texture->width * texture->pixel_bytes, texture->height,
            cmd->color_offset, cmd->color_pitch, cmd->width * cmd->pixel_bytes, cmd->height) ||
        ((cmd->flags & WGPU_TRIANGLE_DEPTH_TEST) &&
         !wgpu_triangle_surfaces_disjoint(texture->offset, texture->pitch,
            texture->width * texture->pixel_bytes, texture->height,
            cmd->depth_offset, cmd->depth_pitch, cmd->width * 2, cmd->height)))
        return false;
    const bool per_axis = mixed || mirror;
    const bool periodic_u = repeat || (mixed & WGPU_TEXTURE_REPEAT_U) || (mirror & WGPU_TEXTURE_MIRROR_U);
    const bool periodic_v = repeat || (mixed & WGPU_TEXTURE_REPEAT_V) || (mirror & WGPU_TEXTURE_MIRROR_V);
    const uint32_t bias_u = per_axis && !periodic_u ? WGPU_TEXTURE_CLAMP_BIAS : 0;
    const uint32_t bias_v = per_axis && !periodic_v ? WGPU_TEXTURE_CLAMP_BIAS : 0;
    const uint32_t maximum_u = periodic_u ? WGPU_TEXTURE_REPEAT_MAX : bias_u ? 2 * bias_u : WGPU_TEXTURE_ONE;
    const uint32_t maximum_v = periodic_v ? WGPU_TEXTURE_REPEAT_MAX : bias_v ? 2 * bias_v : WGPU_TEXTURE_ONE;
    for (unsigned i = 0; i < 3; ++i) {
        const WgpuTextureVertex *vertex = &texture->vertices[i];
        if (!vertex->q || vertex->q > UINT16_MAX ||
            vertex->u + bias_u > maximum_u || vertex->v + bias_v > maximum_v)
            return false;
    }
    return true;
}

static bool triangle_valid(const WgpuState *s, const WgpuTextureTriangleCommand *packet, bool textured)
{
    const WgpuTriangleCommand cmd = packet->triangle;
    const uint32_t depth_controls = WGPU_TRIANGLE_DEPTH_READ_ONLY | WGPU_TRIANGLE_COMPARE_MASK;
    const bool gouraud = (cmd.flags & WGPU_TRIANGLE_GOURAUD) != 0;
    const bool additive = (cmd.flags & WGPU_TRIANGLE_BLEND_ADDITIVE) != 0;
    const bool alpha_test = (cmd.flags & WGPU_TRIANGLE_ALPHA_TEST) != 0;
    const unsigned alpha_compare = (cmd.flags & WGPU_TRIANGLE_ALPHA_COMPARE_MASK) >>
                                   WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT;
    const bool diffuse_alpha = additive || alpha_test || (cmd.flags & WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA);
    const uint32_t blend_flags = WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA | WGPU_TRIANGLE_BLEND_MULTIPLY |
                                 WGPU_TRIANGLE_BLEND_ADDITIVE;
    const uint32_t blend = cmd.flags & blend_flags;
    if (!cmd.width || !cmd.height || cmd.width > WGPU_TRIANGLE_MAX_DIMENSION ||
        cmd.height > WGPU_TRIANGLE_MAX_DIMENSION || (cmd.pixel_bytes != 2 && cmd.pixel_bytes != 4) ||
        (gouraud ? !s->be.triangle_gouraud || (!diffuse_alpha && ((cmd.color | cmd.color1 | cmd.color2) & 0xff000000u))
                 : cmd.color1 || cmd.color2 || (cmd.pixel_bytes == 2 && cmd.color > UINT16_MAX)) ||
        (blend && (!gouraud || (blend & (blend - 1)) ||
                   !(additive ? s->be.additive_blend : s->be.fragment_blend))) ||
        (alpha_test ? !gouraud || !s->be.alpha_test || !alpha_compare || alpha_compare > WGPU_DEPTH_ALWAYS
                    : (cmd.flags & WGPU_TRIANGLE_ALPHA_TEST_FLAGS) != 0) ||
        (cmd.flags & ~(WGPU_TRIANGLE_DEPTH_TEST | depth_controls | WGPU_TRIANGLE_GOURAUD |
                       blend_flags | WGPU_TRIANGLE_ALPHA_TEST_FLAGS)) ||
        ((cmd.flags & WGPU_TRIANGLE_COMPARE_MASK) >> WGPU_TRIANGLE_COMPARE_SHIFT) > WGPU_DEPTH_ALWAYS ||
        (!s->be.triangle_depth_control && (cmd.flags & depth_controls)) ||
        !triangle_surface_fits(cmd.color_offset, cmd.color_pitch, cmd.width,
                              cmd.height, cmd.pixel_bytes, s->be.lfb_size))
        return false;
    if (cmd.flags & WGPU_TRIANGLE_DEPTH_TEST) {
        if (!triangle_surface_fits(cmd.depth_offset, cmd.depth_pitch, cmd.width,
                                  cmd.height, 2, s->be.lfb_size) ||
            !wgpu_triangle_surfaces_disjoint(cmd.color_offset, cmd.color_pitch,
                cmd.width * cmd.pixel_bytes, cmd.height,
                cmd.depth_offset, cmd.depth_pitch, cmd.width * 2u, cmd.height))
            return false;
    } else if (cmd.depth_offset || cmd.depth_pitch || (cmd.flags & depth_controls)) {
        return false;
    }
    for (unsigned v = 0; v < 3; ++v) {
        const WgpuTriangleVertex *vertex = &cmd.vertices[v];
        if (vertex->x > cmd.width * WGPU_TRIANGLE_SUBPIXEL ||
            vertex->y > cmd.height * WGPU_TRIANGLE_SUBPIXEL || vertex->z > UINT16_MAX)
            return false;
    }
    if (textured && ((blend == WGPU_TRIANGLE_BLEND_MULTIPLY && (packet->texture.flags & WGPU_TEXTURE_BLEND_ALPHA)) ||
                     ((packet->texture.flags & WGPU_TEXTURE_SAMPLE_ALPHA) &&
                      (!alpha_test || (packet->texture.flags & WGPU_TEXTURE_BLEND_ALPHA))) ||
                     !texture_valid(&packet->texture, s->be.lfb_size, &cmd, &s->be)))
        return false;
    return true;
}

static int submit_triangle(WgpuState *s, uint32_t at, uint32_t bytes, uint32_t fence, bool textured, bool resident)
{
    WgpuTextureTriangleCommand packet;
    if (!s->be.triangle || (textured && !s->be.texture_triangle) ||
        bytes != (textured ? sizeof(packet) : sizeof(packet.triangle)))
        return WGPU_SUBMIT_BAD_DESCRIPTOR;
    s->be.sync(s->be.opaque, s->be.aperture + at, bytes);
    memcpy(&packet, s->be.aperture + at, bytes);
    if (resident && s->parked_valid && (packet.triangle.flags & WGPU_TRIANGLE_DEPTH_TEST))
        return WGPU_SUBMIT_BAD_DESCRIPTOR;
    if (!triangle_valid(s, &packet, textured))
        return WGPU_SUBMIT_BAD_DESCRIPTOR;
    if (status(s) & WGPU_STATUS_BUSY)
        return WGPU_SUBMIT_RING_FULL;
    if (resident)
        return s->be.resident_flat(s->be.opaque, &packet.triangle) ?
               WGPU_SUBMIT_OK : WGPU_SUBMIT_BAD_DESCRIPTOR;
    int result = textured ? s->be.texture_triangle(s->be.opaque, &packet) :
                            s->be.triangle(s->be.opaque, &packet.triangle);
    if (result == WGPU_SUBMIT_OK)
        set_aperture_word(s, s->fence_offset, fence);
    return result;
}

static int submit_triangle_batch(WgpuState *s, uint32_t at, uint32_t bytes, uint32_t fence,
                                 bool resident, bool flat)
{
    WgpuTextureTriangleCommand packets[WGPU_TEXTURE_BATCH_LARGE_MAX];
    if ((flat && !s->be.flat_batch) || !s->be.triangle || !s->be.texture_triangle || !s->be.texture_batch ||
        !bytes || bytes > sizeof(packets) || bytes % sizeof(packets[0]))
        return WGPU_SUBMIT_BAD_DESCRIPTOR;
    s->be.sync(s->be.opaque, s->be.aperture + at, bytes);
    memcpy(packets, s->be.aperture + at, bytes);
    const unsigned count = bytes / sizeof(packets[0]);
    /* Validate before the first draw so the guest can retry rejected lists. */
    for (unsigned i = 0; i < count; ++i) {
        if (packets[i].texture.flags & WGPU_TEXTURE_FOG) {
            if (!resident || !s->be.resident_fog)
                return WGPU_SUBMIT_BAD_DESCRIPTOR;
            /* Validate the original format on a private copy. No address,
             * dimension, pitch or lower q bit is consumed by fog. */
            WgpuTextureTriangleCommand base = packets[i];
            base.texture.flags &= ~WGPU_TEXTURE_FOG;
            for (unsigned k = 0; k < 3; ++k)
                base.texture.vertices[k].q &= UINT16_MAX;
            if (!triangle_valid(s, &base, !flat) ||
                (flat && memcmp(&base.texture, &(WgpuTriangleTexture){0}, sizeof(base.texture))))
                return WGPU_SUBMIT_BAD_DESCRIPTOR;
            continue;
        }
        if (!triangle_valid(s, &packets[i], !flat) ||
            (flat && memcmp(&packets[i].texture, &(WgpuTriangleTexture){0}, sizeof(WgpuTriangleTexture))))
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
    }
    if (resident && s->parked_valid) {
        for (unsigned i = 0; i < count; ++i) {
            if (flat) {
                if (packets[i].triangle.flags & WGPU_TRIANGLE_DEPTH_TEST)
                    return WGPU_SUBMIT_BAD_DESCRIPTOR;
                continue;
            }
            const WgpuTriangleTexture *texture = &packets[i].texture;
            const uint64_t end = texture->offset + (uint64_t)(texture->height - 1) * texture->pitch +
                                 texture->width * texture->pixel_bytes;
            if ((packets[i].triangle.flags & WGPU_TRIANGLE_DEPTH_TEST) ||
                range_overlaps_window(&s->parked_window, texture->offset, end))
                return WGPU_SUBMIT_BAD_DESCRIPTOR;
        }
    }
    if (status(s) & WGPU_STATUS_BUSY)
        return WGPU_SUBMIT_RING_FULL;
    if (resident)
        return s->be.resident_draw(s->be.opaque, packets, count) ?
               WGPU_SUBMIT_OK : WGPU_SUBMIT_BAD_DESCRIPTOR;
    s->be.texture_batch(s->be.opaque, packets, count);
    set_aperture_word(s, s->fence_offset, fence);
    return WGPU_SUBMIT_OK;
}

static bool sync_submit_supported(const WgpuState *s)
{
    return private_commands(s) && s->be.rectangle;
}

static bool staged_color_supported(const WgpuState *s)
{
    return sync_submit_supported(s) && s->be.stage_color_copy &&
           !s->be.resident_present && !s->be.resident_switch && !s->be.resident_release;
}

static bool resident_supported(const WgpuState *s)
{
    return (s->be.resident_begin || staged_color_supported(s)) &&
           s->be.resident_draw && s->be.resident_end;
}

static bool resident_present_supported(const WgpuState *s)
{
    return resident_supported(s) && s->be.resident_present && s->be.resident_release;
}

static int resident_select(WgpuState *s, uint32_t at, uint32_t bytes,
                           uint32_t fence, bool replacing, bool stable)
{
    WgpuColorWindow window;
    if (!resident_supported(s))
        return WGPU_SUBMIT_NO_ENGINE;
    if (bytes != sizeof(window))
        return WGPU_SUBMIT_BAD_DESCRIPTOR;
    s->be.sync(s->be.opaque, s->be.aperture + at, bytes);
    memcpy(&window, s->be.aperture + at, bytes);
    const unsigned limit = WGPU_TRIANGLE_MAX_DIMENSION;
    if (!window.width || !window.height || window.x >= limit || window.y >= limit ||
        window.width > limit - window.x || window.height > limit - window.y ||
        !triangle_surface_fits(window.color_offset, window.color_pitch,
                               window.x + window.width, window.y + window.height, 2, s->be.lfb_size))
        return WGPU_SUBMIT_BAD_DESCRIPTOR;
    if (replacing) {
        if (!s->be.resident_switch)
            return WGPU_SUBMIT_NO_ENGINE;
        uint64_t first, end;
        resident_range(&window, &first, &end);
        if (range_overlaps_window(&s->resident_window, first, end) ||
            (s->parked_valid && memcmp(&s->parked_window, &window, sizeof(window))))
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
        if (!s->be.resident_switch(s->be.opaque, &window))
            return WGPU_SUBMIT_NO_ENGINE;
        s->parked_window = s->resident_window;
        s->parked_valid = true;
    } else {
        bool (*begin)(void *, const WgpuColorWindow *) =
            s->be.resident_begin ? s->be.resident_begin : s->be.stage_color_copy;
        if (stable) {
            if (!staged_color_supported(s) || !s->be.stage_stable_samplers)
                return WGPU_SUBMIT_NO_ENGINE;
            begin = s->be.stage_stable_samplers;
        }
        if (!begin(s->be.opaque, &window))
            return WGPU_SUBMIT_NO_ENGINE;
        set_aperture_word(s, s->fence_offset, fence);
    }
    s->resident_window = window;
    s->resident_active = true;
    return WGPU_SUBMIT_OK;
}

static uint32_t submit(WgpuState *s, uint32_t desc)
{
    if (!ensure_open(s)) return WGPU_SUBMIT_NO_ENGINE;
    notice_resets(s);
    const uint32_t size = s->be.aperture_size;
    if ((desc & 15) || desc > size - 16 || !fence_offset_valid(s)) return WGPU_SUBMIT_BAD_DESCRIPTOR;
    uint32_t d[4];
    s->be.sync(s->be.opaque, s->be.aperture + desc, 16);
    memcpy(d, s->be.aperture + desc, 16);
    const uint32_t batch = d[0], bytes = d[1], fence = d[2];
    if (s->resident_active && d[3] != WGPU_FLAG_RESIDENT_FLAT_BATCH &&
        d[3] != WGPU_FLAG_RESIDENT_DRAW && d[3] != WGPU_FLAG_RESIDENT_END &&
        d[3] != WGPU_FLAG_RESIDENT_FLAT && d[3] != WGPU_FLAG_RESIDENT_PRESENT &&
        d[3] != WGPU_FLAG_RESIDENT_FILL && d[3] != WGPU_FLAG_RESIDENT_SWITCH)
        return WGPU_SUBMIT_RING_FULL;
    int r;
    if (d[3] == WGPU_FLAG_RESIDENT_END) {
        if (!s->resident_active || batch || bytes)
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
        s->resident_active = s->parked_valid = false;
        if (!s->be.resident_end(s->be.opaque))
            return WGPU_SUBMIT_NO_ENGINE;
        set_aperture_word(s, s->fence_offset, fence);
        r = WGPU_SUBMIT_OK;
    } else if (d[3] == WGPU_FLAG_RESIDENT_PRESENT) {
        if (!s->resident_active || batch || bytes)
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
        if (!resident_present_supported(s) || !s->be.resident_present(s->be.opaque))
            return WGPU_SUBMIT_NO_ENGINE;
        r = WGPU_SUBMIT_OK;
    } else if (d[3] == WGPU_FLAG_RESIDENT_RELEASE) {
        if (batch || bytes)
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
        if (!resident_present_supported(s) || !s->be.resident_release(s->be.opaque))
            return WGPU_SUBMIT_NO_ENGINE;
        set_aperture_word(s, s->fence_offset, fence);
        r = WGPU_SUBMIT_OK;
    } else if ((batch & 7) || !bytes || batch >= size || bytes > size - batch) {
        return WGPU_SUBMIT_BAD_DESCRIPTOR;
    } else if (d[3] == WGPU_FLAG_RESIDENT_BEGIN || d[3] == WGPU_FLAG_BEGIN_STABLE_SAMPLERS) {
        r = resident_select(s, batch, bytes, fence, false, d[3] == WGPU_FLAG_BEGIN_STABLE_SAMPLERS);
    } else if (d[3] == WGPU_FLAG_RESIDENT_SWITCH) {
        if (!s->resident_active)
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
        r = resident_select(s, batch, bytes, fence, true, false);
    } else if (d[3] == WGPU_FLAG_RESIDENT_DRAW) {
        if (!s->resident_active)
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
        r = submit_triangle_batch(s, batch, bytes, fence, true, false);
    } else if (d[3] == WGPU_FLAG_RESIDENT_FLAT_BATCH) {
        if (!s->resident_active || !staged_color_supported(s) || !s->be.resident_flat)
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
        r = submit_triangle_batch(s, batch, bytes, fence, true, true);
    } else if (d[3] == WGPU_FLAG_RESIDENT_FLAT) {
        if (!s->resident_active || !s->be.resident_flat)
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
        r = submit_triangle(s, batch, bytes, fence, false, true);
    } else if (d[3] == WGPU_FLAG_RESIDENT_FILL) {
        if (!s->resident_active)
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
        r = submit_rectangle(s, batch, bytes, fence, true);
    } else if (d[3] == WGPU_FLAG_RECTANGLE) {
        r = submit_rectangle(s, batch, bytes, fence, false);
    } else if (d[3] == WGPU_FLAG_TEXTURE_BATCH || d[3] == WGPU_FLAG_FLAT_BATCH) {
        r = submit_triangle_batch(s, batch, bytes, fence, false, d[3] == WGPU_FLAG_FLAT_BATCH);
    } else if (d[3] == WGPU_FLAG_TRIANGLE || d[3] == WGPU_FLAG_TEXTURE_TRIANGLE) {
        r = submit_triangle(s, batch, bytes, fence, d[3] == WGPU_FLAG_TEXTURE_TRIANGLE, false);
    } else {
        if (d[3] & ~WGPU_FLAG_USER_3D)
            return WGPU_SUBMIT_BAD_DESCRIPTOR;
        if (!s->be.submit)
            return WGPU_SUBMIT_NO_ENGINE;
        r = s->be.submit(s->be.opaque, s->info.aperture_gfx + batch,
                        s->info.aperture_gfx + s->fence_offset, fence);
    }
    if (r == WGPU_SUBMIT_OK) {
        /* A halted guest may never write the LFB again after this draw.
         * Publish the change after synchronous rendering, including a
         * resident surface copied back at END. Raw submits are asynchronous. */
        if (s->be.vram_writes && (d[3] == WGPU_FLAG_RECTANGLE ||
            d[3] == WGPU_FLAG_TRIANGLE || d[3] == WGPU_FLAG_TEXTURE_TRIANGLE ||
            d[3] == WGPU_FLAG_TEXTURE_BATCH || d[3] == WGPU_FLAG_FLAT_BATCH ||
            d[3] == WGPU_FLAG_RESIDENT_FILL || d[3] == WGPU_FLAG_RESIDENT_END ||
            d[3] == WGPU_FLAG_RESIDENT_PRESENT ||
            d[3] == WGPU_FLAG_RESIDENT_RELEASE || d[3] == WGPU_FLAG_RESIDENT_SWITCH))
            __atomic_add_fetch(s->be.vram_writes, 1, __ATOMIC_RELEASE);
        s->submitted = fence;
        s->submits++;
        if ((d[3] & WGPU_FLAG_USER_3D) || d[3] == WGPU_FLAG_TRIANGLE ||
            d[3] == WGPU_FLAG_TEXTURE_TRIANGLE || d[3] == WGPU_FLAG_TEXTURE_BATCH ||
            d[3] == WGPU_FLAG_FLAT_BATCH || d[3] == WGPU_FLAG_RESIDENT_FLAT_BATCH ||
            d[3] == WGPU_FLAG_RESIDENT_DRAW || d[3] == WGPU_FLAG_RESIDENT_FLAT)
            s->user_3d_submits++;
    }
    return (uint32_t)r;
}

uint32_t wgpu_reg_read(WgpuState *s, uint32_t reg)
{
    switch (reg) {
    case WGPU_REG_MAGIC: return WGPU_MAGIC;
    case WGPU_REG_VERSION: return WGPU_VERSION;
    case WGPU_REG_GPU_ID: return ensure_open(s) ? s->info.gpu_id : 0;
    case WGPU_REG_STATUS: return status(s);
    case WGPU_REG_APERTURE_SIZE: return s->be.aperture_size;
    case WGPU_REG_APERTURE_GFX: return ensure_open(s) ? s->info.aperture_gfx : 0;
    case WGPU_REG_LFB_SIZE: return s->be.lfb_size;
    case WGPU_REG_LFB_GFX: return ensure_open(s) ? s->info.lfb_gfx : 0;
    case WGPU_REG_FENCE_OFFSET: return s->fence_offset;
    case WGPU_REG_SUBMIT: return s->submit_result;
    case WGPU_REG_SUBMITTED: return s->submitted;
    case WGPU_REG_COMPLETED: return fence_offset_valid(s) ? aperture_word(s, s->fence_offset) : 0;
    case WGPU_REG_RESETS: notice_resets(s); return s->resets_seen;
    case WGPU_REG_SUBMITS: return s->submits;
    case WGPU_REG_FEATURES: return (sync_submit_supported(s) ? WGPU_FEATURE_SYNC_SUBMIT : 0) |
                                   (s->be.flat_batch && s->be.texture_batch && s->be.triangle &&
                                    s->be.texture_triangle ? WGPU_FEATURE_FLAT_BATCH : 0) |
                                   (resident_supported(s) ? WGPU_FEATURE_RESIDENT_COLOR |
                                   (s->be.resident_fog ? WGPU_FEATURE_RESIDENT_FOG |
                                   (s->be.flat_batch && s->be.resident_flat ? WGPU_FEATURE_RESIDENT_FLAT_FOG : 0) : 0) |
                                   (s->be.resident_flat ? WGPU_FEATURE_RESIDENT_FLAT : 0) |
                                   (staged_color_supported(s) && s->be.stage_stable_samplers ?
                                    WGPU_FEATURE_STABLE_SAMPLERS : 0) |
                                   (staged_color_supported(s) && s->be.stage_stable_samplers && s->be.stage_depth16 ?
                                    WGPU_FEATURE_RESIDENT_Z16 : 0) |
                                   (staged_color_supported(s) && s->be.resident_flat && s->be.flat_batch ?
                                    WGPU_FEATURE_RESIDENT_FLAT_BATCH : 0) |
                                   (resident_present_supported(s) ? WGPU_FEATURE_RESIDENT_PRESENT : 0) |
                                   (s->be.resident_fill ? WGPU_FEATURE_RESIDENT_FILL : 0) |
                                   (s->be.resident_fill && s->be.resident_disjoint_fill ? WGPU_FEATURE_RESIDENT_DISJOINT_FILL : 0) |
                                   (s->be.resident_switch ? WGPU_FEATURE_RESIDENT_SWITCH : 0) : 0) |
                                   (s->be.rectangle ? WGPU_FEATURE_RECTANGLE : 0) |
                                   (s->be.triangle ? WGPU_FEATURE_TRIANGLE |
                                    (s->be.triangle_depth_control ? WGPU_FEATURE_DEPTH_CONTROL : 0) |
                                    (s->be.triangle_gouraud ? WGPU_FEATURE_GOURAUD : 0) |
                                    (s->be.fragment_blend ? WGPU_FEATURE_FRAGMENT_BLEND : 0) |
                                    (s->be.additive_blend ? WGPU_FEATURE_ADDITIVE_BLEND : 0) |
                                    (s->be.alpha_test ? WGPU_FEATURE_ALPHA_TEST : 0) |
                                    (s->be.texture_triangle ? WGPU_FEATURE_TEXTURE |
                                     (s->be.texture_alpha ? WGPU_FEATURE_TEXTURE_ALPHA : 0) |
                                     (s->be.texture_batch ? WGPU_FEATURE_TEXTURE_BATCH | WGPU_FEATURE_TEXTURE_BATCH_LARGE : 0) |
                                     (s->be.texture_packed16 ? WGPU_FEATURE_TEXTURE_PACKED16 : 0) |
                                     (s->be.texture_mirror ? WGPU_FEATURE_TEXTURE_MIRROR : 0) |
                                     (s->be.texture_repeat ? WGPU_FEATURE_TEXTURE_REPEAT |
                                       (s->be.texture_address_uv ? WGPU_FEATURE_TEXTURE_ADDRESS_UV : 0) : 0) : 0) : 0);
    case WGPU_REG_USER_3D_SUBMITS: return s->user_3d_submits;
    default: return 0;
    }
}

void wgpu_reg_write(WgpuState *s, uint32_t reg, uint32_t value)
{
    switch (reg) {
    case WGPU_REG_FENCE_OFFSET: s->fence_offset = value; break;
    case WGPU_REG_SUBMIT: s->submit_result = submit(s, value); break;
    case WGPU_REG_SYNC_SUBMIT:
        if (!sync_submit_supported(s))
            break;
        /* Reserve the first eight bytes for the fence and guest sequence.
         * Do not publish even an error through an invalid descriptor. */
        if (value < 16 || (value & 15u) || value > s->be.aperture_size - 16u) {
            s->submit_result = WGPU_SUBMIT_BAD_DESCRIPTOR;
            break;
        }
        s->fence_offset = 0;
        s->submit_result = submit(s, value);
        set_aperture_word(s, value, WGPU_SYNC_RESULT_TAG | s->submit_result);
        break;
    case WGPU_REG_ERROR_ACK:
        notice_resets(s);
        s->resets_acked = s->resets_seen;
        s->open_failed = false;
        break;
    default: break;
    }
}

/* Probing writes test fences into scratch memory that the caller restores.
 * Keep the matching register state private too. Otherwise NT5 sees a pending
 * guest command forever because SUBMITTED no longer matches COMPLETED. */
bool wgpu_probe_sync(WgpuState *s, uint32_t descriptor)
{
    if (!s || s->submits || s->resident_active || s->parked_valid ||
        !sync_submit_supported(s) || !ensure_open(s))
        return false;
    WgpuState probe = *s;
    probe.be.vram_writes = NULL;
    wgpu_reg_write(&probe, WGPU_REG_SYNC_SUBMIT, descriptor);
    return probe.submit_result == WGPU_SUBMIT_OK && probe.submits == 1;
}

bool wgpu_probe_texture(WgpuState *s, const WgpuTextureTriangleCommand *packet)
{
    if (!s || s->submits || s->resident_active || s->parked_valid ||
        s->be.submit || s->be.write || s->be.map_aperture || !s->be.texture_batch)
        return false;
    /* Use the normal descriptor decoder and fence, but no guest-owned bytes. */
    WgpuState probe = *s;
    _Alignas(64) uint32_t words[64] = {0};
    _Static_assert(32 + sizeof(*packet) <= sizeof(words), "diagnostic packet");
    probe.be.aperture = (uint8_t *)words;
    probe.be.aperture_size = sizeof(words);
    probe.be.vram_writes = NULL;
    probe.fence_offset = 0;
    words[4] = 32;
    words[5] = sizeof(*packet);
    words[6] = 1;
    words[7] = WGPU_FLAG_TEXTURE_BATCH;
    memcpy(words + 8, packet, sizeof(*packet));
    return submit(&probe, 16) == WGPU_SUBMIT_OK && words[0] == 1;
}

uint8_t *wgpu_aperture(WgpuState *s, uint32_t *size)
{
    *size = s->be.aperture_size;
    return s->be.aperture;
}

static bool in_regs(const WgpuState *s, uint32_t addr)
{
    return s->bar0 && addr - s->bar0 < REG_BYTES;
}

static bool in_aperture(const WgpuState *s, uint32_t addr, unsigned len)
{
    return s->bar2 && addr - s->bar2 < s->be.aperture_size && len <= s->be.aperture_size - (addr - s->bar2);
}

bool wgpu_read(WgpuState *s, uint32_t addr, unsigned width, uint32_t *value)
{
    if (!s) return false;
    if (in_regs(s, addr)) {
        uint32_t offset = addr - s->bar0, word = wgpu_reg_read(s, offset & ~3u);
        word >>= (offset & 3) * 8;
        *value = width >= 4 ? word : word & ((1u << (width * 8)) - 1);
        return true;
    }
    if (in_aperture(s, addr, width)) {
        uint8_t *p = s->be.aperture + (addr - s->bar2);
        uint32_t v = 0;
        s->be.sync(s->be.opaque, p, width);
        memcpy(&v, p, width);
        *value = v;
        return true;
    }
    return false;
}

bool wgpu_write(WgpuState *s, uint32_t addr, unsigned width, uint32_t value)
{
    if (!s) return false;
    if (in_regs(s, addr)) {
        uint32_t offset = addr - s->bar0;
        if (width == 4 && !(offset & 3)) wgpu_reg_write(s, offset, value);   /* narrower writes are ignored */
        return true;
    }
    if (in_aperture(s, addr, width)) {
        aperture_store(s, s->be.aperture + (addr - s->bar2), &value, width);
        return true;
    }
    return false;
}

bool wgpu_write_buffer(WgpuState *s, uint32_t addr, const uint8_t *buf, unsigned len)
{
    if (!s) return false;
    if (in_regs(s, addr)) return true;
    if (in_aperture(s, addr, len)) {
        aperture_store(s, s->be.aperture + (addr - s->bar2), buf, len);
        return true;
    }
    return false;
}
