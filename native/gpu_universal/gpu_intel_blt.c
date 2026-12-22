/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gpu_arch.h"
#include "intel_965_bind.h"

/* Intel Blitter (BCS) & MI command opcodes across Gen 4.5 .. Xe3. */
enum {
    INTEL_CMD_MI_BATCH_BUFFER_END = (0x0au << 23),
    INTEL_CMD_MI_FLUSH_DW         = (0x26u << 23),
    INTEL_CMD_XY_COLOR_BLT        = (2u << 29) | (0x50u << 22),
    INTEL_CMD_XY_SRC_COPY_BLT     = (2u << 29) | (0x53u << 22),
    INTEL_CMD_XY_FAST_COPY_BLT    = (2u << 29) | (0x42u << 22),
    INTEL_CMD_XY_FAST_COLOR_BLT   = (2u << 29) | (0x44u << 22),
    INTEL_BLT_WRITE_ALPHA         = (1u << 21),
    INTEL_BLT_WRITE_RGB           = (1u << 20),
    INTEL_BR13_RGB565             = (1u << 24),
    INTEL_BR13_XRGB8888           = (3u << 24),
    INTEL_ROP_SRCCOPY             = (0xccu << 16),
    INTEL_ROP_PATCOPY             = (0xf0u << 16),
};

/* Shared 32-bit linear XY payload. The caller validates the surfaces and
 * reserves room for the generation-specific completion sequence. */
static size_t intel_xy32(const BareGpuRectOp *op, uint32_t *out, uint32_t wmask,
                         uint32_t br13_fmt, uint32_t fill_dw, uint32_t dst_base,
                         uint32_t dst_x1, uint32_t dst_x2, uint32_t src_base, uint32_t src_x1)
{
    size_t n = 0;
    if (op->is_fill) {
        out[n++] = INTEL_CMD_XY_COLOR_BLT | wmask | 4u; /* 6 dwords */
        out[n++] = br13_fmt | INTEL_ROP_PATCOPY | (op->dst_pitch & 0xffffu);
        out[n++] = dst_x1 & 0xffffu; /* dst Y1=0, X1=dst_x1 */
        out[n++] = ((op->height_px & 0xffffu) << 16) | (dst_x2 & 0xffffu);
        out[n++] = (uint32_t)dst_base;
        out[n++] = fill_dw;
    } else {
        out[n++] = INTEL_CMD_XY_SRC_COPY_BLT | wmask | 6u; /* 8 dwords */
        out[n++] = br13_fmt | INTEL_ROP_SRCCOPY | (op->dst_pitch & 0xffffu);
        out[n++] = dst_x1 & 0xffffu; /* dst Y1=0, X1=dst_x1 */
        out[n++] = ((op->height_px & 0xffffu) << 16) | (dst_x2 & 0xffffu);
        out[n++] = (uint32_t)dst_base;
        out[n++] = src_x1 & 0xffffu; /* src Y1=0, X1=src_x1 */
        out[n++] = op->src_pitch & 0xffffu;
        out[n++] = (uint32_t)src_base;
    }
    return n;
}

