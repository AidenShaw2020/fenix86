/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gpu_arch.h"

/* NVIDIA Copy Engine method stream across Tesla (50B5 / NV506F) .. Blackwell (C9B5 / C96F). */
static uint32_t nv50_inc_method(unsigned subch, unsigned method, unsigned count)
{
    /* NV506F / BEGIN_NV04 incrementing method header (Mesa nv50_winsys.h):
     *   [31:29]=0 (INC), [28:18]=count, [15:13]=subch, [12:2]=byte method offset */
    return ((count & 0x7ffu) << 18) | ((subch & 7u) << 13) | (method & 0x1ffcu);
}

static uint32_t nv_inc_method(unsigned subch, unsigned method, unsigned count)
{
    return (1u << 29) | ((count & 0x1fffu) << 16) | ((subch & 7u) << 13) | ((method >> 2) & 0xfffu);
}

size_t bare_gpu_nvidia_encode_rect(const BareGpuProfile *prof, const BareGpuRectOp *op,
                                   uint32_t *out, size_t max_dwords)
{
    if (!prof || prof->vendor != BARE_GPU_VENDOR_NVIDIA || !op || !out)
        return 0;
    if (op->width_px == 0u || op->height_px == 0u || (op->bpp != 2u && op->bpp != 4u))
        return 0;
    const uint64_t row_bytes64 = (uint64_t)op->width_px * op->bpp;
    if (row_bytes64 == 0ull || row_bytes64 > 0x7fffffffu)
        return 0;
    const uint32_t row_bytes = (uint32_t)row_bytes64;
    if (op->dst_pitch < row_bytes || op->dst_pitch > 0x7fffffffu)
        return 0;
    if (!op->is_fill && (op->src_pitch < row_bytes || op->src_pitch > 0x7fffffffu))
        return 0;
    if (op->is_fill && (op->dst_gpu & (uint64_t)(op->bpp - 1u)) != 0ull)
        return 0;
    size_t n = 0;

    if (prof->arch == BARE_GPU_NV_TESLA) {
        if (op->is_fill) {
            /* P238e: NVIDIA Tesla HW 2D Solid Fill via NV50_TWOD (class 0x502D, registered across all
             * Tesla GPUs G80/G84/G92/G98/GT200/GT215 in Linux v6.14 nvkm/engine/gr/{nv50,g84,gt200,gt215}.c
             * and NVIDIA open-gpu-doc classes/twod/cl502d.h).
             * Linear PITCH surface, SRCCOPY, RENDER_SOLID_PRIM_MODE=RECTS, 40-bit VA, 16-bit XY bounds. */
            if (op->width_px > 65535u || op->height_px > 65535u)
                return 0;
            const uint64_t dst_span = (uint64_t)(op->height_px - 1u) * (uint64_t)op->dst_pitch + row_bytes64;
            if (op->dst_gpu > ~0ull - dst_span)
                return 0;
            const uint64_t dst_end = op->dst_gpu + dst_span;
            if (((dst_end - 1ull) >> 40) != 0ull || (op->fence_gpu >> 40) != 0ull)
                return 0;
            if (max_dwords < 36u)
                return 0;
            const uint32_t fmt = (op->bpp == 2u) ? 0x000000E8u /* R5G6B5 */ : 0x000000CFu /* A8R8G8B8 */;
            const uint32_t col = (op->bpp == 2u) ? (op->fill_color & 0xffffu) : op->fill_color;

            out[n++] = nv50_inc_method(4u, 0x0000u, 1u); /* NV502D_SET_OBJECT */
            out[n++] = 0x502Du;
            out[n++] = nv50_inc_method(4u, 0x0060u, 1u); /* NV506F_SET_CONTEXT_DMA_SEMAPHORE */
            out[n++] = 0xfeed0000u;
            out[n++] = nv50_inc_method(4u, 0x0180u, 2u); /* SET_CONTEXT_DMA_NOTIFY, SET_DST_CONTEXT_DMA */
            out[n++] = 0xfeed0001u;
            out[n++] = 0xfeed0000u;
            out[n++] = nv50_inc_method(4u, 0x0200u, 2u); /* SET_DST_FORMAT, SET_DST_MEMORY_LAYOUT=PITCH(1) */
            out[n++] = fmt;
            out[n++] = 1u;
            out[n++] = nv50_inc_method(4u, 0x0214u, 5u); /* PITCH, WIDTH, HEIGHT, OFFSET_UPPER, OFFSET_LOWER */
            out[n++] = op->dst_pitch;
            out[n++] = op->width_px;
            out[n++] = op->height_px;
            out[n++] = (uint32_t)(op->dst_gpu >> 32) & 0xffu;
            out[n++] = (uint32_t)op->dst_gpu;
            out[n++] = nv50_inc_method(4u, 0x0290u, 1u); /* SET_CLIP_ENABLE = FALSE */
            out[n++] = 0u;
            out[n++] = nv50_inc_method(4u, 0x029cu, 1u); /* SET_COLOR_KEY_ENABLE = FALSE */
            out[n++] = 0u;
            out[n++] = nv50_inc_method(4u, 0x02acu, 1u); /* SET_OPERATION = SRCCOPY(3) */
            out[n++] = 3u;
            out[n++] = nv50_inc_method(4u, 0x0580u, 3u); /* RENDER_SOLID_PRIM_MODE=RECTS(4), COLOR_FORMAT, COLOR */
            out[n++] = 4u;
            out[n++] = fmt;
            out[n++] = col;
            out[n++] = nv50_inc_method(4u, 0x0600u, 4u); /* POINT_SET_X(0), POINT_Y(0), SET_X(1), POINT_Y(1) */
            out[n++] = 0u;
            out[n++] = 0u;
            out[n++] = op->width_px;
            out[n++] = op->height_px;
            out[n++] = nv50_inc_method(4u, 0x0010u, 4u); /* NV506F SEMAPHORE_A/B/C/D */
            out[n++] = (uint32_t)(op->fence_gpu >> 32) & 0xffu;
            out[n++] = (uint32_t)op->fence_gpu;
            out[n++] = op->fence_value;
            out[n++] = 0x00000002u; /* OPERATION_RELEASE */
            return n;
        }
        /* P225c: NVIDIA Tesla COPY (G80/G84/G92/G98/GT200/GT215, class 0x5039 NV50_MEMORY_TO_MEMORY_FORMAT):
         * Per NVIDIA open-gpu-doc cl5039.h & Linux drivers/gpu/drm/nouveau/nouveau_bo5039.c + nv84_fence.c.
         * Tesla VA is 40-bit; LINE_LENGTH_IN <= 0x3fffff; LINE_COUNT <= 2047 (split tall copies into <=2047-line chunks). */
        if (row_bytes > 0x3fffffu)
            return 0;
        const uint64_t src_span = (uint64_t)(op->height_px - 1u) * (uint64_t)op->src_pitch + row_bytes64;
        const uint64_t dst_span = (uint64_t)(op->height_px - 1u) * (uint64_t)op->dst_pitch + row_bytes64;
        if (op->src_gpu > ~0ull - src_span || op->dst_gpu > ~0ull - dst_span)
            return 0;
        const uint64_t src_end = op->src_gpu + src_span;
        const uint64_t dst_end = op->dst_gpu + dst_span;
        if (((src_end - 1ull) >> 40) != 0ull || ((dst_end - 1ull) >> 40) != 0ull || (op->fence_gpu >> 40) != 0ull)
            return 0;
        const uint32_t chunks = (op->height_px + 2046u) / 2047u;
        const size_t needed = 12u + (size_t)chunks * 12u + 5u;
        if (max_dwords < needed)
            return 0;

        /* Subchannel 4 bind + DMA object binds (re-emitted so S3 resume cleanly rebinds subchannel & DMA objects). */
        out[n++] = nv50_inc_method(4u, 0x0000u, 1u); /* NV5039_SET_OBJECT */
        out[n++] = 0x5039u;
        out[n++] = nv50_inc_method(4u, 0x0060u, 1u); /* NV506F_SET_CONTEXT_DMA_SEMAPHORE */
        out[n++] = 0xfeed0000u;
        out[n++] = nv50_inc_method(4u, 0x0180u, 3u); /* SET_CONTEXT_DMA_NOTIFY, BUFFER_IN, BUFFER_OUT */
        out[n++] = 0xfeed0001u;
        out[n++] = 0xfeed0000u;
        out[n++] = 0xfeed0000u;
        out[n++] = nv50_inc_method(4u, 0x0200u, 1u); /* NV5039_LINEAR_IN = 1 */
        out[n++] = 1u;
        out[n++] = nv50_inc_method(4u, 0x021cu, 1u); /* NV5039_LINEAR_OUT = 1 */
        out[n++] = 1u;

        for (uint32_t y_done = 0u; y_done < op->height_px; ) {
            const uint32_t lines = (op->height_px - y_done > 2047u) ? 2047u : (op->height_px - y_done);
            const uint64_t csrc = op->src_gpu + (uint64_t)y_done * (uint64_t)op->src_pitch;
            const uint64_t cdst = op->dst_gpu + (uint64_t)y_done * (uint64_t)op->dst_pitch;
            out[n++] = nv50_inc_method(4u, 0x0238u, 2u); /* OFFSET_IN_HIGH, OFFSET_OUT_HIGH */
            out[n++] = (uint32_t)(csrc >> 32) & 0xffu;
            out[n++] = (uint32_t)(cdst >> 32) & 0xffu;
            out[n++] = nv50_inc_method(4u, 0x030cu, 8u); /* OFFSET_IN..BUFFER_NOTIFY */
            out[n++] = (uint32_t)csrc;
            out[n++] = (uint32_t)cdst;
            out[n++] = op->src_pitch;
            out[n++] = op->dst_pitch;
            out[n++] = row_bytes;
            out[n++] = lines;
            out[n++] = (1u << 8) | 1u; /* FORMAT: OUTPUT_INC=1, INPUT_INC=1 */
            out[n++] = 0u;             /* BUFFER_NOTIFY: WRITE_ONLY (trigger) */
            y_done += lines;
        }

        /* NV826F/NV506F channel completion semaphore release (nv84_fence.c). */
        out[n++] = nv50_inc_method(4u, 0x0010u, 4u); /* SEMAPHORE_A/B/C/D */
        out[n++] = (uint32_t)(op->fence_gpu >> 32) & 0xffu;
        out[n++] = (uint32_t)op->fence_gpu;
        out[n++] = op->fence_value;
        out[n++] = 0x00000002u; /* OPERATION_RELEASE */
        return n;
    }

    /* Fermi (90B5) .. Volta (C3B5) and Turing (C5B5) .. Blackwell (C9B5):
     * Unified Copy Engine method layout matching NVIDIA open-gpu-doc cla0b5.h / clc5b5.h:
     *   0x25C COPY_ENABLE (Turing+ GSP-RM)
     *   0x240 SEMAPHORE_A/B/C
     *   0x400 OFFSET_IN/OUT, PITCH_IN/OUT, LINE_LENGTH_IN, LINE_COUNT
     *   0x700 SET_REMAP_CONST_A + 0x708 SET_REMAP_COMPONENTS (when is_fill)
     *   0x300 LAUNCH_DMA */
    const bool gsp_rm = (prof->submit_model == BARE_GPU_SUBMIT_NV_GSP_RM);
    const size_t needed = (gsp_rm ? 2u : 0u) + 4u + 9u + (op->is_fill ? 4u : 0u) + 2u;
    if (max_dwords < needed)
        return 0;

    if (gsp_rm) {
        out[n++] = nv_inc_method(4u, 0x25cu, 1u);
        out[n++] = 1u;
    }
    out[n++] = nv_inc_method(4u, 0x240u, 3u);
    out[n++] = (uint32_t)(op->fence_gpu >> 32);
    out[n++] = (uint32_t)op->fence_gpu;
    out[n++] = op->fence_value;

    out[n++] = nv_inc_method(4u, 0x400u, 8u);
    out[n++] = (uint32_t)(op->src_gpu >> 32);
    out[n++] = (uint32_t)op->src_gpu;
    out[n++] = (uint32_t)(op->dst_gpu >> 32);
    out[n++] = (uint32_t)op->dst_gpu;
    out[n++] = op->src_pitch;
    out[n++] = op->dst_pitch;
    /* Per cla0b5.h/clc5b5.h: LINE_LENGTH_IN is in pixels/components when REMAP_ENABLE=1, bytes otherwise. */
    out[n++] = op->is_fill ? op->width_px : row_bytes;
    out[n++] = op->height_px;

    if (op->is_fill) {
        const uint32_t comp_size = (op->bpp == 4u) ? 3u /* FOUR (4B) */ : 1u /* TWO (2B) */;
        const uint32_t remap_components = 4u /* DST_X=CONST_A */ |
                                          (6u << 4) /* DST_Y=NO_WRITE */ |
                                          (6u << 8) /* DST_Z=NO_WRITE */ |
                                          (6u << 12) /* DST_W=NO_WRITE */ |
                                          (comp_size << 16); /* NUM_SRC=ONE(0), NUM_DST=ONE(0) */
        out[n++] = nv_inc_method(4u, 0x700u, 1u); /* SET_REMAP_CONST_A */
        out[n++] = (op->bpp == 2u) ? (op->fill_color & 0xffffu) : op->fill_color;
        out[n++] = nv_inc_method(4u, 0x708u, 1u); /* SET_REMAP_COMPONENTS */
        out[n++] = remap_components;
    }

    uint32_t launch = 2u /* NON_PIPELINED */ | (1u << 2) /* SYS_FLUSH */ |
                      (1u << 3) /* RELEASE_ONE_WORD */ | (1u << 7) /* SRC_PITCH */ |
                      (1u << 8) /* DST_PITCH */ | (1u << 9) /* MULTI_LINE */;
    if (op->is_fill)
        launch |= (1u << 10); /* REMAP_ENABLE */
    out[n++] = nv_inc_method(4u, 0x300u, 1u);
    out[n++] = launch;
    return n;
}
