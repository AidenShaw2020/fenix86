/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "render_virgl.h"
#include "wgpu_rect.h"
#include "boot.h"
#include "pci_host.h"
#include "render.h"
#include "upgrade-hash.h"
#include "x86.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Modern VirtIO PCI (1.2 sections 4.1 and 5.7), using a split control queue.
 * VirGL object and command IDs refer to the virglrenderer wire protocol. */
enum {
    QUEUE_SIZE = 8, SIDE = 64, TEXTURE_SIDE = 256, TARGET_RESOURCE = 1, TARGET_SURFACE = 1,
    ATLAS_HEIGHT = SIDE * WGPU_TEXTURE_BATCH_LARGE_MAX, ATLAS_RESOURCE = 4, ATLAS_SURFACE = 11,
    TEXTURE_DRAW_WORDS = 100, VIEWPORT_WORDS = 8, CONTROL_WORDS = 3072,
    RESIDENT_SIDE = 1024, RESIDENT_TARGET = 6, RESIDENT_PREVIOUS = 7,
    RESIDENT_SURFACE = 18, RESIDENT_VIEW = 19,
    RESIDENT_SECOND_TARGET = 11, RESIDENT_SECOND_SURFACE = 24,
    WIDE_SIDE = 128, WIDE_RESOURCE = 8, WIDE_SURFACE = 21,
    RESIDENT_TEXTURE_SLOTS = 256, RESIDENT_TEXTURE_HANDLE = 32,
    RESIDENT_TEXTURE_SEED_SLOTS = 8, RESIDENT_TEXTURE_BYTE_BUDGET = 12 * 1024 * 1024,
    DEFAULT_TEXTURE_VIEW = 8,
    INLINE_TEXTURE_FIELDS = 11, TEXTURE_ROWS_PER_WRITE = TEXTURE_SIDE / 2,
    INLINE_TEXTURE_MAX = TEXTURE_SIDE * TEXTURE_SIDE + 2 * (1 + INLINE_TEXTURE_FIELDS),
    COMMON = 1, NOTIFY = 2, DEVICE_CFG = 4,
    ACKNOWLEDGE = 1, DRIVER = 2, DRIVER_OK = 4, FEATURES_OK = 8,
    DESC_NEXT = 1, DESC_WRITE = 2,
    RESOURCE_UNREF = 0x102, ATTACH_BACKING = 0x106, CTX_CREATE = 0x200, CTX_DESTROY = 0x201,
    CTX_ATTACH = 0x202, CREATE_3D = 0x204, TRANSFER_TO_3D = 0x205, TRANSFER_FROM_3D = 0x206, SUBMIT_3D = 0x207,
    OK_NODATA = 0x1100, FENCE = 1,
    TEXTURE_2D = 2, BGRA8 = 1, BIND_RENDER_TARGET = 2, TOP_DOWN = 1,
    BUFFER = 0, R8 = 64, BIND_VERTEX_BUFFER = 1 << 4, RGBA32_FLOAT = 31,
    VIRGL_CREATE = 1, VIRGL_BIND = 2, VIRGL_VIEWPORT = 4, VIRGL_FRAMEBUFFER = 5,
    VIRGL_VERTEX_BUFFERS = 6, VIRGL_CLEAR = 7, VIRGL_DRAW = 8, VIRGL_INLINE_WRITE = 9,
    VIRGL_SAMPLER_VIEWS = 10, VIRGL_CONSTANTS = 12, VIRGL_SAMPLER_STATES = 18, VIRGL_BIND_SHADER = 31,
    VIRGL_BLEND = 1, VIRGL_SHADER = 4, VIRGL_VERTEX_ELEMENTS = 5, VIRGL_SURFACE = 8,
    VERTEX_SHADER = 0, FRAGMENT_SHADER = 1,
    VIRGL_SAMPLER_VIEW = 6, VIRGL_SAMPLER_STATE = 7,
    VERTEX_SHADER_HANDLE = 2, FRAGMENT_SHADER_HANDLE = 3, TEXTURE_SHADER_HANDLE = 6, PERSPECTIVE_SHADER_HANDLE = 9, BILINEAR_SHADER_HANDLE = 10,
    ALPHA_POINT_SHADER = 12, ALPHA_PERSPECTIVE_SHADER = 13, ALPHA_BILINEAR_SHADER = 14,
    BLEND_POINT_SHADER = 16, BLEND_BILINEAR_SHADER = 17, BLEND_GOURAUD_SHADER = 20, GRADIENT_POINT_SHADER = 28, GRADIENT_BILINEAR_SHADER = 29,
    LOCAL_BLEND_BILINEAR_SHADER = 30, LOCAL_GRADIENT_BILINEAR_SHADER = 31,
    VIRGL_COPY_REGION = 17,
    VERTEX_BUFFER = 2, TEXTURE_RESOURCE = 3, BIND_SAMPLER_VIEW = 1 << 3,
};

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
} Descriptor;

typedef struct {
    uint16_t flags, index, entries[QUEUE_SIZE];
} Available;

typedef struct { uint32_t id, length; } UsedItem;
typedef struct {
    uint16_t flags, index;
    UsedItem entries[QUEUE_SIZE];
} Used;

typedef struct {
    uint32_t type, flags;
    uint64_t fence;
    uint32_t context, reserved;
} CommandHeader;

typedef struct { uintptr_t address; uint32_t bytes; } Region;
typedef struct {
    Region common, notify, config;
    uint32_t multiplier;
} Registers;
_Static_assert(sizeof(Descriptor) == 16 && sizeof(CommandHeader) == 24, "VirtIO wire layout");

/* Permanently owned staging. After a device timeout it cannot write to the
 * legacy guest framebuffer or into memory that another subsystem reuses. */
static _Alignas(16) Descriptor descriptors[QUEUE_SIZE];
static _Alignas(2) Available available;
static _Alignas(4) volatile Used used;
static _Alignas(8) struct {
    CommandHeader header;
    uint32_t body[INLINE_TEXTURE_MAX + CONTROL_WORDS];
} request;
static volatile CommandHeader reply;
static _Alignas(8) struct {
    CommandHeader header;
    uint32_t body[12];
} transfer_request;
static volatile CommandHeader transfer_reply;
enum { DRAW_REQUEST = 4, DRAW_REPLY = 5, FRONT_FLUSH = 0x104 };
static _Alignas(8) struct {
    CommandHeader header;
    uint32_t body[INLINE_TEXTURE_MAX + CONTROL_WORDS];
} pending_draw;
static volatile CommandHeader pending_reply;
static bool draw_pending;
static uint16_t draw_index;
static uint64_t draw_deadline;

static _Alignas(4096) uint32_t pixels[SIDE * SIDE];
static _Alignas(4096) uint32_t atlas[SIDE * ATLAS_HEIGHT];
static uint32_t texels[TEXTURE_SIDE * TEXTURE_SIDE];
static uint32_t *resident_texels;
static uint32_t texture_source_rows[TEXTURE_SIDE][TEXTURE_SIDE];
static uint64_t fence;
static uintptr_t doorbell;
static bool attempted, ready, headless, uefi_mapped;
typedef struct {
    bool checked, available;
} ResourceState;

static struct {
    ResourceState triangle, texture, atlas, resident, second, wide, direct;
    bool resident_textures_checked, fill_reported, menu_backing_attached, backup_backing_attached;
    unsigned uploaded_width, uploaded_height, source_format, source_pixel_bytes;
    uint32_t source_alpha;
} context_cache;

static struct {
    BarePci pci;
    uintptr_t common;
    bool owned, reusable, restart_blocked;
} queue;

static bool context_live, resources[RESIDENT_TEXTURE_HANDLE + RESIDENT_TEXTURE_SLOTS];

static struct {
    uint32_t bars[6];
    uint16_t command;
    bool recreate, direct;
} s3_gpu;

void bare_virgl_configure(bool no_framebuffer)
{
    headless = no_framebuffer;
}

#define REG8(base, offset) (*(volatile uint8_t *)((base) + (offset)))
#define REG16(base, offset) (*(volatile uint16_t *)((base) + (offset)))
#define REG32(base, offset) (*(volatile uint32_t *)((base) + (offset)))
#define VIRGL_CMD(command, object, count) ((command) | ((object) << 8) | ((count) << 16))

static unsigned config8(BarePci pci, unsigned offset)
{
    return (bare_pci_read(pci, offset) >> ((offset & 3) * 8)) & 255u;
}

static Region capability_region(BarePci pci, unsigned cap, bool high_mmio)
{
    const unsigned bar = config8(pci, cap + 4);
    if (bar >= 6)
        return (Region){0};
    const uintptr_t base = bare_pci_mmio(pci, 0x10 + bar * 4, 16, high_mmio);
    const uint32_t offset = bare_pci_read(pci, cap + 8);
    const uint32_t bytes = bare_pci_read(pci, cap + 12);
    const uint64_t limit = high_mmio && UINTPTR_MAX > UINT32_MAX ?
                           (UINT64_C(1) << 47) - 1 : UINT32_MAX;
    if (!base || !bytes || (uint64_t)base + offset + bytes - 1 > limit)
        return (Region){0};
    return (Region){base + offset, bytes};
}

