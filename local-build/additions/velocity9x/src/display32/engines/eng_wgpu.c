/*
 * The wyseDOS render channel for V9XHAL.DLL (include\velocity9x\
 * wyse_wgpu.h): an Intel Gen8 3D engine lent to the guest beside the QEMU
 * std-vga, Phase G0 of docs\plans\wyse-wgpu-gen8.md.
 *
 * The 16-bit side mapped the channel's register page and its aperture
 * (V9XWGPUOPEN, src\chipsets\generic\vbe\vbe_hw16.c) and published them as
 * the control window and the ring. A submission is a descriptor in the
 * aperture's status page and one register write; the monitor runs the batch
 * on the GPU's render ring and writes the descriptor's fence value to
 * aperture offset V9X_WGPU_AP_FENCE when it is done. Submissions complete in
 * order, so "everything submitted is done" is the fence equal to the last
 * value sent, which lives beside it in the aperture. Queue and clean-texture
 * metadata are WB DLL statics, shared by every DirectDraw process; HAL calls
 * are serialised by the Win16 lock, as eng_hsw.c relies on.
 *
 * DirectDraw blits are declined: a Gen8 render ring takes no XY_* blitter
 * commands, and fills and copies drawn through the 3D pipeline come with the
 * Gen8 state builders (Phase G2). Until then this engine proves the path:
 * the first validation of a session submits one MI_STORE_DATA_IMM and checks
 * the dword landed, and records the outcome in the status page, where the
 * monitor's `wgpu dump` reads it.
 *
 * A timeout gives the engine up for the session, as every engine here does;
 * the monitor resets a hung GPU on its own and writes the owed fence, so a
 * wait does not hang the guest.
 */
#include "ddhal_internal.h"
#include "velocity9x/wyse_wgpu.h"
#include "velocity9x/wgpu_dirty.h"
#include "velocity9x/wgpu_chain.h"
#include "velocity9x/wgpu_texture_clean.h"
#include "velocity9x/wgpu_access.h"

/* Aperture reads are uncached, a fraction of a microsecond each. Enough for
 * any batch this HAL sends; the monitor gives a stuck one three seconds
 * before it resets the engine and writes the fence anyway. */
#define V9X_WGPU_WAIT_SPINS 0x01000000ul

/* Fault-trace tag: "WGPU". */
#define V9X_WGPU_FAULT_TAG 0x55504757ul

/* MI_STORE_DATA_IMM through the global GTT, one dword (Gen8 Vol 2a:
 * opcode 20h, bit 22 Use Global GTT, length 2), and MI_BATCH_BUFFER_END. */
#define V9X_WGPU_MI_STORE_DATA_IMM_GGTT 0x10400002ul
#define V9X_WGPU_MI_BATCH_BUFFER_END    0x05000000ul

/* What the smoke test writes, and what it records. */
#define V9X_WGPU_SMOKE_VALUE 0x5eed0000ul
#define V9X_WGPU_SMOKE_PASS  0x53534150ul   /* 'PASS' */
#define V9X_WGPU_SMOKE_FAIL  0x4c494146ul   /* 'FAIL' */

static int v9x_wgpu_wait_idle(int wait);
static int v9x_wgpu_flush_draws(void);
static DWORD v9x_wgpu_pending_count;
static DWORD v9x_wgpu_pending_classification;
static DWORD v9x_wgpu_features;
static int v9x_wgpu_features_known;
static DWORD v9x_wgpu_draw_cursor;
static DWORD v9x_wgpu_pending_batch[V9X_WGPU_DRAW_QUEUE];
static DWORD v9x_wgpu_pending_bytes[V9X_WGPU_DRAW_QUEUE];
static struct v9x_wgpu_texture_clean v9x_wgpu_clean_textures;