size_t bare_gpu_intel_encode_rect(const BareGpuProfile *prof, const BareGpuRectOp *op,
                                  uint32_t *out, size_t max_dwords)
{
    if (!prof || prof->vendor != BARE_GPU_VENDOR_INTEL || !op || !out)
        return 0;
    if (op->width_px == 0u || op->height_px == 0u || (op->bpp != 2u && op->bpp != 4u))
        return 0;
    const uint64_t row_bytes = (uint64_t)op->width_px * op->bpp;
    if (op->dst_pitch < row_bytes || (op->dst_pitch & 3u) != 0u)
        return 0;
    if ((op->dst_gpu & (uint64_t)(op->bpp - 1u)) != 0ull)
        return 0;
    /* P225: Fold sub-DWORD 16-bit X offset into BLT X1 so BaseAddress is always 4B-aligned. */
    const uint64_t dst_base = op->dst_gpu & ~3ull;
    const uint32_t dst_x1 = (uint32_t)(op->dst_gpu & 3ull) / op->bpp;
    const uint32_t dst_x2 = dst_x1 + op->width_px;
    if (dst_x2 > 0x7fffu || op->height_px > 0x7fffu || (uint64_t)dst_x2 * op->bpp > op->dst_pitch)
        return 0;

    uint64_t src_base = 0ull;
    uint32_t src_x1 = 0u;
    if (!op->is_fill) {
        if (op->src_pitch < row_bytes || (op->src_pitch & 3u) != 0u || op->src_pitch > 0x7ffcu)
            return 0;
        if ((op->src_gpu & (uint64_t)(op->bpp - 1u)) != 0ull)
            return 0;
        src_base = op->src_gpu & ~3ull;
        src_x1 = (uint32_t)(op->src_gpu & 3ull) / op->bpp;
        const uint32_t src_x2 = src_x1 + op->width_px;
        if (src_x2 > 0x7fffu || (uint64_t)src_x2 * op->bpp > op->src_pitch)
            return 0;
    }

    const uint32_t br13_fmt = (op->bpp == 4u) ? INTEL_BR13_XRGB8888 : INTEL_BR13_RGB565;
    const uint32_t wmask = (op->bpp == 4u) ? (INTEL_BLT_WRITE_ALPHA | INTEL_BLT_WRITE_RGB) : INTEL_BLT_WRITE_RGB;
    const uint32_t fill_dw = (op->bpp == 2u)
        ? ((op->fill_color & 0xffffu) | ((op->fill_color & 0xffffu) << 16))
        : op->fill_color;
    size_t n = 0;

    if (prof->submit_model == BARE_GPU_SUBMIT_INTEL_RING_BLT) {
        /* Gen 4.5 .. Gen 7.5: 32-bit GGTT address layout, signed 16-bit pitch (<= 0x7FFC). */
        if (op->dst_pitch > 0x7ffcu)
            return 0;
        if ((dst_base >> 32) || (!op->is_fill && (src_base >> 32)) || (op->fence_gpu >> 32))
            return 0;
        if (max_dwords < (op->is_fill ? 11u : 13u)) return 0;
        n = intel_xy32(op, out, wmask, br13_fmt, fill_dw, (uint32_t)dst_base,
                       dst_x1, dst_x2, (uint32_t)src_base, src_x1);
        if (prof->arch <= BARE_GPU_INTEL_GEN5) {
            /* P163: Mesa gen45.xml/gen5.xml: MI_FLUSH_DW (0x26) does NOT exist on Gen 4.5-5 (RCS only)!
             * Emit 4-dword PIPE_CONTROL (WriteCacheFlush(12) | PostSync=WriteImm(14), DAT_GGTT(2) in DW1). */
            out[n++] = (3u << 29) | (3u << 27) | (2u << 24) | (1u << 14) | (1u << 12) | 2u;
            out[n++] = ((uint32_t)op->fence_gpu & ~7u) | (1u << 2);
            out[n++] = op->fence_value;
            out[n++] = 0u;
        } else {
            /* Gen 6..7.5 (BCS): 4-dword MI_FLUSH_DW (32-bit GGTT fence address) */
            out[n++] = INTEL_CMD_MI_FLUSH_DW | (1u << 14) | 2u;
            out[n++] = (uint32_t)op->fence_gpu | (1u << 2);
            out[n++] = op->fence_value;
            out[n++] = 0u;
        }
        out[n++] = INTEL_CMD_MI_BATCH_BUFFER_END;
        return n;
    }

    if (prof->submit_model == BARE_GPU_SUBMIT_INTEL_EXECLIST) {
        /* Gen 8 .. Gen 11: 48-bit canonical address layout, signed 16-bit pitch (<= 0x7FFC). */
        if (op->dst_pitch > 0x7ffcu)
            return 0;
        if (op->is_fill) {
            if (max_dwords < 13u) return 0;
            out[n++] = INTEL_CMD_XY_COLOR_BLT | wmask | 5u; /* 7 dwords */
            out[n++] = br13_fmt | INTEL_ROP_PATCOPY | (op->dst_pitch & 0xffffu);
            out[n++] = dst_x1 & 0xffffu;
            out[n++] = ((op->height_px & 0xffffu) << 16) | (dst_x2 & 0xffffu);
            out[n++] = (uint32_t)dst_base;
            out[n++] = (uint32_t)(dst_base >> 32);
            out[n++] = fill_dw;
        } else {
            if (max_dwords < 16u) return 0;
            out[n++] = INTEL_CMD_XY_SRC_COPY_BLT | wmask | 8u; /* 10 dwords */
            out[n++] = br13_fmt | INTEL_ROP_SRCCOPY | (op->dst_pitch & 0xffffu);
            out[n++] = dst_x1 & 0xffffu;
            out[n++] = ((op->height_px & 0xffffu) << 16) | (dst_x2 & 0xffffu);
            out[n++] = (uint32_t)dst_base;
            out[n++] = (uint32_t)(dst_base >> 32);
            out[n++] = src_x1 & 0xffffu;
            out[n++] = op->src_pitch & 0xffffu;
            out[n++] = (uint32_t)src_base;
            out[n++] = (uint32_t)(src_base >> 32);
        }
        /* 5-dword MI_FLUSH_DW (64-bit fence address) + MI_BATCH_BUFFER_END */
        out[n++] = INTEL_CMD_MI_FLUSH_DW | (1u << 14) | 3u;
        out[n++] = (uint32_t)op->fence_gpu | (1u << 2);
        out[n++] = (uint32_t)(op->fence_gpu >> 32);
        out[n++] = op->fence_value;
        out[n++] = 0u;
        out[n++] = INTEL_CMD_MI_BATCH_BUFFER_END;
        return n;
    }

    if (prof->submit_model == BARE_GPU_SUBMIT_INTEL_XE_BLT) {
        /* P164/P225: Official Linux i915/gt/intel_migrate.c & intel_gpu_commands.h:
         *   - Xe-LP (Gen 12.0, ver < 12.55): XY_FAST_COLOR_BLT does NOT exist -> use 7-DW XY_COLOR_BLT!
         *   - Xe-HPG / Xe2 / Xe3 (>= 12.55): 16-DW XY_FAST_COLOR_BLT (0x44):
         *       DW0: Color Depth [21:19] (1=16bpp, 2=32bpp) | length-2 (14)
         *       DW1: MOCS[27:21] (6=Xe-HPG, 2=Xe2/Xe3 per isl.c) | (dst_pitch - 1)[17:0]
         *       DW6: XY_FAST_COLOR_BLT_MEM_TYPE_SYS (1 << 31) for GGTT system RAM!
         *       DW7..DW10: 128-bit fill color (replicated fill_dw across all 4 DWORDs)! */
        const uint32_t xe_depth = (op->bpp == 4u) ? (2u << 19) : (1u << 19);
        if (op->is_fill) {
            if (prof->arch == BARE_GPU_INTEL_XE_LP) {
                if (op->dst_pitch > 0x7ffcu || max_dwords < 13u) return 0;
                out[n++] = INTEL_CMD_XY_COLOR_BLT | wmask | 5u; /* 7 dwords */
                out[n++] = br13_fmt | INTEL_ROP_PATCOPY | (op->dst_pitch & 0xffffu);
                out[n++] = dst_x1 & 0xffffu;
                out[n++] = ((op->height_px & 0xffffu) << 16) | (dst_x2 & 0xffffu);
                out[n++] = (uint32_t)dst_base;
                out[n++] = (uint32_t)(dst_base >> 32);
                out[n++] = fill_dw;
            } else {
                const uint32_t cmd_dwords = 16u;
                const uint32_t xe_mocs = (prof->arch == BARE_GPU_INTEL_XE_HPG) ? 6u : 2u;
                if (op->dst_pitch > 0x40000u || max_dwords < cmd_dwords + 6u) return 0;
                out[n++] = INTEL_CMD_XY_FAST_COLOR_BLT | xe_depth | (cmd_dwords - 2u);
                out[n++] = ((xe_mocs & 0x7fu) << 21) | ((op->dst_pitch - 1u) & 0x3ffffu);
                out[n++] = dst_x1 & 0xffffu;
                out[n++] = ((op->height_px & 0xffffu) << 16) | (dst_x2 & 0xffffu);
                out[n++] = (uint32_t)dst_base;
                out[n++] = (uint32_t)(dst_base >> 32);
                out[n++] = (1u << 31); /* XY_FAST_COLOR_BLT_MEM_TYPE_SYS (System Memory) */
                out[n++] = fill_dw;
                out[n++] = fill_dw;
                out[n++] = fill_dw;
                out[n++] = fill_dw;
                for (uint32_t pad = 11u; pad < cmd_dwords; ++pad)
                    out[n++] = 0u;
            }
        } else {
            if (op->dst_pitch > 0x7ffcu || max_dwords < 16u) return 0;
            out[n++] = INTEL_CMD_XY_FAST_COPY_BLT | 8u; /* 10 dwords */
            out[n++] = br13_fmt | (op->dst_pitch & 0xffffu);
            out[n++] = dst_x1 & 0xffffu;
            out[n++] = ((op->height_px & 0xffffu) << 16) | (dst_x2 & 0xffffu);
            out[n++] = (uint32_t)dst_base;
            out[n++] = (uint32_t)(dst_base >> 32);
            out[n++] = src_x1 & 0xffffu;
            out[n++] = op->src_pitch & 0xffffu;
            out[n++] = (uint32_t)src_base;
            out[n++] = (uint32_t)(src_base >> 32);
        }
        out[n++] = INTEL_CMD_MI_FLUSH_DW | (1u << 14) | 3u;
        out[n++] = (uint32_t)op->fence_gpu | (1u << 2);
        out[n++] = (uint32_t)(op->fence_gpu >> 32);
        out[n++] = op->fence_value;
        out[n++] = 0u;
        out[n++] = INTEL_CMD_MI_BATCH_BUFFER_END;
        return n;
    }

    return 0;
}

