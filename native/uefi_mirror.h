/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Included by the UEFI entry point. Boot services are only used here.
 * No firmware protocol or EDID pointer survives ExitBootServices. */
#include "mirror.h"

static bool valid_sink(const EdidProtocol *sink)
{
    static const uint8_t header[] = {0,255,255,255,255,255,255,0};
    if (!sink || !sink->bytes || sink->size < 128 || memcmp(sink->bytes, header, 8))
        return false;
    uint8_t sum = 0;
    for (unsigned n = 0; n < 128; ++n) sum += sink->bytes[n];
    return !sum;
}

static EFI_GRAPHICS_OUTPUT_PROTOCOL *handle_gop(EFI_BOOT_SERVICES *bs, EFI_HANDLE handle)
{
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
    if (EFI_ERROR(bs->HandleProtocol(handle, &gop_guid, (void **)&gop)) ||
        !gop || !gop->Mode || !gop->Mode->Info) return NULL;
    return gop;
}

/* Refuse ambiguous paths and multi-output ADR nodes. */
static bool output_adr(EFI_BOOT_SERVICES *bs, EFI_HANDLE h, uint32_t *adr)
{
    static const EFI_GUID guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
    EFI_DEVICE_PATH *p = NULL;
    if (EFI_ERROR(bs->HandleProtocol(h, &guid, (void **)&p))) return false;
    for (unsigned i = 0; p && i < 32 && p->Length >= 4 && p->Type != DP_END; ++i) {
        if (p->Type == DP_ACPI && p->SubType == 3) {
            if (p->Length != 8) return false;
            memcpy(adr, (uint8_t *)p + 4, sizeof(*adr));
            return !!(*adr & 0x80000000u);
        }
        p = (EFI_DEVICE_PATH *)((uint8_t *)p + p->Length);
    }
    return false;
}

static unsigned sink_type(EFI_BOOT_SERVICES *bs, EFI_HANDLE handle)
{
    uint32_t adr;
    return output_adr(bs, handle, &adr) ? (adr >> 8) & 15 : 0;
}

static unsigned panel_of_pair(unsigned first, unsigned second)
{
    if (first == 4 && (second == 1 || second == 3)) return 1;
    if (second == 4 && (first == 1 || first == 3)) return 2;
    return 0;
}

/* Two independent active scanouts. Equal dimensions let the two outputs
 * share dirty rectangles even across different pixel formats and strides. */
static bool independent_output(EFI_BOOT_SERVICES *bs)
{
    EFI_HANDLE *handles;
    size_t count;
    if (EFI_ERROR(bs->LocateHandleBuffer(ByProtocol, &gop_guid, NULL, &count, &handles)))
        return false;
    const BareFramebuffer *a = &boot.framebuffer;
    unsigned primary_type = 0;
    for (size_t i = 0; i < count; ++i) {
        EFI_GRAPHICS_OUTPUT_PROTOCOL *g = handle_gop(bs, handles[i]);
        if (!g || g->Mode->FrameBufferBase != a->span.base) continue;
        unsigned type = sink_type(bs, handles[i]);
        if (!type) continue;
        if (primary_type && primary_type != type) {
            primary_type = 0;
            break;
        }
        primary_type = type;
    }
    bool found = false;
    for (size_t i = 0; i < count && !found; ++i) {
        EFI_GRAPHICS_OUTPUT_PROTOCOL *g = handle_gop(bs, handles[i]);
        if (!g || g->Mode->FrameBufferBase == a->span.base) continue;
        const EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = g->Mode->Info;
        const unsigned format = gop_format(info), bpp = bare_pixel_bytes(format);
        if (!bpp || info->HorizontalResolution != a->width || info->VerticalResolution != a->height ||
            info->PixelsPerScanLine > UINT32_MAX / bpp) continue;
        BareFramebuffer b = {{g->Mode->FrameBufferBase, g->Mode->FrameBufferSize},
                             a->width, a->height, info->PixelsPerScanLine * bpp, format};
        EdidProtocol *sink = NULL;
        if (!bare_framebuffer_valid(&b) || b.span.size > (256u << 20) ||
            (b.span.base < a->span.base + a->span.size && a->span.base < b.span.base + b.span.size) ||
            EFI_ERROR(bs->HandleProtocol(handles[i], &edid_active_guid, (void **)&sink)) ||
            !valid_sink(sink)) continue;
        /* Map only the visible rows. */
        b.span.size = (uint64_t)b.stride_bytes * b.height;
        if (map_span(b.span, CACHE_DISABLE)) {
            bare_mirror_register(a, &b, false);
            bare_mirror_panel(panel_of_pair(primary_type, sink_type(bs, handles[i])));
            found = true;
        }
    }
    bs->FreePool(handles);
    return found;
}

