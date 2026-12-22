/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gpu_arch.h"
#include "gpu_gfx7_fence.h"

/* AMD PM4 Type-3 packet opcodes across TeraScale 1..3, GCN 1..3/Polaris/Vega, RDNA 1..4. */
enum {
    AMD_PKT3_CP_DMA          = 0x41u, /* TeraScale 1..3 */
    AMD_PKT3_SURFACE_SYNC    = 0x43u, /* TeraScale 1..3 */
    AMD_PKT3_EVENT_WRITE_EOP = 0x47u, /* TeraScale 1..3 / GFX6 */
    AMD_PKT3_RELEASE_MEM     = 0x49u, /* GFX7..GFX12 */
    AMD_PKT3_DMA_DATA        = 0x50u, /* GFX6..GFX12 */
    AMD_PKT3_ACQUIRE_MEM     = 0x58u, /* GFX7..GFX12 */
    AMD_DMA_SRC_DATA         = (2u << 29),
    AMD_DMA_ENGINE_ME        = (0u << 0),
    AMD_DMA_CP_SYNC          = (1u << 31),
};

static uint32_t pkt3(uint32_t opcode, uint32_t body_dwords)
{
    return (3u << 30) | (((body_dwords - 1u) & 0x3fffu) << 16) | ((opcode & 0xffu) << 8);
}

