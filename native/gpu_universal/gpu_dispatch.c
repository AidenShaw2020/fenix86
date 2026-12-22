/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gpu_dispatch.h"

static void g_zero(void *p, size_t n)
{
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0; i < n; ++i) b[i] = 0u;
}

static void g_copy(uint8_t *dst, const uint8_t *src, size_t n)
{
    for (size_t i = 0; i < n; ++i) dst[i] = src[i];
}

static bool run_tile(BareGpuContext *ctx, bool is_fill, uint32_t tw, uint32_t th, uint32_t bpp,
                     uint32_t src_pitch, uint32_t dst_pitch, uint32_t fill_color,
                     const uint8_t *src_ptr, uint8_t *dst_ptr)
{
    const uint32_t row_bytes = tw * bpp;
    const uint32_t tight = row_bytes * th;
    if (tight == 0u || tight > ctx->stage_bytes)
        return false;

    if (!is_fill) {
        for (uint32_t y = 0; y < th; ++y)
            g_copy(ctx->src_stage_cpu + (size_t)y * row_bytes, src_ptr + (size_t)y * src_pitch, row_bytes);
    }
    /* Seed destination staging with sentinel so we verify actual hardware write. */
    for (size_t i = 0; i < tight; ++i)
        ctx->dst_stage_cpu[i] = 0xa5u;

    if (ctx->next_fence == 0u)
        ctx->next_fence = 1u;
    const uint32_t fence = ctx->next_fence++;
    if (ctx->next_fence == 0u)
        ctx->next_fence = 1u;
    BareGpuRectOp op = {
        .width_px = tw, .height_px = th, .bpp = bpp,
        .src_pitch = row_bytes, .dst_pitch = row_bytes,
        .fill_color = fill_color,
        .src_gpu = ctx->src_stage_gpu, .dst_gpu = ctx->dst_stage_gpu,
        .fence_gpu = ctx->fence_gpu, .fence_value = fence,
        .is_fill = is_fill,
    };
    uint32_t cmd[256];
    const size_t n = bare_gpu_encode_rect(&ctx->profile, &op, cmd, 256u);
    if (!n)
        return false;
    if (!ctx->io.submit_and_wait(ctx->io.ctx, &ctx->profile, cmd, n, fence)) {
        ctx->state = BARE_GPU_STATE_QUARANTINED;
        return false;
    }
    for (uint32_t y = 0; y < th; ++y)
        g_copy(dst_ptr + (size_t)y * dst_pitch, ctx->dst_stage_cpu + (size_t)y * row_bytes, row_bytes);
    ctx->tiles_completed++;
    return true;
}

bool bare_gpu_ctx_init(BareGpuContext *ctx, uint16_t vendor_id, uint16_t device_id,
                       const BareGpuTransport *io, uint64_t epoch,
                       uint8_t *src_cpu, uint64_t src_gpu,
                       uint8_t *dst_cpu, uint64_t dst_gpu,
                       uint64_t fence_gpu, size_t stage_bytes)
{
    if (!ctx || !io || !io->submit_and_wait || !io->quiesce_for_s3 || !io->rearm_after_s3 ||
        !epoch || !src_cpu || !dst_cpu || src_cpu == dst_cpu || stage_bytes < 4096u)
        return false;

    g_zero(ctx, sizeof(*ctx));
    if (!bare_gpu_classify(vendor_id, device_id, &ctx->profile))
        return false;

    ctx->io = *io;
    ctx->epoch = epoch;
    ctx->next_fence = 1u;
    ctx->src_stage_cpu = src_cpu;
    ctx->src_stage_gpu = src_gpu;
    ctx->dst_stage_cpu = dst_cpu;
    ctx->dst_stage_gpu = dst_gpu;
    ctx->fence_gpu = fence_gpu;
    ctx->stage_bytes = stage_bytes;
    ctx->state = BARE_GPU_STATE_READY;

    /* Mandatory first-use private-surface copy self-test (4x2 XRGB8888 with sentinel padding). */
    uint8_t test_src[2 * 24];
    uint8_t test_dst[2 * 24];
    for (size_t i = 0; i < sizeof(test_dst); ++i) test_dst[i] = 0xeeu;
    for (uint32_t y = 0; y < 2u; ++y) {
        for (uint32_t x = 0; x < 16u; ++x)
            test_src[y * 24u + x] = (uint8_t)(0x10u + y * 16u + x);
        for (uint32_t p = 16u; p < 24u; ++p)
            test_src[y * 24u + p] = 0x55u;
    }
    if (!run_tile(ctx, false, 4u, 2u, 4u, 24u, 24u, 0u, test_src, test_dst)) {
        ctx->state = BARE_GPU_STATE_QUARANTINED;
        return false;
    }
    for (uint32_t y = 0; y < 2u; ++y) {
        for (uint32_t x = 0; x < 16u; ++x)
            if (test_dst[y * 24u + x] != test_src[y * 24u + x]) {
                ctx->state = BARE_GPU_STATE_QUARANTINED;
                return false;
            }
        for (uint32_t p = 16u; p < 24u; ++p)
            if (test_dst[y * 24u + p] != 0xeeu) {
                ctx->state = BARE_GPU_STATE_QUARANTINED;
                return false;
            }
    }
    ctx->self_test_passed = true;
    return true;
}