static bool edid_has_1080p60(const EdidProtocol *edid) {
    if (!edid || !edid->bytes || edid->size < 128) return false;
    const uint8_t *e = edid->bytes;
    for (unsigned i = 38; i < 54; i += 2)
        if (e[i] == 0xd1 && e[i + 1] == 0xc0) return true;
    for (unsigned i = 54; i <= 108; i += 18) {
        unsigned clock = e[i] | e[i + 1] << 8;
        unsigned w = e[i + 2] | (e[i + 4] & 0xf0) << 4;
        unsigned h = e[i + 5] | (e[i + 7] & 0xf0) << 4;
        if (w == 1920 && h == 1080 && clock >= 14830 && clock <= 14860 &&
            !(e[i + 17] & 0x80)) return true;
    }
    for (unsigned block = 1; block <= e[126] && block < edid->size / 128; block++) {
        const uint8_t *cta = e + 128 * block;
        uint8_t checksum = 0;
        for (unsigned j = 0; j < 128; ++j) checksum += cta[j];
        if (checksum || cta[0] != 2 || cta[2] < 4 || cta[2] > 127) continue;
        for (unsigned i = 4; i < cta[2]; ) {
            unsigned length = cta[i] & 31;
            unsigned end = i + 1 + length;
            if (end > cta[2]) break;
            if ((cta[i] >> 5) == 2)
                for (unsigned j = i + 1; j < end; j++)
                    if ((cta[j] & 0x7f) == 16) return true;
            i = end;
        }
    }
    return false;
}

/* Internal displays often use reduced blanking. Let GOP select the
 * timing only when the preferred detailed mode is progressive 1080p. */
static bool panel_prefers_1080(const EdidProtocol *sink)
{
    if (!valid_sink(sink)) return false;
    const uint8_t *d = sink->bytes + 54;
    return (d[0] || d[1]) && !(d[17] & 0x80) &&
           (d[2] | ((d[4] & 0xf0) << 4)) == 1920 &&
           (d[5] | ((d[7] & 0xf0) << 4)) == 1080;
}

/* The Cherryview firmware exposes only one GOP at a time. Both endpoint
 * addresses must lead to the same PCI controller, with B already active. */
static EFI_HANDLE port_controller(EFI_BOOT_SERVICES *bs, EFI_HANDLE handle, uint32_t port)
{
    static const EFI_GUID guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
    EFI_DEVICE_PATH *path = NULL;
    if (EFI_ERROR(bs->HandleProtocol(handle, &guid, (void **)&path))) return NULL;
    EFI_HANDLE controller = NULL;
    typedef EFI_STATUS (*LocatePath)(const EFI_GUID *, EFI_DEVICE_PATH **, EFI_HANDLE *);
    if (EFI_ERROR(((LocatePath)bs->LocateDevicePath)(&pci_io_guid, &path, &controller)) ||
        !path || path->Type != DP_ACPI || path->SubType != 3 || path->Length != 8) return NULL;
    uint32_t addr;
    memcpy(&addr, (uint8_t *)path + 4, sizeof(addr));
    return addr == port ? controller : NULL;
}

static EFI_GRAPHICS_OUTPUT_PROTOCOL *routed_gop(EFI_BOOT_SERVICES *bs, EFI_HANDLE controller,
                                                uint32_t port, bool connect)
{
    if (connect) {
        struct { EFI_DEVICE_PATH node; uint32_t port; EFI_DEVICE_PATH end; }
            route = {{DP_ACPI, 3, 8}, port, {DP_END, 0xff, 4}};
        bs->ConnectController(controller, NULL, &route, false);
    }
    EFI_HANDLE *handles;
    size_t count;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *result = NULL;
    if (EFI_ERROR(bs->LocateHandleBuffer(ByProtocol, &gop_guid, NULL, &count, &handles))) return NULL;
    for (size_t i = 0; i < count && !result; ++i)
        if (port_controller(bs, handles[i], port) == controller)
            result = handle_gop(bs, handles[i]);
    bs->FreePool(handles);
    return result;
}

extern void (*bare_chv_stall)(uint32_t);
static EFI_BOOT_SERVICES *training_services;
static void training_delay(uint32_t us) { training_services->Stall(us); }

