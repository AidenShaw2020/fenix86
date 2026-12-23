/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX_GP107_DRAW_H
#define FENIX_GP107_DRAW_H

/* Private driver allocations only. Each address is a guest-independent
 * GPU virtual address. Color and Z16 use one GOB high tiles. */
struct gp107_draw {
    uint32_t color, depth, code, vertex, sampler, header, report, sequence;
    unsigned width, height, count;
    bool clear;
    /* Zero disables depth testing. Values 1..8 use the WGPU compare codes. */
    unsigned depth_func;
    bool depth_write;
    unsigned alpha_func; /* zero disables alpha testing */
    uint32_t alpha_ref_f32;
    bool blend_alpha;
    unsigned color_bytes; /* RGB565 or XRGB8888 */
};

/* Convert a small positive integer to half its value as binary32. */
static uint32_t gp107_extent(unsigned n)
{
    if (!n) return 0;
    unsigned shift=0;
    while (n < 0x800000) { n <<= 1; ++shift; }
    return ((149u-shift)<<23) | (n & 0x7fffff);
}

static unsigned gp107_encode_draw(uint32_t *out, size_t capacity, const struct gp107_draw *d)
{
    if (!d || !out || (d->color_bytes != 2 && d->color_bytes != 4) ||
        d->alpha_func > 8 || d->alpha_ref_f32 > 0x3f800000u ||
        d->depth_func > 8 || (!d->depth_func && d->depth_write) ||
        !d->width || d->width > 4096 ||
        !d->height || d->height > 4096 || !d->count || d->count > 65535 ||
        d->count%3 || !d->sequence || !d->report || (d->report&3))
        return 0;
    const unsigned w=d->width, h=d->height, rows=(h+7)&~7u;
    const unsigned color=((d->color_bytes*w+63)&~63u)*rows, depth=((2*w+63)&~63u)*rows;
    const uint32_t a[]={d->color,d->depth,d->code,d->vertex,d->sampler,d->header,d->report};
    const uint32_t size[]={color,depth,4096,d->count*32,4096,4096,4};
    for (unsigned i=0;i<7;++i) {
        if (!a[i] || (i<6 && (a[i] & (i==3 ? 15u : 4095u))) || a[i]>UINT32_MAX-(size[i]-1))
            return 0;
        for (unsigned j=0;j<i;++j)
            if (a[i]-a[j]<size[j] || a[j]-a[i]<size[i])
                return 0;
    }
    const uint32_t one=0x3f800000,wx=gp107_extent(w),hy=gp107_extent(h);
#define GP107_M(m,n) (0x20000000u|((n)<<16)|((m)>>2))
    const uint32_t draw[]={
        GP107_M(0,1),0xc197,
        GP107_M(0x800,9),0,d->color,w,h,d->color_bytes==2 ? 0xe8u : 0xcfu,0,1,color/4,0,
        GP107_M(0xfe0,5),0,d->depth,0x13,0,depth/4,
        GP107_M(0x1228,3),w,h,1, GP107_M(0x1538,1),1, GP107_M(0x12e8,1),d->depth_write,
        GP107_M(0x130c,1),d->depth_func ? 0x1ffu+d->depth_func : 0x207u, GP107_M(0xd90,1),one, GP107_M(0x121c,1),1,
        GP107_M(0x12ec,1),d->alpha_func != 0,
        GP107_M(0x1310,2),d->alpha_ref_f32,d->alpha_func ? 0x1ffu+d->alpha_func : 0x207u,
        GP107_M(0x12e4,1),0, GP107_M(0x133c,4),0,0x8006,0x4302,0x4303,
        GP107_M(0x1360,1),d->blend_alpha,
        GP107_M(0xff4,2),w<<16,h<<16, GP107_M(0x10f8,1),0,
        GP107_M(0xd80,4),0,0,0,one, GP107_M(0x19d0,1),d->clear?0x3d:0,
        GP107_M(0x110,1),0, GP107_M(0x21c,1),0x1011,
        GP107_M(0x37c,1),1, GP107_M(0x1558,1),1, GP107_M(0x1a00,1),0x1111,
        GP107_M(0x192c,1),1, GP107_M(0x13ac,1),0, GP107_M(0x194c,1),0,
        GP107_M(0xa00,6),wx,hy,one,wx,hy,0,
        GP107_M(0xc00,4),w<<16,h<<16,0,one,
        GP107_M(0xe00,3),1,w<<16,h<<16,
        GP107_M(0xdac,2),0x1b02,0x1b02, GP107_M(0x1918,1),0, GP107_M(0x12cc,1),d->depth_func != 0,
        GP107_M(0xfbc,4),65535,65535,65535,65535,
        GP107_M(0xf10,1),1, GP107_M(0x1234,1),0,
        GP107_M(0x155c,3),0,d->sampler,127,
        GP107_M(0x1574,3),0,d->header,127, GP107_M(0x1330,3),0,0,0,
        GP107_M(0x1608,2),0,d->code,
        GP107_M(0x2040,2),0x11,0x30, GP107_M(0x204c,1),8,
        GP107_M(0x2140,2),0x51,0x830, GP107_M(0x214c,1),8,
        GP107_M(0x1160,2),0x38200000,0x38200800,
        GP107_M(0x1c00,3),0x1020,0,d->vertex, GP107_M(0x1f00,2),0,d->vertex+32*d->count-1,
        GP107_M(0x1618,1),4, GP107_M(0xd74,2),0,d->count, GP107_M(0x1614,1),0,
        GP107_M(0x110,1),0, GP107_M(0x1b00,4),0,d->report,d->sequence,0x1000f000
    };
#undef GP107_M
    const unsigned words=sizeof(draw)/sizeof(draw[0]);
    if (capacity<words) return 0;
    for (unsigned i=0;i<words;++i) out[i]=draw[i];
    return words;
}
/* Queue complete C197 draws under one producer update. Keep each draw's
 * ordering barrier, but signal completion only after the final draw.
 * A zero result invalidates the entire scratch buffer. */
static inline unsigned gp107_encode_batch(uint32_t *out, size_t capacity,
                                           const struct gp107_draw *draws, unsigned count)
{
    if (!out || !draws || !count || count > 24)
        return 0;
    unsigned used = 0;
    for (unsigned i=0; i<count; ++i) {
        const struct gp107_draw *d = draws+i;
        if (d->report != draws[0].report || (i && d->clear))
            return 0;
        unsigned n = gp107_encode_draw(out+used, capacity-used, d);
        if (n < 5 || out[used+n-5] != 0x200406c0u)
            return 0;
        used += n;
        if (i+1 < count)
            used -= 5; /* REPORT_SEMAPHORE packet */
    }
    return used;
}
#endif