bool bare_gpu_ctx_rect_op(BareGpuContext *ctx, uint64_t live_epoch,
                          bool is_fill, uint32_t width_px, uint32_t height_px, uint32_t bpp,
                          uint32_t src_pitch, uint32_t dst_pitch, uint32_t fill_color,
                          const uint8_t *guest_src, uint8_t *guest_dst)
{
    if (!ctx || !guest_dst || (!is_fill && !guest_src))
        return false;
    if (ctx->state != BARE_GPU_STATE_READY || !ctx->self_test_passed)
        return false;
    if (live_epoch != ctx->epoch) {
        ctx->state = BARE_GPU_STATE_QUARANTINED;
        return false;
    }
    if (is_fill && !(ctx->profile.caps & BARE_GPU_CAP_RECT_FILL))
        return false;
    if (!width_px || !height_px || (bpp != 2u && bpp != 4u))
        return false;
    if (dst_pitch < width_px * bpp || (!is_fill && src_pitch < width_px * bpp))
        return false;

    /* Tile cleanly into <= 16x16 (XRGB8888) or <= 32x16 (RGB565) chunks (<= 1024 B each <= 4096 B). */
    const uint32_t max_tw = (bpp == 4u) ? 16u : 32u;
    const uint32_t max_th = 16u;
    for (uint32_t ty = 0; ty < height_px; ty += max_th) {
        const uint32_t th = (height_px - ty < max_th) ? (height_px - ty) : max_th;
        for (uint32_t tx = 0; tx < width_px; tx += max_tw) {
            const uint32_t tw = (width_px - tx < max_tw) ? (width_px - tx) : max_tw;
            const uint8_t *sp = is_fill ? NULL : (guest_src + (size_t)ty * src_pitch + (size_t)tx * bpp);
            uint8_t *dp = guest_dst + (size_t)ty * dst_pitch + (size_t)tx * bpp;
            if (!run_tile(ctx, is_fill, tw, th, bpp, src_pitch, dst_pitch, fill_color, sp, dp))
                return false;
        }
    }
    ctx->ops_completed++;
    return true;
}

bool bare_gpu_ctx_s3_suspend(BareGpuContext *ctx)
{
    if (!ctx || ctx->state != BARE_GPU_STATE_READY)
        return false;
    if (!ctx->io.quiesce_for_s3(ctx->io.ctx, &ctx->profile)) {
        ctx->state = BARE_GPU_STATE_QUARANTINED;
        return false;
    }
    ctx->state = BARE_GPU_STATE_SUSPENDED;
    return true;
}

bool bare_gpu_ctx_s3_resume(BareGpuContext *ctx, uint64_t new_epoch)
{
    if (!ctx || ctx->state != BARE_GPU_STATE_SUSPENDED || !new_epoch || new_epoch <= ctx->epoch)
        return false;
    if (!ctx->io.rearm_after_s3(ctx->io.ctx, &ctx->profile, new_epoch)) {
        ctx->state = BARE_GPU_STATE_QUARANTINED;
        return false;
    }
    ctx->epoch = new_epoch;
    ctx->state = BARE_GPU_STATE_READY;
    ctx->s3_cycles++;
    return true;
}
