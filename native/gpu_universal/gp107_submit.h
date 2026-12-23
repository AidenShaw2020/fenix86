/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX_GP107_SUBMIT_H
#define FENIX_GP107_SUBMIT_H

/* Single owner of the GP107 graphics channel. The report word is separate
 * from the GUI/2D fence. Never reuse the command buffer after a failed
 * submission until the channel has been retired. */
static bool gp107_submit_sync(uint32_t binding, unsigned words, uint32_t sequence)
{
    if (!words || words > GPU_CMD_RING_DWORDS || !sequence)
        return false;
    __atomic_store_n(hw_fence_page+3, 0u, __ATOMIC_RELEASE);
    flush_dma_range(hw_fence_page, 64);
    flush_dma_range(ring_2d, words*sizeof(*ring_2d));
    if (!gp107_requeue(binding, nv_gp_put_idx, GPU_VA_RING2D_PAGE*4096u, words))
        return false;
    nv_gp_put_idx = (nv_gp_put_idx+1) & GP107_QUEUE_MASK;
    for (unsigned i=0; i<30000; ++i) {
        flush_dma_range(hw_fence_page, 64);
        const uint32_t done = __atomic_load_n(hw_fence_page+3, __ATOMIC_ACQUIRE);
        if (mmio_r32(0x259c) || mmio_r32(0x400100) || mmio_r32(0x2100))
            return false;
        if (done == sequence)
            return gr_idle();
        gpu_delay_us(5);
    }
    return false;
}

/* Private driver pages only. Reject both rounded tile and pitched linear
 * footprints outside their reservations before constructing the transfer. */
static bool gp107_surface_sync(uint32_t binding, unsigned tiled, unsigned tiled_pages,
                               unsigned linear, unsigned linear_pages, unsigned pitch,
                               unsigned row, unsigned height, bool upload, uint32_t sequence)
{
    if (tiled >= GR_PAGES || linear >= GR_PAGES || tiled_pages > GR_PAGES-tiled ||
        linear_pages > GR_PAGES-linear || !row || row > 65536 || !height || height > 16384 ||
        ((row+63u)&~63u) * ((height+7u)&~7u) > tiled_pages*4096u ||
        (uint64_t)pitch*height > linear_pages*4096u)
        return false;
    if (!gp107_encode_transfer(ring_2d, GPU_CMD_RING_DWORDS,
            GR_BASE+tiled*4096u, GR_BASE+linear*4096u, pitch,row,height,upload,
            GPU_VA_FENCE_PAGE*4096u+12, sequence))
        return false;
    flush_dma_range(gr_data[linear], pitch*height);
    if (!gp107_submit_sync(binding, GP107_COPY_WORDS, sequence))
        return false;
    if (!upload)
        flush_dma_range(gr_data[linear], pitch*height);
    return true;
}
#endif