static int v9x_wgpu_ready(void)
{
    return v9x_hal != 0 &&
        (v9x_hal->fb.flags & V9X_DD_FB_VALID) != 0ul &&
        (v9x_hal->engine.flags & V9X_DD_ENGINE_VALID) != 0ul &&
        v9x_hal->engine.engine_type == V9X_DD_ENGINE_TYPE_WYSE_GEN8 &&
        v9x_hal->engine.control_linear_base != 0ul &&
        v9x_hal->engine.ring_linear_base != 0ul &&
        v9x_hal->engine.ring_bytes >= V9X_WGPU_APERTURE_MIN;
}

static DWORD v9x_wgpu_read32(DWORD offset)
{
    return *(volatile DWORD *)(v9x_hal->engine.control_linear_base + offset);
}

static void v9x_wgpu_write32(DWORD offset, DWORD value)
{
    *(volatile DWORD *)(v9x_hal->engine.control_linear_base + offset) = value;
}

/* A dword of the aperture, by byte offset. */
static volatile DWORD *v9x_wgpu_ap(DWORD offset)
{
    return (volatile DWORD *)(v9x_hal->engine.ring_linear_base + offset);
}

/* CLFLUSH, and MFENCE to order the flushes before what follows. Native
 * instructions on the Wyse's Atom; the guest's CPUID names a Pentium, but
 * nothing here runs on one (the channel exists only under wyseDOS). */
static void v9x_wgpu_clflush(const volatile void *line);
#pragma aux v9x_wgpu_clflush = 0x0f 0xae 0x38 parm [eax] modify exact [];
static void v9x_wgpu_mfence(void);
#pragma aux v9x_wgpu_mfence = 0x0f 0xae 0xf0 modify exact [];
static DWORD v9x_wgpu_clock(void);
#pragma aux v9x_wgpu_clock = "rdtsc" "shrd eax,edx,10" value [eax] modify exact [eax edx];

/* Inclusive callback time in WB shared DLL data, never a WC store per poll.
 * Publish only at a successful Flip: header then 52 (count,ticks) pairs.
 * Nested callbacks of distinct IDs are inclusive; totals must not be added.
 * A same-ID reentry is counted once at its outermost level. */
static DWORD v9x_wgpu_cb_start[V9X_DD_TRACE_ID_COUNT];
static DWORD v9x_wgpu_cb_depth[V9X_DD_TRACE_ID_COUNT];
static DWORD v9x_wgpu_cb_count[V9X_DD_TRACE_ID_COUNT];
static DWORD v9x_wgpu_cb_ticks[V9X_DD_TRACE_ID_COUNT];
static DWORD v9x_wgpu_gen8_perf[21];
static DWORD v9x_wgpu_gen8_diag[28];
DWORD *v9x_wgpu_diag(void)
{
    return v9x_wgpu_gen8_diag;
}
DWORD *v9x_wgpu_perf(void)
{
    return v9x_wgpu_gen8_perf;
}
void v9x_wgpu_callback_enter(WORD id)
{
    if (id >= V9X_DD_TRACE_ID_COUNT || !v9x_wgpu_ready()) return;
    if (v9x_wgpu_cb_depth[id]++ == 0ul)
        v9x_wgpu_cb_start[id] = v9x_wgpu_clock();
}

void v9x_wgpu_callback_exit(WORD id, DWORD result)
{
    volatile DWORD *out;
    DWORD index;
    if (id >= V9X_DD_TRACE_ID_COUNT || !v9x_wgpu_ready() ||
        v9x_wgpu_cb_depth[id] == 0ul) return;
    if (--v9x_wgpu_cb_depth[id] != 0ul) return;
    v9x_wgpu_cb_ticks[id] += v9x_wgpu_clock() - v9x_wgpu_cb_start[id];
    ++v9x_wgpu_cb_count[id];
    if (id != V9X_TRACE_FLIP || result != V9X_DD_OK) return;
    out = v9x_wgpu_ap(V9X_WGPU_AP_CALLBACK_PERF);
    out[0] = 0x31424356ul; /* VCB1 */
    out[1] = V9X_DD_TRACE_ID_COUNT;
    out[2] = v9x_wgpu_clock();
    for (index = 0ul; index < V9X_DD_TRACE_ID_COUNT; ++index) {
        out[4ul + index * 2ul] = v9x_wgpu_cb_count[index];
        out[5ul + index * 2ul] = v9x_wgpu_cb_ticks[index];
    }
    out[3] = out[2];
    /* Keep per-draw RMW counters in WB RAM; one bounded publication per
     * accepted Flip avoids uncached/WC reads perturbing the hot path. */
    out = v9x_wgpu_ap(V9X_WGPU_AP_GEN8_PERF);
    for (index = 0ul; index < 21ul; ++index)
        out[index] = v9x_wgpu_gen8_perf[index];
    out[21] = v9x_hal->d3d_diagnostics.flip_handled;
    out[22] = GetTickCount();
    out = v9x_wgpu_ap(V9X_WGPU_AP_GEN8_DIAG);
    for (index = 0ul; index < 28ul; ++index) {
        out[index] = v9x_wgpu_gen8_diag[index];
    }
}