/* GM965 has one render ring. Emit direct commands, not a batch buffer.
 * One private GGTT page per surface, pitch 128, with untouched guard pixels
 * on every side. The caller owns both mappings and a separate physical HWS.
 * Intel 965 PRM vol. 1 sec. 8.8.1 reserves HWS dwords below 0x20. */
size_t bare_gpu_i965_blt_probe(uint32_t pci, uint32_t src, uint32_t dst,
                              uint32_t aperture_bytes, uint32_t sequence, uint32_t bpp,
                              uint32_t *out, size_t capacity)
{
    if (pci != 0x2a028086u || !out || capacity < 22 || !sequence ||
        !src || !dst || src == dst || ((src | dst | aperture_bytes) & 4095u) ||
        aperture_bytes > (256u << 20) || src >= aperture_bytes || dst >= aperture_bytes)
        return 0;

    if (bpp != 2 && bpp != 4) return 0;
    /* Same byte footprint for both formats. Each 565 word covers two pixels. */
    const unsigned scale = 4 / bpp;
    BareGpuRectOp op = {.is_fill = true, .width_px = 16 * scale, .height_px = 16, .bpp = bpp,
                        .dst_pitch = 128, .src_pitch = 128};
    const uint32_t writes = INTEL_BLT_WRITE_RGB | (bpp == 4 ? INTEL_BLT_WRITE_ALPHA : 0);
    const uint32_t fmt = bpp == 4 ? INTEL_BR13_XRGB8888 : INTEL_BR13_RGB565;
    uint32_t color = sequence * 0x9e3779u;
    color = bpp == 4 ? color | 0xff000000u : (color & 65535u) * 65537u;
    const uint32_t flush = 4u << 23;
    const uint32_t store_index = (0x21u << 23) | 1u;
    /* Different origins catch incorrect base, pitch and source selection. */
    size_t n = intel_xy32(&op, out, writes, fmt, color,
                          src + 4 * 128, 4 * scale, 20 * scale, 0, 0);
    out[n++] = flush;
    out[n++] = 0;
    op.is_fill = false;
    n += intel_xy32(&op, out + n, writes, fmt, 0,
                    dst + 8 * 128, 8 * scale, 24 * scale, src + 4 * 128, 4 * scale);
    out[n++] = flush;
    out[n++] = 0;
    out[n++] = store_index;
    out[n++] = 0x20u * 4;
    out[n++] = sequence;
    out[n++] = 0;
    return n;
}