static bool kick_queue(uint16_t next)
{
    __atomic_store_n(&available.index, next, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    REG16(doorbell, 0) = 0;
    const uint64_t deadline = bare_time_us() + 500000u;
    do {
        if (__atomic_load_n(&used.index, __ATOMIC_ACQUIRE) == next)
            return true;
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static void publish_front_flush(void);
static bool reported_direct_scanout;

static void report_direct_scanout(void)
{
    if (!reported_direct_scanout) {
        reported_direct_scanout = true;
        bare_serial("Fenix86: F86GCU resident frame displayed without RAM readback\n");
    }
}

/* The pending slot owns its request until the device reply is acquired.
 * A completed snapshot must enqueue its display notification before a
 * later command can touch the front or resident resources. */
static bool retire_pending_display(bool wait, uint64_t now)
{
    const uint16_t next = (uint16_t)(draw_index + 1);
    bool complete = __atomic_load_n(&used.index, __ATOMIC_ACQUIRE) == next;
    if (!wait && !complete && now < draw_deadline)
        return true;

    const bool flush = pending_draw.header.type == FRONT_FLUSH;
    const bool fenced = (pending_draw.header.flags & FENCE) != 0;
    const bool copy = fenced && !flush;
    while (wait && !complete && bare_time_us() < draw_deadline) {
        cpu_pause();
        complete = __atomic_load_n(&used.index, __ATOMIC_ACQUIRE) == next;
    }
    if (!complete || used.entries[draw_index % QUEUE_SIZE].id != DRAW_REQUEST ||
        used.entries[draw_index % QUEUE_SIZE].length != sizeof(pending_reply) ||
        pending_reply.type != OK_NODATA ||
        (fenced && (!(pending_reply.flags & FENCE) || pending_reply.fence != pending_draw.header.fence))) {
        ready = false;
        return false;
    }

    draw_pending = false;
    if (copy)
        publish_front_flush();
    if (flush)
        report_direct_scanout();
    return true;
}

static bool finish_pending_draw(void)
{
    if (!ready)
        return false;
    while (draw_pending) {
        if (!retire_pending_display(true, 0))
            return false;
    }
    return true;
}

void bare_virgl_poll_front(uint64_t now)
{
    if (ready && draw_pending && (pending_draw.header.flags & FENCE))
        (void)retire_pending_display(false, now);
}

static bool completed_fence(const volatile CommandHeader *response)
{
    return response->type == OK_NODATA && (response->flags & FENCE) && response->fence == fence;
}

static bool command(uint32_t type, uint32_t context, const uint32_t *body, unsigned words)
{
    if (draw_pending && !finish_pending_draw())
        return false;
    if (words > sizeof(request.body) / sizeof(request.body[0]))
        return false;
    request.header = (CommandHeader){.type = type, .flags = FENCE, .fence = ++fence, .context = context};
    if (words)
        memcpy(request.body, body, words * sizeof(uint32_t));
    reply.type = 0;
    descriptors[0].length = sizeof(CommandHeader) + words * sizeof(uint32_t);
    const uint16_t index = available.index;
    available.entries[index % QUEUE_SIZE] = 0;
    if (!kick_queue(index + 1) || used.entries[index % QUEUE_SIZE].id ||
        used.entries[index % QUEUE_SIZE].length != sizeof(reply) || !completed_fence(&reply))
        return false;
    if (type == CTX_CREATE || type == CTX_DESTROY)
        context_live = type == CTX_CREATE;
    if ((type == CREATE_3D || type == RESOURCE_UNREF) && words &&
        body[0] < sizeof(resources) / sizeof(*resources))
        resources[body[0]] = type == CREATE_3D;
    return true;
}

static void configure_address(uintptr_t common, unsigned offset, const volatile void *address)
{
    const uint64_t physical = (uintptr_t)address;
    REG32(common, offset) = (uint32_t)physical;
    REG32(common, offset + 4) = (uint32_t)(physical >> 32);
}

static bool find_device(BarePci *pci)
{
    /* Prefer a secondary VirtIO GPU. VirtIO VGA can also lend its separate
     * control queue when firmware has left that queue uninitialized. */
    const uint16_t classes[] = {0x0380, 0x0300};
    for (unsigned i = 0; i < sizeof(classes) / sizeof(classes[0]); ++i) {
        unsigned cursor = 0;
        while (bare_pci_next(classes[i], &cursor, pci)) {
            if (bare_pci_read(*pci, 0) == 0x10501af4u)
                return true;
        }
    }
    return false;
}

static bool find_registers(BarePci pci, bool high_mmio, Registers *regs)
{
    *regs = (Registers){0};
    for (unsigned cap = config8(pci, 0x34), i = 0;
         cap >= 0x40 && cap <= 0xf0 && !(cap & 3) && i < 48;
         cap = config8(pci, cap + 1), ++i) {
        if (config8(pci, cap) != 9 || config8(pci, cap + 2) < 16)
            continue;
        switch (config8(pci, cap + 3)) {
        case COMMON: regs->common = capability_region(pci, cap, high_mmio); break;
        case DEVICE_CFG: regs->config = capability_region(pci, cap, high_mmio); break;
        case NOTIFY:
            if (cap <= 0xec && config8(pci, cap + 2) >= 20) {
                regs->notify = capability_region(pci, cap, high_mmio);
                regs->multiplier = bare_pci_read(pci, cap + 16);
            }
            break;
        }
    }
    return regs->common.address && regs->common.bytes >= 56 && !(regs->common.address & 3) &&
           regs->notify.address && !(regs->notify.address & 1) &&
           regs->config.address && regs->config.bytes >= 16;
}

void bare_virgl_prepare_uefi(bool (*map_mmio)(BareSpan))
{
    BarePci pci;
    Registers regs;
    if (find_device(&pci) && find_registers(pci, true, &regs))
        uefi_mapped = map_mmio((BareSpan){regs.common.address, regs.common.bytes}) &&
                      map_mmio((BareSpan){regs.notify.address, regs.notify.bytes}) &&
                      map_mmio((BareSpan){regs.config.address, regs.config.bytes});
}

static bool open_queue(BarePci pci)
{
    Registers regs;
    if (!find_registers(pci, uefi_mapped, &regs))
        return false;
    const uintptr_t common = regs.common.address;
    const uint16_t original = (uint16_t)bare_pci_read(pci, 4);
    bare_pci_set_command(pci, original | 2);
    const bool firmware_owned = REG8(common, 20) != 0;
    const bool secondary = (bare_pci_read(pci, 8) >> 16) == 0x0380;
    if (firmware_owned && (!headless || !secondary))
        goto restore;
    REG32(common, 0) = 0;
    if (!(REG32(common, 4) & 1u))
        goto restore;
    REG32(common, 0) = 1;
    if (!(REG32(common, 4) & 1u))
        goto restore;
    if (firmware_owned) {
        /* The firmware may have used GOP blits even though it gave us no
         * linear framebuffer. Its VirtIO queue is private to boot services. */
        REG8(common, 20) = 0;
        const uint64_t deadline = bare_time_us() + 500000u;
        while (REG8(common, 20) != 0) {
            if (bare_time_us() >= deadline)
                goto restore;
            cpu_pause();
        }
        bare_serial("Fenix86: reclaimed headless firmware VirtIO GPU\n");
    }
    REG16(common, 22) = 0;
    const uint64_t notify_offset = (uint64_t)regs.multiplier * REG16(common, 30);
    if ((notify_offset & 1) || notify_offset + 2 > regs.notify.bytes || REG16(common, 24) < QUEUE_SIZE)
        goto restore;
    doorbell = regs.notify.address + (uintptr_t)notify_offset;
    queue.pci = pci;
    queue.common = common;
    queue.owned = true;
    bare_pci_enable_dma(pci);
    REG8(common, 20) = ACKNOWLEDGE | DRIVER;
    REG32(common, 8) = 0; REG32(common, 12) = 1;
    REG32(common, 8) = 1; REG32(common, 12) = 1;
    REG8(common, 20) = ACKNOWLEDGE | DRIVER | FEATURES_OK;
    if (!(REG8(common, 20) & FEATURES_OK)) {
        REG8(common, 20) = 0;
        goto restore;
    }
    available = (Available){.flags = 1}; /* polling queue */
    used = (Used){0};
    descriptors[0] = (Descriptor){.address = (uintptr_t)&request, .flags = DESC_NEXT, .next = 1};
    descriptors[1] = (Descriptor){.address = (uintptr_t)&reply, .length = sizeof(reply), .flags = DESC_WRITE};
    descriptors[2] = (Descriptor){.address = (uintptr_t)&transfer_request, .length = sizeof(transfer_request),
                                  .flags = DESC_NEXT, .next = 3};
    descriptors[3] = (Descriptor){.address = (uintptr_t)&transfer_reply, .length = sizeof(transfer_reply),
                                  .flags = DESC_WRITE};
    descriptors[DRAW_REQUEST] = (Descriptor){.address = (uintptr_t)&pending_draw,
        .flags = DESC_NEXT, .next = DRAW_REPLY};
    descriptors[DRAW_REPLY] = (Descriptor){.address = (uintptr_t)&pending_reply,
        .length = sizeof(pending_reply), .flags = DESC_WRITE};
    REG16(common, 24) = QUEUE_SIZE;
    configure_address(common, 32, descriptors);
    configure_address(common, 40, &available);
    configure_address(common, 48, &used);
    REG16(common, 28) = 1;
    REG8(common, 20) = ACKNOWLEDGE | DRIVER | FEATURES_OK | DRIVER_OK;
    return true;

restore:
    bare_pci_set_command(pci, original);
    return false;
}

static bool open_renderer(void)
{
    BarePci pci;
    if (!find_device(&pci))
        return false;
    if (!queue.reusable && !open_queue(pci)) {
        bare_serial("Fenix86: VirtIO GPU has no usable VirGL queue\n");
        return false;
    }
    const uintptr_t backing = (uintptr_t)pixels;
    const uint32_t create[] = {1, TEXTURE_2D, BGRA8, BIND_RENDER_TARGET, SIDE, SIDE, 1, 1, 0, 0, TOP_DOWN, 0};
    const uint32_t attach[] = {1, 1, (uint32_t)backing, (uint32_t)((uint64_t)backing >> 32), sizeof(pixels), 0};
    const uint32_t context[18] = {6, 0, 0x65726162, 0x3638};
    const uint32_t resource[] = {1, 0};
    if (command(CTX_CREATE, 1, context, 18) && command(CREATE_3D, 0, create, 12) &&
        command(CTX_ATTACH, 1, resource, 2) && command(ATTACH_BACKING, 0, attach, 6))
        return true;
    bare_serial("Fenix86: VirGL context or staging resource rejected\n");
    return false;
}

static uint32_t float_bits(float value)
{
    union { float number; uint32_t bits; } word = {.number = value};
    return word.bits;
}

static uint32_t channel(uint32_t value)
{
    return float_bits((value & 255u) / 255.0f);
}

static bool prepare_draw(const uint32_t *body, unsigned words, unsigned upload_words)
{
    if (draw_pending && !finish_pending_draw())
        return false;
    if (words + upload_words > sizeof(request.body) / sizeof(request.body[0]))
        return false;
    request.header = (CommandHeader){.type = SUBMIT_3D, .context = 1};
    request.body[0] = (words - 2 + upload_words) * sizeof(uint32_t);
    request.body[1] = 0;
    memcpy(request.body + 2 + upload_words, body + 2, (words - 2) * sizeof(uint32_t));
    descriptors[0].length = sizeof(CommandHeader) + (words + upload_words) * sizeof(uint32_t);
    reply.type = 0;
    available.entries[available.index % QUEUE_SIZE] = 0;
    return true;
}

static bool paired_draw_replies(uint16_t index)
{
    const UsedItem first = used.entries[index % QUEUE_SIZE];
    const UsedItem second = used.entries[(index + 1) % QUEUE_SIZE];
    return ((first.id == 0 && second.id == 2) || (first.id == 2 && second.id == 0)) &&
           first.length == sizeof(reply) && second.length == sizeof(transfer_reply) &&
           reply.type == OK_NODATA;
}

static bool queue_draw(const uint32_t *body, unsigned words, unsigned upload_words,
                       const uint32_t *initial_transfer)
{
    if (!prepare_draw(body, words, upload_words))
        return false;
    /* Joining a queued front copy may enqueue and finish its notification. */
    const uint16_t index = available.index;
    if (initial_transfer) {
        /* Upload and draw are ordered in the same context. The first draw
         * needs both acknowledgments. END fences the eventual readback. */
        transfer_request.header = (CommandHeader){.type = TRANSFER_TO_3D, .context = 1};
        memcpy(transfer_request.body, initial_transfer, sizeof(transfer_request.body));
        transfer_reply.type = 0;
        available.entries[index % QUEUE_SIZE] = 2;
        available.entries[(index + 1) % QUEUE_SIZE] = 0;
        return kick_queue(index + 2) && paired_draw_replies(index) &&
               transfer_reply.type == OK_NODATA;
    }
    return kick_queue(index + 1) && used.entries[index % QUEUE_SIZE].id == 0 &&
           used.entries[index % QUEUE_SIZE].length == sizeof(reply) && reply.type == OK_NODATA;
}

static bool read_after_prepared_draw(const uint32_t *box)
{
    /* Both requests use the same in-order VirGL context. Only the readback
     * needs a fence. Wait for both replies before reusing either chain. */
    transfer_request.header = (CommandHeader){.type = TRANSFER_FROM_3D, .flags = FENCE,
                                               .fence = ++fence, .context = 1};
    memcpy(transfer_request.body, box, sizeof(transfer_request.body));
    transfer_reply.type = 0;
    const uint16_t index = available.index;
    available.entries[(index + 1) % QUEUE_SIZE] = 2;
    return kick_queue(index + 2) && paired_draw_replies(index) && completed_fence(&transfer_reply);
}

static bool submit_region(uint32_t *body, unsigned words, unsigned resource,
                          unsigned width, unsigned height, unsigned layer_bytes, unsigned upload_words)
{
    const uint32_t box[] = {0, 0, 0, width, height, 1, 0, 0, resource, 0, SIDE * 4, layer_bytes};
    return prepare_draw(body, words, upload_words) && read_after_prepared_draw(box);
}

static bool submit_readback(uint32_t *body, unsigned words, unsigned width, unsigned height)
{
    return submit_region(body, words, TARGET_RESOURCE, width, height, sizeof(pixels), 0);
}

static bool submit(uint32_t *body, unsigned words)
{
    body[0] = (words - 2) * sizeof(uint32_t);
    return command(SUBMIT_3D, 1, body, words);
}

static bool init_surface(void)
{
    uint32_t body[] = {0, 0, VIRGL_CMD(VIRGL_CREATE, VIRGL_SURFACE, 5), 1, 1, BGRA8, 0, 0,
                       VIRGL_CMD(VIRGL_FRAMEBUFFER, 0, 3), 1, 0, 1};
    return submit(body, sizeof(body) / sizeof(body[0]));
}

static bool clear_readback(uint32_t color, unsigned width, unsigned height)
{
    uint32_t body[] = {0, 0, VIRGL_CMD(VIRGL_CLEAR, 0, 8), 4, channel(color >> 16),
                       channel(color >> 8), channel(color), channel(color >> 24), 0, 0, 0};
    return submit_readback(body, sizeof(body) / sizeof(body[0]), width, height);
}

static bool renderer_ready(void)
{
    if (attempted)
        return ready;
    attempted = true;
    if (!open_renderer())
        return false;
    /* Check RGB, alpha, fence and all four rows before touching guest RAM. */
    const uint32_t sentinel = 0x7f136bd5u;
    ready = init_surface() && clear_readback(sentinel, 4, 4);
    for (unsigned y = 0; ready && y < 4; ++y)
        for (unsigned x = 0; x < 4; ++x)
            if (pixels[y * SIDE + x] != sentinel)
                ready = false;
    if (!ready)
        bare_serial("Fenix86: VirGL clear qualification failed\n");
    return ready;
}

bool bare_virgl_fill(uint8_t *dst, uint32_t pitch, unsigned width, unsigned height, uint32_t color)
{
    if (!width || !height || width > SIDE || height > SIDE || !renderer_ready())
        return false;
    if (!clear_readback(color, width, height)) {
        ready = false;
        bare_serial("Fenix86: VirGL clear failed, using F86GCU CPU renderer\n");
        return false;
    }
    for (unsigned y = 0; y < height; ++y)
        memcpy(dst + y * pitch, pixels + y * SIDE, width * sizeof(uint32_t));
    if (!context_cache.fill_reported) {
        context_cache.fill_reported = true;
        bare_serial("Fenix86: VirGL completed F86GCU color fill\n");
    }
    return true;
}

static bool upload_shader(unsigned handle, unsigned stage, const char *text, unsigned bytes)
{
    uint32_t body[CONTROL_WORDS] = {0};
    const unsigned words = (bytes + 3) / 4;
    if (8 + words > sizeof(body) / sizeof(body[0]))
        return false;
    body[2] = VIRGL_CMD(VIRGL_CREATE, VIRGL_SHADER, 5 + words);
    body[3] = handle;
    body[4] = stage;
    body[5] = bytes;
    body[6] = 512; /* TGSI translation token allocation hint */
    memcpy(body + 8, text, bytes);
    return submit(body, 8 + words);
}

static bool init_triangles(void)
{
    static const char vertex_shader[] =
        "VERT\nDCL IN[0]\nDCL OUT[0], POSITION\n0: MOV OUT[0], IN[0]\n1: END\n";
    /* The three edge equations fit exactly in FP32 on a 64-pixel tile.
     * Biasing excluded edges by one reproduces the WGPU top-left rule. */
    static const char fragment_shader[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\nDCL CONST[0..3]\nDCL TEMP[0]\n"
        "0: MUL TEMP[0], IN[0].xxxx, CONST[0]\n"
        "1: MAD TEMP[0], IN[0].yyyy, CONST[1], TEMP[0]\n"
        "2: ADD TEMP[0], TEMP[0], CONST[2]\n"
        "3: KILL_IF TEMP[0]\n4: MOV OUT[0], CONST[3]\n5: END\n";
    const uint32_t create[] = {VERTEX_BUFFER, BUFFER, R8, BIND_VERTEX_BUFFER, 48, 1, 1, 1, 0, 0, 0, 0};
    const uint32_t attach[] = {VERTEX_BUFFER, 0};
    uint32_t body[] = {0, 0,
        VIRGL_CMD(VIRGL_CREATE, VIRGL_BLEND, 11), 4, 0, 0, 15u << 27, 0, 0, 0, 0, 0, 0, 0,
        VIRGL_CMD(VIRGL_BIND, VIRGL_BLEND, 1), 4,
        VIRGL_CMD(VIRGL_BIND_SHADER, 0, 2), VERTEX_SHADER_HANDLE, VERTEX_SHADER,
        VIRGL_CMD(VIRGL_BIND_SHADER, 0, 2), FRAGMENT_SHADER_HANDLE, FRAGMENT_SHADER,
        VIRGL_CMD(VIRGL_VIEWPORT, 0, 7), 0,
        float_bits(SIDE / 2.0f), float_bits(SIDE / 2.0f), float_bits(0.5f),
        float_bits(SIDE / 2.0f), float_bits(SIDE / 2.0f), float_bits(0.5f),
        VIRGL_CMD(VIRGL_CREATE, VIRGL_VERTEX_ELEMENTS, 5), 5, 0, 0, 0, RGBA32_FLOAT,
        VIRGL_CMD(VIRGL_BIND, VIRGL_VERTEX_ELEMENTS, 1), 5,
        VIRGL_CMD(VIRGL_INLINE_WRITE, 0, 23), VERTEX_BUFFER, 0, 0, 0, 0, 0, 0, 0, 48, 1, 1,
        float_bits(-1.0f), float_bits(-1.0f), 0, float_bits(1.0f),
        float_bits(3.0f), float_bits(-1.0f), 0, float_bits(1.0f),
        float_bits(-1.0f), float_bits(3.0f), 0, float_bits(1.0f),
        VIRGL_CMD(VIRGL_VERTEX_BUFFERS, 0, 3), 16, 0, VERTEX_BUFFER,
    };
    return command(CREATE_3D, 0, create, 12) && command(CTX_ATTACH, 1, attach, 2) &&
           upload_shader(VERTEX_SHADER_HANDLE, VERTEX_SHADER, vertex_shader, sizeof(vertex_shader)) &&
           upload_shader(FRAGMENT_SHADER_HANDLE, FRAGMENT_SHADER, fragment_shader, sizeof(fragment_shader)) &&
           submit(body, sizeof(body) / sizeof(body[0]));
}

typedef struct {
    int32_t x, y;
} Point;

static void encode_edges(uint32_t *edges, uint32_t *bias, const Point pts[3], unsigned origin_y)
{
    for (unsigned i = 0; i < 3; ++i) {
        const Point a = pts[(i + 1) % 3], b = pts[(i + 2) % 3];
        const int32_t dx = b.x - a.x, dy = b.y - a.y;
        const bool include = dy < 0 || (!dy && dx > 0);
        edges[i] = float_bits(-dy * (int)WGPU_TRIANGLE_SUBPIXEL);
        edges[4 + i] = float_bits(dx * (int)WGPU_TRIANGLE_SUBPIXEL);
        edges[8 + i] = float_bits(dy * a.x - dx * (a.y + (int32_t)origin_y * (int)WGPU_TRIANGLE_SUBPIXEL) - !include);
        if (bias)
            bias[i] = float_bits(!include);
    }
}

static unsigned encode_flat(uint32_t *stream, const Point pts[3], uint32_t rgb, unsigned origin_y)
{
    uint32_t body[] = {0, 0,
        VIRGL_CMD(VIRGL_CLEAR, 0, 8), 4, 0, 0, 0, 0, 0, 0, 0,
        VIRGL_CMD(VIRGL_BIND_SHADER, 0, 2), FRAGMENT_SHADER_HANDLE, FRAGMENT_SHADER,
        VIRGL_CMD(VIRGL_CONSTANTS, 0, 18), FRAGMENT_SHADER, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        channel(rgb >> 16), channel(rgb >> 8), channel(rgb), float_bits(1.0f),
        VIRGL_CMD(VIRGL_DRAW, 0, 12), 0, 3, 4, 0, 1, 0, 0, 0, 0, 0, 2, 0,
    };
    if (pts)
        encode_edges(body + 17, NULL, pts, origin_y);
    memcpy(stream, body, sizeof(body));
    return sizeof(body) / sizeof(body[0]);
}

static bool draw_flat(const Point pts[3], unsigned width, unsigned height, uint32_t rgb)
{
    uint32_t body[TEXTURE_DRAW_WORDS];
    const unsigned words = encode_flat(body, pts, rgb, 0);
    return submit_readback(body, words, width, height);
}

#define VIRGL_POINT_SAMPLE \
"0: MUL TEMP[0], IN[0].xxxx, CONST[0]\n" \
"1: MAD TEMP[0], IN[0].yyyy, CONST[1], TEMP[0]\n" \
"2: ADD TEMP[0], TEMP[0], CONST[2]\n" \
"3: KILL_IF TEMP[0]\n" \
"4: ADD TEMP[0], TEMP[0], CONST[3]\n" \
"5: F2U TEMP[0], TEMP[0]\n" \
"6: UMUL TEMP[1], TEMP[0], CONST[4]\n" \
"7: UMUL TEMP[2], TEMP[0], CONST[5]\n" \
"8: UADD TEMP[1].x, TEMP[1].xxxx, TEMP[1].yyyy\n" \
"9: UADD TEMP[1].x, TEMP[1].xxxx, TEMP[1].zzzz\n" \
"10: UADD TEMP[2].x, TEMP[2].xxxx, TEMP[2].yyyy\n" \
"11: UADD TEMP[2].x, TEMP[2].xxxx, TEMP[2].zzzz\n" \
"12: USHR TEMP[2].x, TEMP[2].xxxx, IMM[0].yyyy\n" \
"13: UADD TEMP[3].x, TEMP[1].xxxx, TEMP[2].xxxx\n" \
"14: UMUL TEMP[1], TEMP[0], CONST[6]\n" \
"15: UMUL TEMP[2], TEMP[0], CONST[7]\n" \
"16: UADD TEMP[1].x, TEMP[1].xxxx, TEMP[1].yyyy\n" \
"17: UADD TEMP[1].x, TEMP[1].xxxx, TEMP[1].zzzz\n" \
"18: UADD TEMP[2].x, TEMP[2].xxxx, TEMP[2].yyyy\n" \
"19: UADD TEMP[2].x, TEMP[2].xxxx, TEMP[2].zzzz\n" \
"20: USHR TEMP[2].x, TEMP[2].xxxx, IMM[0].yyyy\n" \
"21: UADD TEMP[3].y, TEMP[1].xxxx, TEMP[2].xxxx\n" \
"22: UDIV TEMP[3].xy, TEMP[3], CONST[8]\n" \
"23: UMIN TEMP[3].xy, TEMP[3], CONST[9]\n" \
"24: MOV TEMP[3].zw, IMM[0].xxxx\n" \
"25: TXF TEMP[4], TEMP[3], SAMP[0], 2D\n"

#define VIRGL_PERSPECTIVE_SAMPLE \
"0: MUL TEMP[0], IN[0].xxxx, CONST[0]\n" \
"1: MAD TEMP[0], IN[0].yyyy, CONST[1], TEMP[0]\n" \
"2: ADD TEMP[0], TEMP[0], CONST[2]\n" \
"3: KILL_IF TEMP[0]\n" \
"4: ADD TEMP[0], TEMP[0], CONST[3]\n" \
"5: F2U TEMP[0], TEMP[0]\n" \
 \
"6: UMUL TEMP[1], TEMP[0].xxxx, CONST[4]\n" \
"7: UMUL_HI TEMP[2], TEMP[0].xxxx, CONST[4]\n" \
"8: UMUL TEMP[3], TEMP[0].yyyy, CONST[5]\n" \
"9: UMUL_HI TEMP[4], TEMP[0].yyyy, CONST[5]\n" \
"10: UADD TEMP[1], TEMP[1], TEMP[3]\n" \
"11: USLT TEMP[5], TEMP[1], TEMP[3]\n" \
"12: AND TEMP[5], TEMP[5], IMM[0].yyyy\n" \
"13: UADD TEMP[2], TEMP[2], TEMP[4]\n" \
"14: UADD TEMP[2], TEMP[2], TEMP[5]\n" \
"15: UMUL TEMP[3], TEMP[0].zzzz, CONST[6]\n" \
"16: UMUL_HI TEMP[4], TEMP[0].zzzz, CONST[6]\n" \
"17: UADD TEMP[1], TEMP[1], TEMP[3]\n" \
"18: USLT TEMP[5], TEMP[1], TEMP[3]\n" \
"19: AND TEMP[5], TEMP[5], IMM[0].yyyy\n" \
"20: UADD TEMP[2], TEMP[2], TEMP[4]\n" \
"21: UADD TEMP[2], TEMP[2], TEMP[5]\n" \
 \
"22: MOV TEMP[6], IMM[0].xxxx\n" \
"23: MOV TEMP[7].x, IMM[0].zzzz\n" \
"24: BGNLOOP :42\n" \
"25: OR TEMP[8].xy, TEMP[6], TEMP[7].xxxx\n" \
"26: UMUL TEMP[3].xy, TEMP[1].zwzw, TEMP[8]\n" \
"27: UMUL_HI TEMP[4].xy, TEMP[1].zwzw, TEMP[8]\n" \
"28: UMUL TEMP[5].xy, TEMP[2].zwzw, TEMP[8]\n" \
"29: UADD TEMP[4].xy, TEMP[4], TEMP[5]\n" \
"30: USLT TEMP[9].xy, TEMP[4], TEMP[2]\n" \
"31: USEQ TEMP[10].xy, TEMP[4], TEMP[2]\n" \
"32: USGE TEMP[5].xy, TEMP[1], TEMP[3]\n" \
"33: AND TEMP[10].xy, TEMP[10], TEMP[5]\n" \
"34: OR TEMP[9].xy, TEMP[9], TEMP[10]\n" \
"35: UCMP TEMP[6].xy, TEMP[9], TEMP[8], TEMP[6]\n" \
"36: USHR TEMP[7].x, TEMP[7].xxxx, IMM[0].yyyy\n" \
"37: USEQ TEMP[5].x, TEMP[7].xxxx, IMM[0].xxxx\n" \
"38: UIF TEMP[5].xxxx :40\n" \
"39: BRK\n" \
"40: ENDIF\n" \
"41: ENDLOOP :24\n" \
 \
"42: UMIN TEMP[6].xy, TEMP[6], CONST[7]\n" \
"43: TXF TEMP[4], TEMP[6], SAMP[0], 2D\n"

/* The local variant changes only the edge origin. Blend fetches still
 * use the unmodified framebuffer coordinate in IN[0]. */
#define VIRGL_BILINEAR_EDGE_ABSOLUTE \
"0: MUL TEMP[0], IN[0].xxxx, CONST[0]\n" \
"1: MAD TEMP[0], IN[0].yyyy, CONST[1], TEMP[0]\n"
#define VIRGL_BILINEAR_EDGE_LOCAL \
"ADD TEMP[13].x, IN[0].xxxx, -CONST[0].wwww\n" \
"ADD TEMP[13].y, IN[0].yyyy, -CONST[1].wwww\n" \
"MOV TEMP[0].w, IMM[0].xxxx\n" \
"0: MUL TEMP[0].xyz, TEMP[13].xxxx, CONST[0]\n" \
"1: MAD TEMP[0].xyz, TEMP[13].yyyy, CONST[1], TEMP[0]\n"
#define VIRGL_BILINEAR_SAMPLE_FROM(EDGE) \
EDGE \
"2: ADD TEMP[0], TEMP[0], CONST[2]\n" \
"3: KILL_IF TEMP[0]\n" \
"4: ADD TEMP[0], TEMP[0], CONST[3]\n" \
"5: F2U TEMP[0], TEMP[0]\n" \
"6: UMUL TEMP[1], TEMP[0].xxxx, CONST[4]\n" \
"7: UMUL TEMP[2], TEMP[0].yyyy, CONST[5]\n" \
"8: UADD TEMP[1], TEMP[1], TEMP[2]\n" \
"9: UMUL TEMP[2], TEMP[0].zzzz, CONST[6]\n" \
"10: UADD TEMP[1], TEMP[1], TEMP[2]\n" \
"11: UDIV TEMP[3].xy, TEMP[1], CONST[7].xxxx\n" \
"12: UMOD TEMP[4].xy, TEMP[1], CONST[7].xxxx\n" \
"13: SHL TEMP[4].xy, TEMP[4], IMM[0].wwww\n" \
"14: UADD TEMP[4].xy, TEMP[4], TEMP[1].zwzw\n" \
"15: UDIV TEMP[4].xy, TEMP[4], CONST[7].xxxx\n" \
"16: SHL TEMP[3].xy, TEMP[3], IMM[0].wwww\n" \
"17: UADD TEMP[3].xy, TEMP[3], TEMP[4]\n" \
/* Clamp the four texel addresses and retain the two interpolation weights. */ \
"18: UMUL TEMP[3].xy, TEMP[3], CONST[7].yzyz\n" \
"19: UADD TEMP[3].xy, TEMP[3], IMM[1].xxxx\n" \
"20: IMAX TEMP[3].xy, TEMP[3], IMM[1].yyyy\n" \
"21: UMIN TEMP[3].xy, TEMP[3], CONST[8]\n" \
"22: AND TEMP[4].xy, TEMP[3], IMM[1].zzzz\n" \
"23: USHR TEMP[3].xy, TEMP[3], IMM[1].wwww\n" \
"24: MOV TEMP[3].zw, IMM[1].yyyy\n" \
"25: UADD TEMP[5].xy, TEMP[3], IMM[2].xxxx\n" \
"26: UMIN TEMP[5].xy, TEMP[5], CONST[9]\n" \
"27: MOV TEMP[5].zw, IMM[1].yyyy\n" \
"28: MOV TEMP[6], TEMP[3]\n" \
"29: MOV TEMP[6].x, TEMP[5].xxxx\n" \
"30: MOV TEMP[7], TEMP[3]\n" \
"31: MOV TEMP[7].y, TEMP[5].yyyy\n" \
"32: TXF TEMP[8], TEMP[3], SAMP[0], 2D\n" \
"33: TXF TEMP[9], TEMP[6], SAMP[0], 2D\n" \
"34: TXF TEMP[10], TEMP[7], SAMP[0], 2D\n" \
"35: TXF TEMP[11], TEMP[5], SAMP[0], 2D\n" \
/* Round each horizontal result before the vertical blend. */ \
"36: MAD TEMP[8], TEMP[8], IMM[3].xxxx, IMM[3].yyyy\n" \
"37: MAD TEMP[9], TEMP[9], IMM[3].xxxx, IMM[3].yyyy\n" \
"38: MAD TEMP[10], TEMP[10], IMM[3].xxxx, IMM[3].yyyy\n" \
"39: MAD TEMP[11], TEMP[11], IMM[3].xxxx, IMM[3].yyyy\n" \
"40: F2U TEMP[8], TEMP[8]\n" \
"41: F2U TEMP[9], TEMP[9]\n" \
"42: F2U TEMP[10], TEMP[10]\n" \
"43: F2U TEMP[11], TEMP[11]\n" \
"44: NOT TEMP[12].xy, TEMP[4]\n" \
"45: UADD TEMP[12].xy, TEMP[12], IMM[2].yyyy\n" \
"46: UMUL TEMP[8], TEMP[8], TEMP[12].xxxx\n" \
"47: UMUL TEMP[9], TEMP[9], TEMP[4].xxxx\n" \
"48: UADD TEMP[8], TEMP[8], TEMP[9]\n" \
"49: UADD TEMP[8], TEMP[8], IMM[2].zzzz\n" \
"50: USHR TEMP[8], TEMP[8], IMM[1].wwww\n" \
"51: UMUL TEMP[10], TEMP[10], TEMP[12].xxxx\n" \
"52: UMUL TEMP[11], TEMP[11], TEMP[4].xxxx\n" \
"53: UADD TEMP[10], TEMP[10], TEMP[11]\n" \
"54: UADD TEMP[10], TEMP[10], IMM[2].zzzz\n" \
"55: USHR TEMP[10], TEMP[10], IMM[1].wwww\n" \
"56: UMUL TEMP[8], TEMP[8], TEMP[12].yyyy\n" \
"57: UMUL TEMP[10], TEMP[10], TEMP[4].yyyy\n" \
"58: UADD TEMP[8], TEMP[8], TEMP[10]\n" \
"59: UADD TEMP[8], TEMP[8], IMM[2].zzzz\n" \
"60: USHR TEMP[8], TEMP[8], IMM[1].wwww\n" \
"61: U2F TEMP[8], TEMP[8]\n" \
"62: MUL TEMP[8], TEMP[8], IMM[3].zzzz\n"

#define VIRGL_TEST_ALPHA(S) \
    "ADD TEMP[13].x, " S ".wwww, -CONST[11].xxxx\n" \
    "ADD TEMP[13].y, CONST[11].yyyy, -" S ".wwww\n" \
    "MIN TEMP[13].x, TEMP[13].xxxx, TEMP[13].yyyy\n" \
    "MUL TEMP[13].x, TEMP[13].xxxx, CONST[11].zzzz\n" \
    "KILL_IF TEMP[13].xxxx\n"

#define VIRGL_BILINEAR_SAMPLE VIRGL_BILINEAR_SAMPLE_FROM(VIRGL_BILINEAR_EDGE_ABSOLUTE)

#define VIRGL_RGB565_BLEND(S, R, P, Q, F, BEFORE_BLEND, MODULATOR, AFTER_MULTIPLY) \
    BEFORE_BLEND \
    "F2U TEMP[13].xy, IN[0]\n" \
    "INEG TEMP[13].y, TEMP[13].yyyy\n" \
    "USHR TEMP[16].w, CONST[11].wwww, " P ".yyyy\n" \
    "UADD TEMP[13].y, TEMP[13].yyyy, TEMP[16].wwww\n" \
    "MOV TEMP[13].zw, " R ".zzzz\n" \
    "TXF TEMP[14], TEMP[13], SAMP[1], 2D\n" \
    "MAD TEMP[14].xyz, TEMP[14], " F ".xxxx, " F ".yyyy\n" \
    "F2U TEMP[14].xyz, TEMP[14]\n" \
    "MAD TEMP[15], " S ", " F ".xxxx, " F ".yyyy\n" \
    "F2U TEMP[15], TEMP[15]\n" \
    "UMUL TEMP[15], TEMP[15], " MODULATOR "\n" \
    "UADD TEMP[15], TEMP[15], " R ".xxxx\n" \
    "USHR TEMP[16], TEMP[15], " R ".yyyy\n" \
    "UADD TEMP[15], TEMP[15], TEMP[16]\n" \
    "USHR TEMP[15], TEMP[15], " R ".yyyy\n" \
    AFTER_MULTIPLY \
    "AND TEMP[13].z, CONST[11].wwww, " P ".yyyy\n" \
    "UIF TEMP[13].zzzz\n" \
    "UMUL TEMP[15].xyz, TEMP[15], TEMP[14]\n" \
    "ELSE\n" \
    "INEG TEMP[16].w, TEMP[15].wwww\n" \
    "UADD TEMP[16].w, TEMP[16].wwww, " P ".wwww\n" \
    "AND TEMP[13].w, CONST[11].wwww, " P ".xxxx\n" \
    "UCMP TEMP[16].w, TEMP[13].wwww, " P ".wwww, TEMP[16].wwww\n" \
    "UMUL TEMP[14].xyz, TEMP[14], TEMP[16].wwww\n" \
    "UMUL TEMP[15].xyz, TEMP[15], TEMP[15].wwww\n" \
    "UADD TEMP[15].xyz, TEMP[15], TEMP[14]\n" \
    "ENDIF\n" \
    "UADD TEMP[15].xyz, TEMP[15], " R ".xxxx\n" \
    "USHR TEMP[16].xyz, TEMP[15], " R ".yyyy\n" \
    "UADD TEMP[15].xyz, TEMP[15], TEMP[16]\n" \
    "USHR TEMP[15].xyz, TEMP[15], " R ".yyyy\n" \
    "UMIN TEMP[15].xyz, TEMP[15], " P ".wwww\n" \
    "USHR TEMP[15].xyz, TEMP[15], " P "\n" \
    "SHL TEMP[16].xyz, TEMP[15], " P "\n" \
    "USHR TEMP[15].xyz, TEMP[15], " Q "\n" \
    "OR TEMP[15].xyz, TEMP[15], TEMP[16]\n" \
    "U2F TEMP[15].xyz, TEMP[15]\n" \
    "MUL OUT[0].xyz, TEMP[15], " F ".zzzz\n" \
    "MOV OUT[0].w, " F ".wwww\n" \
    "END\n"


/* The already checked affine edge weights sum to the positive area. The
 * shared UV limit bounds the RGBA numerator, including rounding, in u32. */
#define VIRGL_VERTEX_RGBA \
    "UMUL TEMP[17], TEMP[0].xxxx, CONST[12]\n" \
    "UMUL TEMP[18], TEMP[0].yyyy, CONST[13]\n" \
    "UADD TEMP[17], TEMP[17], TEMP[18]\n" \
    "UMUL TEMP[18], TEMP[0].zzzz, CONST[14]\n" \
    "UADD TEMP[17], TEMP[17], TEMP[18]\n" \
    "UADD TEMP[17], TEMP[17], CONST[15].yyyy\n" \
    "UDIV TEMP[17], TEMP[17], CONST[15].xxxx\n"

#define VIRGL_TEST_COMBINED_ALPHA(F) \
    "U2F TEMP[18].w, TEMP[15].wwww\n" \
    "MUL TEMP[18].w, TEMP[18].wwww, " F ".zzzz\n" \
    VIRGL_TEST_ALPHA("TEMP[18]")

static bool init_textures(void)
{
    /* Restore edge weights after the coverage test. For each axis, form
     * floor(sum(weight * uv) / 256) from separate UV bytes. Then divide
     * by area * (256 / size), which gives the exact point sample for a
     * power-of-two size and never needs a 64-bit shader integer. */
    static const char shader[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\n"
        "DCL CONST[0..10]\nDCL TEMP[0..4]\nDCL SAMP[0]\n"
        "IMM[0] UINT32 {0, 8, 0, 0}\n"
        VIRGL_POINT_SAMPLE
        "26: MUL OUT[0], TEMP[4], CONST[10]\n"
        "27: END\n";
    static const char shader_alpha[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\n"
        "DCL CONST[0..11]\nDCL TEMP[0..13]\nDCL SAMP[0]\n"
        "IMM[0] UINT32 {0, 8, 0, 0}\n"
        VIRGL_POINT_SAMPLE
        "26: ADD TEMP[13].x, TEMP[4].wwww, -CONST[11].xxxx\n"
        "27: ADD TEMP[13].y, CONST[11].yyyy, -TEMP[4].wwww\n"
        "28: MIN TEMP[13].x, TEMP[13].xxxx, TEMP[13].yyyy\n"
        "29: MUL TEMP[13].x, TEMP[13].xxxx, CONST[11].zzzz\n"
        "30: KILL_IF TEMP[13].xxxx\n"
        "31: MUL OUT[0].xyz, TEMP[4], CONST[10]\n"
        "32: MAX OUT[0].w, TEMP[4].wwww, CONST[11].wwww\n"
        "33: END\n";
    /* Accumulate exact 64-bit numerators and denominators in pairs of
     * 32-bit lanes. Each vector holds U, V, U divisor and V divisor.
     * Test eight quotient bits in parallel for the two axes. */
    static const char perspective[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\n"
        "DCL CONST[0..8]\nDCL TEMP[0..10]\nDCL SAMP[0]\n"
        "IMM[0] UINT32 {0, 1, 128, 0}\n"
        VIRGL_PERSPECTIVE_SAMPLE
        "44: MUL OUT[0], TEMP[4], CONST[8]\n"
        "45: END\n";
    static const char perspective_alpha[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\n"
        "DCL CONST[0..9]\nDCL TEMP[0..13]\nDCL SAMP[0]\n"
        "IMM[0] UINT32 {0, 1, 128, 0}\n"
        VIRGL_PERSPECTIVE_SAMPLE
        "44: ADD TEMP[13].x, TEMP[4].wwww, -CONST[9].xxxx\n"
        "45: ADD TEMP[13].y, CONST[9].yyyy, -TEMP[4].wwww\n"
        "46: MIN TEMP[13].x, TEMP[13].xxxx, TEMP[13].yyyy\n"
        "47: MUL TEMP[13].x, TEMP[13].xxxx, CONST[9].zzzz\n"
        "48: KILL_IF TEMP[13].xxxx\n"
        "49: MUL OUT[0].xyz, TEMP[4], CONST[8]\n"
        "50: MAX OUT[0].w, TEMP[4].wwww, CONST[9].wwww\n"
        "51: END\n";
    static const char bilinear[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\n"
        "DCL CONST[0..10]\nDCL TEMP[0..12]\nDCL SAMP[0]\n"
        "IMM[0] UINT32 {0, 0, 0, 8}\n"
        "IMM[1] UINT32 {4294934528, 0, 65535, 16}\n"
        "IMM[2] UINT32 {1, 65537, 32768, 0}\n"
        "IMM[3] FLT32 {255.0, 0.5, 0.003921568627451, 0.0}\n"
        /* WGPU coverage and affine weights. */
        VIRGL_BILINEAR_SAMPLE
        "63: MUL OUT[0], TEMP[8], CONST[10]\n"
        "64: END\n";
    static const char bilinear_alpha[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\n"
        "DCL CONST[0..11]\nDCL TEMP[0..13]\nDCL SAMP[0]\n"
        "IMM[0] UINT32 {0, 0, 0, 8}\n"
        "IMM[1] UINT32 {4294934528, 0, 65535, 16}\n"
        "IMM[2] UINT32 {1, 65537, 32768, 0}\n"
        "IMM[3] FLT32 {255.0, 0.5, 0.003921568627451, 0.0}\n"
        /* WGPU coverage and affine weights. */
        VIRGL_BILINEAR_SAMPLE
        "63: ADD TEMP[13].x, TEMP[8].wwww, -CONST[11].xxxx\n"
        "64: ADD TEMP[13].y, CONST[11].yyyy, -TEMP[8].wwww\n"
        "65: MIN TEMP[13].x, TEMP[13].xxxx, TEMP[13].yyyy\n"
        "66: MUL TEMP[13].x, TEMP[13].xxxx, CONST[11].zzzz\n"
        "67: KILL_IF TEMP[13].xxxx\n"
        "68: MUL OUT[0].xyz, TEMP[8], CONST[10]\n"
        "69: MAX OUT[0].w, TEMP[8].wwww, CONST[11].wwww\n"
        "70: END\n";
    static const char blend_point[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\n"
        "DCL CONST[0..11]\nDCL TEMP[0..16]\nDCL SAMP[0]\nDCL SAMP[1]\n"
        "IMM[0] UINT32 {0, 8, 0, 0}\n"
        "IMM[1] UINT32 {128, 8, 0, 0}\n"
        "IMM[2] UINT32 {3, 2, 3, 255}\n"
        "IMM[3] UINT32 {2, 4, 2, 63}\n"
        "IMM[4] FLT32 {255.0, 0.5, 0.003921568627451, 1.0}\n"
        VIRGL_POINT_SAMPLE
        VIRGL_RGB565_BLEND("TEMP[4]", "IMM[1]", "IMM[2]", "IMM[3]", "IMM[4]",
                         VIRGL_TEST_ALPHA("TEMP[4]"), "CONST[10]", "");
    static const char blend_bilinear[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\n"
        "DCL CONST[0..11]\nDCL TEMP[0..16]\nDCL SAMP[0]\nDCL SAMP[1]\n"
        "IMM[0] UINT32 {0, 0, 0, 8}\n"
        "IMM[1] UINT32 {4294934528, 0, 65535, 16}\n"
        "IMM[2] UINT32 {1, 65537, 32768, 0}\n"
        "IMM[3] FLT32 {255.0, 0.5, 0.003921568627451, 0.0}\n"
        "IMM[4] UINT32 {128, 8, 0, 0}\n"
        "IMM[5] UINT32 {3, 2, 3, 255}\n"
        "IMM[6] UINT32 {2, 4, 2, 63}\n"
        "IMM[7] FLT32 {255.0, 0.5, 0.003921568627451, 1.0}\n"
        VIRGL_BILINEAR_SAMPLE
        VIRGL_RGB565_BLEND("TEMP[8]", "IMM[4]", "IMM[5]", "IMM[6]", "IMM[7]",
                         VIRGL_TEST_ALPHA("TEMP[8]"), "CONST[10]", "");
    static const char local_blend_bilinear[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\n"
        "DCL CONST[0..11]\nDCL TEMP[0..16]\nDCL SAMP[0]\nDCL SAMP[1]\n"
        "IMM[0] UINT32 {0, 0, 0, 8}\n"
        "IMM[1] UINT32 {4294934528, 0, 65535, 16}\n"
        "IMM[2] UINT32 {1, 65537, 32768, 0}\n"
        "IMM[3] FLT32 {255.0, 0.5, 0.003921568627451, 0.0}\n"
        "IMM[4] UINT32 {128, 8, 0, 0}\n"
        "IMM[5] UINT32 {3, 2, 3, 255}\n"
        "IMM[6] UINT32 {2, 4, 2, 63}\n"
        "IMM[7] FLT32 {255.0, 0.5, 0.003921568627451, 1.0}\n"
        VIRGL_BILINEAR_SAMPLE_FROM(VIRGL_BILINEAR_EDGE_LOCAL)
        VIRGL_RGB565_BLEND("TEMP[8]", "IMM[4]", "IMM[5]", "IMM[6]", "IMM[7]",
                         VIRGL_TEST_ALPHA("TEMP[8]"), "CONST[10]", "");
    static const char gradient_point[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\n"
        "DCL CONST[0..15]\nDCL TEMP[0..18]\nDCL SAMP[0]\nDCL SAMP[1]\n"
        "IMM[0] UINT32 {0, 8, 0, 0}\n"
        "IMM[1] UINT32 {128, 8, 0, 0}\n"
        "IMM[2] UINT32 {3, 2, 3, 255}\n"
        "IMM[3] UINT32 {2, 4, 2, 63}\n"
        "IMM[4] FLT32 {255.0, 0.5, 0.003921568627451, 1.0}\n"
        VIRGL_POINT_SAMPLE
        VIRGL_RGB565_BLEND("TEMP[4]", "IMM[1]", "IMM[2]", "IMM[3]", "IMM[4]",
                         VIRGL_VERTEX_RGBA, "TEMP[17]", VIRGL_TEST_COMBINED_ALPHA("IMM[4]"));
    static const char gradient_bilinear[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\n"
        "DCL CONST[0..15]\nDCL TEMP[0..18]\nDCL SAMP[0]\nDCL SAMP[1]\n"
        "IMM[0] UINT32 {0, 0, 0, 8}\n"
        "IMM[1] UINT32 {4294934528, 0, 65535, 16}\n"
        "IMM[2] UINT32 {1, 65537, 32768, 0}\n"
        "IMM[3] FLT32 {255.0, 0.5, 0.003921568627451, 0.0}\n"
        "IMM[4] UINT32 {128, 8, 0, 0}\n"
        "IMM[5] UINT32 {3, 2, 3, 255}\n"
        "IMM[6] UINT32 {2, 4, 2, 63}\n"
        "IMM[7] FLT32 {255.0, 0.5, 0.003921568627451, 1.0}\n"
        VIRGL_BILINEAR_SAMPLE
        VIRGL_RGB565_BLEND("TEMP[8]", "IMM[4]", "IMM[5]", "IMM[6]", "IMM[7]",
                         VIRGL_VERTEX_RGBA, "TEMP[17]", VIRGL_TEST_COMBINED_ALPHA("IMM[7]"));
    static const char local_gradient_bilinear[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\n"
        "DCL CONST[0..15]\nDCL TEMP[0..18]\nDCL SAMP[0]\nDCL SAMP[1]\n"
        "IMM[0] UINT32 {0, 0, 0, 8}\n"
        "IMM[1] UINT32 {4294934528, 0, 65535, 16}\n"
        "IMM[2] UINT32 {1, 65537, 32768, 0}\n"
        "IMM[3] FLT32 {255.0, 0.5, 0.003921568627451, 0.0}\n"
        "IMM[4] UINT32 {128, 8, 0, 0}\n"
        "IMM[5] UINT32 {3, 2, 3, 255}\n"
        "IMM[6] UINT32 {2, 4, 2, 63}\n"
        "IMM[7] FLT32 {255.0, 0.5, 0.003921568627451, 1.0}\n"
        VIRGL_BILINEAR_SAMPLE_FROM(VIRGL_BILINEAR_EDGE_LOCAL)
        VIRGL_RGB565_BLEND("TEMP[8]", "IMM[4]", "IMM[5]", "IMM[6]", "IMM[7]",
                         VIRGL_VERTEX_RGBA, "TEMP[17]", VIRGL_TEST_COMBINED_ALPHA("IMM[7]"));
    static const char blend_gouraud[] =
        "FRAG\nPROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
        "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\n"
        "DCL CONST[0..11]\nDCL TEMP[0..16]\nDCL SAMP[1]\n"
        "IMM[0] UINT32 {128, 8, 0, 0}\n"
        "IMM[1] UINT32 {3, 2, 3, 255}\n"
        "IMM[2] UINT32 {2, 4, 2, 63}\n"
        "IMM[3] FLT32 {255.0, 0.5, 0.003921568627451, 1.0}\n"
        "MUL TEMP[0], IN[0].xxxx, CONST[0]\n"
        "MAD TEMP[0], IN[0].yyyy, CONST[1], TEMP[0]\n"
        "ADD TEMP[0], TEMP[0], CONST[2]\n"
        "KILL_IF TEMP[0]\n"
        "ADD TEMP[0], TEMP[0], CONST[3]\n"
        "F2U TEMP[0], TEMP[0]\n"
        "UIF CONST[7].zzzz\n"
        "MOV TEMP[1], CONST[4]\n"
        "ELSE\n"
        "UMUL TEMP[1], TEMP[0].xxxx, CONST[4]\n"
        "UMUL TEMP[2], TEMP[0].yyyy, CONST[5]\n"
        "UADD TEMP[1], TEMP[1], TEMP[2]\n"
        "UMUL TEMP[2], TEMP[0].zzzz, CONST[6]\n"
        "UADD TEMP[1], TEMP[1], TEMP[2]\n"
        "UADD TEMP[1], TEMP[1], CONST[7].yyyy\n"
        "UDIV TEMP[1], TEMP[1], CONST[7].xxxx\n"
        "ENDIF\n"
        "U2F TEMP[4], TEMP[1]\n"
        "MUL TEMP[4], TEMP[4], IMM[3].zzzz\n"
        VIRGL_RGB565_BLEND("TEMP[4]", "IMM[0]", "IMM[1]", "IMM[2]", "IMM[3]",
                         VIRGL_TEST_ALPHA("TEMP[4]")
                         "MAX TEMP[4].w, TEMP[4].wwww, CONST[9].xxxx\n", "CONST[10]", "");
    const uint32_t create[] = {TEXTURE_RESOURCE, TEXTURE_2D, BGRA8, BIND_SAMPLER_VIEW,
                               TEXTURE_SIDE, TEXTURE_SIDE, 1, 1, 0, 0, 0, 0};
    const uint32_t resource[] = {TEXTURE_RESOURCE, 0};
    uint32_t body[] = {0, 0,
        VIRGL_CMD(VIRGL_CREATE, VIRGL_SAMPLER_STATE, 9), 7, 0, 0, 0, 0, 0, 0, 0, 0,
        VIRGL_CMD(VIRGL_CREATE, VIRGL_SAMPLER_VIEW, 6), 8, TEXTURE_RESOURCE, BGRA8, 0, 0, 0x688,
        VIRGL_CMD(VIRGL_SAMPLER_STATES, 0, 3), FRAGMENT_SHADER, 0, 7,
        VIRGL_CMD(VIRGL_SAMPLER_VIEWS, 0, 3), FRAGMENT_SHADER, 0, 8,
    };
    return command(CREATE_3D, 0, create, 12) && command(CTX_ATTACH, 1, resource, 2) &&
           upload_shader(TEXTURE_SHADER_HANDLE, FRAGMENT_SHADER, shader, sizeof(shader)) &&
           upload_shader(PERSPECTIVE_SHADER_HANDLE, FRAGMENT_SHADER, perspective, sizeof(perspective)) &&
           upload_shader(BILINEAR_SHADER_HANDLE, FRAGMENT_SHADER, bilinear, sizeof(bilinear)) &&
           upload_shader(ALPHA_POINT_SHADER, FRAGMENT_SHADER, shader_alpha, sizeof(shader_alpha)) &&
           upload_shader(ALPHA_PERSPECTIVE_SHADER, FRAGMENT_SHADER, perspective_alpha, sizeof(perspective_alpha)) &&
           upload_shader(ALPHA_BILINEAR_SHADER, FRAGMENT_SHADER, bilinear_alpha, sizeof(bilinear_alpha)) &&
           upload_shader(BLEND_POINT_SHADER, FRAGMENT_SHADER, blend_point, sizeof(blend_point)) &&
           upload_shader(BLEND_BILINEAR_SHADER, FRAGMENT_SHADER, blend_bilinear, sizeof(blend_bilinear)) &&
           upload_shader(BLEND_GOURAUD_SHADER, FRAGMENT_SHADER, blend_gouraud, sizeof(blend_gouraud)) &&
           upload_shader(GRADIENT_POINT_SHADER, FRAGMENT_SHADER, gradient_point, sizeof(gradient_point)) &&
           upload_shader(GRADIENT_BILINEAR_SHADER, FRAGMENT_SHADER, gradient_bilinear, sizeof(gradient_bilinear)) &&
           upload_shader(LOCAL_BLEND_BILINEAR_SHADER, FRAGMENT_SHADER, local_blend_bilinear, sizeof(local_blend_bilinear)) &&
           upload_shader(LOCAL_GRADIENT_BILINEAR_SHADER, FRAGMENT_SHADER, local_gradient_bilinear, sizeof(local_gradient_bilinear)) &&
           submit(body, sizeof(body) / sizeof(body[0]));
}

/* Prefix the draw stream with an ordered texture write. Two bands keep
 * even a 256x256 texture within VirGL's 16-bit per-command word count. */
static unsigned encode_texture_resource_upload(uint32_t *start, unsigned width, unsigned height,
                                               uint32_t resource)
{
    uint32_t *out = start;
    const uint32_t *pixels_for_resource = resource == TEXTURE_RESOURCE ? texels : resident_texels;
    for (unsigned y = 0; y < height;) {
        const unsigned remaining = height - y;
        const unsigned rows = remaining < TEXTURE_ROWS_PER_WRITE ? remaining : TEXTURE_ROWS_PER_WRITE;
        const unsigned pixels = width * rows;
        const uint32_t fields[] = {
            VIRGL_CMD(VIRGL_INLINE_WRITE, 0, INLINE_TEXTURE_FIELDS + pixels),
            resource, 0, 0, width * sizeof(uint32_t), 0, 0, y, 0, width, rows, 1,
        };
        _Static_assert(sizeof(fields) == (1 + INLINE_TEXTURE_FIELDS) * sizeof(uint32_t),
                       "VirGL inline write layout");
        memcpy(out, fields, sizeof(fields));
        out += 1 + INLINE_TEXTURE_FIELDS;
        for (unsigned row = 0; row < rows; ++row, ++y) {
            memcpy(out, pixels_for_resource + y * TEXTURE_SIDE, width * sizeof(uint32_t));
            out += width;
        }
    }
    return out - start;
}

static unsigned encode_texture_upload(uint32_t *start, unsigned width, unsigned height)
{
    return encode_texture_resource_upload(start, width, height, TEXTURE_RESOURCE);
}

typedef struct {
    float lower, upper, sign, coverage;
    uint32_t blend_color;
    unsigned blend_height;
    unsigned blend_mode; /* 0 = alpha, 1 = additive, 2 = multiply */
    uint32_t vertex_rgba[3];
    uint32_t gradient_area;
    unsigned local_x, local_y;
} AlphaWindow;

static unsigned first_alpha(unsigned diffuse, unsigned reference)
{
    if (!reference)
        return 0;
    if (!diffuse)
        return 256;
    const unsigned limit = (255 * reference - 127 + diffuse - 1) / diffuse;
    return limit < 256 ? limit : 256;
}

static AlphaWindow alpha_window_for_diffuse(const WgpuTriangleCommand *cmd, unsigned diffuse)
{
    if (!(cmd->flags & WGPU_TRIANGLE_ALPHA_TEST))
        return (AlphaWindow){0};
    const unsigned compare = (cmd->flags & WGPU_TRIANGLE_ALPHA_COMPARE_MASK) >>
                             WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT;
    const unsigned ref = (cmd->flags & WGPU_TRIANGLE_ALPHA_REF_MASK) >> WGPU_TRIANGLE_ALPHA_REF_SHIFT;
    const unsigned lo = first_alpha(diffuse, ref);
    const unsigned hi = first_alpha(diffuse, ref + 1);
    unsigned lower = 0, upper = 256;
    float sign = 1.0f;
    switch (compare) {
    case WGPU_DEPTH_NEVER: lower = 256; break;
    case WGPU_DEPTH_LESS: upper = lo; break;
    case WGPU_DEPTH_LEQUAL: upper = hi; break;
    case WGPU_DEPTH_GREATER: lower = hi; break;
    case WGPU_DEPTH_GEQUAL: lower = lo; break;
    case WGPU_DEPTH_NOT_EQUAL: sign = -1.0f; /* Use the complement of EQUAL. */
        /* fall through */
    case WGPU_DEPTH_EQUAL: lower = lo; upper = hi; break;
    }
    /* Every sampled alpha is a multiple of 1/255, so the half-step edges
     * implement an exact inclusive lower and exclusive upper bound. */
    return (AlphaWindow){.lower = (lower - 0.5f) / 255.0f, .upper = (upper - 0.5f) / 255.0f,
                         .sign = sign, .coverage = 1.0f};
}

static AlphaWindow alpha_window(const WgpuTriangleCommand *cmd)
{
    return alpha_window_for_diffuse(cmd, cmd->color >> 24);
}

static unsigned finish_texture(uint32_t *stream, const uint32_t *body, unsigned words,
                               AlphaWindow alpha, unsigned alpha_shader)
{
    if (!alpha.coverage && !alpha.blend_height) {
        memcpy(stream, body, words * sizeof(uint32_t));
        return words;
    }
    const unsigned bind_handle = 12, constants_header = 14, draw_words = 13;
    const unsigned draw_start = words - draw_words;
    const uint32_t alpha_words[] = {
        float_bits(alpha.lower), float_bits(alpha.upper), float_bits(alpha.sign),
        /* Packed as the last Y row above two low blend-mode bits (0=alpha, 1=additive, 2=multiply). */
        alpha.blend_height ? (alpha.blend_height - 1) * 4 + (alpha.blend_mode & 3u) : float_bits(alpha.coverage),
    };
    memcpy(stream, body, draw_start * sizeof(uint32_t));
    if (alpha.blend_height) {
        stream[bind_handle] = alpha_shader == ALPHA_POINT_SHADER ? BLEND_POINT_SHADER : BLEND_BILINEAR_SHADER;
        for (unsigned i = 0; i < 4; ++i)
            stream[draw_start - 4 + i] = (alpha.blend_color >> ((i == 3 ? 3 : 2 - i) * 8)) & 255;
    } else {
        stream[bind_handle] = alpha_shader;
    }
    unsigned count = 4;
    memcpy(stream + draw_start, alpha_words, sizeof(alpha_words));
    if (alpha.gradient_area) {
        stream[bind_handle] = alpha_shader == ALPHA_POINT_SHADER ? GRADIENT_POINT_SHADER : GRADIENT_BILINEAR_SHADER;
        uint32_t *constants = stream + draw_start + count;
        for (unsigned v = 0; v < 3; ++v)
            for (unsigned channel = 0; channel < 4; ++channel)
                constants[v * 4 + channel] = (alpha.vertex_rgba[v] >> ((channel == 3 ? 3 : 2 - channel) * 8)) & 255u;
        constants[12] = alpha.gradient_area;
        constants[13] = alpha.gradient_area / 2;
        constants[14] = constants[15] = 0;
        count += 16;
    }
    if (alpha.local_x || alpha.local_y) {
        stream[bind_handle] = alpha.gradient_area ? LOCAL_GRADIENT_BILINEAR_SHADER : LOCAL_BLEND_BILINEAR_SHADER;
        stream[20] = float_bits(alpha.local_x);
        stream[24] = float_bits(alpha.local_y);
    }
    stream[constants_header] += count << 16;
    memcpy(stream + draw_start + count, body + draw_start, draw_words * sizeof(uint32_t));
    return words + count;
}

static void encode_affine_edges(uint32_t *edges, uint32_t *bias, const Point pts[3],
                                unsigned origin_y, int32_t divisor)
{
    if (divisor == 1) {
        encode_edges(edges, bias, pts, origin_y);
        return;
    }
    const int32_t step = WGPU_TRIANGLE_SUBPIXEL;
    for (unsigned index = 0; index < 3; ++index) {
        const Point a = pts[(index + 1) % 3], b = pts[(index + 2) % 3];
        const int32_t dx = b.x - a.x, dy = b.y - a.y;
        const bool include = dy < 0 || (!dy && dx > 0);
        edges[index] = float_bits(-dy * step / divisor);
        edges[index + 4] = float_bits(dx * step / divisor);
        edges[index + 8] = float_bits((dy * a.x - dx * (a.y + (int32_t)origin_y * step)) / divisor - !include);
        bias[index] = float_bits(!include);
    }
}

static unsigned encode_texture(uint32_t *stream, const Point pts[3],
                               const WgpuTextureVertex uv[3], uint32_t area,
                               unsigned tw, unsigned th, uint32_t rgb, bool linear, unsigned origin_y,
                               AlphaWindow alpha, int32_t divisor)
{
    area /= divisor;
    if (linear) {
        uint32_t body[] = {0, 0,
            VIRGL_CMD(VIRGL_CLEAR, 0, 8), 4, 0, 0, 0, 0, 0, 0, 0,
            VIRGL_CMD(VIRGL_BIND_SHADER, 0, 2), BILINEAR_SHADER_HANDLE, FRAGMENT_SHADER,
            VIRGL_CMD(VIRGL_CONSTANTS, 0, 46), FRAGMENT_SHADER, 0,
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            uv[0].u >> 8, uv[0].v >> 8, uv[0].u & 255, uv[0].v & 255,
            uv[1].u >> 8, uv[1].v >> 8, uv[1].u & 255, uv[1].v & 255,
            uv[2].u >> 8, uv[2].v >> 8, uv[2].u & 255, uv[2].v & 255,
            area, tw, th, 0,
            (tw - 1) << 16, (th - 1) << 16, 0, 0,
            tw - 1, th - 1, 0, 0,
            channel(rgb >> 16), channel(rgb >> 8), channel(rgb), float_bits(1.0f),
            VIRGL_CMD(VIRGL_DRAW, 0, 12), 0, 3, 4, 0, 1, 0, 0, 0, 0, 0, 2, 0,
        };
        encode_affine_edges(body + 17, body + 29, pts, origin_y, divisor);
        return finish_texture(stream, body, sizeof(body) / sizeof(body[0]), alpha, ALPHA_BILINEAR_SHADER);
    }
    if (uv[0].q != uv[1].q || uv[0].q != uv[2].q) {
        const uint32_t du = 65536u / tw, dv = 65536u / th;
        uint32_t body[] = {0, 0,
            VIRGL_CMD(VIRGL_CLEAR, 0, 8), 4, 0, 0, 0, 0, 0, 0, 0,
            VIRGL_CMD(VIRGL_BIND_SHADER, 0, 2), PERSPECTIVE_SHADER_HANDLE, FRAGMENT_SHADER,
            VIRGL_CMD(VIRGL_CONSTANTS, 0, 38), FRAGMENT_SHADER, 0,
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            uv[0].q * uv[0].u, uv[0].q * uv[0].v, uv[0].q * du, uv[0].q * dv,
            uv[1].q * uv[1].u, uv[1].q * uv[1].v, uv[1].q * du, uv[1].q * dv,
            uv[2].q * uv[2].u, uv[2].q * uv[2].v, uv[2].q * du, uv[2].q * dv,
            tw - 1, th - 1, 0, 0,
            channel(rgb >> 16), channel(rgb >> 8), channel(rgb), float_bits(1.0f),
            VIRGL_CMD(VIRGL_DRAW, 0, 12), 0, 3, 4, 0, 1, 0, 0, 0, 0, 0, 2, 0,
        };
        encode_edges(body + 17, body + 29, pts, origin_y);
        return finish_texture(stream, body, sizeof(body) / sizeof(body[0]), alpha, ALPHA_PERSPECTIVE_SHADER);
    }
    uint32_t body[] = {0, 0,
        VIRGL_CMD(VIRGL_CLEAR, 0, 8), 4, 0, 0, 0, 0, 0, 0, 0,
        VIRGL_CMD(VIRGL_BIND_SHADER, 0, 2), TEXTURE_SHADER_HANDLE, FRAGMENT_SHADER,
        VIRGL_CMD(VIRGL_CONSTANTS, 0, 46), FRAGMENT_SHADER, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        uv[0].u >> 8, uv[1].u >> 8, uv[2].u >> 8, 0,
        uv[0].u & 255, uv[1].u & 255, uv[2].u & 255, 0,
        uv[0].v >> 8, uv[1].v >> 8, uv[2].v >> 8, 0,
        uv[0].v & 255, uv[1].v & 255, uv[2].v & 255, 0,
        area * (256 / tw), area * (256 / th), 0, 0,
        tw - 1, th - 1, 0, 0,
        channel(rgb >> 16), channel(rgb >> 8), channel(rgb), float_bits(1.0f),
        VIRGL_CMD(VIRGL_DRAW, 0, 12), 0, 3, 4, 0, 1, 0, 0, 0, 0, 0, 2, 0,
    };
    encode_affine_edges(body + 17, body + 29, pts, origin_y, divisor);
    return finish_texture(stream, body, sizeof(body) / sizeof(body[0]), alpha, ALPHA_POINT_SHADER);
}

static bool draw_texture(const Point pts[3], const WgpuTextureVertex uv[3], uint32_t area,
                         unsigned width, unsigned height, unsigned tw, unsigned th, uint32_t rgb,
                         bool linear, unsigned upload_words)
{
    uint32_t body[TEXTURE_DRAW_WORDS];
    const unsigned words = encode_texture(body, pts, uv, area, tw, th, rgb, linear, 0, (AlphaWindow){0}, 1);
    return submit_region(body, words, TARGET_RESOURCE, width, height, sizeof(pixels), upload_words);
}

static bool triangle_ready(void)
{
    ResourceState *cached = &context_cache.triangle;
    if (cached->checked)
        return cached->available;
    cached->checked = true;
    const Point vertices[] = {{0, 0}, {64, 0}, {0, 64}};
    const Point opposite[] = {{64, 0}, {64, 64}, {0, 64}};
    const Point fractional[] = {{24, 8}, {56, 8}, {24, 40}};
    const Point *const cases[] = {vertices, opposite, fractional};
    const uint32_t rgb = 0x136bd5;
    if (!init_triangles()) {
        ready = false;
        return false;
    }
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        if (!draw_flat(cases[i], 4, 4, rgb)) {
            ready = false;
            return false;
        }
        for (unsigned y = 0; y < 4; ++y)
            for (unsigned x = 0; x < 4; ++x) {
                const bool cover = i == 0 ? x + y < 3 : i == 1 ? x + y >= 3 : x >= 1 && x + y < 3;
                if (pixels[y * SIDE + x] != (cover ? (0xff000000u | rgb) : 0)) {
                    ready = false;
                    bare_serial("Fenix86: VirGL triangle qualification pixel mismatch\n");
                    return false;
                }
            }
    }
    cached->available = true;
    return true;
}

static bool texture_ready(void)
{
    ResourceState *cached = &context_cache.texture;
    if (cached->checked)
        return cached->available;
    cached->checked = true;
    if (!init_textures()) {
        ready = false;
        bare_serial("Fenix86: VirGL texture setup rejected\n");
        return false;
    }
    const Point vertices[] = {{0, 0}, {128, 0}, {0, 128}};
    const WgpuTextureVertex uv[] = {{0, 0, 1}, {131072, 0, 1}, {0, 131072, 1}};
    const uint32_t colors[] = {0xff156bae, 0xff5d3c91, 0xff173069, 0xff934aac};
    memcpy(texels, colors, 8);
    memcpy(texels + TEXTURE_SIDE, colors + 2, 8);
    const uint32_t expected_colors[2][4] = {
        {0xff156bae, 0xff5d3c91, 0xff173069, 0xff934aac},
        {0xff0d2c8f, 0xff391977, 0xff0e1456, 0xff591f8d},
    };
    const unsigned upload_words = encode_texture_upload(request.body + 2, 2, 2);
    for (unsigned mode = 0; mode < 2; ++mode) {
        const uint32_t modulation = mode ? 0x9b6ad1 : 0xffffff;
        if (!draw_texture(vertices, uv, 16384, 5, 5, 2, 2, modulation, false, mode ? 0 : upload_words)) {
            ready = false;
            bare_serial("Fenix86: VirGL texture qualification command rejected\n");
            return false;
        }
        for (unsigned y = 0; y < 5; ++y)
            for (unsigned x = 0; x < 5; ++x) {
                const uint32_t expected = x + y < 7 ? expected_colors[mode][(y >= 2 ? 2 : 0) + (x >= 2)] : 0;
                if (pixels[y * SIDE + x] != expected) {
                    ready = false;
                    bare_serial("Fenix86: VirGL texture qualification expected ");
                    bare_serial_hex(expected);
                    bare_serial(", read ");
                    bare_serial_hex(pixels[y * SIDE + x]);
                    bare_serial("\n");
                    return false;
                }
            }
    }
    const WgpuTextureVertex varying_q[] = {{0, 0, 30000}, {65536, 0, 60000}, {0, 65536, 40000}};
    if (!draw_texture(vertices, varying_q, 16384, 5, 5, 2, 2, 0xffffff, false, 0)) {
        ready = false;
        return false;
    }
    for (unsigned y = 0; y < 5; ++y)
        for (unsigned x = 0; x < 5; ++x) {
            uint32_t expected = 0;
            if (x + y < 7) {
                const unsigned u = (x * 16 + 8) * varying_q[1].q;
                const unsigned v = (y * 16 + 8) * varying_q[2].q;
                const unsigned total = u + v + (112 - 16 * (x + y)) * varying_q[0].q;
                expected = colors[(2 * v >= total ? 2 : 0) + (2 * u >= total)];
            }
            if (pixels[y * SIDE + x] != expected) {
                ready = false;
                bare_serial("Fenix86: VirGL perspective qualification expected ");
                bare_serial_hex(expected);
                bare_serial(", read ");
                bare_serial_hex(pixels[y * SIDE + x]);
                bare_serial("\n");
                return false;
            }
        }
    const WgpuTextureVertex affine[] = {{0, 0, 1}, {65536, 0, 1}, {0, 65536, 1}};
    if (!draw_texture(vertices, affine, 16384, 5, 5, 2, 2, 0xffffff, true, 0)) {
        ready = false;
        return false;
    }
    for (unsigned y = 0; y < 5; ++y)
        for (unsigned x = 0; x < 5; ++x) {
            uint32_t expected = 0;
            if (x + y < 7) {
                unsigned fx = x >= 2 ? x * 16384 - 24576 : 0;
                unsigned fy = y >= 2 ? y * 16384 - 24576 : 0;
                for (unsigned shift = 0; shift < 32; shift += 8) {
                    const unsigned a = (colors[0] >> shift) & 255, b = (colors[1] >> shift) & 255;
                    const unsigned c = (colors[2] >> shift) & 255, d = (colors[3] >> shift) & 255;
                    const unsigned upper = (a * (65536 - fx) + b * fx + 32768) >> 16;
                    const unsigned lower = (c * (65536 - fx) + d * fx + 32768) >> 16;
                    expected |= ((upper * (65536 - fy) + lower * fy + 32768) >> 16) << shift;
                }
            }
            if (pixels[y * SIDE + x] != expected) {
                ready = false;
                bare_serial("Fenix86: VirGL bilinear qualification expected ");
                bare_serial_hex(expected);
                bare_serial(", read ");
                bare_serial_hex(pixels[y * SIDE + x]);
                bare_serial("\n");
                return false;
            }
        }
    cached->available = true;
    return true;
}

static bool texture_supported(const WgpuTriangleTexture *texture)
{
    const uint32_t flags = WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_MODULATE |
                           WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444 |
                           WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA;
    const bool projective = texture->vertices[0].q != texture->vertices[1].q ||
                            texture->vertices[0].q != texture->vertices[2].q;
    return !(texture->flags & ~flags) && !(projective && (texture->flags & WGPU_TEXTURE_FILTER_LINEAR)) &&
           texture->width <= TEXTURE_SIDE && !(texture->width & (texture->width - 1)) &&
           texture->height <= TEXTURE_SIDE && !(texture->height & (texture->height - 1));
}

static bool stage_texture(const uint8_t *lfb, const WgpuTriangleTexture *texture)
{
    const unsigned format = texture->flags & (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444);
    const uint32_t alpha = texture->flags & (WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA) ?
                           0 : 0xff000000u;
    const bool resized = context_cache.uploaded_width != texture->width || context_cache.uploaded_height != texture->height;
    const bool same_format = !resized && context_cache.source_format == format &&
                             context_cache.source_pixel_bytes == texture->pixel_bytes && context_cache.source_alpha == alpha;
    const unsigned row_bytes = texture->width * texture->pixel_bytes;
    bool changed = resized;
    for (unsigned y = 0; y < texture->height; ++y) {
        const uint8_t *row = lfb + texture->offset + y * texture->pitch;
        uint8_t *snapshot = (uint8_t *)texture_source_rows[y];
        /* Check current guest bytes on every draw, including in-place writes. */
        if (same_format && !memcmp(row, snapshot, row_bytes))
            continue;
        memcpy(snapshot, row, row_bytes);
        uint32_t *dst = texels + y * TEXTURE_SIDE;
        for (unsigned x = 0; x < texture->width; ++x) {
            const uint32_t pixel = bare_render_texel(snapshot, texture, x) | alpha;
            changed |= dst[x] != pixel;
            dst[x] = pixel;
        }
    }
    context_cache.uploaded_width = texture->width;
    context_cache.uploaded_height = texture->height;
    context_cache.source_format = format;
    context_cache.source_pixel_bytes = texture->pixel_bytes;
    context_cache.source_alpha = alpha;
    return changed;
}

typedef struct {
    uint8_t *bytes;
    uint32_t offset, pitch, width, height, format, pixel_bytes;
    unsigned capacity_width, capacity_height;
    uint64_t last_use;
} ResidentTexture;

static ResidentTexture resident_textures[RESIDENT_TEXTURE_SLOTS];
static uint64_t resident_texture_clock;
static unsigned resident_texture_count;

struct ResidentTextureCapacity {
    uint64_t slots, bytes, fallback_draws;
};
volatile struct ResidentTextureCapacity resident_texture_capacity;

static bool resident_texture_ready(ResidentTexture *slot, uint32_t handle, unsigned width, unsigned height)
{
    const unsigned size = width * height * sizeof(uint32_t);
    uint8_t *bytes = malloc(size);
    if (!bytes)
        return false;
    const uint32_t create[] = {handle, TEXTURE_2D, BGRA8, BIND_SAMPLER_VIEW,
                               width, height, 1, 1, 0, 0, 0, 0};
    const uint32_t resource[] = {handle, 0};
    uint32_t view[] = {0, 0, VIRGL_CMD(VIRGL_CREATE, VIRGL_SAMPLER_VIEW, 6),
                       handle, handle, BGRA8, 0, 0, 0x688};
    if (!command(CREATE_3D, 0, create, 12) || !command(CTX_ATTACH, 1, resource, 2) ||
        !submit(view, sizeof(view) / sizeof(view[0]))) {
        free(bytes);
        ready = false;
        return false;
    }
    slot->bytes = bytes;
    slot->capacity_width = width;
    slot->capacity_height = height;
    ++resident_texture_capacity.slots;
    resident_texture_capacity.bytes += size;
    return true;
}

/* Reserve cache resources before a window can contain pending draws.
 * An ordinary heap shortage leaves the already available slots usable.
 * A failed device transaction falls back before BEGIN takes ownership. */
static bool init_resident_textures(void)
{
    if (context_cache.resident_textures_checked)
        return ready;
    context_cache.resident_textures_checked = true;
    resident_texels = malloc(TEXTURE_SIDE * TEXTURE_SIDE * sizeof(*resident_texels));
    if (!resident_texels)
        return true;
    while (resident_texture_count < RESIDENT_TEXTURE_SEED_SLOTS &&
           resident_texture_ready(&resident_textures[resident_texture_count],
                                  RESIDENT_TEXTURE_HANDLE + resident_texture_count, TEXTURE_SIDE, TEXTURE_SIDE))
        ++resident_texture_count;
    return ready;
}

static inline void decode_texture_row(uint32_t *restrict output, const uint8_t *restrict input,
                                      unsigned width, WgpuTriangleTexture format, uint32_t alpha)
{
    for (unsigned x = 0; x < width; ++x)
        output[x] = bare_render_texel(input, &format, x) | alpha;
}

static void decode_resident_texture_row(uint32_t *output, const uint8_t *input,
                                        unsigned width, unsigned pixel_bytes, unsigned format,
                                        uint32_t alpha)
{
    /* The guest samples one format for the entire texture. Pass constant
     * layouts to the portable conversion so each loop can specialize. */
    if (pixel_bytes == 4)
        decode_texture_row(output, input, width, (WgpuTriangleTexture){.pixel_bytes = 4}, alpha);
    else if (format & WGPU_TEXTURE_ARGB1555)
        decode_texture_row(output, input, width, (WgpuTriangleTexture){
                               .pixel_bytes = 2, .flags = WGPU_TEXTURE_ARGB1555}, alpha);
    else if (format & WGPU_TEXTURE_ARGB4444)
        decode_texture_row(output, input, width, (WgpuTriangleTexture){
                               .pixel_bytes = 2, .flags = WGPU_TEXTURE_ARGB4444}, alpha);
    else
        decode_texture_row(output, input, width, (WgpuTriangleTexture){.pixel_bytes = 2}, alpha);
}

static uint32_t stage_resident_texture(const uint8_t *lfb, const WgpuTriangleTexture *texture,
                                       bool *upload)
{
    if (!resident_texels) {
        *upload = stage_texture(lfb, texture);
        return TEXTURE_RESOURCE;
    }

    const uint32_t format = texture->flags & (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444);
    const bool sample_alpha = texture->flags & (WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA);
    const uint32_t key_format = format | (sample_alpha ? WGPU_TEXTURE_SAMPLE_ALPHA : 0);
    const uint32_t alpha = sample_alpha ? 0 : 0xff000000u;
    unsigned index = resident_texture_count;
    bool same = false;
    for (unsigned i = 0; i < resident_texture_count; ++i) {
        const ResidentTexture *slot = &resident_textures[i];
        if (slot->last_use && slot->offset == texture->offset && slot->pitch == texture->pitch &&
            slot->width == texture->width && slot->height == texture->height &&
            slot->pixel_bytes == texture->pixel_bytes && slot->format == key_format) {
            index = i;
            same = true;
            break;
        }
        if (slot->capacity_width >= texture->width && slot->capacity_height >= texture->height &&
            (index == resident_texture_count || slot->last_use < resident_textures[index].last_use))
            index = i;
    }
    const unsigned bytes = texture->width * texture->height * sizeof(uint32_t);
    if (!same && (index == resident_texture_count || resident_textures[index].last_use) &&
        resident_texture_count < RESIDENT_TEXTURE_SLOTS &&
        resident_texture_capacity.bytes + bytes <= RESIDENT_TEXTURE_BYTE_BUDGET) {
        const unsigned next = resident_texture_count;
        if (resident_texture_ready(&resident_textures[next], RESIDENT_TEXTURE_HANDLE + next,
                                   texture->width, texture->height)) {
            index = resident_texture_count++;
            static bool reported;
            if (!reported) {
                reported = true;
                bare_serial("Fenix86: VirGL allocated a size-matched resident texture slot\n");
            }
        } else if (!ready) {
            return 0;
        }
    }
    if (index == resident_texture_count) {
        ++resident_texture_capacity.fallback_draws;
        *upload = stage_texture(lfb, texture);
        return TEXTURE_RESOURCE;
    }
    ResidentTexture *slot = &resident_textures[index];
    const uint32_t handle = RESIDENT_TEXTURE_HANDLE + index;
    const size_t row_bytes = texture->width * texture->pixel_bytes;
    bool unchanged = same;
    for (unsigned y = 0; unchanged && y < texture->height; ++y)
        unchanged = !memcmp(lfb + texture->offset + y * texture->pitch,
                            slot->bytes + y * row_bytes, row_bytes);
    static bool reported_eviction;
    if (!same && slot->last_use && !reported_eviction) {
        reported_eviction = true;
        bare_serial("Fenix86: VirGL reused a resident texture slot\n");
    }
    slot->last_use = ++resident_texture_clock;
    *upload = !unchanged;
    if (unchanged) {
        static bool reported_hit;
        if (!reported_hit) {
            reported_hit = true;
            bare_serial("Fenix86: VirGL resident texture cache hit\n");
        }
        return handle;
    }

    /* Decode a complete snapshot before appending the inline upload. This
     * scratch buffer can then be reused while queued uploads stay immutable. */
    for (unsigned y = 0; y < texture->height; ++y) {
        uint8_t *snapshot = slot->bytes + y * row_bytes;
        memcpy(snapshot, lfb + texture->offset + y * texture->pitch, row_bytes);
        decode_resident_texture_row(resident_texels + y * TEXTURE_SIDE, snapshot,
                                    texture->width, texture->pixel_bytes, format, alpha);
    }
    slot->offset = texture->offset;
    slot->pitch = texture->pitch;
    slot->width = texture->width;
    slot->height = texture->height;
    slot->format = key_format;
    slot->pixel_bytes = texture->pixel_bytes;
    return handle;
}

typedef struct {
    Point points[3];
    unsigned left, top, width, height;
    int32_t area;
} TriangleTile;

static bool triangle_tile(const WgpuTriangleCommand *cmd, TriangleTile *tile, unsigned limit)
{
    uint32_t left = cmd->vertices[0].x, top = cmd->vertices[0].y;
    uint32_t right = left, bottom = top;
    for (unsigned i = 1; i < 3; ++i) {
        const WgpuTriangleVertex v = cmd->vertices[i];
        if (v.x < left) left = v.x;
        if (v.x > right) right = v.x;
        if (v.y < top) top = v.y;
        if (v.y > bottom) bottom = v.y;
    }
    const unsigned step = WGPU_TRIANGLE_SUBPIXEL;
    left /= step;
    top /= step;
    const unsigned width = (right + step - 1) / step - left;
    const unsigned height = (bottom + step - 1) / step - top;
    if (!width || !height || width > limit || height > limit)
        return false;
    Point *pts = tile->points;
    for (unsigned i = 0; i < 3; ++i)
        pts[i] = (Point){cmd->vertices[i].x - left * step, cmd->vertices[i].y - top * step};
    const int32_t area = (pts[1].x - pts[0].x) * (pts[2].y - pts[0].y) -
                         (pts[1].y - pts[0].y) * (pts[2].x - pts[0].x);
    if (!area)
        return false;
    if (area < 0) {
        const Point tmp = pts[1];
        pts[1] = pts[2];
        pts[2] = tmp;
    }
    tile->left = left;
    tile->top = top;
    tile->width = width;
    tile->height = height;
    tile->area = area;
    return true;
}

static void commit_opaque(uint8_t *lfb, const WgpuTriangleCommand *cmd,
                          const TriangleTile *tile, const uint32_t *source, unsigned stride, uint32_t high)
{
    uint8_t *dst = lfb + cmd->color_offset + tile->top * cmd->color_pitch + tile->left * cmd->pixel_bytes;
    for (unsigned y = 0; y < tile->height; ++y) {
        for (unsigned x = 0; x < tile->width; ++x) {
            const uint32_t sample = source[x];
            if (sample >> 24) {
                if (cmd->pixel_bytes == 2)
                    ((uint16_t *)dst)[x] = (uint16_t)(((sample >> 8) & 0xf800u) |
                                                   ((sample >> 5) & 0x07e0u) | ((sample >> 3) & 31u));
                else
                    ((uint32_t *)dst)[x] = high | (sample & 0xffffffu);
            }
        }
        dst += cmd->color_pitch;
        source += stride;
    }
}

static bool resident_color_synchronized;
static bool wide_sync_triangle(uint8_t *lfb, const WgpuTriangleCommand *cmd,
                               const WgpuTriangleTexture *texture);

static bool prefer_sync_composition(const WgpuTriangleCommand *cmd)
{
    return resident_color_synchronized && cmd->pixel_bytes == 2 &&
           !(cmd->flags & WGPU_TRIANGLE_DEPTH_TEST);
}

bool bare_virgl_triangle(uint8_t *lfb, const WgpuTriangleCommand *cmd,
                         const WgpuTriangleTexture *texture)
{
    const uint32_t depth_flags = WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_DEPTH_READ_ONLY |
                                 WGPU_TRIANGLE_COMPARE_MASK;
    if (texture ? prefer_sync_composition(cmd) || !texture_supported(texture) : (cmd->flags & ~depth_flags) != 0)
        return false;
    TriangleTile tile;
    if (!triangle_tile(cmd, &tile, SIDE))
        return wide_sync_triangle(lfb, cmd, texture);
    const unsigned width = tile.width, height = tile.height;
    const Point *pts = tile.points;
    const int32_t area = tile.area;
    if (!renderer_ready() || !triangle_ready())
        return false;
    const uint32_t color = cmd->color;
    const uint32_t rgb = (cmd->pixel_bytes == 2 && !(cmd->flags & WGPU_TRIANGLE_GOURAUD)) ?
                         bare_render_rgb565((uint16_t)color) : color;
    const bool sampled_texture = texture && ((cmd->flags & ~depth_flags) ||
        (texture->flags & (WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA)));
    bool complete;
    if (texture) {
        if (!texture_ready())
            return false;
        WgpuTextureVertex uv[3] = {texture->vertices[0], texture->vertices[area > 0 ? 1 : 2],
                                  texture->vertices[area > 0 ? 2 : 1]};
        const unsigned upload_words = stage_texture(lfb, texture) ?
            encode_texture_upload(request.body + 2, texture->width, texture->height) : 0;
        complete = draw_texture(pts, uv, area > 0 ? area : -area, width, height, texture->width,
                         texture->height, (!sampled_texture && (texture->flags & WGPU_TEXTURE_MODULATE)) ? rgb : 0xffffff,
                         (texture->flags & WGPU_TEXTURE_FILTER_LINEAR) != 0, upload_words);
    } else {
        complete = draw_flat(pts, width, height, rgb);
    }
    if (!complete) {
        ready = false;
        bare_serial("Fenix86: VirGL triangle failed, using F86GCU CPU renderer\n");
        return false;
    }
    if (sampled_texture || (cmd->flags & WGPU_TRIANGLE_DEPTH_TEST)) {
        bare_render_commit_shaded(lfb, cmd, texture, (const uint8_t *)pixels, SIDE * 4, sampled_texture);
        static bool reported_depth;
        if (!reported_depth && (cmd->flags & WGPU_TRIANGLE_DEPTH_TEST)) {
            reported_depth = true;
            bare_serial("Fenix86: VirGL shading completed with F86GCU depth composition\n");
        }
    } else {
        commit_opaque(lfb, cmd, &tile, pixels, SIDE, texture ? 0 : color & 0xff000000u);
    }
    static bool reported_alpha;
    if (sampled_texture && !reported_alpha &&
        (texture->flags & (WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA))) {
        reported_alpha = true;
        bare_serial("Fenix86: VirGL sampled F86GCU texture alpha\n");
    }
    static bool reported_linear;
    if (texture && !reported_linear && (texture->flags & WGPU_TEXTURE_FILTER_LINEAR)) {
        reported_linear = true;
        bare_serial("Fenix86: VirGL filtered F86GCU texture bilinearly\n");
    }
    static bool reported_perspective;
    if (texture && !reported_perspective &&
        (texture->vertices[0].q != texture->vertices[1].q ||
         texture->vertices[0].q != texture->vertices[2].q)) {
        reported_perspective = true;
        bare_serial("Fenix86: VirGL completed F86GCU perspective texture\n");
    }
    static bool reported[2];
    if (!reported[texture != NULL]) {
        reported[texture != NULL] = true;
        bare_serial(texture ? "Fenix86: VirGL completed F86GCU textured triangle\n" :
                              "Fenix86: VirGL completed F86GCU flat triangle\n");
    }
    return true;
}


/* Each primitive renders into its own tightly stacked viewport. The atlas
 * holds raw samples so depth and blend still run in descriptor order. */
static unsigned atlas_begin(uint32_t *stream)
{
    const uint32_t body[] = {0, 0,
        VIRGL_CMD(VIRGL_FRAMEBUFFER, 0, 3), 1, 0, ATLAS_SURFACE,
        VIRGL_CMD(VIRGL_CLEAR, 0, 8), 4, 0, 0, 0, 0, 0, 0, 0,
    };
    memcpy(stream, body, sizeof(body));
    return sizeof(body) / sizeof(body[0]);
}

static void set_viewport(uint32_t *stream, unsigned width, unsigned height, unsigned x, unsigned y)
{
    const float half_width = width * 0.5f, half_height = height * 0.5f;
    const uint32_t body[] = {VIRGL_CMD(VIRGL_VIEWPORT, 0, 7), 0,
        float_bits(half_width), float_bits(half_height), float_bits(0.5f),
        float_bits(x + half_width), float_bits(y + half_height), float_bits(0.5f),
    };
    _Static_assert(sizeof(body) == VIEWPORT_WORDS * sizeof(uint32_t), "VirGL viewport layout");
    memcpy(stream, body, sizeof(body));
}

static unsigned append_draw(uint32_t *stream, const uint32_t *draw, unsigned words)
{
    /* Keep the shared target contents between draws. */
    const unsigned state_header = 11;
    memcpy(stream, draw + state_header, (words - state_header) * sizeof(uint32_t));
    return words - state_header;
}

static unsigned atlas_append(uint32_t *stream, const uint32_t *draw, unsigned words,
                             unsigned width, unsigned height, unsigned y)
{
    /* Gallium's viewport origin is at the bottom, while fragment coordinates
     * and readback start at the top. */
    set_viewport(stream, width, height, 0, ATLAS_HEIGHT - height - y);
    return VIEWPORT_WORDS + append_draw(stream + VIEWPORT_WORDS, draw, words);
}

static bool atlas_readback(uint32_t *stream, unsigned words, unsigned width, unsigned height,
                           unsigned upload_words)
{
    const uint32_t framebuffer[] = {VIRGL_CMD(VIRGL_FRAMEBUFFER, 0, 3), 1, 0, TARGET_SURFACE};
    memcpy(stream + words, framebuffer, sizeof(framebuffer));
    words += sizeof(framebuffer) / sizeof(framebuffer[0]);
    set_viewport(stream + words, SIDE, SIDE, 0, 0);
    return submit_region(stream, words + VIEWPORT_WORDS, ATLAS_RESOURCE, width, height,
                         sizeof(atlas), upload_words);
}

static bool atlas_ready(void)
{
    ResourceState *cached = &context_cache.atlas;
    if (cached->checked)
        return cached->available;
    cached->checked = true;
    const uint32_t create[] = {ATLAS_RESOURCE, TEXTURE_2D, BGRA8, BIND_RENDER_TARGET,
                               SIDE, ATLAS_HEIGHT, 1, 1, 0, 0, TOP_DOWN, 0};
    const uint32_t resource[] = {ATLAS_RESOURCE, 0};
    const uint64_t backing = (uintptr_t)atlas;
    const uint32_t attach[] = {ATLAS_RESOURCE, 1, (uint32_t)backing, (uint32_t)(backing >> 32),
                               sizeof(atlas), 0};
    uint32_t surface[] = {0, 0, VIRGL_CMD(VIRGL_CREATE, VIRGL_SURFACE, 5),
                          ATLAS_SURFACE, ATLAS_RESOURCE, BGRA8, 0, 0};
    if (!command(CREATE_3D, 0, create, 12) || !command(CTX_ATTACH, 1, resource, 2) ||
        !command(ATTACH_BACKING, 0, attach, 6) || !submit(surface, sizeof(surface) / sizeof(surface[0]))) {
        ready = false;
        return false;
    }
    const unsigned widths[] = {4, 7}, heights[] = {4, 3}, rows[] = {0, 4};
    const uint32_t colors[] = {0x13ba75, 0x7d1ec9};
    uint32_t stream[16 + 2 * (TEXTURE_DRAW_WORDS + VIEWPORT_WORDS) + 12];
    unsigned used_words = atlas_begin(stream);
    for (unsigned i = 0; i < 2; ++i) {
        const Point vertices[] = {{0, 0}, {widths[i] * 16, 0}, {0, heights[i] * 16}};
        uint32_t draw[TEXTURE_DRAW_WORDS];
        const unsigned words = encode_flat(draw, vertices, colors[i], rows[i]);
        used_words += atlas_append(stream + used_words, draw, words, widths[i], heights[i], rows[i]);
    }
    if (!atlas_readback(stream, used_words, 7, 7, 0)) {
        ready = false;
        return false;
    }
    for (unsigned i = 0; i < 2; ++i)
        for (unsigned y = 0; y < heights[i]; ++y)
            for (unsigned x = 0; x < 7; ++x) {
                const bool covered = (2 * x + 1) * heights[i] + (2 * y + 1) * widths[i] <
                                     2 * widths[i] * heights[i];
                const uint32_t expected = covered ? 0xff000000u | colors[i] : 0;
                const uint32_t pixel = atlas[(rows[i] + y) * SIDE + x];
                if (pixel != expected) {
                    ready = false;
                    bare_serial("Fenix86: VirGL texture batch expected ");
                    bare_serial_hex(expected);
                    bare_serial(", read ");
                    bare_serial_hex(pixel);
                    bare_serial("\n");
                    return false;
                }
            }
    cached->available = true;
    return true;
}

static bool opaque_batch_tile(const WgpuTextureTriangleCommand *commands, const TriangleTile *tiles,
                              unsigned count, TriangleTile *bounds, bool blend, unsigned max_extent, bool resident)
{
    const WgpuTriangleCommand *first = &commands[0].triangle;
    const uint32_t texture_flags = commands[0].texture.flags;
    const bool resident_multiply = resident && (first->flags & WGPU_TRIANGLE_BLEND_MULTIPLY) != 0;
    if (blend) {
        if (first->pixel_bytes != 2 ||
            (!(texture_flags & WGPU_TEXTURE_BLEND_ALPHA) && !resident_multiply))
            return false;
    } else if ((texture_flags & WGPU_TEXTURE_BLEND_ALPHA) || (first->flags & WGPU_TRIANGLE_BLEND_MULTIPLY)) {
        return false;
    }
    const uint32_t allowed_flags = WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_ALPHA_TEST_FLAGS |
                                   (blend ? WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA : 0) |
                                   (blend && resident ? (WGPU_TRIANGLE_BLEND_ADDITIVE | WGPU_TRIANGLE_BLEND_MULTIPLY) : 0);
    unsigned left = tiles[0].left, top = tiles[0].top, right = left, bottom = top;
    for (unsigned i = 0; i < count; ++i) {
        const WgpuTriangleCommand *cmd = &commands[i].triangle;
        const TriangleTile *tile = &tiles[i];
        const bool alpha_test = (cmd->flags & WGPU_TRIANGLE_ALPHA_TEST) != 0;
        const bool is_mul = (cmd->flags & WGPU_TRIANGLE_BLEND_MULTIPLY) != 0;
        const bool is_add = (cmd->flags & WGPU_TRIANGLE_BLEND_ADDITIVE) != 0;
        const bool is_diff = (cmd->flags & WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA) != 0;
        const uint32_t differences = (cmd->color ^ cmd->color1) | (cmd->color ^ cmd->color2);
        const WgpuTextureVertex *uv = commands[i].texture.vertices;
        if ((cmd->flags & ~allowed_flags) ||
            (is_mul && (is_add || is_diff || (texture_flags & WGPU_TEXTURE_BLEND_ALPHA))) ||
            (blend && resident && !(texture_flags & WGPU_TEXTURE_BLEND_ALPHA) && !is_mul) ||
            (blend && (uv[0].q != uv[1].q || uv[0].q != uv[2].q)) ||
            (!resident && (alpha_test || (cmd->flags & WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA)) &&
             (differences & 0xff000000u)) ||
            (!resident && (cmd->flags & WGPU_TRIANGLE_GOURAUD) && (texture_flags & WGPU_TEXTURE_MODULATE) &&
             (differences & 0xffffffu)) ||
            cmd->color_offset != first->color_offset ||
            cmd->color_pitch != first->color_pitch || cmd->pixel_bytes != first->pixel_bytes)
            return false;
        if (left > tile->left) left = tile->left;
        if (top > tile->top) top = tile->top;
        if (right < tile->left + tile->width) right = tile->left + tile->width;
        if (bottom < tile->top + tile->height) bottom = tile->top + tile->height;
    }
    *bounds = (TriangleTile){.left = left, .top = top, .width = right - left, .height = bottom - top};
    return bounds->width <= max_extent && bounds->height <= max_extent;
}

static WgpuColorWindow resident_window;
static uint32_t *resident_pixels;
static uint32_t *resident_backing[2];
static unsigned resident_index;

static unsigned resident_target(void)
{
    return resident_index ? RESIDENT_SECOND_TARGET : RESIDENT_TARGET;
}

static unsigned resident_surface(void)
{
    return resident_index ? RESIDENT_SECOND_SURFACE : RESIDENT_SURFACE;
}
static uint32_t resident_stream[INLINE_TEXTURE_MAX + CONTROL_WORDS];
static unsigned resident_words;

static void publish_pending_display_command(unsigned words)
{
    pending_reply.type = 0;
    descriptors[DRAW_REQUEST].length = sizeof(CommandHeader) + words * sizeof(uint32_t);
    draw_index = available.index;
    available.entries[draw_index % QUEUE_SIZE] = DRAW_REQUEST;
    draw_deadline = bare_time_us() + 500000u;
    draw_pending = true;
    __atomic_store_n(&available.index, (uint16_t)(draw_index + 1), __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    REG16(doorbell, 0) = 0;

}

static bool submit_resident_draw(const uint32_t *stream, unsigned words, bool front_copy)
{
    if (!finish_pending_draw() || words < 2 || words > sizeof(pending_draw.body) / sizeof(pending_draw.body[0]))
        return false;

    pending_draw.header = (CommandHeader){.type = SUBMIT_3D, .context = 1};
    if (front_copy) {
        pending_draw.header.flags = FENCE;
        pending_draw.header.fence = ++fence;
    }
    pending_draw.body[0] = (words - 2) * sizeof(uint32_t);
    pending_draw.body[1] = 0;
    memcpy(pending_draw.body + 2, stream + 2, (words - 2) * sizeof(uint32_t));
    publish_pending_display_command(words);
    if (front_copy) {
        static bool reported_copy;
        if (!reported_copy) {
            reported_copy = true;
            bare_serial("Fenix86: VirGL deferred a fenced front copy\n");
        }
        return true;
    }
    static bool reported;
    if (!reported) {
        reported = true;
        bare_serial("Fenix86: VirGL submitted a resident draw without waiting\n");
    }
    return true;
}

static bool append_resident_draw(const uint32_t *body, unsigned words,
                                 const WgpuTriangleTexture *upload, uint32_t resource)
{
    const unsigned upload_words = upload ?
        upload->width * upload->height + (1 + INLINE_TEXTURE_FIELDS) *
        ((upload->height + TEXTURE_ROWS_PER_WRITE - 1) / TEXTURE_ROWS_PER_WRITE) : 0;
    const unsigned draw_words = words - 2;
    const unsigned capacity = sizeof(resident_stream) / sizeof(*resident_stream);
    if (upload_words + draw_words > capacity - 2)
        return false;
    if (resident_words + upload_words + draw_words > capacity) {
        if (!submit_resident_draw(resident_stream, resident_words, false))
            return false;
        resident_words = 2;
    }
    if (upload)
        resident_words += encode_texture_resource_upload(resident_stream + resident_words,
                                                         upload->width, upload->height, resource);
    memcpy(resident_stream + resident_words, body + 2, draw_words * sizeof(*body));
    resident_words += draw_words;
    return true;
}
static bool resident_dirty, resident_live;
static unsigned resident_left, resident_top, resident_right, resident_bottom;

typedef struct {
    WgpuColorWindow window;
    unsigned index, left, top, right, bottom;
    bool dirty;
} ResidentSurface;
static ResidentSurface parked_surface;
static bool parked_surface_valid;

static ResidentSurface save_resident(void)
{
    return (ResidentSurface){resident_window, resident_index, resident_left, resident_top,
                             resident_right, resident_bottom, resident_dirty};
}

static void select_resident(const ResidentSurface *surface)
{
    resident_window = surface->window;
    resident_index = surface->index;
    resident_pixels = resident_backing[resident_index];
    resident_left = surface->left;
    resident_top = surface->top;
    resident_right = surface->right;
    resident_bottom = surface->bottom;
    resident_dirty = surface->dirty;
    resident_words = 2;
}

static bool resident_surface_ready(void)
{
    ResourceState *cached = &context_cache.resident;
    if (cached->checked)
        return cached->available;
    cached->checked = true;
    /* Stable private DMA backing for both transfers. It remains owned by
     * the renderer even if the device times out. */
    if (!resident_backing[0])
        resident_backing[0] = malloc(RESIDENT_SIDE * RESIDENT_SIDE * sizeof(*resident_pixels));
    resident_pixels = resident_backing[0];
    if (!resident_pixels)
        return false;
    const uint32_t target[] = {RESIDENT_TARGET, TEXTURE_2D, BGRA8, BIND_RENDER_TARGET,
                               RESIDENT_SIDE, RESIDENT_SIDE, 1, 1, 0, 0, TOP_DOWN, 0};
    const uint32_t previous[] = {RESIDENT_PREVIOUS, TEXTURE_2D, BGRA8,
                                 BIND_RENDER_TARGET | BIND_SAMPLER_VIEW,
                                 RESIDENT_SIDE, RESIDENT_SIDE, 1, 1, 0, 0, TOP_DOWN, 0};
    const uint32_t target_attach[] = {RESIDENT_TARGET, 0}, previous_attach[] = {RESIDENT_PREVIOUS, 0};
    const uint64_t backing = (uintptr_t)resident_pixels;
    const uint32_t attach[] = {RESIDENT_TARGET, 1, (uint32_t)backing, (uint32_t)(backing >> 32),
                               RESIDENT_SIDE * RESIDENT_SIDE * sizeof(*resident_pixels), 0};
    uint32_t setup[] = {0, 0,
        VIRGL_CMD(VIRGL_CREATE, VIRGL_SURFACE, 5), RESIDENT_SURFACE, RESIDENT_TARGET, BGRA8, 0, 0,
        VIRGL_CMD(VIRGL_CREATE, VIRGL_SAMPLER_VIEW, 6), RESIDENT_VIEW, RESIDENT_PREVIOUS, BGRA8, 0, 0, 0x688,
        VIRGL_CMD(VIRGL_SAMPLER_STATES, 0, 3), FRAGMENT_SHADER, 1, 7,
    };
    cached->available = command(CREATE_3D, 0, target, 12) && command(CREATE_3D, 0, previous, 12) &&
                  command(CTX_ATTACH, 1, target_attach, 2) && command(CTX_ATTACH, 1, previous_attach, 2) &&
                  command(ATTACH_BACKING, 0, attach, 6) && submit(setup, sizeof(setup) / sizeof(setup[0]));
    if (!cached->available)
        ready = false;
    return cached->available;
}

static bool second_resident_ready(void)
{
    ResourceState *cached = &context_cache.second;
    if (cached->checked)
        return cached->available;
    cached->checked = true;
    const unsigned size = RESIDENT_SIDE * RESIDENT_SIDE * sizeof(*resident_pixels);
    if (!resident_backing[1])
        resident_backing[1] = malloc(size);
    if (!resident_backing[1])
        return false;
    const uint64_t address = (uintptr_t)resident_backing[1];
    const uint32_t target[] = {RESIDENT_SECOND_TARGET, TEXTURE_2D, BGRA8, BIND_RENDER_TARGET,
                               RESIDENT_SIDE, RESIDENT_SIDE, 1, 1, 0, 0, TOP_DOWN, 0};
    const uint32_t attach[] = {RESIDENT_SECOND_TARGET, 0};
    const uint32_t backing[] = {RESIDENT_SECOND_TARGET, 1, (uint32_t)address,
                                (uint32_t)(address >> 32), size, 0};
    uint32_t setup[] = {0, 0, VIRGL_CMD(VIRGL_CREATE, VIRGL_SURFACE, 5),
                        RESIDENT_SECOND_SURFACE, RESIDENT_SECOND_TARGET, BGRA8, 0, 0};
    cached->available = command(CREATE_3D, 0, target, 12) &&
                  command(CTX_ATTACH, 1, attach, 2) &&
                  command(ATTACH_BACKING, 0, backing, 6) &&
                  submit(setup, sizeof(setup) / sizeof(*setup));
    return cached->available;
}

static bool read_resident(unsigned x, unsigned y, unsigned width, unsigned height)
{
    const uint32_t stride = width * sizeof(*resident_pixels);
    const uint32_t box[] = {x, y, 0, width, height, 1, 0, 0,
                            resident_target(), 0, stride, stride * height};
    const bool pending = resident_words > 2;
    const bool completed = pending ?
        prepare_draw(resident_stream, resident_words, 0) && read_after_prepared_draw(box) :
        command(TRANSFER_FROM_3D, 1, box, sizeof(box) / sizeof(box[0]));
    resident_words = 2;
    if (!completed) {
        ready = false;
        return false;
    }
    return true;
}

static void stage_resident(const uint8_t *lfb)
{
    const WgpuColorWindow *w = &resident_window;
    const uint8_t *base = lfb + w->color_offset + w->y * w->color_pitch + w->x * 2;
    for (unsigned y = 0; y < w->height; ++y) {
        const uint16_t *src = (const uint16_t *)(base + y * w->color_pitch);
        uint32_t *dst = resident_pixels + y * w->width;
        for (unsigned x = 0; x < w->width; ++x)
            dst[x] = 0xff000000u | bare_render_rgb565(src[x]);
    }
}

static bool resident_target_contains(const WgpuTriangleCommand *cmd, const TriangleTile *bounds)
{
    const WgpuColorWindow *window = &resident_window;
    return cmd->color_offset == window->color_offset && cmd->color_pitch == window->color_pitch &&
           bounds->left >= window->x && bounds->top >= window->y &&
           bounds->left + bounds->width <= window->x + window->width &&
           bounds->top + bounds->height <= window->y + window->height;
}

static bool resident_contains(const WgpuTextureTriangleCommand *commands, const TriangleTile *bounds)
{
    if (!resident_target_contains(&commands[0].triangle, bounds))
        return false;
    const WgpuColorWindow *window = &resident_window;

    const WgpuTriangleTexture *texture = &commands[0].texture;
    const uint32_t start = window->color_offset + window->y * window->color_pitch + window->x * 2;
    return wgpu_triangle_surfaces_disjoint(start, window->color_pitch, window->width * 2, window->height,
                                          texture->offset, texture->pitch,
                                          texture->width * texture->pixel_bytes, texture->height);
}

static bool exact_shader_integer(int64_t value)
{
    const int64_t limit = INT64_C(1) << 24;
    return value >= -limit && value <= limit;
}

static bool wide_triangle_exact_scaled(const TriangleTile *tile, bool linear,
                                       unsigned origin_left, unsigned origin_top, int32_t divisor)
{
    const uint32_t area = tile->area < 0 ? -tile->area : tile->area;
    /* The affine shaders accumulate UV whole and fractional bytes in 32 bits. */
    if (area / divisor > UINT32_MAX / (linear ? 511u : 256u))
        return false;
    const int step = WGPU_TRIANGLE_SUBPIXEL;
    const int x = (tile->left - origin_left) * step;
    const int y = (tile->top - origin_top) * step;
    const int sx[] = {x + step / 2, x + tile->width * step - step / 2};
    const int sy[] = {y + step / 2, y + tile->height * step - step / 2};
    /* FP32 evaluates edge coverage relative to the whole resident target.
     * Check endpoints of each affine intermediate for exact integer math. */
    for (unsigned i = 0; i < 3; ++i) {
        const Point a = tile->points[(i + 1) % 3], b = tile->points[(i + 2) % 3];
        const int64_t dx = b.x - a.x, dy = b.y - a.y;
        const int64_t bias = !(dy < 0 || (!dy && dx > 0));
        const int64_t intercept = (dy * (a.x + x) - dx * (a.y + y)) / divisor - bias;
        if (!exact_shader_integer(intercept))
            return false;
        for (unsigned corner = 0; corner < 4; ++corner) {
            const int64_t x_term = -dy * sx[corner & 1u] / divisor;
            const int64_t y_term = dx * sy[corner >> 1] / divisor;
            const int64_t edge = x_term + y_term + intercept;
            if (!exact_shader_integer(x_term) || !exact_shader_integer(y_term) ||
                !exact_shader_integer(x_term + y_term) || !exact_shader_integer(edge) ||
                !exact_shader_integer(edge + bias))
                return false;
        }
    }
    return true;
}

static bool wide_triangle_exact(const TriangleTile *tile, bool linear,
                                unsigned origin_left, unsigned origin_top)
{
    return wide_triangle_exact_scaled(tile, linear, origin_left, origin_top, 1);
}

static int32_t affine_scale(const TriangleTile *tile)
{
    uint32_t shared = tile->area;
    const int32_t half_step = WGPU_TRIANGLE_SUBPIXEL / 2;
    for (unsigned index = 0; index < 3; ++index) {
        const Point a = tile->points[(index + 1) % 3], b = tile->points[(index + 2) % 3];
        const int32_t dx = b.x - a.x, dy = b.y - a.y;
        /* Every evaluated center is a half-step multiple. Preserve the edge
         * zero and all ratios, then reapply the top-left coverage bias. */
        shared |= (uint32_t)(dx * half_step) | (uint32_t)(dy * half_step) |
                  (uint32_t)(dy * a.x - dx * a.y);
    }
    return 1u << __builtin_ctz(shared);
}

static bool wide_resident_triangle_exact(const TriangleTile *tile, bool linear)
{
    return wide_triangle_exact(tile, linear, resident_window.x, resident_window.y);
}

enum { FRONT_RESOURCE = 9, BACKUP_RESOURCE = 10, FRONT_SURFACE = 22,
       SCANOUT_BIND = (1u << 18) | BIND_RENDER_TARGET };
static bool scanout_active, menu_active, legacy_requested, legacy_visible;
static uint32_t *menu_pixels, *backup_pixels;
static unsigned menu_width, menu_height;
static bool menu_setup_failed;
static bool front_bound;
static unsigned front_width, front_height;
static unsigned front_content_width, front_content_height;

void bare_virgl_set_scanout_size(unsigned width, unsigned height)
{
    /* The guest runtime sizes its software framebuffer before rendering starts. */
    if (!front_width && width && height &&
        (uint64_t)width * height <= UINT32_MAX / sizeof(uint32_t)) {
        front_width = width;
        front_height = height;
    }
}
static bool front_cpu_valid, front_gpu_valid;
static bool copy_full_frame(unsigned dst, unsigned src)
{
    uint32_t stream[] = {0, 0, VIRGL_CMD(VIRGL_COPY_REGION, 0, 13), dst, 0, 0, 0, 0,
                         src, 0, 0, 0, 0, front_width, front_height, 1};
    return submit(stream, sizeof(stream) / sizeof(*stream));
}

static bool clear_front(void)
{
    uint32_t stream[] = {0, 0,
        VIRGL_CMD(VIRGL_FRAMEBUFFER, 0, 3), 1, 0, FRONT_SURFACE,
        VIRGL_CMD(VIRGL_CLEAR, 0, 8), 4, 0, 0, 0, float_bits(1.0f), 0, 0, 0,
        VIRGL_CMD(VIRGL_FRAMEBUFFER, 0, 3), 1, 0, TARGET_SURFACE,
    };
    return submit(stream, sizeof(stream) / sizeof(*stream));
}

static bool flush_front(void)
{
    const uint32_t scanout[] = {0, 0, front_width, front_height, 0, FRONT_RESOURCE};
    const uint32_t flush[] = {0, 0, front_width, front_height, FRONT_RESOURCE, 0};
    if (!front_bound) {
        if (!command(0x103, 0, scanout, 6))
            return false;
        front_bound = true;
    }
    return command(0x104, 0, flush, 6);
}


/* The copy fence already passed before this call. Reuse the existing
 * deferred slot for the fenced display notification only after the join.
 * Any later queue user joins this request before touching the front buffer. */
static void publish_front_flush(void)
{
    const uint32_t flush[] = {0, 0, front_width, front_height, FRONT_RESOURCE, 0};
    pending_draw.header = (CommandHeader){.type = FRONT_FLUSH, .flags = FENCE, .fence = ++fence};
    memcpy(pending_draw.body, flush, sizeof(flush));
    publish_pending_display_command(sizeof(flush) / sizeof(*flush));
    static bool reported;
    if (!reported) {
        reported = true;
        bare_serial("Fenix86: VirGL deferred a fenced front flush\n");
    }
}

static bool defer_front_flush(void)
{
    if (!finish_pending_draw())
        return false;
    publish_front_flush();
    return true;
}

static bool initialize_menu_scanout(unsigned width, unsigned height)
{
    if (context_cache.menu_backing_attached)
        return width == menu_width && height == menu_height;
    if (menu_setup_failed || width != front_width || height != front_height)
        return false;
    const uint32_t size = width * height * sizeof(*menu_pixels);
    if (!menu_pixels)
        menu_pixels = malloc(size);
    if (!menu_pixels) {
        menu_setup_failed = true;
        bare_serial("Fenix86: VirGL kept firmware scanout because OSD backing was unavailable\n");
        return false;
    }
    const uint64_t backing = (uintptr_t)menu_pixels;
    const uint32_t create[] = {BACKUP_RESOURCE, TEXTURE_2D, BGRA8, BIND_RENDER_TARGET,
                               width, height, 1, 1, 0, 0, TOP_DOWN, 0};
    const uint32_t ctx[] = {BACKUP_RESOURCE, 0};
    const uint32_t attach[] = {FRONT_RESOURCE, 1, (uint32_t)backing, (uint32_t)(backing >> 32), size, 0};
    if (!command(CREATE_3D, 0, create, 12) || !command(CTX_ATTACH, 1, ctx, 2) ||
        !command(ATTACH_BACKING, 0, attach, 6)) {
        menu_setup_failed = true;
        bare_serial("Fenix86: VirGL kept firmware scanout because OSD setup failed\n");
        return false;
    }
    menu_width = width;
    menu_height = height;
    context_cache.menu_backing_attached = true;
    return true;
}

bool bare_virgl_prepare_osd(unsigned width, unsigned height)
{
    return (!scanout_active && !legacy_requested) || initialize_menu_scanout(width, height);
}

static bool present_cpu_surface(const uint32_t *source, unsigned width, unsigned height, bool bind)
{
    if (width != menu_width || height != menu_height)
        return false;
    const uint32_t stride = width * sizeof(*menu_pixels);
    unsigned left = width, top = height, right = 0, bottom = 0;
    const bool replacing_gpu = front_gpu_valid;
    const bool compare_cpu_image = front_cpu_valid;
    if (replacing_gpu) {
        left = (width - front_content_width) / 2;
        top = (height - front_content_height) / 2;
        right = left + front_content_width;
        bottom = top + front_content_height;
    }
    /* The GPU path clears everything outside the centered viewport on
     * ownership changes. Its viewport is conservatively dirty. The
     * unknown or failed path still transfers the complete CPU image. */
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            const unsigned index = y * width + x;
            const uint32_t pixel = source[index] | 0xff000000u;
            const uint32_t previous = compare_cpu_image ? menu_pixels[index] : 0xff000000u;
            menu_pixels[index] = pixel;
            if (previous == pixel)
                continue;
            if (x < left) left = x;
            if (y < top) top = y;
            if (x >= right) right = x + 1;
            if (y >= bottom) bottom = y + 1;
        }
    }
    if (!replacing_gpu && (bind || !front_cpu_valid)) {
        left = top = 0;
        right = width;
        bottom = height;
    }
    if (left >= right || top >= bottom)
        return true;
    const uint32_t offset = top * stride + left * sizeof(*menu_pixels);
    const uint32_t box[] = {left, top, 0, right - left, bottom - top, 1, offset, 0,
                            FRONT_RESOURCE, 0, stride, stride * height};
    front_gpu_valid = false;
    front_cpu_valid = command(TRANSFER_TO_3D, 1, box, 12) && flush_front();
    static bool reported_crop;
    if (front_cpu_valid && !reported_crop && (right - left) * (bottom - top) < width * height) {
        reported_crop = true;
        bare_serial("Fenix86: VirGL uploaded a cropped software scanout\n");
    }
    return front_cpu_valid;
}

bool bare_virgl_present_osd(const uint32_t *source, unsigned width, unsigned height)
{
    if ((!scanout_active && !legacy_requested) ||
        (!menu_active && scanout_active && !legacy_requested &&
         !copy_full_frame(BACKUP_RESOURCE, FRONT_RESOURCE)) ||
        !present_cpu_surface(source, width, height, !menu_active))
        return false;
    if (!menu_active) {
        menu_active = true;
        bare_serial("Fenix86: VirGL displayed alternate OSD surface\n");
    }
    return true;
}

void bare_virgl_restore_scanout(void)
{
    if (!menu_active)
        return;
    menu_active = false;
    if (legacy_requested)
        return;
    front_cpu_valid = false;
    scanout_active = copy_full_frame(FRONT_RESOURCE, BACKUP_RESOURCE) && flush_front();
    front_gpu_valid = scanout_active;
    bare_serial(scanout_active ? "Fenix86: VirGL scanout restored after OSD\n" :
                                      "Fenix86: VirGL scanout restore failed\n");
}

bool bare_virgl_resident_release(void *opaque)
{
    (void)opaque;
    if (scanout_active)
        legacy_requested = true;
    return true;
}

bool bare_virgl_legacy_requested(void)
{
    return legacy_requested;
}

bool bare_virgl_present_legacy(const uint32_t *source, unsigned width, unsigned height)
{
    if (!initialize_menu_scanout(width, height) ||
        !present_cpu_surface(source, width, height, !legacy_visible))
        return false;
    if (!legacy_visible) {
        scanout_active = false;
        legacy_visible = true;
        reported_direct_scanout = false;
        bare_serial("Fenix86: VirGL restored emulated VGA scanout\n");
    }
    return true;
}

bool bare_virgl_prepare_direct_scanout(void)
{
    if (!front_width || !front_height)
        return false;
    ResourceState *cached = &context_cache.direct;
    if (!cached->checked) {
        cached->checked = true;
        const bool ok = renderer_ready();
        /* Direct scanout belongs only to primary VirtIO VGA (class 0x0300) or
         * headless VirtIO GPU. When a separate primary VGA owns the display
         * framebuffer (!headless && class 0x0380), VirGL renders 3D offscreen
         * and reads back to the primary LFB. */
        if (!ok || (!headless && (bare_pci_read(queue.pci, 8) >> 16) == 0x0380)) {
            cached->available = false;
            return false;
        }
        const uint32_t create[] = {FRONT_RESOURCE, TEXTURE_2D, BGRA8, SCANOUT_BIND,
                                   front_width, front_height, 1, 1, 0, 0, TOP_DOWN, 0};
        const uint32_t attach[] = {FRONT_RESOURCE, 0};
        uint32_t surface[] = {0, 0, VIRGL_CMD(VIRGL_CREATE, VIRGL_SURFACE, 5),
                              FRONT_SURFACE, FRONT_RESOURCE, BGRA8, 0, 0};
        cached->available = command(CREATE_3D, 0, create, 12) &&
                  command(CTX_ATTACH, 1, attach, 2) && submit(surface, sizeof(surface) / sizeof(*surface)) &&
                  initialize_menu_scanout(front_width, front_height);
        if (cached->available)
            bare_serial("Fenix86: VirGL direct scanout and OSD backing available\n");
    }
    return cached->available;
}

bool bare_virgl_resident_present(void *opaque)
{
    (void)opaque;
    const unsigned width = resident_window.width, height = resident_window.height;
    if (!ready || !resident_dirty || width > front_width || height > front_height || menu_active)
        return false;
    const bool was_gpu = front_gpu_valid &&
                         width == front_content_width && height == front_content_height;
    front_cpu_valid = false;
    front_gpu_valid = false;
    if (!was_gpu && !clear_front())
        return false;
    const uint32_t copy[] = {
        VIRGL_CMD(VIRGL_COPY_REGION, 0, 13), FRONT_RESOURCE, 0,
        (front_width - width) / 2, (front_height - height) / 2, 0,
        resident_target(), 0, 0, RESIDENT_SIDE - height, 0, width, height, 1,
    };
    /* The scanout owns a snapshot. Later draws can change the resident target
     * while guest RAM and the displayed image retain their earlier content. */
    uint32_t stream[2 + sizeof(copy) / sizeof(*copy)] = {0, 0};
    memcpy(stream + 2, copy, sizeof(copy));
    const unsigned copy_words = sizeof(copy) / sizeof(*copy);
    const unsigned capacity = sizeof(resident_stream) / sizeof(*resident_stream);
    bool copied;
    const bool merged = resident_words > 2 && resident_words + copy_words <= capacity;
    const bool deferred_copy = merged && was_gpu && front_bound;
    if (merged) {
        memcpy(resident_stream + resident_words, copy, sizeof(copy));
        copied = deferred_copy ? submit_resident_draw(resident_stream, resident_words + copy_words, true) :
                                 submit(resident_stream, resident_words + copy_words);
    } else {
        copied = (resident_words <= 2 || queue_draw(resident_stream, resident_words, 0, NULL)) &&
                 submit(stream, sizeof(stream) / sizeof(*stream));
    }
    if (!copied) {
        ready = false;
        return false;
    }
    resident_words = 2;
    if (!deferred_copy) {
        if (front_bound) {
            if (!defer_front_flush())
                return false;
        } else {
            if (!flush_front())
                return false;
            report_direct_scanout();
        }
    }
    scanout_active = true;
    front_content_width = width;
    front_content_height = height;
    front_gpu_valid = true;
    legacy_requested = false;
    legacy_visible = false;
    return true;
}

static uint32_t *wide_pixels;

static bool wide_surface_ready(void)
{
    ResourceState *cached = &context_cache.wide;
    if (cached->checked)
        return cached->available;
    cached->checked = true;
    const unsigned size = WIDE_SIDE * WIDE_SIDE * sizeof(*wide_pixels);
    wide_pixels = malloc(size);
    if (!wide_pixels)
        return false;
    const uint64_t backing = (uintptr_t)wide_pixels;
    const uint32_t image[] = {WIDE_RESOURCE, TEXTURE_2D, BGRA8, BIND_RENDER_TARGET,
                              WIDE_SIDE, WIDE_SIDE, 1, 1, 0, 0, TOP_DOWN, 0};
    const uint32_t resource[] = {WIDE_RESOURCE, 0};
    const uint32_t attach[] = {WIDE_RESOURCE, 1, (uint32_t)backing, (uint32_t)(backing >> 32), size, 0};
    uint32_t surface[] = {0, 0, VIRGL_CMD(VIRGL_CREATE, VIRGL_SURFACE, 5),
                          WIDE_SURFACE, WIDE_RESOURCE, BGRA8, 0, 0};
    cached->available = command(CREATE_3D, 0, image, 12) && command(CTX_ATTACH, 1, resource, 2) &&
                  command(ATTACH_BACKING, 0, attach, 6) && submit(surface, sizeof(surface) / sizeof(*surface));
    if (!cached->available)
        ready = false;
    return cached->available;
}

static bool wide_sync_triangle(uint8_t *lfb, const WgpuTriangleCommand *cmd,
                               const WgpuTriangleTexture *texture)
{
    TriangleTile tile;
    if (cmd->flags || !triangle_tile(cmd, &tile, WIDE_SIDE))
        return false;
    const bool linear = texture && (texture->flags & WGPU_TEXTURE_FILTER_LINEAR);
    if (texture && ((texture->flags & (WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA)) ||
                    texture->vertices[0].q != texture->vertices[1].q ||
                    texture->vertices[0].q != texture->vertices[2].q))
        return false;
    if (!wide_triangle_exact(&tile, linear, tile.left, tile.top) || !renderer_ready() ||
        !triangle_ready() || (texture && !texture_ready()) || !wide_surface_ready())
        return false;
    const uint32_t color = cmd->color;
    const uint32_t rgb = cmd->pixel_bytes == 2 ? bare_render_rgb565((uint16_t)color) : color;
    uint32_t draw[TEXTURE_DRAW_WORDS];
    unsigned draw_words, upload_words = 0;
    if (texture) {
        const WgpuTextureVertex *uv = texture->vertices;
        const WgpuTextureVertex ordered[] = {uv[0], uv[tile.area > 0 ? 1 : 2], uv[tile.area > 0 ? 2 : 1]};
        if (stage_texture(lfb, texture))
            upload_words = encode_texture_upload(request.body + 2, texture->width, texture->height);
        draw_words = encode_texture(draw, tile.points, ordered, tile.area > 0 ? tile.area : -tile.area,
                                    texture->width, texture->height,
                                    texture->flags & WGPU_TEXTURE_MODULATE ? rgb : 0xffffff,
                                    linear, 0, (AlphaWindow){0}, 1);
    } else {
        draw_words = encode_flat(draw, tile.points, rgb, 0);
    }
    uint32_t stream[2 + 8 + 2 * VIEWPORT_WORDS + TEXTURE_DRAW_WORDS] = {0, 0,
        VIRGL_CMD(VIRGL_FRAMEBUFFER, 0, 3), 1, 0, WIDE_SURFACE,
    };
    unsigned words = 6;
    set_viewport(stream + words, tile.width, tile.height, 0, WIDE_SIDE - tile.height);
    words += VIEWPORT_WORDS;
    memcpy(stream + words, draw + 2, (draw_words - 2) * sizeof(*draw));
    words += draw_words - 2;
    const uint32_t restore[] = {VIRGL_CMD(VIRGL_FRAMEBUFFER, 0, 3), 1, 0, TARGET_SURFACE};
    memcpy(stream + words, restore, sizeof(restore));
    words += sizeof(restore) / sizeof(*restore);
    set_viewport(stream + words, SIDE, SIDE, 0, 0);
    words += VIEWPORT_WORDS;
    const uint32_t stride = tile.width * sizeof(*wide_pixels);
    const uint32_t box[] = {0, 0, 0, tile.width, tile.height, 1, 0, 0, WIDE_RESOURCE, 0,
                            stride, stride * tile.height};
    if (!prepare_draw(stream, words, upload_words) || !read_after_prepared_draw(box)) {
        ready = false;
        return false;
    }
    commit_opaque(lfb, cmd, &tile, wide_pixels, tile.width, texture ? 0 : color & 0xff000000u);
    static bool reported;
    if (!reported) {
        reported = true;
        bare_serial("Fenix86: VirGL completed F86GCU wide synchronous triangle\n");
    }
    return true;
}

static void mark_resident_dirty(const TriangleTile *bounds)
{
    const unsigned left = bounds->left - resident_window.x;
    const unsigned top = bounds->top - resident_window.y;
    const unsigned right = left + bounds->width;
    const unsigned bottom = top + bounds->height;
    if (!resident_dirty || left < resident_left) resident_left = left;
    if (!resident_dirty || top < resident_top) resident_top = top;
    if (!resident_dirty || right > resident_right) resident_right = right;
    if (!resident_dirty || bottom > resident_bottom) resident_bottom = bottom;
    resident_dirty = true;
}

static bool queue_resident_stream(uint8_t *lfb, uint32_t *stream, unsigned used_words,
                                  const WgpuTriangleTexture *upload, uint32_t resource, const TriangleTile *changed)
{
    const uint32_t restore[] = {
        VIRGL_CMD(VIRGL_FRAMEBUFFER, 0, 3), 1, 0, TARGET_SURFACE,
        VIRGL_CMD(VIRGL_SAMPLER_VIEWS, 0, 4), FRAGMENT_SHADER, 0, DEFAULT_TEXTURE_VIEW, 0,
    };
    memcpy(stream + used_words, restore, sizeof(restore));
    used_words += sizeof(restore) / sizeof(restore[0]);
    set_viewport(stream + used_words, SIDE, SIDE, 0, 0);
    used_words += VIEWPORT_WORDS;
    const uint32_t stride = resident_window.width * sizeof(*resident_pixels);
    const uint32_t box[] = {0, 0, 0, resident_window.width, resident_window.height,
                            1, 0, 0, resident_target(), 0, stride, stride * resident_window.height};
    /* DRAW advances submission only. END fences the last batch and
     * publishes pixels after the full window has completed. */
    if (!append_resident_draw(stream, used_words, upload, resource)) {
        ready = false;
        return false;
    }
    if (!resident_dirty) {
        stage_resident(lfb);
        if (!queue_draw(resident_stream, resident_words, 0, box)) {
            ready = false;
            return false;
        }
        resident_words = 2;
    } else if (!draw_pending && resident_words >= (INLINE_TEXTURE_MAX + CONTROL_WORDS) * 3 / 4) {
        if (!submit_resident_draw(resident_stream, resident_words, false)) {
            ready = false;
            return false;
        }
        resident_words = 2;
    }
    mark_resident_dirty(changed);
    return true;
}

static bool varying_texture_rgba(const WgpuTriangleCommand *cmd, uint32_t texture_flags)
{
    if (!(cmd->flags & WGPU_TRIANGLE_GOURAUD))
        return false;
    const uint32_t used = (texture_flags & WGPU_TEXTURE_MODULATE ? 0xffffffu : 0) |
                          (cmd->flags & (WGPU_TRIANGLE_BLEND_ADDITIVE | WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA | WGPU_TRIANGLE_ALPHA_TEST) ? 0xff000000u : 0);
    return (((cmd->color ^ cmd->color1) | (cmd->color ^ cmd->color2)) & used) != 0;
}


static int texture_batch(uint8_t *lfb, const WgpuTextureTriangleCommand *commands, unsigned count, bool resident)
{
    if (count < (resident ? 1u : 2u) || count > WGPU_TEXTURE_BATCH_LARGE_MAX)
        return 0;
    const WgpuTriangleTexture *texture = &commands[0].texture;
    TriangleTile tiles[WGPU_TEXTURE_BATCH_LARGE_MAX];
    unsigned rows[WGPU_TEXTURE_BATCH_LARGE_MAX];
    int32_t divisors[WGPU_TEXTURE_BATCH_LARGE_MAX];
    bool local_edges[WGPU_TEXTURE_BATCH_LARGE_MAX] = {0};
    unsigned width = 0, height = 0;
    for (unsigned i = 0; i < count; ++i) {
        const WgpuTextureTriangleCommand *cmd = &commands[i];
        if (memcmp(texture, &cmd->texture, offsetof(WgpuTriangleTexture, vertices)) ||
            !texture_supported(&cmd->texture) || !triangle_tile(&cmd->triangle, &tiles[i], resident ? RESIDENT_SIDE : SIDE)) {
            /* Resident submission is atomic. The synchronous path can
             * complete a leading group before the fallback draws the rest. */
            if (resident || i < 2)
                return 0;
            count = i;
            break;
        }
        divisors[i] = 1;
        rows[i] = height;
        height += tiles[i].height;
        if (width < tiles[i].width)
            width = tiles[i].width;
    }
    TriangleTile shared;
    const bool blend = opaque_batch_tile(commands, tiles, count, &shared, true, resident ? RESIDENT_SIDE : SIDE, resident);
    TriangleTile changed;
    if (resident) {
        if (!blend || !resident_contains(commands, &shared))
            return 0;
        const bool linear = (texture->flags & WGPU_TEXTURE_FILTER_LINEAR) != 0;
        for (unsigned i = 0; i < count; ++i) {
            if ((tiles[i].width <= SIDE && tiles[i].height <= SIDE) ||
                wide_resident_triangle_exact(&tiles[i], linear))
                continue;
            const int32_t divisor = affine_scale(&tiles[i]);
            if (divisor == 1 || !wide_triangle_exact_scaled(&tiles[i], linear, resident_window.x,
                                                           resident_window.y, divisor)) {
                if (!linear || !wide_triangle_exact_scaled(&tiles[i], true, tiles[i].left,
                                                           tiles[i].top, divisor))
                    return false;
                local_edges[i] = true;
            }
            divisors[i] = divisor;
        }
        changed = shared;
        shared = (TriangleTile){.left = resident_window.x, .top = resident_window.y,
                                .width = resident_window.width, .height = resident_window.height};
    }
    if (!renderer_ready())
        return 0;
    /* Keep resident blending on the GPU. Compose synchronous shared-color
     * batches directly to avoid uploading and reading back the same region. */
    if (blend && !resident)
        return -(int)count;
    const bool composite = resident || (opaque_batch_tile(commands, tiles, count, &shared, false, SIDE, false) &&
                                        shared.width * shared.height <= width * height);
    if (!triangle_ready() || !texture_ready() || (!resident && !atlas_ready()))
        return 0;
    bool upload_texture;
    const uint32_t texture_resource = resident ? stage_resident_texture(lfb, texture, &upload_texture) :
                                               TEXTURE_RESOURCE;
    if (!texture_resource)
        return 0;
    if (!resident)
        upload_texture = stage_texture(lfb, texture);
    const uint32_t texture_view = texture_resource == TEXTURE_RESOURCE ? DEFAULT_TEXTURE_VIEW : texture_resource;
    uint32_t stream[16 + WGPU_TEXTURE_BATCH_LARGE_MAX * (TEXTURE_DRAW_WORDS + 14 + VIEWPORT_WORDS) + 24];
    _Static_assert(sizeof(stream) <= CONTROL_WORDS * sizeof(uint32_t), "VirGL batch fits control request");
    bool tested_alpha = false, drew_gradient = false;
    unsigned additive_triangles = 0, multiply_triangles = 0;
    unsigned used_words = 2;
    if (resident) {
        const uint32_t framebuffer[] = {
            VIRGL_CMD(VIRGL_FRAMEBUFFER, 0, 3), 1, 0, resident_surface(),
            VIRGL_CMD(VIRGL_SAMPLER_VIEWS, 0, 4), FRAGMENT_SHADER, 0, texture_view, RESIDENT_VIEW,
        };
        memcpy(stream + used_words, framebuffer, sizeof(framebuffer));
        used_words += sizeof(framebuffer) / sizeof(framebuffer[0]);
    } else {
        used_words = atlas_begin(stream);
    }
    if (composite && !resident) {
        width = shared.width;
        height = shared.height;
        set_viewport(stream + used_words, width, height, 0, ATLAS_HEIGHT - height);
        used_words += VIEWPORT_WORDS;
    }
    for (unsigned i = 0; i < count; ++i) {
        const WgpuTriangleCommand *cmd = &commands[i].triangle;
        const TriangleTile *tile = &tiles[i];
        const WgpuTextureVertex *uv = commands[i].texture.vertices;
        const WgpuTextureVertex ordered[] = {uv[0], uv[tile->area > 0 ? 1 : 2], uv[tile->area > 0 ? 2 : 1]};
        const uint32_t area = tile->area > 0 ? tile->area : -tile->area;
        Point points[3];
        memcpy(points, tile->points, sizeof(points));
        uint32_t rgb = 0xffffff;
        AlphaWindow alpha = {0};
        if (composite) {
            if (!local_edges[i]) {
                for (unsigned v = 0; v < 3; ++v) {
                    points[v].x += (tile->left - shared.left) * WGPU_TRIANGLE_SUBPIXEL;
                    points[v].y += (tile->top - shared.top) * WGPU_TRIANGLE_SUBPIXEL;
                }
            }
            if (texture->flags & WGPU_TEXTURE_MODULATE)
                rgb = cmd->pixel_bytes == 2 && !(cmd->flags & WGPU_TRIANGLE_GOURAUD) ?
                      bare_render_rgb565((uint16_t)cmd->color) : cmd->color;
            alpha = alpha_window(cmd);
            tested_alpha |= alpha.coverage != 0;
            if (resident) {
                const bool gradient = varying_texture_rgba(cmd, texture->flags);
                if (gradient) {
                    drew_gradient = true;
                    alpha = alpha_window_for_diffuse(cmd, 255);
                    alpha.gradient_area = area / divisors[i];
                    const uint32_t mask = (texture->flags & WGPU_TEXTURE_MODULATE ? 0xffffffu : 0) |
                        (cmd->flags & (WGPU_TRIANGLE_BLEND_ADDITIVE | WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA | WGPU_TRIANGLE_ALPHA_TEST) ? 0xff000000u : 0);
                    alpha.vertex_rgba[0] = cmd->color | ~mask;
                    alpha.vertex_rgba[1] = (tile->area > 0 ? cmd->color1 : cmd->color2) | ~mask;
                    alpha.vertex_rgba[2] = (tile->area > 0 ? cmd->color2 : cmd->color1) | ~mask;
                }
                unsigned diffuse_alpha = cmd->flags &
                    (WGPU_TRIANGLE_BLEND_ADDITIVE | WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA | WGPU_TRIANGLE_ALPHA_TEST) ? cmd->color >> 24 : 255;
                if (local_edges[i]) {
                    alpha.local_x = tile->left - shared.left;
                    alpha.local_y = tile->top - shared.top;
                }
                alpha.blend_height = RESIDENT_SIDE;
                const bool multiply = (cmd->flags & WGPU_TRIANGLE_BLEND_MULTIPLY) != 0;
                const bool additive = !multiply && (cmd->flags & WGPU_TRIANGLE_BLEND_ADDITIVE) != 0;
                alpha.blend_mode = multiply ? 2u : (additive ? 1u : 0u);
                additive_triangles += additive;
                multiply_triangles += multiply;
                alpha.blend_color = (diffuse_alpha << 24) | (rgb & 0xffffffu);

                /* The GL image-copy and FBO paths interpret TOP_DOWN Y
                 * differently. A full-height band has identical coordinates
                 * in both paths and only covers columns this draw can read. */
                const unsigned x = tile->left - shared.left;
                const unsigned y = RESIDENT_SIDE - (tile->top - shared.top) - tile->height;
                set_viewport(stream + used_words, tile->width, tile->height, x, y);
                used_words += VIEWPORT_WORDS;
                const uint32_t copy[] = {
                    VIRGL_CMD(VIRGL_COPY_REGION, 0, 13),
                    RESIDENT_PREVIOUS, 0, x, 0, 0,
                    resident_target(), 0, x, 0, 0,
                    tile->width, RESIDENT_SIDE, 1,
                };
                memcpy(stream + used_words, copy, sizeof(copy));
                used_words += sizeof(copy) / sizeof(copy[0]);
            }
        }
        uint32_t draw[TEXTURE_DRAW_WORDS];
        const unsigned words = encode_texture(draw, points, ordered, area,
                                              texture->width, texture->height, rgb,
                                              (texture->flags & WGPU_TEXTURE_FILTER_LINEAR) != 0,
                                              composite ? 0 : rows[i], alpha, divisors[i]);
        used_words += composite ? append_draw(stream + used_words, draw, words) :
                      atlas_append(stream + used_words, draw, words, tile->width, tile->height, rows[i]);
    }
    if (resident) {
        if (!queue_resident_stream(lfb, stream, used_words, upload_texture ? texture : NULL, texture_resource, &changed))
            return 0;
        static bool reported_additive;
        if (additive_triangles) {
            if (!reported_additive) {
                reported_additive = true;
                bare_serial("Fenix86: VirGL kept an additive texture resident\n");
            }
        }
        static bool reported_multiply;
        if (multiply_triangles && !reported_multiply) {
            reported_multiply = true;
            bare_serial("Fenix86: VirGL kept a multiply-blended texture resident\n");
        }
        static bool reported_local;
        for (unsigned i = 0; !reported_local && i < count; ++i) {
            if (local_edges[i]) {
                reported_local = true;
                bare_serial("Fenix86: VirGL kept a local-origin bilinear texture resident\n");
            }
        }
        static bool reported_gradient, reported;
        if (drew_gradient && !reported_gradient) {
            reported_gradient = true;
            bare_serial("Fenix86: VirGL kept an interpolated RGBA texture resident\n");
        }
        for (unsigned i = 0; !reported && i < count; ++i) {
            if (divisors[i] > 1) {
                reported = true;
                bare_serial("Fenix86: VirGL kept a scaled affine texture resident\n");
            }
        }
        return count;
    }
    const unsigned upload_words = upload_texture ?
        encode_texture_upload(request.body + 2, texture->width, texture->height) : 0;
    if (!atlas_readback(stream, used_words, width, height, upload_words)) {
        ready = false;
        return 0;
    }
    if (composite) {
        commit_opaque(lfb, &commands[0].triangle, &shared, atlas, SIDE, 0);
        static bool reported_composite, reported_alpha;
        if (tested_alpha && !reported_alpha) {
            reported_alpha = true;
            bare_serial("Fenix86: VirGL alpha-tested F86GCU shared color on GPU\n");
        }
        if (!reported_composite) {
            reported_composite = true;
            bare_serial("Fenix86: VirGL composited F86GCU batch color on GPU\n");
        }
    } else {
        for (unsigned i = 0; i < count; ++i)
            bare_render_commit_shaded(lfb, &commands[i].triangle, &commands[i].texture,
                                      (const uint8_t *)(atlas + rows[i] * SIDE), SIDE * 4, true);
    }
    static bool reported;
    if (!reported) {
        reported = true;
        bare_serial("Fenix86: VirGL completed F86GCU texture batch\n");
    }
    static bool reported_large;
    if (count > WGPU_TEXTURE_BATCH_MAX && !reported_large) {
        reported_large = true;
        bare_serial("Fenix86: VirGL completed F86GCU large texture batch\n");
    }
    return count;
}

int bare_virgl_texture_prefix(uint8_t *lfb, const WgpuTextureTriangleCommand *commands, unsigned count)
{
    if (!count)
        return 0;
    /* Once the resident route is in use, compose color-only RGB565 draws
     * directly in guest memory instead of reading back temporary GPU tiles. */
    const bool direct = prefer_sync_composition(&commands[0].triangle);
    unsigned prefix = 1;
    while (prefix < count && prefer_sync_composition(&commands[prefix].triangle) == direct)
        ++prefix;
    return direct ? -(int)prefix : texture_batch(lfb, commands, prefix, false);
}

bool bare_virgl_resident_begin(void *opaque, const WgpuColorWindow *window)
{
    (void)opaque;
    if (window->width > RESIDENT_SIDE || window->height > RESIDENT_SIDE || !renderer_ready() ||
        !triangle_ready() || !texture_ready() || !resident_surface_ready() || !init_resident_textures())
        return false;
    const ResidentSurface first = {.window = *window};
    select_resident(&first);
    resident_live = true;
    parked_surface_valid = false;
    return true;
}

static bool select_resident_surface(void *opaque, const WgpuColorWindow *window)
{
    (void)opaque;
    if (!ready || window->width > RESIDENT_SIDE || window->height > RESIDENT_SIDE ||
        !second_resident_ready())
        return false;

    const ResidentSurface next = parked_surface_valid ? parked_surface :
        (ResidentSurface){.window = *window, .index = 1};
    if (memcmp(&next.window, window, sizeof(*window)))
        return false;

    /* The previous resource stays GPU-owned. Commands for the two surfaces
     * share one ordered context, including use of the previous-color scratch. */
    if (resident_words > 2 && !submit_resident_draw(resident_stream, resident_words, false)) {
        ready = false;
        return false;
    }
    parked_surface = save_resident();
    parked_surface_valid = true;
    select_resident(&next);
    return true;
}

bool bare_virgl_resident_switch(void *opaque, const WgpuColorWindow *window)
{
    return select_resident_surface(opaque, window);
}

static bool resident_triangle_empty(const WgpuTriangleCommand *cmd)
{
    const WgpuTriangleVertex a = cmd->vertices[0], b = cmd->vertices[1], c = cmd->vertices[2];
    const int64_t abx = (int64_t)b.x - a.x, aby = (int64_t)b.y - a.y;
    const int64_t acx = (int64_t)c.x - a.x, acy = (int64_t)c.y - a.y;
    return abx * acy == aby * acx;
}

bool bare_virgl_resident_draw(void *opaque, const WgpuTextureTriangleCommand *commands, unsigned count)
{
    if (!ready || !count || count > WGPU_TEXTURE_BATCH_LARGE_MAX)
        return false;
    unsigned first_empty = 0;
    while (first_empty < count && !resident_triangle_empty(&commands[first_empty].triangle))
        ++first_empty;
    if (first_empty == count)
        return texture_batch(opaque, commands, count, true) == (int)count;

    /* WGPU has already validated every descriptor. A zero-area primitive has
     * no fragments, so it needs neither an upload nor a resident END. */
    WgpuTextureTriangleCommand draws[WGPU_TEXTURE_BATCH_LARGE_MAX];
    memcpy(draws, commands, first_empty * sizeof(*draws));
    unsigned nonempty = first_empty;
    for (unsigned index = first_empty + 1; index < count; ++index)
        if (!resident_triangle_empty(&commands[index].triangle))
            draws[nonempty++] = commands[index];
    return !nonempty || texture_batch(opaque, draws, nonempty, true) == (int)nonempty;
}

static bool queue_resident_gradient(void *opaque, const WgpuTriangleCommand *cmd)
{
    const uint32_t permitted = WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA |
                               WGPU_TRIANGLE_BLEND_MULTIPLY | WGPU_TRIANGLE_ALPHA_TEST_FLAGS;
    const bool multiply = (cmd->flags & WGPU_TRIANGLE_BLEND_MULTIPLY) != 0;
    if ((cmd->flags & ~permitted) || (multiply && (cmd->flags & WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA)))
        return false;
    TriangleTile tile;
    if (!triangle_tile(cmd, &tile, RESIDENT_SIDE) || !resident_target_contains(cmd, &tile))
        return false;
    int32_t divisor = 1;
    if (!wide_resident_triangle_exact(&tile, false)) {
        divisor = affine_scale(&tile);
        if (divisor == 1 ||
            !wide_triangle_exact_scaled(&tile, false, resident_window.x, resident_window.y, divisor))
            return false;
    }
    const unsigned x = tile.left - resident_window.x, y = tile.top - resident_window.y;
    for (unsigned index = 0; index < 3; ++index) {
        tile.points[index].x += x * WGPU_TRIANGLE_SUBPIXEL;
        tile.points[index].y += y * WGPU_TRIANGLE_SUBPIXEL;
    }
    const uint32_t area = (tile.area < 0 ? -tile.area : tile.area) / divisor;
    const uint32_t colors[] = {cmd->color, tile.area > 0 ? cmd->color1 : cmd->color2,
                               tile.area > 0 ? cmd->color2 : cmd->color1};
    WgpuTriangleCommand alpha_test = *cmd;
    alpha_test.color = 0xff000000u;
    const AlphaWindow alpha = alpha_window(&alpha_test);

    uint32_t stream[128] = {0, 0,
        VIRGL_CMD(VIRGL_FRAMEBUFFER, 0, 3), 1, 0, resident_surface(),
        VIRGL_CMD(VIRGL_SAMPLER_VIEWS, 0, 3), FRAGMENT_SHADER, 1, RESIDENT_VIEW,
    };
    unsigned words = 10;
    set_viewport(stream + words, tile.width, tile.height, x, RESIDENT_SIDE - y - tile.height);
    words += VIEWPORT_WORDS;
    const uint32_t start[] = {
        VIRGL_CMD(VIRGL_COPY_REGION, 0, 13),
        RESIDENT_PREVIOUS, 0, x, 0, 0, resident_target(), 0, x, 0, 0, tile.width, RESIDENT_SIDE, 1,
        VIRGL_CMD(VIRGL_BIND_SHADER, 0, 2), BLEND_GOURAUD_SHADER, FRAGMENT_SHADER,
        VIRGL_CMD(VIRGL_CONSTANTS, 0, 50), FRAGMENT_SHADER, 0,
    };
    memcpy(stream + words, start, sizeof(start));
    words += sizeof(start) / sizeof(*start);
    uint32_t constants[48] = {0};
    encode_affine_edges(constants, constants + 12, tile.points, 0, divisor);
    for (unsigned v = 0; v < 3; ++v) {
        for (unsigned c = 0; c < 4; ++c) {
            const unsigned shift = (c == 3 ? 3 : 2 - c) * 8;
            constants[16 + v * 4 + c] = (colors[v] >> shift) & 255u;
        }
    }
    constants[28] = area;
    constants[29] = area / 2;
    constants[30] = colors[0] == colors[1] && colors[0] == colors[2];
    constants[36] = float_bits((cmd->flags & WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA) ? 0.0f : 1.0f);
    constants[40] = constants[41] = constants[42] = constants[43] = 255u;
    constants[44] = float_bits(alpha.lower);
    constants[45] = float_bits(alpha.upper);
    constants[46] = float_bits(alpha.sign);
    constants[47] = (RESIDENT_SIDE - 1) * 4 + (multiply ? 2u : 0u);
    memcpy(stream + words, constants, sizeof(constants));
    words += sizeof(constants) / sizeof(*constants);
    const uint32_t draw[] = {
        VIRGL_CMD(VIRGL_DRAW, 0, 12), 0, 3, 4, 0, 1, 0, 0, 0, 0, 0, 2, 0,
    };
    memcpy(stream + words, draw, sizeof(draw));
    words += sizeof(draw) / sizeof(*draw);
    const bool accepted = queue_resident_stream(opaque, stream, words, NULL, TEXTURE_RESOURCE, &tile);
    static bool reported, reported_mul;
    if (accepted && divisor > 1 && !reported) {
        reported = true;
        bare_serial("Fenix86: VirGL kept a scaled untextured gradient resident\n");
    }
    if (accepted && multiply && !reported_mul) {
        reported_mul = true;
        bare_serial("Fenix86: VirGL kept a multiply-blended gradient resident\n");
    }
    return accepted;
}


bool bare_virgl_resident_flat(void *opaque, const WgpuTriangleCommand *cmd)
{
    if (!ready || cmd->pixel_bytes != 2)
        return false;
    if (resident_triangle_empty(cmd))
        return true;
    const bool gouraud = (cmd->flags & WGPU_TRIANGLE_GOURAUD) != 0;
    if (cmd->flags & WGPU_TRIANGLE_DEPTH_TEST)
        return false;
    if (cmd->flags & WGPU_TRIANGLE_BLEND_MULTIPLY) {
        if (gouraud)
            return queue_resident_gradient(opaque, cmd);
        WgpuTriangleCommand g = *cmd;
        g.flags |= WGPU_TRIANGLE_GOURAUD;
        g.color = g.color1 = g.color2 = bare_render_rgb565((uint16_t)cmd->color) | 0xff000000u;
        return queue_resident_gradient(opaque, &g);
    }
    if (gouraud && (cmd->color != cmd->color1 || cmd->color != cmd->color2)) {
        return queue_resident_gradient(opaque, cmd);
    }
    if (gouraud && (cmd->flags & WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA)) {
        return queue_resident_gradient(opaque, cmd);
    }
    if (cmd->flags & ~WGPU_TRIANGLE_GOURAUD)
        return false;
    TriangleTile tile;
    if (!triangle_tile(cmd, &tile, RESIDENT_SIDE) || !resident_target_contains(cmd, &tile) ||
        !wide_resident_triangle_exact(&tile, false)) {
        return false;
    }

    const unsigned x = tile.left - resident_window.x, y = tile.top - resident_window.y;
    for (unsigned index = 0; index < 3; ++index) {
        tile.points[index].x += x * WGPU_TRIANGLE_SUBPIXEL;
        tile.points[index].y += y * WGPU_TRIANGLE_SUBPIXEL;
    }
    const uint32_t color = cmd->color;
    const uint16_t packed = gouraud ? ((color >> 8) & 0xf800u) |
                                     ((color >> 5) & 0x07e0u) | ((color >> 3) & 31u) : color;
    uint32_t stream[16 + 2 * VIEWPORT_WORDS + TEXTURE_DRAW_WORDS + 16] = {0, 0,
        VIRGL_CMD(VIRGL_FRAMEBUFFER, 0, 3), 1, 0, resident_surface(),
    };
    unsigned words = 6;
    set_viewport(stream + words, tile.width, tile.height, x, RESIDENT_SIDE - y - tile.height);
    words += VIEWPORT_WORDS;
    uint32_t draw[TEXTURE_DRAW_WORDS];
    const unsigned draw_words = encode_flat(draw, tile.points, bare_render_rgb565(packed), 0);
    words += append_draw(stream + words, draw, draw_words);
    return queue_resident_stream(opaque, stream, words, NULL, TEXTURE_RESOURCE, &tile);
}

bool bare_virgl_resident_fill(void *opaque, const WgpuRectCommand *cmd)
{
    const WgpuColorWindow *w = &resident_window;
    if (!ready || cmd->dst.offset != w->color_offset || cmd->dst.pitch != w->color_pitch ||
        cmd->dst.x < w->x || cmd->dst.y < w->y)
        return false;
    const unsigned x = cmd->dst.x - w->x, y = cmd->dst.y - w->y;
    if (x >= w->width || y >= w->height ||
        cmd->width > w->width - x || cmd->height > w->height - y)
        return false;

    const TriangleTile tile = {.left = cmd->dst.x, .top = cmd->dst.y,
                               .width = cmd->width, .height = cmd->height};
    uint32_t stream[16 + 2 * VIEWPORT_WORDS + TEXTURE_DRAW_WORDS + 16] = {0, 0,
        VIRGL_CMD(VIRGL_FRAMEBUFFER, 0, 3), 1, 0, resident_surface(),
    };
    unsigned words = 6;
    set_viewport(stream + words, tile.width, tile.height, x, RESIDENT_SIDE - y - tile.height);
    words += VIEWPORT_WORDS;
    uint32_t draw[TEXTURE_DRAW_WORDS];
    /* The existing clip-space covering triangle and the exact filling
     * viewport define coverage. Zero edge coefficients discard no pixels. */
    const unsigned count = encode_flat(draw, NULL, bare_render_rgb565((uint16_t)cmd->color), 0);
    words += append_draw(stream + words, draw, count);
    if (!queue_resident_stream(opaque, stream, words, NULL, TEXTURE_RESOURCE, &tile))
        return false;
    static bool logged;
    if (!logged) {
        logged = true;
        bare_serial("Fenix86: VirGL kept a color fill on its resident target\n");
    }
    return true;
}

static void commit_resident_surface(void *opaque, const ResidentSurface *surface)
{
    if (!surface->dirty)
        return;
    const WgpuColorWindow *w = &surface->window;
    const unsigned width = surface->right - surface->left;
    const unsigned height = surface->bottom - surface->top;
    uint8_t *base = (uint8_t *)opaque + w->color_offset +
                    (w->y + surface->top) * w->color_pitch + (w->x + surface->left) * 2;
    for (unsigned y = 0; y < height; ++y) {
        uint16_t *dst = (uint16_t *)(base + y * w->color_pitch);
        const uint32_t *src = resident_backing[surface->index] + y * width;
        for (unsigned x = 0; x < width; ++x) {
            const uint32_t rgb = src[x];
            dst[x] = (uint16_t)(((rgb >> 8) & 0xf800u) | ((rgb >> 5) & 0x07e0u) | ((rgb >> 3) & 31u));
        }
    }
}

static bool capture_resident_surface(const ResidentSurface *surface)
{
    return !surface->dirty || read_resident(surface->left, surface->top,
                             surface->right - surface->left, surface->bottom - surface->top);
}

bool bare_virgl_resident_end(void *opaque)
{
    resident_live = false;
    const ResidentSurface active = save_resident();
    const ResidentSurface parked = parked_surface;
    const bool has_parked = parked_surface_valid;
    resident_dirty = parked_surface_valid = false;
    if (!ready || !capture_resident_surface(&active))
        return false;
    if (has_parked) {
        select_resident(&parked);
        resident_dirty = false;
        if (!capture_resident_surface(&parked))
            return false;
    }

    /* Both independent transfer backings must be complete before guest RAM
     * receives either surface. END then publishes one completion fence. */
    commit_resident_surface(opaque, &active);
    if (has_parked)
        commit_resident_surface(opaque, &parked);
    if (active.dirty || (has_parked && parked.dirty)) {
        resident_color_synchronized = true;
        static bool reported;
        if (!reported) {
            reported = true;
            bare_serial("Fenix86: VirGL blended F86GCU batch RGB565 on GPU\n");
            bare_serial("Fenix86: VirGL synchronized F86GCU resident color window\n");
        }
    }
    return true;
}

static struct {
    ResidentSurface active, parked;
    unsigned content_width, content_height;
    uint8_t resident_digest[2][32], front_digest[32], backup_digest[32];
    bool required, retiring, resident, parked_valid;
    bool bound, backup, menu, scanout, legacy_due, legacy_shown, cpu_valid, gpu_valid;
} s3_images;

static bool has_live_gpu_images(void)
{
    return resident_live || parked_surface_valid || front_bound ||
           scanout_active || menu_active || legacy_visible;
}

bool bare_virgl_s3_ready(void)
{
    return !queue.owned || (!queue.restart_blocked && (ready || !has_live_gpu_images()));
}

static bool attach_backup_backing(void)
{
    if (context_cache.backup_backing_attached)
        return true;
    const unsigned size = front_width * front_height * sizeof(*backup_pixels);
    if (!backup_pixels)
        backup_pixels = malloc(size);
    if (!backup_pixels) {
        bare_serial("Fenix86: S3 VirGL backup allocation failed\n");
        return false;
    }
    const uint64_t address = (uintptr_t)backup_pixels;
    const uint32_t attach[] = {BACKUP_RESOURCE, 1, (uint32_t)address, (uint32_t)(address >> 32), size, 0};
    context_cache.backup_backing_attached = command(ATTACH_BACKING, 0, attach, sizeof(attach) / sizeof(*attach));
    if (!context_cache.backup_backing_attached)
        bare_serial("Fenix86: S3 VirGL backup attachment failed\n");
    return context_cache.backup_backing_attached;
}

static bool transfer_image(unsigned direction, uint32_t resource, unsigned width, unsigned height)
{
    const unsigned stride = width * sizeof(uint32_t);
    const uint32_t box[] = {0, 0, 0, width, height, 1, 0, 0, resource, 0, stride, stride * height};
    return command(direction, 1, box, sizeof(box) / sizeof(*box));
}

static void image_digest(const void *backing, unsigned bytes, uint8_t digest[32])
{
    UpgradeHash hash;
    upgrade_hash_init(&hash);
    upgrade_hash_add(&hash, backing, bytes);
    upgrade_hash_finish(&hash, digest);
}

static bool save_image(uint32_t resource, unsigned width, unsigned height,
                       uint32_t *backing, uint8_t digest[32])
{
    if (!backing) {
        bare_serial("Fenix86: S3 VirGL image backing missing\n");
        return false;
    }
    const unsigned bytes = width * height * sizeof(*backing);
    uint8_t check[32];
    /* A fence acknowledges the transfer, while different initial backing
       bytes let us also verify that the device produced the image. */
    memset(backing, 0x5a, bytes);
    if (!transfer_image(TRANSFER_FROM_3D, resource, width, height))
        return false;
    image_digest(backing, bytes, digest);
    memset(backing, 0xa5, bytes);
    if (!transfer_image(TRANSFER_FROM_3D, resource, width, height))
        return false;
    image_digest(backing, bytes, check);
    return !memcmp(digest, check, sizeof(check));
}

static bool restore_image(uint32_t resource, unsigned width, unsigned height,
                          uint32_t *backing, const uint8_t digest[32])
{
    const unsigned bytes = width * height * sizeof(*backing);
    uint8_t check[32];
    const uint8_t different = ~(uint8_t)backing[0];
    if (!transfer_image(TRANSFER_TO_3D, resource, width, height))
        return false;
    memset(backing, different, bytes);
    if (!transfer_image(TRANSFER_FROM_3D, resource, width, height))
        return false;
    image_digest(backing, bytes, check);
    return !memcmp(digest, check, sizeof(check));
}

static bool save_resident_image(const ResidentSurface *surface)
{
    const unsigned index = surface->index;
    return !surface->dirty || save_image(index ? RESIDENT_SECOND_TARGET : RESIDENT_TARGET,
        surface->window.width, surface->window.height, resident_backing[index], s3_images.resident_digest[index]);
}

static bool save_gpu_images(void)
{
    memset(&s3_images, 0, sizeof(s3_images));
    s3_images.resident = resident_live;
    s3_images.parked_valid = parked_surface_valid;
    s3_images.required = has_live_gpu_images();
    s3_images.active = save_resident();
    s3_images.parked = parked_surface;
    s3_images.bound = front_bound;
    s3_images.menu = menu_active;
    s3_images.scanout = scanout_active;
    s3_images.legacy_due = legacy_requested;
    s3_images.legacy_shown = legacy_visible;
    s3_images.cpu_valid = front_cpu_valid;
    s3_images.gpu_valid = front_gpu_valid;
    s3_images.content_width = front_content_width;
    s3_images.content_height = front_content_height;
    s3_images.backup = menu_active && scanout_active && !legacy_requested;

    if (s3_images.backup && !attach_backup_backing())
        return false;

    /* Preserve complete viewports after issuing buffered draws. Later
       rendering can read pixels outside the previously modified area. */
    if (resident_words > 2) {
        if (!submit_resident_draw(resident_stream, resident_words, false))
            return false;
        resident_words = 2;
    }
    if ((s3_images.resident && !save_resident_image(&s3_images.active)) ||
        (s3_images.parked_valid && !save_resident_image(&s3_images.parked)))
        return false;
    if (s3_images.bound && !save_image(FRONT_RESOURCE, front_width, front_height, menu_pixels,
                                        s3_images.front_digest)) {
        bare_serial("Fenix86: S3 VirGL front readback failed\n");
        front_cpu_valid = false;
        return false;
    }
    if (s3_images.backup && !save_image(BACKUP_RESOURCE, front_width, front_height, backup_pixels,
                                         s3_images.backup_digest)) {
        bare_serial("Fenix86: S3 VirGL backup readback failed\n");
        return false;
    }
    if (s3_images.required)
        bare_serial("Fenix86: S3 VirGL live images captured\n");
    return true;
}

static bool restore_resident_image(const ResidentSurface *surface)
{
    select_resident(surface);
    return !surface->dirty || restore_image(resident_target(), resident_window.width,
                          resident_window.height, resident_pixels, s3_images.resident_digest[surface->index]);
}

static bool restore_gpu_images(void)
{
    if (s3_images.resident) {
        if (!triangle_ready() || !texture_ready() || !resident_surface_ready() ||
            !init_resident_textures() || (s3_images.parked_valid &&
            (!second_resident_ready() || !restore_resident_image(&s3_images.parked))) ||
            !restore_resident_image(&s3_images.active))
            return false;
        resident_live = true;
        parked_surface = s3_images.parked;
        parked_surface_valid = s3_images.parked_valid;
    }

    if (s3_images.backup && (!attach_backup_backing() ||
        !restore_image(BACKUP_RESOURCE, front_width, front_height, backup_pixels, s3_images.backup_digest)))
        return false;
    if (s3_images.bound && (!restore_image(FRONT_RESOURCE, front_width, front_height, menu_pixels,
                                          s3_images.front_digest) || !flush_front()))
        return false;
    menu_active = s3_images.menu;
    scanout_active = s3_images.scanout;
    legacy_requested = s3_images.legacy_due;
    legacy_visible = s3_images.legacy_shown;
    front_cpu_valid = s3_images.cpu_valid;
    front_gpu_valid = s3_images.gpu_valid;
    front_content_width = s3_images.content_width;
    front_content_height = s3_images.content_height;
    if (s3_images.required)
        bare_serial("Fenix86: S3 VirGL live images restored and verified\n");
    return true;
}

static bool reset_gpu_queue(void)
{
    const BarePci pci = queue.pci;
    Registers regs;
    if (bare_pci_read(pci, 0) != 0x10501af4u ||
        !(bare_pci_read(pci, 4) & 2) ||
        !find_registers(pci, uefi_mapped, &regs) || regs.common.address != queue.common)
        return false;
    REG8(queue.common, 20) = 0;
    const uint64_t deadline = bare_time_us() + 500000u;
    while (REG8(queue.common, 20) != 0) {
        if (bare_time_us() >= deadline)
            return false;
        cpu_pause();
    }
    const uint16_t command = (uint16_t)bare_pci_read(pci, 4);
    bare_pci_set_command(pci, command & ~4u);
    if (bare_pci_read(pci, 4) & 4)
        return false;
    queue.owned = false;
    return true;
}

static bool disarm_gpu_dma(void)
{
    if (bare_pci_read(queue.pci, 0) != 0x10501af4u)
        return false;
    const uint16_t command = (uint16_t)bare_pci_read(queue.pci, 4);
    bare_pci_set_command(queue.pci, command & ~4u);
    return !(bare_pci_read(queue.pci, 4) & 4);
}

static void forget_context(void)
{
    /* Device reset and PCI DMA shutdown must be confirmed before callers
       reuse descriptors or release backing storage. */
    memset(&context_cache, 0, sizeof(context_cache));
    for (unsigned i = 0; i < resident_texture_count; ++i)
        free(resident_textures[i].bytes);
    memset(resident_textures, 0, sizeof(resident_textures));
    resident_texture_count = 0;
    resident_texture_clock = 0;
    resident_texture_capacity.slots = resident_texture_capacity.bytes = 0;
    free(resident_texels);
    free(wide_pixels);
    resident_texels = resident_pixels = wide_pixels = NULL;
    /* The resident and scanout backing allocations carry exact pixels
       into the replacement context. Only their GPU bindings are forgotten. */
    menu_width = menu_height = 0;
    menu_setup_failed = false;
    front_cpu_valid = front_gpu_valid = false;
    front_content_width = front_content_height = 0;
    legacy_requested = legacy_visible = false;
    front_bound = scanout_active = menu_active = false;
    resident_live = resident_dirty = parked_surface_valid = false;
    resident_color_synchronized = false;
    draw_pending = false;
    resident_words = 0;
    context_live = false;
    memset(resources, 0, sizeof(resources));
    ready = false;
}

bool bare_virgl_s3_suspend(void)
{
    memset(&s3_images, 0, sizeof(s3_images));
    if (!queue.owned)
        return true;
    if (!bare_virgl_s3_ready())
        return false;
    if (ready) {
        /* A fenced transfer on the context is also a completion barrier for
           earlier jobs that only waited for the VirtIO descriptor. */
        const uint32_t box[] = {0, 0, 0, 1, 1, 1, 0, 0, TARGET_RESOURCE, 0, SIDE * 4, sizeof(pixels)};
        if (!finish_pending_draw() || !command(TRANSFER_FROM_3D, 1, box, sizeof(box) / sizeof(*box))) {
            ready = false;
            return false;
        }
        bare_serial("Fenix86: S3 VirGL context drained\n");
        if (!save_gpu_images())
            return false;
    }
    const bool recreate = ready;
    const bool direct = context_cache.direct.available;
    s3_images.retiring = true;
    if (context_live) {
        ready = false;
        if (!command(CTX_DESTROY, 1, NULL, 0))
            return false;
    }
    for (unsigned i = 1; i < sizeof(resources) / sizeof(*resources); ++i) {
        const uint32_t unref[] = {i, 0};
        if (resources[i] && !command(RESOURCE_UNREF, 0, unref, sizeof(unref) / sizeof(*unref)))
            return false;
    }
    bare_serial("Fenix86: S3 VirGL resources retired\n");

    s3_gpu.command = (uint16_t)bare_pci_read(queue.pci, 4);
    for (unsigned i = 0; i < sizeof(s3_gpu.bars) / sizeof(*s3_gpu.bars); ++i)
        s3_gpu.bars[i] = bare_pci_read(queue.pci, 0x10 + i * 4);
    /* For a working renderer the context and every resource were retired.
       Leave the empty queue registered until the platform resets or retains
       it. A definite cancellation can reuse the verified empty transport. */
    const bool stopped = recreate ?
        (__atomic_load_n(&used.index, __ATOMIC_ACQUIRE) == available.index && disarm_gpu_dma()) :
        reset_gpu_queue();
    if (!stopped) {
        ready = false;
        queue.restart_blocked = true;
        return false;
    }
    s3_gpu.recreate = recreate;
    s3_gpu.direct = direct;
    forget_context();
    bare_serial(recreate ? "Fenix86: S3 VirGL empty queue DMA disabled\n" :
                          "Fenix86: S3 VirGL queue reset and DMA disabled\n");
    return true;
}

static bool restore_gpu_pci(void)
{
    const BarePci pci = queue.pci;
    if (bare_pci_read(pci, 0) != 0x10501af4u)
        return false;
    bare_pci_set_command(pci, 0);
    if (bare_pci_read(pci, 4) & 7)
        return false;
    for (unsigned i = 0; i < sizeof(s3_gpu.bars) / sizeof(*s3_gpu.bars); ++i) {
        const unsigned offset = 0x10 + i * 4;
        if (bare_pci_read(pci, offset) != s3_gpu.bars[i])
            bare_pci_write(pci, offset, s3_gpu.bars[i]);
        if (bare_pci_read(pci, offset) != s3_gpu.bars[i])
            return false;
    }
    bare_pci_set_command(pci, s3_gpu.command & ~4u);
    Registers regs;
    return !(bare_pci_read(pci, 4) & 4) && find_registers(pci, uefi_mapped, &regs) &&
           regs.common.address == queue.common;
}

static uint64_t queue_pointer(unsigned offset)
{
    return REG32(queue.common, offset) | (uint64_t)REG32(queue.common, offset + 4) << 32;
}

static bool retained_queue_matches(void)
{
    REG16(queue.common, 22) = 0;
    /* A VirtIO PCI transport can clear DRIVER_OK when BME is disabled. */
    return (REG8(queue.common, 20) & ~DRIVER_OK) == (ACKNOWLEDGE | DRIVER | FEATURES_OK) &&
        REG16(queue.common, 24) == QUEUE_SIZE && REG16(queue.common, 28) == 1 &&
        queue_pointer(32) == (uintptr_t)descriptors && queue_pointer(40) == (uintptr_t)&available &&
        queue_pointer(48) == (uintptr_t)&used &&
        __atomic_load_n(&used.index, __ATOMIC_ACQUIRE) == available.index;
}

bool bare_virgl_s3_resume(bool primary_vga)
{
    if (!s3_gpu.recreate)
        return !s3_images.required || !s3_images.retiring;
    s3_gpu.recreate = false;
    BarePci rediscovered;
    if (restore_gpu_pci() && find_device(&rediscovered) && rediscovered.address == queue.pci.address) {
        queue.owned = REG8(queue.common, 20) != 0;
        queue.reusable = queue.owned && retained_queue_matches();
        if (!queue.owned || queue.reusable) {
            if (queue.reusable) {
                bare_pci_enable_dma(queue.pci);
                REG8(queue.common, 20) = ACKNOWLEDGE | DRIVER | FEATURES_OK | DRIVER_OK;
                if (!(bare_pci_read(queue.pci, 4) & 4) ||
                    REG8(queue.common, 20) != (ACKNOWLEDGE | DRIVER | FEATURES_OK | DRIVER_OK)) {
                    queue.reusable = false;
                    queue.restart_blocked = true;
                    return disarm_gpu_dma() && !s3_images.required;
                }
                bare_serial("Fenix86: S3 VirGL retained empty queue verified\n");
            }
            attempted = false;
            const bool recreated = renderer_ready() &&
                (!s3_gpu.direct || bare_virgl_prepare_direct_scanout()) && restore_gpu_images();
            queue.reusable = false;
            if (recreated) {
                /* Primary VirtIO VGA can lose its firmware scanout at reset.
                   Bind the existing CPU frame through VirGL when it had no front. */
                if (primary_vga && context_cache.direct.available && !front_bound)
                    legacy_requested = true;
                bare_serial("Fenix86: S3 VirGL context recreated\n");
                s3_images.retiring = s3_images.required = false;
                return true;
            }
        }
    }
    attempted = true;
    ready = false;
    if (queue.owned) {
        if (!disarm_gpu_dma())
            return false;
        queue.restart_blocked = true;
    }
    if (s3_images.required) {
        bare_serial("Fenix86: S3 VirGL live image recovery incomplete\n");
        return false;
    }
    bare_serial("Fenix86: S3 VirGL context unavailable, using CPU rendering\n");
    return true;
}