/* Write back and invalidate framebuffer bytes [start, end). */
void v9x_wgpu_flush_fb(DWORD start, DWORD end)
{
    DWORD at;
    DWORD started;
    volatile DWORD *perf;

    if (v9x_hal == 0 || v9x_hal->fb.linear_base == 0ul || end <= start) {
        return;
    }
    if (end > v9x_hal->fb.vram_bytes) {
        end = v9x_hal->fb.vram_bytes;
    }
    perf = v9x_wgpu_perf();
    started = v9x_wgpu_clock();
    ++perf[16];
    perf[17] += ((end + 63ul) >> 6) - (start >> 6);
    for (at = start & ~63ul; at < end; at += 64ul) {
        v9x_wgpu_clflush((const volatile void *)(v9x_hal->fb.linear_base +
                                                 at));
    }
    v9x_wgpu_mfence();
    perf[18] += v9x_wgpu_clock() - started;
}

void v9x_wgpu_flush_texture(DWORD start, DWORD end)
{
    if (v9x_wgpu_texture_clean_prepare(&v9x_wgpu_clean_textures, start, end))
        v9x_wgpu_flush_fb(start, end);
}

/* Keep color and depth separate; their enclosing interval may span most
 * of VRAM even when a draw touched only a few rows of either surface. */
void v9x_wgpu_note_written(DWORD start, DWORD end)
{
    volatile DWORD *shared = v9x_wgpu_ap(V9X_WGPU_AP_DIRTY_START);
    v9x_u32 ranges[4];
    unsigned int i;

    if (end <= start) {
        return;
    }
    for (i = 0u; i < 4u; ++i) {
        ranges[i] = shared[i];
    }
    v9x_wgpu_dirty_add(ranges, start, end);
    for (i = 0u; i < 4u; ++i) {
        shared[i] = ranges[i];
    }
}

/* Once idle: make the CPU see every range the GPU wrote. */
static void v9x_wgpu_flush_written(void)
{
    volatile DWORD *shared = v9x_wgpu_ap(V9X_WGPU_AP_DIRTY_START);
    unsigned int i;
    v9x_u32 actions = v9x_wgpu_access_actions(
        *v9x_wgpu_ap(V9X_WGPU_AP_GPU_ONLY_WAIT));

    if ((actions & V9X_WGPU_ACCESS_FORGET_CLEAN) != 0ul) {
        *v9x_wgpu_ap(V9X_WGPU_AP_CLEAN_START) = 0ul;
        *v9x_wgpu_ap(V9X_WGPU_AP_CLEAN_END) = 0ul;
        v9x_wgpu_texture_clean_reset(&v9x_wgpu_clean_textures);
    }
    if ((actions & V9X_WGPU_ACCESS_INVALIDATE) == 0ul) {
        return;
    }
    for (i = 0u; i < 4u; i += 2u) {
        if (shared[i + 1u] != 0ul) {
            v9x_wgpu_flush_fb(shared[i], shared[i + 1u]);
            shared[i] = 0ul;
            shared[i + 1u] = 0ul;
        }
    }
}