size_t bare_gpu_amd_encode_rect(const BareGpuProfile *prof, const BareGpuRectOp *op,
                                uint32_t *out, size_t max_dwords)
{
    if (!prof || prof->vendor != BARE_GPU_VENDOR_AMD || !op || !out)
        return 0;
    if (op->width_px == 0u || op->height_px == 0u || (op->bpp != 2u && op->bpp != 4u))
        return 0;

    const uint64_t row_bytes64 = (uint64_t)op->width_px * (uint64_t)op->bpp;
    if (row_bytes64 == 0ull || row_bytes64 > 0xffffffffull)
        return 0;
    const uint32_t row_bytes = (uint32_t)row_bytes64;
    if (op->dst_pitch < row_bytes || (!op->is_fill && op->src_pitch < row_bytes))
        return 0;

    const uint64_t dst_span = (uint64_t)(op->height_px - 1u) * (uint64_t)op->dst_pitch + row_bytes64;
    if (dst_span < row_bytes64 || op->dst_gpu > ~0ull - dst_span)
        return 0;
    if (!op->is_fill) {
        const uint64_t src_span = (uint64_t)(op->height_px - 1u) * (uint64_t)op->src_pitch + row_bytes64;
        if (src_span < row_bytes64 || op->src_gpu > ~0ull - src_span)
            return 0;
    }

    const uint64_t total_bytes = row_bytes64 * (uint64_t)op->height_px;
    if (total_bytes / (uint64_t)op->height_px != row_bytes64)
        return 0;
    const bool contiguous = (op->dst_pitch == row_bytes) && (op->is_fill || op->src_pitch == row_bytes);
    /* P224: AMD CP_DMA / DMA_DATA SRC_SEL=DATA writes a repeating 32-bit DWORD!
     * For 16-bit RGB565 fills, pack the 16-bit pixel into BOTH halves of the 32-bit pattern DWORD. */
    const uint32_t fill_dw = (op->bpp == 2u)
        ? ((op->fill_color & 0xffffu) | ((op->fill_color & 0xffffu) << 16))
        : op->fill_color;
    size_t n = 0;

    if (prof->arch <= BARE_GPU_AMD_GCN1) {
        /* TeraScale 1..3 (R700/Evergreen/NI) & GCN 1 (GFX6/SI per Linux sid.h & gfx_v6_0.c):
         * GFX6 does NOT implement PACKET3_DMA_DATA(0x50), ACQUIRE_MEM(0x58), or RELEASE_MEM(0x49)!
         * CP_DMA addresses are 40-bit; DW5 BYTE_COUNT[20:0] (bit 21 = DIS_WC) -> DWORD-aligned chunk_max = 0x1ffffc. */
        const uint64_t dst_end = op->dst_gpu + dst_span;
        if (((dst_end - 1ull) >> 40) != 0ull || (op->fence_gpu >> 40) != 0ull)
            return 0;
        if (!op->is_fill) {
            const uint64_t src_end = op->src_gpu + (uint64_t)(op->height_px - 1u) * (uint64_t)op->src_pitch + row_bytes64;
            if (((src_end - 1ull) >> 40) != 0ull)
                return 0;
        }
        const uint32_t chunk_max = 0x1ffffcu;
        const size_t trailer_dw = 5u + 6u; /* SURFACE_SYNC (5) + EVENT_WRITE_EOP (6) */
        if (max_dwords <= trailer_dw)
            return 0;
        const uint64_t max_pkts = (uint64_t)((max_dwords - trailer_dw) / 6u);
        uint64_t pkts;
        if (contiguous) {
            if (op->is_fill && ((op->dst_gpu & 3ull) != 0ull || (total_bytes & 3ull) != 0ull))
                return 0; /* CP_DMA DATA fill writes 32-bit DWORDs -> fail closed on unaligned/odd-byte fill */
            pkts = (total_bytes + chunk_max - 1ull) / chunk_max;
        } else {
            if (op->is_fill && ((op->dst_gpu & 3ull) != 0ull || (op->dst_pitch & 3u) != 0u || (row_bytes & 3u) != 0u))
                return 0; /* CP_DMA DATA fill requires 4B-aligned dst, pitch, and row_bytes */
            const uint64_t row_chunks = (row_bytes64 + chunk_max - 1ull) / chunk_max;
            if (row_chunks == 0ull || row_chunks > max_pkts / (uint64_t)op->height_px)
                return 0;
            pkts = (uint64_t)op->height_px * row_chunks;
        }
        if (pkts == 0ull || pkts > max_pkts)
            return 0;
        if (contiguous) {
            uint64_t off = 0ull;
            while (off < total_bytes) {
                const uint64_t rem = total_bytes - off;
                const uint32_t bytes = (rem > chunk_max) ? chunk_max : (uint32_t)rem;
                const uint64_t dst = op->dst_gpu + off;
                const uint64_t src = op->is_fill ? (uint64_t)fill_dw : (op->src_gpu + off);
                out[n++] = pkt3(AMD_PKT3_CP_DMA, 5u);
                out[n++] = (uint32_t)src;
                out[n++] = (op->is_fill ? (2u << 29) : 0u) | ((uint32_t)(src >> 32) & 0xffu) | (1u << 31);
                out[n++] = (uint32_t)dst;
                out[n++] = (uint32_t)(dst >> 32) & 0xffu;
                out[n++] = bytes & 0x1fffffu;
                off += bytes;
            }
        } else {
            for (uint32_t y = 0; y < op->height_px; ++y) {
                const uint64_t dst_row = op->dst_gpu + (uint64_t)y * (uint64_t)op->dst_pitch;
                const uint64_t src_row = op->src_gpu + (uint64_t)y * (uint64_t)op->src_pitch;
                uint64_t row_off = 0ull;
                while (row_off < row_bytes64) {
                    const uint64_t rem = row_bytes64 - row_off;
                    const uint32_t bytes = (rem > chunk_max) ? chunk_max : (uint32_t)rem;
                    const uint64_t dst = dst_row + row_off;
                    const uint64_t src = op->is_fill ? (uint64_t)fill_dw : (src_row + row_off);
                    out[n++] = pkt3(AMD_PKT3_CP_DMA, 5u);
                    out[n++] = (uint32_t)src;
                    out[n++] = (op->is_fill ? (2u << 29) : 0u) | ((uint32_t)(src >> 32) & 0xffu) | (1u << 31);
                    out[n++] = (uint32_t)dst;
                    out[n++] = (uint32_t)(dst >> 32) & 0xffu;
                    out[n++] = bytes & 0x1fffffu;
                    row_off += bytes;
                }
            }
        }
        /* PACKET3_SURFACE_SYNC */
        out[n++] = pkt3(AMD_PKT3_SURFACE_SYNC, 4u);
        out[n++] = 0x00400000u; /* COHER_CNTL: TC_ACTION_ENA */
        out[n++] = 0xffffffffu; /* COHER_SIZE */
        out[n++] = 0u;          /* COHER_BASE */
        out[n++] = 10u;         /* POLL_INTERVAL */
        /* PACKET3_EVENT_WRITE_EOP */
        out[n++] = pkt3(AMD_PKT3_EVENT_WRITE_EOP, 5u);
        out[n++] = 0x14u | (5u << 8); /* CACHE_FLUSH_AND_INV_TS_EVENT */
        out[n++] = (uint32_t)op->fence_gpu;
        out[n++] = (1u << 29) | ((uint32_t)(op->fence_gpu >> 32) & 0xffffu); /* DATA_SEL=1 (32-bit) */
        out[n++] = op->fence_value;
        out[n++] = 0u;
        return n;
    }

    if (prof->submit_model == BARE_GPU_SUBMIT_AMD_PM4_GCN ||
        prof->submit_model == BARE_GPU_SUBMIT_AMD_PM4_RDNA) {
        /* P225b: Per Linux drivers/gpu/drm/amd/amdgpu/cikd.h (GFX7/GCN2) & vid.h (GFX8/GCN3/Polaris),
         * PACKET3_DMA_DATA DW6 has BYTE_COUNT[20:0] (max 0x1fffff, bit 21 = DIS_WC) -> chunk_max = 0x1ffffc.
         * Vega (GFX9, soc15d.h) .. RDNA 4 (GFX12, nvd.h) widen BYTE_COUNT to [25:0] -> chunk_max = 0x3fffffc. */
        const bool wide_byte_count = (prof->arch >= BARE_GPU_AMD_VEGA);
        const uint32_t chunk_max = wide_byte_count ? 0x3fffffcu : 0x1ffffcu;
        const uint32_t count_mask = wide_byte_count ? 0x3ffffffu : 0x1fffffu;
        const bool is_rdna = (prof->submit_model == BARE_GPU_SUBMIT_AMD_PM4_RDNA);
        const uint32_t acq_body = is_rdna ? 7u : 6u;
        const uint32_t rel_body = wide_byte_count ? 7u : 6u;
        const bool gfx7 = prof->arch == BARE_GPU_AMD_GCN2;
        if (gfx7 && ((op->fence_gpu >> 48) || (op->fence_gpu & 3u))) return 0;
        const size_t trailer_dw = acq_body + 1u + (gfx7 ? GFX7_FENCE_DWORDS : rel_body + 1u);
        if (max_dwords <= trailer_dw)
            return 0;
        const uint64_t max_pkts = (uint64_t)((max_dwords - trailer_dw) / 7u);
        uint64_t pkts;
        if (contiguous) {
            if (op->is_fill && ((op->dst_gpu & 3ull) != 0ull || (total_bytes & 3ull) != 0ull))
                return 0; /* DMA_DATA DATA fill writes 32-bit DWORDs -> fail closed on unaligned/odd-byte fill */
            pkts = (total_bytes + chunk_max - 1ull) / chunk_max;
        } else {
            if (op->is_fill && ((op->dst_gpu & 3ull) != 0ull || (op->dst_pitch & 3u) != 0u || (row_bytes & 3u) != 0u))
                return 0; /* DMA_DATA DATA fill requires 4B-aligned dst, pitch, and row_bytes */
            const uint64_t row_chunks = (row_bytes64 + chunk_max - 1ull) / chunk_max;
            if (row_chunks == 0ull || row_chunks > max_pkts / (uint64_t)op->height_px)
                return 0;
            pkts = (uint64_t)op->height_px * row_chunks;
        }
        if (pkts == 0ull || pkts > max_pkts)
            return 0;
        const uint32_t hdr = AMD_DMA_CP_SYNC | AMD_DMA_ENGINE_ME | (op->is_fill ? AMD_DMA_SRC_DATA : 0u);
        if (contiguous) {
            uint64_t off = 0ull;
            while (off < total_bytes) {
                const uint64_t rem = total_bytes - off;
                const uint32_t bytes = (rem > chunk_max) ? chunk_max : (uint32_t)rem;
                const uint64_t dst = op->dst_gpu + off;
                const uint64_t src = op->is_fill ? (uint64_t)fill_dw : (op->src_gpu + off);
                out[n++] = pkt3(AMD_PKT3_DMA_DATA, 6u);
                out[n++] = hdr;
                out[n++] = (uint32_t)src;
                out[n++] = (uint32_t)(src >> 32);
                out[n++] = (uint32_t)dst;
                out[n++] = (uint32_t)(dst >> 32);
                out[n++] = bytes & count_mask;
                off += bytes;
            }
        } else {
            for (uint32_t y = 0; y < op->height_px; ++y) {
                const uint64_t dst_row = op->dst_gpu + (uint64_t)y * (uint64_t)op->dst_pitch;
                const uint64_t src_row = op->src_gpu + (uint64_t)y * (uint64_t)op->src_pitch;
                uint64_t row_off = 0ull;
                while (row_off < row_bytes64) {
                    const uint64_t rem = row_bytes64 - row_off;
                    const uint32_t bytes = (rem > chunk_max) ? chunk_max : (uint32_t)rem;
                    const uint64_t dst = dst_row + row_off;
                    const uint64_t src = op->is_fill ? (uint64_t)fill_dw : (src_row + row_off);
                    out[n++] = pkt3(AMD_PKT3_DMA_DATA, 6u);
                    out[n++] = hdr;
                    out[n++] = (uint32_t)src;
                    out[n++] = (uint32_t)(src >> 32);
                    out[n++] = (uint32_t)dst;
                    out[n++] = (uint32_t)(dst >> 32);
                    out[n++] = bytes & count_mask;
                    row_off += bytes;
                }
            }
        }
        /* PACKET3_ACQUIRE_MEM per Linux gfx_v7_0.c/gfx_v8_0.c/gfx_v9_0.c (6-DW body) vs gfx_v10_0.c+ (7-DW body with GCR_CNTL) */
        out[n++] = pkt3(AMD_PKT3_ACQUIRE_MEM, acq_body);
        out[n++] = is_rdna ? 0u : 0x00400000u;
        out[n++] = 0xffffffffu;
        out[n++] = 0xffu;
        out[n++] = 0u;
        out[n++] = 0u;
        out[n++] = 10u;
        if (is_rdna) out[n++] = 0x00000041u; /* GCR_CNTL: GL2_WB | GLI_INV on RDNA */
        if (gfx7) {
            gfx7_fence(out + n, op->fence_gpu, op->fence_value);
            return n + GFX7_FENCE_DWORDS;
        }
        /* PACKET3_RELEASE_MEM per Linux gfx_v8_0.c (6-DW body) vs gfx_v9_0.c+ (7-DW body with int_ctxid) */
        out[n++] = pkt3(AMD_PKT3_RELEASE_MEM, rel_body);
        out[n++] = 0x14u | (5u << 8) | (1u << 16); /* CACHE_FLUSH_AND_INV_TS + TC_WB */
        out[n++] = (1u << 29) | (0u << 16);        /* DATA_SEL=1 (32-bit), DST_SEL=0 (MEM) */
        out[n++] = (uint32_t)op->fence_gpu;
        out[n++] = (uint32_t)(op->fence_gpu >> 32);
        out[n++] = op->fence_value;
        out[n++] = 0u;
        if (rel_body == 7u) out[n++] = 0u; /* int_ctxid (GFX9+ only) */
        return n;
    }

    return 0;
}
