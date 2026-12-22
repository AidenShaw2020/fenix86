# SPDX-License-Identifier: GPL-3.0-or-later
"""Hosted tests for Gen8 batch submission with a simulated GPU."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

SOURCE = r'''
/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "render_gen8.c"
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
int _fltused;
static uint8_t lfb[1024 * 1024], stage[STAGE_LARGE], tex[STAGE_SMALL];
static WgpuTextureTriangleCommand jobs[WGPU_TEXTURE_BATCH_LARGE_MAX];
static unsigned uploads, draws, commits, expected;
static bool fail, filling;
static unsigned filled;
void bare_serial(const char *s) { (void)s; }
bool gpu3d_probe(void) { return true; }
bool gpu3d_open(void) { return true; }
static unsigned cached_uploads;
static bool flat_pair;
static uint8_t window_mem[STAGE_SMALL], tiled_z[STAGE_SMALL];
static unsigned z_flush, z_draws;
static uint8_t test_z[4096];
static unsigned publication_flushes, window_draws;
static uint8_t snap[STAGE_SMALL], sampled[STAGE_SMALL];
static bool allocated, want_tiny;
static uint8_t tiny_snapshot[4096], tiny_sampler[4096];
static unsigned tiny_uploads;
void *malloc(size_t n) {
    if (want_tiny && n==4096) return tiny_snapshot;
    if (allocated || n!=16384) return NULL;
    allocated=true;
    return snap;
}
void free(void *p) { CHECK(!p); }
void *gpu3d_alloc(uint32_t pages, uint32_t *gpu) {
    if (want_tiny && pages==1) { *gpu=5; return tiny_sampler; }
    CHECK(pages==4);
    *gpu=3;
    return sampled;
}
void gpu3d_flush_cpu(const void *p, uint32_t size) {
    if(p==window_mem+512*32 || p==tiled_z+512*32) CHECK(size==512*32);
    else if(p==test_z) CHECK(size==4096);
    else if(p==tiled_z) { CHECK(size==512*32); z_flush++; }
    else if(p==window_mem) { CHECK(size==512*32); publication_flushes++; }
    else if(p==tiny_sampler) { CHECK(size==1024); ++tiny_uploads; }
    else if(p==sampled) { CHECK(size==4096); cached_uploads++; }
    else if(p==tex) { CHECK(size==64 || size==256 || size==4096 || size==2048); if(size==256) uploads++; }
    else CHECK(p==stage && size<=sizeof(stage));
}
void *memcpy(void *dst,const void *src,size_t n) {
    for(size_t i=0;i<n;++i)((uint8_t*)dst)[i]=((const uint8_t*)src)[i];
    return dst;
}
void *memset(void *dst,int value,size_t n) {
    for(size_t i=0;i<n;++i)((uint8_t*)dst)[i]=(uint8_t)value;
    return dst;
}
int memcmp(const void *p,const void *q,size_t n) {
    for(size_t i=0;i<n;++i)if(((const uint8_t*)p)[i]!=((const uint8_t*)q)[i])return 1;
    return 0;
}
static bool pending, stall, pump;
uint64_t bare_time_us(void) {
    static uint64_t ticks;
    if(pump) bare_gen8_worker();
    return ticks+=1000;
}
bool gpu3d_finish_draw(void) {
    if(pending && stall) return false;
    pending=false;
    return true;
}
bool gpu3d_draw_private(const G3dTarget *t,const G3dVertex *v,unsigned count) {
    CHECK(t->color==4 && t->texture!=2);
    pending=gpu3d_draw(t,v,count);
    return pending;
}
bool gpu3d_draw(const G3dTarget *t, const G3dVertex *v, unsigned count) {
    CHECK(gpu3d_finish_draw());
    if (t->depth==7) {
        CHECK(count==3 && v[1].z==1 && t->depth_write && t->depth_pitch==128);
        uint16_t *z=(uint16_t *)test_z;
        z[0]=8192; z[1]=24576; z[2]=40959;
        z[8]=8192; z[9]=24576; z[16]=8192;
        return true;
    }
    if (t->depth) {
        CHECK(t->depth==6 && t->depth_pitch==512 && t->depth_rows==32);
        CHECK(t->depth_compare==G3D_DEPTH_LEQUAL && !t->source_over && count==6);
        CHECK(v[0].z==0.0f && v[1].z==1.0f && v[2].z>0.49f && v[2].z<0.51f);
        CHECK(v[3].z==1.0f && v[4].z==0.0f);
        CHECK(*(uint16_t*)tiled_z==0xbcde || *(uint16_t*)tiled_z==0x1234);
        if (t->depth_write) {
            *(uint16_t*)tiled_z=0x1234;
            *(uint16_t*)(tiled_z+16)=0x2345;
        }
        z_draws++;
        return !fail;
    }
    if (filling) {
        CHECK(count == 6 && !t->color_bgra8888 && t->color == 1);
        uint16_t color = (uint16_t)((unsigned)(v[0].r*31+0.5f)<<11 |
            (unsigned)(v[0].g*63+0.5f)<<5 | (unsigned)(v[0].b*31+0.5f));
        for(unsigned y=0;y<t->height;++y)
            for(unsigned x=0;x<t->width;++x)
                ((uint16_t*)(stage+y*t->pitch))[x]=color;
        ++filled;
        return true;
    }
    if (t->width==2 && t->texture_format) {
        CHECK(count==3 && t->texture==2 && t->color==1 && t->color_bgra8888);
        /* Simulate a bad 1555 device so that format falls back to expansion. */
        if (t->texture_format==G3D_TEX_ARGB4444) {
            CHECK(*(uint16_t*)tex==(t->bilinear?0x7f35:0x135f));
            *(uint32_t*)stage=t->bilinear?0x77ff3355u:0x113355ffu;
        }
        return true;
    }
    if (t->source_over && t->width==4) {
        CHECK(count==3 && !t->color_bgra8888 && t->pitch==64);
        CHECK(*(uint32_t*)tex==0x80ffffffu && t->alpha_compare==G3D_DEPTH_GREATER);
        if(t->alpha_test && t->alpha_ref>=128) return true;
        for(unsigned y=0;y<4;y++) for(unsigned x=0;x<4;x++)
            if(3*(2*x+1)+4*(2*y+1)<24)
                ((uint16_t*)(stage+y*t->pitch))[x]=(16u<<11)|(t->additive?31u:15u);
        return true;
    }
    if (t->color==4 && !t->source_over) {
        CHECK(count==6 && !t->texture && t->pitch==512 && t->width==256 && t->height==32);
        for(unsigned i=0;i<6;i++) {
            CHECK(v[i].x==((i&1)?256.0f:253.0f));
            CHECK(v[i].y==((i==2 || i==3 || i==4)?32.0f:30.0f));
            CHECK(v[i].r==1 && v[i].g==0 && v[i].b==1 && v[i].a==1);
        }
        for(unsigned y=30;y<32;y++)
            for(unsigned x=253;x<256;x++)
                ((uint16_t*)(window_mem+y*512))[x]=0xf81f;
        return !fail;
    }
    if (t->color==4) {
        CHECK(t->source_over && t->pitch==512 && t->width==256 && t->height==32);
        CHECK(!t->depth && t->alpha_test && t->alpha_ref==10 && v[0].x==4);
        CHECK((t->texture && count==6) || (!t->texture && (count==3 || count==6)));
        if (t->vertex_fog) {
            CHECK(!!t->projective_texture==!!t->texture && count==6);
            CHECK(v[0].fog_rgba==0xff563412u && v[1].fog_rgba==0x80563412u);
            CHECK(v[2].fog_rgba==0x00563412u && v[3].fog_rgba==v[0].fog_rgba);
            if(t->texture) CHECK(v[0].q==0.5f && v[1].q==0.25f && v[0].s==0.125f);
        } else if (t->projective_texture) {
            CHECK(count==6 && v[0].q==2.0f && v[1].q==1.0f && v[3].q==2.0f);
            CHECK(v[0].s==0.5f && v[3].t==1.0f);
        }
        CHECK(*(uint16_t*)(window_mem+8)==0x1234+window_draws);
        ++window_draws;
        *(uint16_t*)(window_mem+8)=0x1234+window_draws;
        return !fail;
    }
    if (t->additive) {
        CHECK(count==3 && !t->texture && t->source_over && t->alpha_test);
        CHECK(!t->color_bgra8888 && t->width==128 && t->height==12);
        CHECK(t->alpha_ref==10 && t->alpha_compare==G3D_DEPTH_GREATER);
        CHECK(v[0].a==1 && v[1].a==0 && v[2].a==1);
        CHECK(*(uint16_t*)stage==0xf00d);
        *(uint16_t*)stage=0xbabe;
        draws++;
        return !fail;
    }
    if (t->source_over) {
        CHECK(!t->color_bgra8888 && t->width==160 && t->height==12 && count==6);
        CHECK(t->alpha_test && t->alpha_ref==10 && t->alpha_compare==G3D_DEPTH_GREATER);
        CHECK(v[0].a==1 && v[1].a==0 && v[2].a==1 && v[3].x==32);
        CHECK(flat_pair ? !t->texture : t->texture && *(uint32_t*)tex==0x80abcdefu);
        CHECK(*(uint16_t*)stage==0xf00d);
        *(uint16_t*)stage=0xbabe;
        draws++;
        return !fail;
    }
    CHECK(count==expected*3 && t->texture==2 && t->color==1 && t->color_bgra8888);
    CHECK(t->width<=1024 && t->height<=1024 && !t->depth);
    for(unsigned i=0;i<expected;i++) {
        unsigned x=i%8*128, y=i/8*12;
        CHECK(v[3*i].x==(float)x && v[3*i].y==(float)y);
        CHECK(v[3*i+1].x==(float)(x+128) && v[3*i+2].y==(float)(y+12));
        CHECK(x+128<=t->width && y+12<=t->height);
        stage[y*t->pitch+x*4]=(uint8_t)(i+1);
    }
    draws++;
    return !fail;
}
void bare_render_commit_shaded(uint8_t *p,const WgpuTriangleCommand *c,const WgpuTriangleTexture *t,
                               const uint8_t *s,unsigned pitch,bool sampled) {
    CHECK(p==lfb && commits<expected && &jobs[commits].triangle==c && &jobs[commits].texture==t);
    CHECK(s[0]==commits+1 && pitch>=128*4 && !sampled);
    commits++;
}
static void test_tile_rows(void)
{
    static uint8_t input[1440 * 482], tiled[1536 * 512], output[1440 * 482];
    const unsigned widths[] = {2,14,16,18,126,128,130,1280,1282};
    const unsigned heights[] = {1,3,4,5,31,32,33,480,481};
    for (unsigned j=0; j<sizeof(input); ++j) input[j]=(uint8_t)(j*31u+(j>>10));
    for (unsigned i=0; i<9; ++i) {
        const unsigned width=widths[i], height=heights[i];
        memset(tiled,0xed,sizeof tiled);
        memset(output,0xdd,sizeof output);
        copy_depth(tiled,1536,input+2,1440,width,height,true);
        for (unsigned y=0;y<height;y++) {
            for (unsigned x=0;x<width;x++)
                CHECK(tiled[(y/32)*1536*32+(x/128)*4096+((x/16)%8)*512+(y%32)*16+x%16] == input[2+y*1440+x]);
        }
        copy_depth(tiled,1536,output+2,1440,width,height,false);
        for (unsigned j=0;j<sizeof output;j++) {
            unsigned k=j-2;
            CHECK(output[j]==(k/1440<height && k%1440<width ? input[j] : 0xdd));
        }
    }
}

static void test_window_rows(void)
{
    Gen8Window w={.bounds={.height=1024}};
    mark_window_rows(&w,1023,1024);
    CHECK(w.first_row==992 && w.end_row==1024);
    mark_window_rows(&w,32,64);
    CHECK(!w.first_row && w.end_row==1024);
    w=(Gen8Window){.bounds={.height=67}};
    mark_window_rows(&w,64,66);
    CHECK(w.first_row==32 && w.end_row==67);
    Gen8Scratch color={window_mem,4,false}, depth={tiled_z,6,false};
    window=(Gen8Window){.bounds={.width=128,.height=96,.color_pitch=512},
                        .lfb=lfb,.surface=&color,.pitch=512};
    window_z=(Gen8WindowDepth){&depth,65536,512,512,512*96,true};
    mark_window_rows(&window,37,59);
    CHECK(window.first_row==32 && window.end_row==64);
    memset(lfb,0x55,131072);
    memset(window_mem,0xaa,512*96);
    memset(tiled_z,0xbb,512*96);
    CHECK(bare_gen8_window_end(lfb));
    for(unsigned y=0;y<96;y++) for(unsigned x=0;x<512;x++) {
        unsigned changed=y>=32 && y<64 && x<256;
        CHECK(lfb[512*y+x]==(changed?0xaa:0x55));
        CHECK(lfb[65536+512*y+x]==(changed?0xbb:0x55));
    }
}
void start(void) {
    enabled=true;
    test_window_rows();
    memset(lfb,0,sizeof(lfb));
    enabled=false;
    for(unsigned channel=0;channel<256;++channel) {
        float normalized=(float)channel/255.0f;
        CHECK(!memcmp(&unorm8[channel],&normalized,sizeof(normalized)));
    }
    for(unsigned b=2;b<=4;b+=2) {
        uint32_t rgb=b==2?0xa385u:0xf143ee56u;
        for(unsigned n=b;n<=68;n+=b) {
            for(unsigned x=0;x<n;x+=b) memcpy(stage+x,&rgb,b);
            CHECK(filled_row(stage,n,b,rgb));
            for(unsigned x=0;x<n;x++) {
                stage[x]^=1;
                CHECK(!filled_row(stage,n,b,rgb));
                stage[x]^=1;
            }
        }
    }
    /* Unaligned starts and tails, including each bit position in a line. */
    for(unsigned n=0;n<196;++n) {
        uint8_t *a=lfb+1, *b=stage+3;
        for(unsigned j=0;j<=n;++j) a[j]=b[j]=(uint8_t)(j*31);
        b[n]^=1;
        CHECK(texture_equal(a,b,n));
        for(unsigned j=0;j<n;++j) {
            b[j]^=(uint8_t)(1u<<(j&7));
            CHECK(!texture_equal(a,b,n));
            b[j]=a[j];
        }
    }
    memset(stage,0,256);
    memset(lfb,0,256);
    enabled=initialized=true;
    color_qualification[1]=GEN8_PASSED;
    color_stage[0]=color_stage[1]=(Gen8Scratch){stage,1,false};
    filling=true;
    CHECK(bare_gen8_fill(lfb,64,28,12,2,0x4762) && filled==3);
    memset(stage,0x33,1024);
    memset(lfb,0xaa,1024);
    CHECK(bare_gen8_fill(lfb,68,28,12,2,0x4762) && filled==3);
    for(unsigned y=0;y<12;++y) {
        CHECK(filled_row(lfb+68*y,56,2,0x4762));
        CHECK(lfb[68*y+56]==0xaa && lfb[68*y+67]==0xaa);
    }
    CHECK(bare_gen8_fill(lfb,64,28,12,2,0x4763) && filled==4);
    CHECK(bare_gen8_fill(lfb,64,27,12,2,0x4763) && filled==5);
    CHECK(!bare_gen8_fill(lfb,52,27,12,2,0x4763) && filled==5);
    CHECK(bare_gen8_fill(lfb,64,28,12,2,0x4762) && filled==5);
    fill_qualification[0]=GEN8_UNTESTED;
    filling=false;
    memset(lfb,0,1024);
    texture_stage[0]=(Gen8Scratch){tex,2,false};
    for(unsigned i=0;i<24;i++) {
        WgpuTriangleCommand *c=&jobs[i].triangle;
        c->flags=WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA;
        c->color_pitch=1024;c->width=256;c->height=32;c->pixel_bytes=4;
        c->vertices[1].x=128*WGPU_TRIANGLE_SUBPIXEL;
        c->vertices[2].y=12*WGPU_TRIANGLE_SUBPIXEL;
        jobs[i].texture=(WgpuTriangleTexture){.offset=65536,.pitch=16,.width=4,.height=4,.pixel_bytes=4};
        for(unsigned j=0;j<3;j++) jobs[i].texture.vertices[j].q=1;
    }
    CHECK(!bare_gen8_texture_prefix(lfb,jobs,1));
    CHECK(!bare_gen8_texture_prefix(lfb,jobs,25));
    expected=24;
    CHECK(bare_gen8_texture_prefix(lfb,jobs,24)==24 && uploads==1 && commits==24 && draws==1);
    jobs[2].texture.offset+=16;
    expected=2;commits=0;
    CHECK(bare_gen8_texture_prefix(lfb,jobs,24)==2 && commits==2 && uploads==2);
    jobs[1].triangle.color_offset=65536;
    CHECK(!bare_gen8_texture_prefix(lfb,jobs,2) && draws==2);
    jobs[1].triangle.color_offset=0;
    jobs[1].texture.vertices[0].q=2;
    CHECK(!bare_gen8_texture_prefix(lfb,jobs,2) && draws==2);
    jobs[1].texture.vertices[0].q=1;
    fail=true;commits=0;
    CHECK(!bare_gen8_texture_prefix(lfb,jobs,2) && draws==3 && !enabled && !commits);
    enabled=true;fail=false;draws=uploads=0;
    color_qualification[0]=GEN8_PASSED;
    for(unsigned i=0;i<2;++i){
        WgpuTriangleCommand *c=&jobs[i].triangle;
        c->flags=WGPU_TRIANGLE_GOURAUD|WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA|WGPU_TRIANGLE_ALPHA_TEST|
            (WGPU_DEPTH_GREATER<<WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT)|(10u<<WGPU_TRIANGLE_ALPHA_REF_SHIFT);
        c->pixel_bytes=2;
        c->color=c->color2=0xff000000u;
        for(unsigned j=0;j<3;++j) c->vertices[j].x+=(4+i*32)*WGPU_TRIANGLE_SUBPIXEL;
        jobs[i].texture.flags=WGPU_TEXTURE_BLEND_ALPHA;
    }
    *(uint32_t*)(lfb+65536)=0x80abcdefu;
    *(uint16_t*)(lfb+8)=0xf00d;
    CHECK(bare_gen8_texture_prefix(lfb,jobs,2)==2 && draws==1 && uploads==1 && !commits);
    CHECK(*(uint16_t*)(lfb+8)==0xbabe && !lfb[7] && !lfb[328]);
    *(uint16_t*)(lfb+8)=0xf00d;
    WgpuTextureTriangleCommand pair[2]={jobs[0],jobs[1]};
    pair[0].texture=pair[1].texture=(WgpuTriangleTexture){0};
    flat_pair=true;
    pair[1].triangle.color_offset=16;
    CHECK(!bare_gen8_texture_prefix(lfb,pair,2) && draws==1);
    pair[1].triangle.color_offset=0;
    CHECK(bare_gen8_texture_prefix(lfb,pair,2)==2 && draws==2 && uploads==1 && !commits);
    CHECK(*(uint16_t*)(lfb+8)==0xbabe && !lfb[7] && !lfb[328]);
    flat_pair=false;
    *(uint16_t*)(lfb+8)=0xf00d;
    WgpuTriangleCommand one=jobs[0].triangle;
    one.flags=(one.flags&~WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA)|WGPU_TRIANGLE_BLEND_ADDITIVE;
    CHECK(bare_gen8_triangle(lfb,&one,NULL) && draws==3 && !commits);
    CHECK(*(uint16_t*)(lfb+8)==0xbabe);
    *(uint16_t*)(lfb+8)=0xf00d;
    G3dTarget dst={.source_over=true};
    WgpuTriangleTexture t={.offset=65536,.pitch=132,.width=32,.height=32,.pixel_bytes=4,
                           .flags=WGPU_TEXTURE_BLEND_ALPHA};
    CHECK(stage_texture(lfb,&t,&dst) && dst.texture==3 && cached_uploads==1);
    CHECK(*(uint32_t*)sampled==0x80abcdefu);
    lfb[65536+128]=1;
    t.flags|=WGPU_TEXTURE_FILTER_LINEAR;
    CHECK(stage_texture(lfb,&t,&dst) && cached_uploads==1 && dst.bilinear);
    lfb[65536+31*132+127]=17;
    CHECK(stage_texture(lfb,&t,&dst) && cached_uploads==2 && sampled[4095]==17);
    t.offset+=16384;
    CHECK(stage_texture(lfb,&t,&dst) && dst.texture==2 && cached_uploads==2);
    t.offset-=16384;
    CHECK(stage_texture(lfb,&t,&dst) && dst.texture==3 && cached_uploads==2);
    t.pitch=128;
    lfb[65536+4095]=34;
    CHECK(stage_texture(lfb,&t,&dst) && cached_uploads==3 && sampled[4095]==34);
    CHECK(stage_texture(lfb,&t,&dst) && cached_uploads==3);
    lfb[65536+4095]=35;
    CHECK(stage_texture(lfb,&t,&dst) && cached_uploads==4 && sampled[4095]==35);
    WgpuTriangleTexture tiny=t;
    tiny.offset=90000;
    tiny.width=tiny.height=16;
    tiny.pitch=64;
    want_tiny=true;
    CHECK(stage_texture(lfb,&tiny,&dst) && dst.texture==5 && tiny_uploads==1);
    CHECK(stage_texture(lfb,&tiny,&dst) && tiny_uploads==1);
    lfb[tiny.offset+1023]=0x57;
    CHECK(stage_texture(lfb,&tiny,&dst) && tiny_uploads==2 && tiny_sampler[1023]==0x57);
    want_tiny=false;
    CHECK(stage_texture(lfb,&t,&dst) && dst.texture==3 && cached_uploads==4);
    t.pitch=132;
    dst.source_over=false;
    CHECK(stage_texture(lfb,&t,&dst) && dst.texture==2 && tex[3]==255);
    dst.source_over=true;
    t.pixel_bytes=2;
    t.flags=WGPU_TEXTURE_ARGB4444|WGPU_TEXTURE_BLEND_ALPHA;
    CHECK(stage_texture(lfb,&t,&dst) && dst.texture_format==G3D_TEX_ARGB4444);
    CHECK(dst.tex_pitch==64 && *(uint16_t*)tex==0xcdef);
    t.flags=WGPU_TEXTURE_ARGB1555|WGPU_TEXTURE_BLEND_ALPHA;
    CHECK(stage_texture(lfb,&t,&dst) && dst.texture_format==G3D_TEX_BGRA8888);
    CHECK(dst.tex_pitch==128 && *(uint32_t*)tex==bare_render_texel(lfb+t.offset,&t,0));
    window_stage[0]=(Gen8Scratch){window_mem,4,false};
    WgpuColorWindow win={.width=256,.height=32,.color_pitch=1024};
    *(uint16_t*)(lfb+8)=0x1234;
    lfb[512]=0xad;
    CHECK(!bare_gen8_window_end(lfb) && !bare_gen8_window_flat(lfb,&one));
    CHECK(bare_gen8_window_begin(lfb,&win) && !bare_gen8_window_begin(lfb,&win));
    CHECK(publication_flushes==1);
    WgpuRectCommand tile={.op=WGPU_RECT_FILL,.pixel_bytes=2,.width=3,.height=2,
                         .dst={.pitch=1024,.x=253,.y=30},.color=0xf81f};
    CHECK(!bare_gen8_window_fill(lfb,&tile)); /* requires the self-test */
    fill_qualification[0]=GEN8_PASSED;
    tile.dst.offset=2;
    CHECK(!bare_gen8_window_fill(lfb,&tile));
    tile.dst.offset=0; tile.dst.pitch=512;
    CHECK(!bare_gen8_window_fill(lfb,&tile));
    tile.dst.pitch=1024; tile.dst.x=254;
    CHECK(!bare_gen8_window_fill(lfb,&tile));
    tile.dst.x=253; tile.dst.y=0xffffffff;
    CHECK(!bare_gen8_window_fill(lfb,&tile));
    tile.dst.y=30;
    CHECK(bare_gen8_window_fill(lfb,&tile));
    CHECK(*(uint16_t*)(lfb+31*1024+510)!=0xf81f);
    pair[1].triangle.color_offset=16;
    CHECK(!bare_gen8_window_draw(lfb,pair,2) && !window_draws);
    pair[1].triangle.color_offset=0;
    pair[1].triangle.flags|=WGPU_TRIANGLE_DEPTH_TEST;
    CHECK(!bare_gen8_window_draw(lfb,pair,2) && !window_draws);
    pair[1].triangle.flags&=~WGPU_TRIANGLE_DEPTH_TEST;
    jobs[1].texture.offset=0;
    CHECK(!bare_gen8_window_draw(lfb,jobs,2) && !window_draws);
    jobs[1].texture.offset=jobs[0].texture.offset;
    CHECK(bare_gen8_window_draw(lfb,jobs,2));
    CHECK(bare_gen8_window_draw(lfb,pair,2));
    CHECK(bare_gen8_window_flat(lfb,&one));
    CHECK(publication_flushes==1 && window_draws==3 && *(uint16_t*)(lfb+8)==0x1234);
    CHECK(pending && bare_gen8_window_end(lfb) && !pending && publication_flushes==2);
    CHECK(*(uint16_t*)(lfb+8)==0x1237 && lfb[512]==0xad);
    CHECK(*(uint16_t*)(lfb+31*1024+510)==0xf81f && *(uint16_t*)(lfb+30*1024+506)==0xf81f);
    CHECK(*(uint16_t*)(lfb+30*1024+504)!=0xf81f);
    CHECK(bare_gen8_window_begin(lfb,&win));
    fail=true;
    CHECK(!bare_gen8_window_draw(lfb,jobs,2) && !bare_gen8_window_end(lfb));
    CHECK(*(uint16_t*)(lfb+8)==0x1237 && publication_flushes==3 && !enabled);
    enabled=true;
    *(uint16_t*)(lfb+8)=0xf00d;
    CHECK(!bare_gen8_texture_prefix(lfb,jobs,2) && draws==4 && !enabled && !commits);
    CHECK(*(uint16_t*)(lfb+8)==0xf00d);
    enabled=true;fail=false;
    *(uint16_t*)(lfb+8)=0x1234+window_draws;
    CHECK(bare_gen8_window_begin(lfb,&win) && bare_gen8_window_flat(lfb,&one) && pending);
    stall=true;
    CHECK(!bare_gen8_window_end(lfb) && !enabled && publication_flushes==4);
    CHECK(*(uint16_t*)(lfb+8)==0x1238);
    stall=false; pending=false; enabled=true;
    /* The opt-in sampler lifetime ends on END or a disjoint fill.
     * Changing the pitch always forces a new comparison. */
    unsigned old_uploads=cached_uploads;
    t=(WgpuTriangleTexture){.offset=65536,.pitch=132,.width=32,.height=32,.pixel_bytes=4,
                            .flags=WGPU_TEXTURE_BLEND_ALPHA};
    dst=(G3dTarget){.source_over=true};
    lfb[65536]=111;
    CHECK(bare_gen8_window_stable(lfb,&win) && stage_texture(lfb,&t,&dst));
    CHECK(sampled[0]==111 && cached_uploads==old_uploads+1);
    lfb[65536]=112;
    CHECK(stage_texture(lfb,&t,&dst) && sampled[0]==111);
    bare_gen8_forget_samplers();
    CHECK(stage_texture(lfb,&t,&dst) && sampled[0]==112);
    lfb[65536]=113;
    t.pitch=128;
    CHECK(stage_texture(lfb,&t,&dst) && sampled[0]==113);
    CHECK(bare_gen8_window_end(lfb));
    lfb[65536]=114;
    CHECK(bare_gen8_window_stable(lfb,&win) && stage_texture(lfb,&t,&dst));
    CHECK(sampled[0]==114 && bare_gen8_window_end(lfb));
    CHECK(bare_gen8_window_begin(lfb,&win));
    CHECK(stage_texture(lfb,&t,&dst));
    lfb[65536]=115;
    CHECK(stage_texture(lfb,&t,&dst) && sampled[0]==115 && bare_gen8_window_end(lfb));
    bare_gen8_worker();
    CHECK(worker_online && !worker_failed);
    produced=consumed=0xfffffffc;
    *(uint16_t*)(lfb+8)=0x1234+window_draws;
    pump=true;
    CHECK(bare_gen8_window_begin(lfb,&win));
    unsigned initial=window_draws;
    for(unsigned i=0;i<2*DRAW_SLOTS+3;++i) {
        WgpuTriangleCommand local=one;
        CHECK(bare_gen8_window_flat(lfb,&local));
        local.vertices[0].x=0;
        CHECK(*(uint16_t*)(lfb+8)==0x1234+initial);
    }
    CHECK(window_draws>initial && produced!=consumed);
    CHECK(bare_gen8_window_end(lfb) && !pending && produced==consumed);
    CHECK(window_draws==initial+2*DRAW_SLOTS+3);
    CHECK(*(uint16_t*)(lfb+8)==0x1234+window_draws);
    WgpuTextureTriangleCommand persp[2]={jobs[0],jobs[1]};
    projective_qualification=GEN8_PASSED;
    CHECK(bare_gen8_window_stable(lfb,&win));
    for(unsigned i=0;i<2;++i){
        persp[i].texture.width=persp[i].texture.height=32;
        persp[i].texture.pitch=128;
        for(unsigned j=0;j<3;++j)persp[i].texture.vertices[j].q=(j?1:2)*65536;
        persp[i].texture.vertices[0].u=WGPU_TEXTURE_ONE/4;
        persp[i].texture.vertices[0].v=WGPU_TEXTURE_ONE/2;
        if(!i){
            persp[1].texture=persp[0].texture;
            persp[1].texture.vertices[0].q=65536;
            CHECK(!bare_gen8_window_draw(lfb,persp,2));
        }
    }
    initial=window_draws;
    CHECK(bare_gen8_window_draw(lfb,persp,2) && produced!=consumed);
    CHECK(bare_gen8_window_end(lfb) && window_draws==initial+1);
    CHECK(bare_gen8_window_stable(lfb,&win));
    for(unsigned i=0;i<2;++i){
        persp[i].texture.flags |= WGPU_TEXTURE_FOG;
        persp[i].texture.vertices[0].q=0x12ff8000u;
        persp[i].texture.vertices[1].q=0x34804000u;
        persp[i].texture.vertices[2].q=0x56004000u;
    }
    CHECK(bare_gen8_window_draw(lfb,persp,2) && produced!=consumed);
    CHECK(bare_gen8_window_end(lfb) && window_draws==initial+2);
    CHECK(bare_gen8_window_stable(lfb,&win));
    for(unsigned i=0;i<2;++i){
        persp[i].texture=(WgpuTriangleTexture){.flags=WGPU_TEXTURE_FOG};
        persp[i].texture.vertices[0].q=0x12ff0000u;
        persp[i].texture.vertices[1].q=0x34800000u;
        persp[i].texture.vertices[2].q=0x56000000u;
    }
    persp[1].texture.flags=0;
    CHECK(!bare_gen8_window_draw(lfb,persp,2));
    persp[1].texture.flags=WGPU_TEXTURE_FOG;
    CHECK(bare_gen8_window_draw(lfb,persp,2) && produced!=consumed);
    CHECK(bare_gen8_window_end(lfb) && window_draws==initial+3);
    /* Retain color and Z16 across batches. Check the original guest pitch,
     * a read-only draw, a conflicting texture, and an aborted publication. */
    depth_stage[0]=(Gen8Scratch){test_z,7,false};
    depth_qualification[0]=GEN8_PASSED;
    window_depth[0]=(Gen8Scratch){tiled_z,6,false};
    const unsigned zbase=131072, pitch=1024;
    *(uint16_t*)(lfb+zbase)=0xbcde;
    lfb[zbase+512]=0xad;
    WgpuTextureTriangleCommand zp[2]={pair[0],pair[1]};
    for(unsigned i=0;i<2;++i) {
        WgpuTriangleCommand *c=&zp[i].triangle;
        c->flags=WGPU_TRIANGLE_GOURAUD|WGPU_TRIANGLE_DEPTH_TEST|
                 (WGPU_DEPTH_LEQUAL<<WGPU_TRIANGLE_COMPARE_SHIFT);
        c->depth_offset=zbase;
        c->depth_pitch=pitch;
        c->vertices[i].z=0;
        c->vertices[1-i].z=65535;
        c->vertices[2].z=32768;
    }
    CHECK(bare_gen8_window_stable(lfb,&win));
    zp[1].triangle.depth_offset+=32;
    CHECK(!bare_gen8_window_draw(lfb,zp,2) && !bare_gen8_window_has_depth());
    zp[1].triangle.depth_offset=zbase;
    CHECK(bare_gen8_window_draw(lfb,zp,2) && bare_gen8_window_has_depth());
    CHECK(z_flush==1 && *(uint16_t*)(lfb+zbase)==0xbcde);
    WgpuTextureTriangleCommand overlap=jobs[0];
    overlap.texture.offset=zbase;
    CHECK(!bare_gen8_window_draw(lfb,&overlap,1));
    for(unsigned i=0;i<2;++i) zp[i].triangle.flags|=WGPU_TRIANGLE_DEPTH_READ_ONLY;
    CHECK(bare_gen8_window_draw(lfb,zp,2));
    CHECK(bare_gen8_window_end(lfb) && !bare_gen8_window_has_depth());
    CHECK(z_flush==2 && z_draws==2 && *(uint16_t*)(lfb+zbase)==0x1234);
    CHECK(*(uint16_t*)(lfb+zbase+pitch)==0x2345 && lfb[zbase+512]==0xad);
    CHECK(bare_gen8_window_stable(lfb,&win) && bare_gen8_window_draw(lfb,zp,2));
    CHECK(bare_gen8_window_end(lfb) && z_flush==3 && z_draws==3);
    for(unsigned i=0;i<2;++i) zp[i].triangle.flags&=~WGPU_TRIANGLE_DEPTH_READ_ONLY;
    *(uint16_t*)(lfb+zbase)=0xbcde;
    CHECK(bare_gen8_window_stable(lfb,&win) && bare_gen8_window_draw(lfb,zp,2));
    CHECK(!bare_gen8_window_end(lfb+2) && !bare_gen8_window_has_depth());
    CHECK(z_flush==4 && *(uint16_t*)(lfb+zbase)==0xbcde);
    unsigned published=window_draws;
    CHECK(bare_gen8_window_begin(lfb,&win));
    CHECK(bare_gen8_window_flat(lfb,&one) && produced!=consumed);
    unsigned flushes=publication_flushes;
    CHECK(!bare_gen8_window_end(lfb+2) && !pending && produced==consumed);
    CHECK(publication_flushes==flushes && *(uint16_t*)(lfb+8)==0x1234+published);
    published=window_draws;
    *(uint16_t*)(lfb+8)=0x1234+published;
    CHECK(bare_gen8_window_begin(lfb,&win));
    CHECK(bare_gen8_window_draw(lfb,pair,2));
    pair[0].triangle.vertices[0].x=0;
    fail=true;
    CHECK(!bare_gen8_window_end(lfb) && !enabled && worker_failed);
    CHECK(*(uint16_t*)(lfb+8)==0x1234+published);
    fail=false; enabled=true; worker_failed=false; pump=false;
    CHECK(bare_gen8_window_begin(lfb,&win));
    CHECK(bare_gen8_window_flat(lfb,&one));
    CHECK(!bare_gen8_window_end(lfb) && !enabled && worker_failed);
    CHECK(*(uint16_t*)(lfb+8)==0x1234+published);
    test_tile_rows();
    ExitProcess(0);
}
'''

with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'gen8_batch_test.c'
    source.write_text(SOURCE)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / f'gen8_batch-{arch}.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Inative', '-Ipc', '-Iefi/platform', '-DFENIX86_BUILD=1', '-ffunction-sections', '-fno-builtin')
        exe = directory / f'gen8_batch-{arch}.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: one upload per batch, ordering, RGB565 source-over, alpha test, packed formats, texture reuse and invalidation, projective window jobs, resident Z16 copy, ordering and fills, queue wrap, stalls and failure handling')