/* The fault record (wyse_wgpu.h), then the trace flush every engine does. */
static void v9x_wgpu_fault(DWORD kind, DWORD extra)
{
    volatile DWORD *record = v9x_wgpu_ap(V9X_WGPU_AP_FAULT);

    record[0] = kind;
    record[1] = *v9x_wgpu_ap(V9X_WGPU_AP_FENCE);
    record[2] = *v9x_wgpu_ap(V9X_WGPU_AP_SENT);
    record[3] = extra;
    v9x_trace_flush_fault(V9X_WGPU_FAULT_TAG, kind << 24 | (extra & 0xfffffful));
}

static int v9x_wgpu_idle_now(void)
{
    return *v9x_wgpu_ap(V9X_WGPU_AP_FENCE) == *v9x_wgpu_ap(V9X_WGPU_AP_SENT);
}

/*
 * Queue the batch at aperture offset batch (bytes long, ending in
 * MI_BATCH_BUFFER_END) and return the fence value it will write, or 0 when
 * the monitor refused it. The descriptor slot is reused: the monitor reads
 * it during the SUBMIT write itself.
 */
DWORD v9x_wgpu_submit(DWORD batch, DWORD bytes, DWORD classification)
{
    volatile DWORD *descriptor = v9x_wgpu_ap(V9X_WGPU_AP_DESCRIPTOR);
    volatile DWORD *sent = v9x_wgpu_ap(V9X_WGPU_AP_SENT);
    DWORD fence;

    if (classification != 0ul && !v9x_wgpu_features_known) {
        v9x_wgpu_features = v9x_wgpu_read32(V9X_WGPU_REG_FEATURES);
        v9x_wgpu_features_known = 1;
    }
    fence = *sent + 1ul;
    if (fence == 0ul) {
        fence = 1ul;
    }
    descriptor[V9X_WGPU_DESC_BATCH] = batch;
    descriptor[V9X_WGPU_DESC_BYTES] = bytes;
    descriptor[V9X_WGPU_DESC_FENCE] = fence;
    descriptor[V9X_WGPU_DESC_FLAGS] = classification & v9x_wgpu_features &
        V9X_WGPU_FLAG_USER_3D;
    /* The batch and the descriptor out of the write-combining buffers
     * before the register write makes the monitor read them. */
    v9x_wc_drain();
    v9x_wgpu_write32(V9X_WGPU_REG_SUBMIT, V9X_WGPU_AP_DESCRIPTOR);
    if (v9x_wgpu_read32(V9X_WGPU_REG_SUBMIT) != V9X_WGPU_SUBMIT_OK) {
        return 0ul;
    }
    *sent = fence;
    v9x_present_note_submission();
    return fence;
}

/* Sixteen immutable 256-KiB slots occupy [1 MiB,5 MiB). Eight draws form
 * one submission; CPU construction of later groups overlaps earlier GPU
 * groups. CPU-visible accesses and arena wrap drain all submitted work. */
static int v9x_wgpu_flush_draws(void)
{
    DWORD i, end, tail[16], first, bytes;
    volatile DWORD *at;
    if (v9x_wgpu_pending_count == 0ul) return 1;
    first = v9x_wgpu_pending_batch[0];
    bytes = v9x_wgpu_pending_bytes[0];
    for (i = 0ul; i + 1ul < v9x_wgpu_pending_count; ++i) {
        at = v9x_wgpu_ap(v9x_wgpu_pending_batch[i]);
        end = v9x_wgpu_pending_bytes[i] / 4ul;
        if (end == 0ul) return 0;
        if (at[end - 1ul] == 0ul) --end; /* optional qword padding */
        if (end == 0ul || at[end - 1ul] != V9X_WGPU_MI_BATCH_BUFFER_END ||
            (end + 15ul) * 4ul > 0x4000ul) return 0;
        v9x_wgpu_chain_tail(tail, v9x_hal->engine.reserve_offset +
                            v9x_wgpu_pending_batch[i + 1ul]);
        for (bytes = 0ul; bytes < 16ul; ++bytes)
            at[end - 1ul + bytes] = tail[bytes];
    }
    bytes = v9x_wgpu_pending_bytes[0];
    if (v9x_wgpu_submit(first, bytes, v9x_wgpu_pending_classification) == 0ul) return 0;
    v9x_wgpu_pending_count = 0ul;
    v9x_wgpu_pending_classification = 0ul;
    return 1;
}

