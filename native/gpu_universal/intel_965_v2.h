/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_INTEL_965_V2_H
#define FENIX86_INTEL_965_V2_H
#include "../../pc/voodoo2_gpu.h"

/* One private transaction. The renderer never binds guest addresses.
 * Two packed input planes, three independent output surfaces, two
 * immutable texture snapshots and bounded per-draw constants. */
typedef struct {
    unsigned width, height, pitch, data_words, table_bytes, texture_words;
    unsigned plane, input, color, aux, fragments, textures, tables, data, bytes;
    unsigned strips;
    struct { unsigned left, top, right, bottom; } rect[8];
} I965V2Layout;

static inline unsigned i965_v2_align(unsigned n) { return (n+4095u)&~4095u; }

static inline bool i965_v2_layout(I965V2Layout *l, unsigned width, unsigned height,
                                  unsigned words, unsigned tables, unsigned textures)
{
    if (!l || !width || width > 2048 || !height || height > 4096 ||
        words > (1u<<20) || !tables || tables > 65536 ||
        textures > 2*V2G_DECODED_TEXTURE_ELEMENTS) return false;
    unsigned pitch = (width*2+63u)&~63u;
    unsigned plane = i965_v2_align(pitch * height);
    /* 80 constant moves, two origin offsets, <=1600 instructions and
     * an additional cache line for prefetch. */
    /* Keep immutable texture data at a stable offset across changing bounds. */
    unsigned tex = 7*4096;
    unsigned tab = tex+i965_v2_align((textures+1)*4);
    unsigned data = tab+i965_v2_align(tables);
    unsigned base = data+i965_v2_align((words+4)*4);
    unsigned bytes = base+plane*5;
    if (bytes > 4096u*I965_MAX_TARGET_PAGES) return false;
    *l = (I965V2Layout){width,height,pitch,words,tables,textures,plane,base,
                        base+2*plane,base+3*plane,base+4*plane,tex,tab,data,bytes,0,{{0}}};
    return true;
}

static inline bool i965_v2_valid(const I965V2Layout *l)
{
    I965V2Layout v;
    if (!l || l->strips>8) return false;
    for (unsigned i=0; i<l->strips; ++i)
        if (l->rect[i].left>=l->rect[i].right || l->rect[i].right>l->width ||
            l->rect[i].top>=l->rect[i].bottom || l->rect[i].bottom>l->height ||
            (i && l->rect[i-1].bottom>l->rect[i].top)) return false;
    return i965_v2_layout(&v,l->width,l->height,l->data_words,l->table_bytes,l->texture_words) &&
           v.pitch == l->pitch && v.plane == l->plane && v.input == l->input &&
           v.color == l->color && v.aux == l->aux && v.fragments == l->fragments &&
           v.textures == l->textures && v.tables == l->tables && v.data == l->data &&
           v.bytes == l->bytes;
}

enum { I965_V2_MAX = 8 };

static inline bool i965_v2_row(const V2gDraw *d, int y, unsigned *lo, unsigned *hi)
{
    if (y<d->y0 || y>d->y1) return false;
    *lo = (unsigned)d->x0;
    *hi = (unsigned)d->x1;
    if (d->fragment_spans) {
        int64_t index = ((int64_t)y-d->fragment_first_row)*d->fragment_row_step;
        if (index<0 || index>=d->fragment_span_count) return false;
        uint32_t span = d->fragment_spans[index];
        *lo = span&65535u;
        *hi = span>>16;
        if (*lo<(unsigned)d->x0 || *hi>(unsigned)d->x1) return false;
    }
    return *lo<=*hi;
}

/* Conservative, disjoint Y bands. Exact X coverage is still evaluated
 * by the pixel shader. Skip a band only if every span in it is empty. */
