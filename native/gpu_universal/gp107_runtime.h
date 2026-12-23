/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX_GP107_RUNTIME_H
#define FENIX_GP107_RUNTIME_H
#include "gp107_region.h"

/* Copy only visible texels. Padding and neighbouring surfaces belong to
 * the caller. No transient DMA mappings of guest memory are required. */
static void gp107_stage(unsigned page, uint8_t *base, unsigned pitch,
                        unsigned row, unsigned rows, bool upload)
{
    uint8_t *linear=(uint8_t *)gr_data + page*4096u;
    for (unsigned y=0;y<rows;y++) {
        if (upload)
            __builtin_memcpy(linear+y*row,base+y*pitch,row);
        else
            __builtin_memcpy(base+y*pitch,linear+y*row,row);
    }
}

/* C0B5 executes both copies on the same subchannel. Wait for the
 * last release before handing either surface to graphics or the CPU. */
static bool gp107_targets(uint32_t binding, unsigned row, unsigned w,
                          unsigned h, bool depth, bool upload)
{
    if (!w || w>640 || (w&1) || !h || h>480 || (row!=w*2 && row!=w*4))
        return false;
    unsigned seq=upload ? 0x4abc8301u : 0x4abc7800u;
    if (!depth)
        return gp107_surface_sync(binding,640,300,1100,300,row,row,h,upload,seq);
    const unsigned report=GPU_VA_FENCE_PAGE*4096u+12;
    if (!gp107_encode_transfer(ring_2d,GPU_CMD_RING_DWORDS,GR_BASE+640*4096u,
            GR_BASE+1100*4096u,row,row,h,upload,report,seq) ||
        !gp107_encode_transfer(ring_2d+GP107_COPY_WORDS,GPU_CMD_RING_DWORDS-GP107_COPY_WORDS,
            GR_BASE+944*4096u,GR_BASE+1404*4096u,w*2,w*2,h,upload,report,seq+1))
        return false;
    flush_dma_range(gr_data[1100],row*h);
    flush_dma_range(gr_data[1404],2*w*h);
    if (!gp107_submit_sync(binding,2*GP107_COPY_WORDS,seq+1))
        return false;
    if (!upload) {
        flush_dma_range(gr_data[1100],row*h);
        flush_dma_range(gr_data[1404],2*w*h);
    }
    return true;
}

static bool gp107_render(uint8_t *fb, unsigned size, const WgpuTriangleCommand *c,
                         const WgpuTriangleTexture *t)
{
    unsigned w=c->width, h=c->height, row=w*c->pixel_bytes;
    unsigned zp=c->depth_pitch ? c->depth_pitch : w*2;
    const bool z=(c->flags&WGPU_TRIANGLE_DEPTH_TEST)!=0;
    if (!fb || w>640 || h>480 ||
        !surface_in_bounds(c->color_offset,c->color_pitch,w,h,c->pixel_bytes,size))
        return false;
    if (z && (!surface_in_bounds(c->depth_offset,zp,w,h,2,size) ||
        !wgpu_triangle_surfaces_disjoint(c->color_offset,c->color_pitch,row,h,
                                        c->depth_offset,zp,2*w,h)))
        return false;
    if (t && (!surface_in_bounds(t->offset,t->pitch,t->width,t->height,t->pixel_bytes,size) ||
        !wgpu_triangle_surfaces_disjoint(c->color_offset,c->color_pitch,row,h,
                                        t->offset,t->pitch,t->width*t->pixel_bytes,t->height) ||
        (z && !wgpu_triangle_surfaces_disjoint(c->depth_offset,zp,w*2,h,
                                        t->offset,t->pitch,t->width*t->pixel_bytes,t->height))))
        return false;
    WgpuTriangleCommand region;
    if (!gp107_region(&region,c)) return false;
    c=&region;
    w=c->width;
    h=c->height;
    row=w*c->pixel_bytes;
    zp=c->depth_pitch;
    struct gp107_draw d={.color=GR_BASE+640*4096,.depth=GR_BASE+944*4096,
        .code=GR_BASE+(t?528:530)*4096,.vertex=GR_BASE+529*4096,
        .sampler=GR_BASE+577*4096,.header=GR_BASE+576*4096,
        .report=GPU_VA_FENCE_PAGE*4096u+12,.sequence=0x4abc8601,
        .width=w,.height=h,.color_bytes=c->pixel_bytes};
    if (!gp107_prepare_triangle(&d,gr_data[529],24,c,t))
        return false;
    const unsigned binding=0xa0000000u|(uint32_t)(active_nv_inst_dma>>12);
    if (t) {
        if (!gp107_sampler(gr_data[576],gr_data[577],GR_BASE+GR_TILED_TEX*4096,GR_TEX_PAGES*4096,c,t))
            return false;
        const unsigned tr=t->width*t->pixel_bytes;
        if (tr&3) return false;
        gp107_stage(GR_LINEAR_TEX,fb+t->offset,t->pitch,tr,t->height,true);
        flush_dma_range(gr_data[576],8192);
        if (!gp107_surface_sync(binding,GR_TILED_TEX,GR_TEX_PAGES,GR_LINEAR_TEX,GR_TEX_PAGES,tr,tr,t->height,true,0x4abc8300))
            goto failed;
    }
    flush_dma_range(gr_data[529],96);
    gp107_stage(1100,fb+c->color_offset,c->color_pitch,row,h,true);
    if (z)
        gp107_stage(1404,fb+c->depth_offset,zp,2*w,h,true);
    if (!gp107_targets(binding,row,w,h,z,true)) goto failed;
    unsigned words=gp107_encode_batch(ring_2d,GPU_CMD_RING_DWORDS,&d,1);
    if (!words) return false;
    active_caps.hw_submissions_3d++;
    if (!gp107_submit_sync(binding,words,d.sequence) ||
        !gp107_targets(binding,row,w,h,d.depth_write,false))
        goto failed;
    gp107_stage(1100,fb+c->color_offset,c->color_pitch,row,h,false);
    if (d.depth_write)
        gp107_stage(1404,fb+c->depth_offset,zp,2*w,h,false);
    active_caps.hw_completions++;
    return true;
failed:
    quarantine_backend("GP107 render transfer failed");
    return false;
}
#endif