int v9x_wgpu_prepare_draw(void)
{
    DWORD old_flag;
    int ready;
    if (v9x_wgpu_pending_count == V9X_WGPU_DRAW_QUEUE &&
        !v9x_wgpu_flush_draws()) return 0;
    if (v9x_wgpu_draw_cursor != 0ul) return 1;
    old_flag = *v9x_wgpu_ap(V9X_WGPU_AP_GPU_ONLY_WAIT);
    *v9x_wgpu_ap(V9X_WGPU_AP_GPU_ONLY_WAIT) = 1ul;
    ready = v9x_wgpu_wait_idle(1);
    *v9x_wgpu_ap(V9X_WGPU_AP_GPU_ONLY_WAIT) = old_flag;
    return ready;
}

DWORD v9x_wgpu_draw_slot(void)
{
    return V9X_WGPU_DRAW_FIRST + v9x_wgpu_draw_cursor * V9X_WGPU_DRAW_BYTES;
}

int v9x_wgpu_queue_draw(DWORD batch, DWORD bytes, DWORD classification)
{
    if (v9x_wgpu_pending_count >= V9X_WGPU_DRAW_QUEUE || batch != v9x_wgpu_draw_slot() ||
        bytes < 8ul || bytes > 0x3fc0ul) return 0;
    v9x_wgpu_pending_batch[v9x_wgpu_pending_count] = batch;
    v9x_wgpu_pending_classification |= classification;
    v9x_wgpu_pending_bytes[v9x_wgpu_pending_count++] = bytes;
    v9x_wgpu_draw_cursor = (v9x_wgpu_draw_cursor + 1ul) % V9X_WGPU_DRAW_SLOTS;
    return 1;
}

/* Wait for the fence to reach value; 0 on timeout. */
static int v9x_wgpu_wait_fence(DWORD value)
{
    DWORD spins;
    DWORD started;
    volatile DWORD *perf;

    perf = v9x_wgpu_perf();
    started = v9x_wgpu_clock();
    ++perf[19];

    for (spins = 0ul; spins < V9X_WGPU_WAIT_SPINS; ++spins) {
        if (*v9x_wgpu_ap(V9X_WGPU_AP_FENCE) == value) {
            perf[20] += v9x_wgpu_clock() - started;
            return 1;
        }
    }
    return 0;
}

/*
 * One MI_STORE_DATA_IMM into the status page, and the check that it landed:
 * the HAL can reach the channel, the monitor runs what it is given, and the
 * fence and the GPU's write are both visible here. The outcome stays in the
 * status page for the monitor to read.
 */
static int v9x_wgpu_smoke(void)
{
    volatile DWORD *batch = v9x_wgpu_ap(V9X_WGPU_AP_SMOKE_BATCH);
    volatile DWORD *target = v9x_wgpu_ap(V9X_WGPU_AP_SMOKE);
    DWORD value;
    DWORD fence;

    value = V9X_WGPU_SMOKE_VALUE | (*v9x_wgpu_ap(V9X_WGPU_AP_SENT) & 0xfffful);
    target[0] = 0ul;
    target[1] = 0ul;
    batch[0] = V9X_WGPU_MI_STORE_DATA_IMM_GGTT;
    batch[1] = v9x_hal->engine.reserve_offset + V9X_WGPU_AP_SMOKE;
    batch[2] = 0ul;
    batch[3] = value;
    batch[4] = V9X_WGPU_MI_BATCH_BUFFER_END;
    batch[5] = 0ul;
    fence = v9x_wgpu_submit(V9X_WGPU_AP_SMOKE_BATCH, 24ul, 0ul);
    if (fence == 0ul) {
        target[1] = V9X_WGPU_SMOKE_FAIL;
        v9x_wgpu_fault(V9X_WGPU_FAULT_SMOKE_SUBMIT,
                       v9x_wgpu_read32(V9X_WGPU_REG_SUBMIT));
        return 0;
    }
    if (!v9x_wgpu_wait_fence(fence)) {
        target[1] = V9X_WGPU_SMOKE_FAIL;
        v9x_wgpu_fault(V9X_WGPU_FAULT_SMOKE_FENCE,
                       v9x_wgpu_read32(V9X_WGPU_REG_STATUS));
        return 0;
    }
    if (target[0] != value) {
        target[1] = V9X_WGPU_SMOKE_FAIL;
        v9x_wgpu_fault(V9X_WGPU_FAULT_SMOKE_VALUE, target[0]);
        return 0;
    }
    target[1] = V9X_WGPU_SMOKE_PASS;
    return 1;
}