static inline void i965_v2_bands(I965V2Layout *l, const V2gDraw *d)
{
    l->strips = 0;
    if (!d->fragment_spans || l->width<12 || l->height<8 ||
        l->width*l->height<512) return;
    unsigned area = 0;
    unsigned step = ((l->height+7)/8+1)&~1u;
    for (unsigned y=0; y<l->height; y+=step) {
        unsigned end = y+step<l->height ? y+step : l->height;
        unsigned left = l->width, right = 0;
        for (unsigned j=y; j<end; ++j) {
            unsigned lo,hi;
            if (!i965_v2_row(d,d->y0+(int)j,&lo,&hi)) continue;
            lo -= d->x0;
            hi -= d->x0;
            if (lo<left) left=lo;
            if (hi+1>right) right=hi+1;
        }
        if (left>=right) continue;
        left &= ~1u;
        unsigned k = l->strips++;
        l->rect[k].left=left;
        l->rect[k].right=right;
        l->rect[k].top=y;
        l->rect[k].bottom=end;
        area += (end-y)*(right-left);
    }
    if (area*4 >= l->width*l->height*3) l->strips = 0;
}

static inline bool i965_v2_intersect(const V2gDraw *a, const V2gDraw *b)
{
    if (a->x1<b->x0 || b->x1<a->x0) return false;
    for (int y=a->y0>b->y0?a->y0:b->y0; y<=a->y1 && y<=b->y1; ++y) {
        unsigned al,ah,bl,bh;
        if (i965_v2_row(a,y,&al,&ah) && i965_v2_row(b,y,&bl,&bh) &&
            al<=bh && bl<=ah) return true;
    }
    return false;
}

/* The first record owns the shared read-only textures and lookup tables.
 * Each additional record has a state page, program and private planes.
 * Its data and planes follow its program directly. */
/* Each draw ends with exactly three contiguous GPU-written planes.
 * Extra jobs share the first texture and lookup tables. */
static inline unsigned i965_v2_job_bytes(const I965V2Layout *v, unsigned i)
{
    return i ? 4096 + v[i].textures + (v[i].bytes-v[i].data) : v[i].bytes;
}

static inline unsigned i965_v2_span(const I965V2Layout *v, unsigned count)
{
    if (!v || !count || count > I965_V2_MAX) return 0;
    unsigned bytes = 0;
    for (unsigned i=0; i<count; ++i) {
        if (!i965_v2_valid(v+i) || v[i].texture_words != v->texture_words ||
            v[i].table_bytes != v->table_bytes) return 0;
        bytes += i965_v2_job_bytes(v,i);
        if (bytes > 4096u*I965_MAX_TARGET_PAGES) return 0;
    }
    return bytes;
}

static inline bool i965_v2_state(const I965V2Layout *l, uint32_t state, uint32_t target,
                                 volatile uint32_t *s, volatile uint32_t *ring)
{
    if (!i965_v2_valid(l) || target <= state || (target|state)&4095u ||
        target > (256u<<20)-l->bytes) return false;
    const unsigned offsets[] = {l->color,l->aux,l->input,l->textures,l->tables,l->data,l->data,l->fragments};
    const unsigned format[] = {SURFACEFORMAT_R16_UINT,SURFACEFORMAT_R16_UINT,SURFACEFORMAT_R16_UINT,
        SURFACEFORMAT_R32_UINT,SURFACEFORMAT_R8_UINT,SURFACEFORMAT_R32_UINT,
        SURFACEFORMAT_R32G32B32A32_UINT,SURFACEFORMAT_R16_UINT};
    const unsigned sizes[] = {2,2,2,4,1,4,16,2};
    const unsigned lengths[] = {0,0,l->plane,l->texture_words ? l->texture_words : 1,
        l->table_bytes,l->data_words ? l->data_words : 1,
        l->data_words ? (l->data_words+3)/4 : 1,0};
    for (unsigned i=0; i<8; ++i) {
        struct gen4_surface_state surf = {0};
        surf.ss0.surface_type = lengths[i] ? SURFACE_BUFFER : SURFACE_2D;
        surf.ss0.surface_format = format[i];
        surf.ss1.base_addr = target+offsets[i];
        if (lengths[i]) {
            unsigned n = lengths[i]-1;
            surf.ss2.width = n&127;
            surf.ss2.height = (n>>7)&8191;
            surf.ss3.depth = n>>20;
            surf.ss3.pitch = sizes[i]-1;
        } else {
            surf.ss2.width = l->width-1;
            surf.ss2.height = l->height-1;
            surf.ss3.pitch = l->pitch-1;
        }
        unsigned at = 1024+64*i;
        s[448/4+i]=at;
        i965_state_write(s+at/4,&surf,sizeof(surf));
    }
    struct gen4_wm_state wm = {0};
    wm.wm0.kernel_start_pointer = (target-state)/64;
    wm.wm0.grf_reg_count = 7;
    wm.wm1.binding_table_entry_count = 8;
    wm.wm3.dispatch_grf_start_reg = 3;
    wm.wm3.urb_entry_read_length = 2;
    wm.wm4.sampler_state_pointer = 384/32;
    wm.wm4.sampler_count = 1;
    wm.wm5.max_threads = 7;
    wm.wm5.thread_dispatch_enable = 1;
    wm.wm5.enable_16_pix = 1;
    wm.wm5.program_uses_killpixel = 1;
    i965_state_write(s+192/4,&wm,sizeof(wm));
    i965_state_write(s+768/4,i965_flat_setup,sizeof(i965_flat_setup));
    s[640/4] = l->width | (l->height<<16);
    s[640/4+3] = l->width;
    s[640/4+6] = 0;
    if (l->strips) {
        for (unsigned i=0; i<l->strips; ++i) {
            volatile uint32_t *p = s+1600/4+9*i;
            p[0] = l->rect[i].right | (l->rect[i].bottom<<16);
            p[3] = l->rect[i].right | (l->rect[i].top<<16);
            p[6] = l->rect[i].left | (l->rect[i].top<<16);
        }
    }
    ring[17] = ((l->height-1)<<16) | (l->width-1);
    ring[50] = GEN4_3DPRIMITIVE | (_3DPRIM_RECTLIST << 10) | 4;
    return true;
}