static bool prepare_panel_pair(EFI_BOOT_SERVICES *bs)
{
    static const EFI_GUID discovered =
        {0x1c0c34f6,0xd380,0x41fa,{0xa0,0x49,0x8a,0xd0,0x6c,0x1a,0x66,0xaa}};
    EFI_HANDLE *h, ctrl = NULL;
    size_t n;
    uint32_t panel = 0, monitor = 0;
    bool external_active = false;
    if (EFI_ERROR(bs->LocateHandleBuffer(ByProtocol, &discovered, NULL, &n, &h))) return true;
    for (size_t i = 0; i < n; ++i) {
        EdidProtocol *sink = NULL;
        uint32_t adr;
        if (EFI_ERROR(bs->HandleProtocol(h[i], &discovered, (void **)&sink)) ||
            !valid_sink(sink) || !output_adr(bs, h[i], &adr)) continue;
        EFI_HANDLE one = port_controller(bs, h[i], adr);
        if (!one || (ctrl && one != ctrl)) goto skip;
        ctrl = one;
        const unsigned type = (adr >> 8) & 15;
        if (type == 4 && !panel) panel = adr;
        else if (type == 3 && !monitor && edid_has_1080p60(sink)) {
            monitor = adr;
            external_active = handle_gop(bs, h[i]) != NULL;
        } else goto skip;
    }
    if (!ctrl || !panel || !monitor) goto skip;
    bs->FreePool(h);
    const BareFramebuffer *fb = &boot.framebuffer;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *g = routed_gop(bs, ctrl, external_active ? monitor : panel, false);
    if (!g || g->Mode->FrameBufferBase != fb->span.base) return true;
    const uintptr_t base = bare_pci_mmio32((BarePci){0x80001000u}, 0x10, 4u << 20);
    if (!base || !bare_pair_candidate(base, external_active)) return true;
    if (!external_active) g = routed_gop(bs, ctrl, monitor, true);
    const bool trained = g && g->Mode->FrameBufferBase == fb->span.base &&
        g->Mode->Info->HorizontalResolution == fb->width &&
        g->Mode->Info->VerticalResolution == fb->height &&
        g->Mode->Info->PixelsPerScanLine == 1920 && gop_format(g->Mode->Info) == fb->format &&
        bare_pair_capture(base);
    if (external_active && !trained) return true;
    g = routed_gop(bs, ctrl, panel, true);
    if (!g || g->Mode->FrameBufferBase != fb->span.base || g->Mode->FrameBufferSize < fb->span.size ||
        g->Mode->Info->HorizontalResolution != fb->width || g->Mode->Info->VerticalResolution != fb->height ||
        g->Mode->Info->PixelsPerScanLine != 1920 || gop_format(g->Mode->Info) != fb->format) {
        if (external_active) (void)routed_gop(bs, ctrl, monitor, true);
        return false;
    }
    if (trained) bare_pair_panel_ready(base);
    return true;
skip:
    bs->FreePool(h);
    return true;
}

static bool prepare_mirror(EFI_BOOT_SERVICES *bs)
{
    const BareFramebuffer first = boot.framebuffer;
    if (!bare_framebuffer_valid(&first) || boot.setup_test || boot.setup_ftp) return true;
    if (independent_output(bs)) return true;
    const BarePci gpu = {0x80001000u};
    if (first.width == 1920 && first.height == 1080 && first.stride_bytes == 7680 &&
        first.format == BARE_PIXELS_BGRX && (boot.flags & (BARE_NATIVE_DISPLAY | BARE_DISPLAY_AUDIO)) &&
        bare_pci_read(gpu, 0) == 0x19168086u && (bare_pci_read(gpu, 4) & 2) &&
        bs->LocateDevicePath && bs->ConnectController)
        return prepare_panel_pair(bs);
    if (first.width != 1920 || first.height != 1080 || first.stride_bytes != 7680 ||
        bare_pci_read(gpu, 0) != 0x22b08086u || !(bare_pci_read(gpu, 4) & 2) ||
        !bs->LocateDevicePath || !bs->ConnectController || !bs->Stall) return true;
    uintptr_t base = bare_pci_mmio32(gpu, 0x10, 4u << 20);
    if (!base || !map_span((BareSpan){base, 4u << 20}, CACHE_DISABLE)) return true;
    static const EFI_GUID discovered =
        {0x1c0c34f6,0xd380,0x41fa,{0xa0,0x49,0x8a,0xd0,0x6c,0x1a,0x66,0xaa}};
    const uint32_t b = 0x800103b1u, d = 0x800103d2u;
    EFI_HANDLE *handles, primary = NULL, secondary = NULL;
    size_t count;
    if (EFI_ERROR(bs->LocateHandleBuffer(ByProtocol, &discovered, NULL, &count, &handles))) return true;
    for (size_t i = 0; i < count; ++i) {
        EdidProtocol *sink = NULL;
        if (EFI_ERROR(bs->HandleProtocol(handles[i], &discovered, (void **)&sink)) || !valid_sink(sink))
            continue;
        EFI_HANDLE one = port_controller(bs, handles[i], b);
        EFI_HANDLE two = port_controller(bs, handles[i], d);
        if (one) primary = one;
        if (two && edid_has_1080p60(sink)) secondary = two;
    }
    bs->FreePool(handles);
    if (!primary || primary != secondary) return true;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *g = routed_gop(bs, primary, b, false);
    if (!g || g->Mode->FrameBufferBase != first.span.base) return true;
    g = routed_gop(bs, primary, d, true);
    training_services = bs;
    bare_chv_stall = training_delay;
    bool trained = g && chv_mirror_capture();
    bare_chv_stall = NULL;
    training_services = NULL;
    g = routed_gop(bs, primary, b, true);
    if (!g) {
        bs->ConnectController(primary, NULL, NULL, false);
        g = routed_gop(bs, primary, b, false);
    }
    if (!g || g->Mode->FrameBufferBase != first.span.base ||
        g->Mode->FrameBufferSize < first.span.size || g->Mode->Info->HorizontalResolution != first.width ||
        g->Mode->Info->VerticalResolution != first.height ||
        g->Mode->Info->PixelsPerScanLine != 1920 || gop_format(g->Mode->Info) != first.format) return false;
    if (trained) bare_mirror_register(&first, NULL, true);
    return true;
}