static int v9x_wgpu_validate(void)
{
    DWORD status;

    if (!v9x_wgpu_ready()) {
        return 0;
    }
    if ((v9x_hal->engine.flags & V9X_DD_ENGINE_STATUS_VALIDATED) != 0ul) {
        return 1;
    }
    if (v9x_hal->engine.reserve_offset == 0ul ||
        v9x_wgpu_read32(V9X_WGPU_REG_MAGIC) != V9X_WGPU_MAGIC) {
        return 0;
    }
    status = v9x_wgpu_read32(V9X_WGPU_REG_STATUS);
    if ((status & V9X_WGPU_STATUS_READY) == 0ul) {
        return 0;
    }
    if ((status & V9X_WGPU_STATUS_ERROR) != 0ul) {
        v9x_wgpu_write32(V9X_WGPU_REG_ERROR_ACK, 1ul);
    }
    /* Every process names the same offset, so this is idempotent. A fence
     * left behind by an earlier boot's driver, or by a reset, is taken as
     * the starting point rather than waited for. */
    v9x_wgpu_write32(V9X_WGPU_REG_FENCE_OFFSET, V9X_WGPU_AP_FENCE);
    *v9x_wgpu_ap(V9X_WGPU_AP_LFB_GFX) = v9x_wgpu_read32(V9X_WGPU_REG_LFB_GFX);
    v9x_wgpu_pending_count = v9x_wgpu_draw_cursor = 0ul;
    v9x_wgpu_pending_classification = 0ul;
    v9x_d3d_gen8_reset_kernel_keys();
    v9x_wgpu_texture_clean_reset(&v9x_wgpu_clean_textures);
    *v9x_wgpu_ap(V9X_WGPU_AP_DIRTY_START) = 0ul;
    *v9x_wgpu_ap(V9X_WGPU_AP_DIRTY_END) = 0ul;
    *v9x_wgpu_ap(V9X_WGPU_AP_DIRTY_SECOND_START) = 0ul;
    *v9x_wgpu_ap(V9X_WGPU_AP_DIRTY_SECOND_END) = 0ul;
    *v9x_wgpu_ap(V9X_WGPU_AP_GPU_ONLY_WAIT) = 0ul;
    *v9x_wgpu_ap(V9X_WGPU_AP_CLEAN_START) = 0ul;
    *v9x_wgpu_ap(V9X_WGPU_AP_CLEAN_END) = 0ul;
    if (!v9x_wgpu_idle_now() &&
        !v9x_wgpu_wait_fence(*v9x_wgpu_ap(V9X_WGPU_AP_SENT))) {
        *v9x_wgpu_ap(V9X_WGPU_AP_SENT) = *v9x_wgpu_ap(V9X_WGPU_AP_FENCE);
    }
    if (!v9x_wgpu_smoke()) {
        ++v9x_hal->engine.idle_timeouts;
        v9x_hal->engine.flags &= ~V9X_DD_ENGINE_VALID;
        return 0;
    }
    v9x_hal->engine.flags |= V9X_DD_ENGINE_STATUS_VALIDATED;
    return 1;
}

