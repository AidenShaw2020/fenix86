/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX_GP107_REGION_H
#define FENIX_GP107_REGION_H
#include "wgpu_triangle.h"

/* Rebase all vertices by an integral pixel translation. Inputs are
 * unsigned 28.4 coordinates. Validate original spans before cropping.
 * Keep even row widths for the copy engine's dword pitch. */
static bool gp107_region(WgpuTriangleCommand *dst, const WgpuTriangleCommand *src)
{
    if (!dst || !src || !src->width || !src->height ||
        src->width>640 || src->height>480 || (src->width&1) ||
        (src->pixel_bytes!=2 && src->pixel_bytes!=4))
        return false;
    unsigned left=src->width,top=src->height,right=0,bottom=0;
    for (unsigned i=0;i<3;i++) {
        unsigned x=src->vertices[i].x, y=src->vertices[i].y;
        if (x>src->width*16 || y>src->height*16) return false;
        if (x/16<left) left=x/16;
        if (y/16<top) top=y/16;
        if ((x+15)/16>right) right=(x+15)/16;
        if ((y+15)/16>bottom) bottom=(y+15)/16;
    }
    if (left>=right || top>=bottom) return false;
    left &= ~1u;
    right = (right+1)&~1u;
    *dst=*src;
    dst->width=right-left;
    dst->height=bottom-top;
    dst->color_offset+=top*src->color_pitch+left*src->pixel_bytes;
    if (src->flags&WGPU_TRIANGLE_DEPTH_TEST) {
        dst->depth_pitch=src->depth_pitch ? src->depth_pitch : src->width*2;
        dst->depth_offset+=top*dst->depth_pitch+left*2;
    }
    for (unsigned i=0;i<3;i++) {
        dst->vertices[i].x-=left*16;
        dst->vertices[i].y-=top*16;
    }
    return true;
}
#endif