/* Single canonical definition shared across translation units so pointer
 * comparisons (lease->transfer == i965_sync_identity_pages) always match. */
bool i965_sync_identity_pages(void *owner, const I965Probe *p, bool to_gpu)
{
    uintptr_t base = (uintptr_t)owner;
    unsigned pages = p ? i965_target_pages(p) : 0;
    unsigned bytes = (pages+2u)*4096;
    if (!pages || !base || (base & 4095u) || base > UINTPTR_MAX - (bytes-1u) ||
        p->ring_phys != base || p->src_phys != base + 4096 || p->dst_phys != base + 8192)
        return false;
    __asm__ volatile ("mfence" ::: "memory");
    unsigned skip = bytes, resume = bytes;
    const I965V2Layout *v = p->draw ? p->draw->v2 : NULL;
    if (v && !to_gpu) {
        /* Only the three render targets are GPU-writable. Commands and
         * constants are read-only and the ring/state use aperture stores. */
        unsigned end = 8192;
        for (unsigned j = 0; j < p->draw->count; ++j) {
            end += i965_v2_job_bytes(v,j);
            unsigned start = end - 3u*v[j].plane;
            for (unsigned i = start; i < end; i += 64)
                __asm__ volatile ("clflush (%0)" :: "r"(base + i) : "memory");
        }
        skip = 0;
    } else if (v && p->draw->resident_texture) {
        skip = 8192 + v->textures;
        resume = 8192 + v->data; /* immutable lookup follows resident textures */
    }
    for (unsigned i = 0; i < skip; i += 64)
        __asm__ volatile ("clflush (%0)" :: "r"(base + i) : "memory");
    for (unsigned i = resume; i < bytes; i += 64)
        __asm__ volatile ("clflush (%0)" :: "r"(base + i) : "memory");
    __asm__ volatile ("mfence" ::: "memory");
    return true;
}