/* For d3d\d3d_gen8.c: everything submitted is done, waiting up to the
 * bounded spin; 0 on timeout, when the engine is given up as in
 * v9x_wgpu_wait_idle. */
int v9x_wgpu_idle(void)
{
    return v9x_wgpu_wait_idle(1);
}

/* Internal backend glue: presentation reads pixels without granting CPU
 * writers access. Restore the caller's scope even on a bounded timeout. */
int v9x_wgpu_present_idle(int wait)
{
    DWORD old_flag = *v9x_wgpu_ap(V9X_WGPU_AP_GPU_ONLY_WAIT);
    int ready;

    *v9x_wgpu_ap(V9X_WGPU_AP_GPU_ONLY_WAIT) = V9X_WGPU_ACCESS_SCANOUT;
    ready = v9x_wgpu_wait_idle(wait);
    *v9x_wgpu_ap(V9X_WGPU_AP_GPU_ONLY_WAIT) = old_flag;
    return ready;
}

static int v9x_wgpu_validated(void)
{
    return v9x_wgpu_ready() &&
        (v9x_hal->engine.flags & V9X_DD_ENGINE_STATUS_VALIDATED) != 0ul;
}

static int v9x_wgpu_wait_idle(int wait)
{
    if (!v9x_wgpu_validate()) {
        return 0;
    }
    if (!v9x_wgpu_flush_draws()) return 0;
    if (!(wait && v9x_fault_injected())) {
        if (v9x_wgpu_idle_now()) {
            v9x_wgpu_draw_cursor = 0ul;
            v9x_wgpu_flush_written();
            return 1;
        }
        if (!wait) {
            return 0;
        }
        if (v9x_wgpu_wait_fence(*v9x_wgpu_ap(V9X_WGPU_AP_SENT))) {
            v9x_wgpu_draw_cursor = 0ul;
            v9x_wgpu_flush_written();
            return 1;
        }
    }
    if (v9x_hal->engine.idle_timeouts++ == 0ul) {
        v9x_wgpu_fault(V9X_WGPU_FAULT_IDLE,
                       v9x_wgpu_read32(V9X_WGPU_REG_STATUS));
    }
    v9x_hal->engine.flags &= ~V9X_DD_ENGINE_VALID;
    return 0;
}

static int v9x_wgpu_can_blt(void)
{
    return v9x_wgpu_wait_idle(0);
}

/* Gen8 fills colour and tiled Z with two triangles; copies retain the CPU
 * fallback. The render engine owns cache maintenance for these fills. */
static int v9x_wgpu_fill(V9X_DDHAL_BLTDATA *data, DWORD offset,
                         DWORD bytes_per_pixel, int wait)
{
    (void)offset;
    if (data != 0 && data->lpDDDestSurface != 0 &&
        (data->lpDDDestSurface->ddsCaps & V9X_DDSCAPS_ZBUFFER) != 0ul) {
        if (bytes_per_pixel != 2ul) {
            return V9X_BLT_DECLINED;
        }
        return v9x_d3d_gen8_depth_fill(data->lpDDDestSurface, data->rDest,
                                       data->bltFX.dwFillColor, wait);
    }
    if (data != 0) {
        return v9x_d3d_gen8_color_fill(data->lpDDDestSurface, data->rDest,
                                      data->bltFX.dwFillColor,
                                      bytes_per_pixel, wait);
    }
    return V9X_BLT_DECLINED;
}

static int v9x_wgpu_copy(V9X_DDHAL_BLTDATA *data, DWORD source_offset,
                         DWORD destination_offset, DWORD bytes_per_pixel,
                         int wait)
{
    (void)data;
    (void)source_offset;
    (void)destination_offset;
    (void)bytes_per_pixel;
    (void)wait;
    return V9X_BLT_DECLINED;
}

const V9X_ENGINE32_OPS v9x_engine32_wgpu = {
    v9x_wgpu_ready,
    v9x_wgpu_validate,
    v9x_wgpu_validated,
    v9x_wgpu_can_blt,
    v9x_wgpu_wait_idle,
    v9x_wgpu_fill,
    v9x_wgpu_copy
};