/* Set up additional state in WB staging memory before cache handoff.
 * No command bytes or addresses are taken from the guest. */
static inline void i965_v2_extra_state(const I965V2Layout *v, uint32_t *s,
                                       unsigned address, unsigned shared)
{
    uint32_t scratch[1024];
    i965_texture_prepare(address,address+4096,1,true,2,true,scratch,s,NULL);
    /* Use the canonical layout to build the state, then compact the
     * per-draw storage and point bindings 3/4 at the first texture set. */
    i965_v2_state(v,4096,8192,s,scratch);
    for (unsigned j=0; j<8; ++j) {
        uint32_t *base = s+1024/4+16*j+1;
        *base = (*base-8192) + ((j==3 || j==4) ? shared :
                address+4096-(v->data-v->textures));
    }
}

static inline unsigned i965_v2_stride(const I965V2Layout *v, unsigned count)
{
    for (unsigned i=0; i<count; ++i) if (v[i].strips) return 128;
    return 64;
}

static inline void i965_v2_commands(const I965V2Layout *v, unsigned count,
                                    uint32_t target, volatile uint32_t *ring)
{
    unsigned stride = i965_v2_stride(v,count);
    uint32_t seq = ring[60], address = target+v->bytes;
    /* Copy the original state block before customizing the first draw. */
    for (unsigned i=1; i<count; ++i) {
        volatile uint32_t *next = ring+stride*i;
        for (unsigned j=0; j<58; ++j) next[j]=ring[j];
        next[3]=next[4]=address|1u;
        next[17]=((v[i].height-1)<<16)|(v[i].width-1);
        next[47]=address+640;
        address += 4096+v[i].textures+v[i].bytes-v[i].data;
    }
    for (unsigned i=0; i<count; ++i) {
        volatile uint32_t *next = ring+stride*i;
        if (v[i].strips) {
            next[47]+=1600-640;
            next[48]=3*v[i].strips-1;
            for (unsigned k=1; k<v[i].strips; ++k) {
                unsigned at = 50+8*k;
                for (unsigned j=0; j<8; ++j) next[at+j]=next[50+j];
                next[at+2]=3*k;
            }
        }
        if (!i && v[i].strips<2)
            for (unsigned j=58; j<62; ++j) next[j]=0;
    }
    unsigned fence = stride*count-6;
    ring[fence]=(0x21u<<23)|1;
    ring[fence+1]=128;
    ring[fence+2]=seq;
    ring[fence+3]=0;
}
#endif
