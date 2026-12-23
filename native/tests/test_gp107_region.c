/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gpu_universal/gp107_region.h"
#include "gpu_universal/gp107_sampler.h"
#define CHECK(e) do { if (!(e)) return __LINE__; } while (0)
static int test(void)
{
    WgpuTriangleCommand c={.width=640,.height=480,.pixel_bytes=2,
        .color_offset=4096,.color_pitch=1344,.depth_offset=1000000,
        .flags=WGPU_TRIANGLE_DEPTH_TEST,.vertices={{256,256,1},{1280,256,2},{256,1280,3}}};
    WgpuTriangleCommand d;
    CHECK(gp107_region(&d,&c) && d.width==64 && d.height==64);
    CHECK(d.color_offset==4096+16*1344+32 && d.depth_offset==1000000+16*1280+32);
    CHECK(d.depth_pitch==1280 && d.vertices[1].x==1024);
    for (unsigned i=0;i<10240;i++) {
        unsigned y=(i*17)%7680;
        c.vertices[0].x=c.vertices[2].x=i;
        c.vertices[0].y=c.vertices[1].y=y;
        c.vertices[1].x=i+1;
        c.vertices[2].y=y+1;
        CHECK(gp107_region(&d,&c));
        CHECK(d.width==2 && d.height==1 && d.vertices[0].x==i%32 && d.vertices[0].y==y%16);
        CHECK(d.color_offset==4096+(y/16)*1344+(i/32)*4);
        CHECK(d.depth_offset==1000000+(y/16)*1280+(i/32)*4);
        CHECK(d.vertices[2].z==3 && d.vertices[1].x<=32);
    }
    c.vertices[1].x++;
    CHECK(!gp107_region(&d,&c));
    static uint32_t code[1024];
    CHECK(gp107_texture_programs(code,1024));
    uint32_t tic[8],tsc[8];
    WgpuTriangleTexture t={.width=512,.height=512,.pixel_bytes=4};
    CHECK(gp107_sampler(tic,tsc,4096,1048576,&c,&t));
    CHECK(!gp107_sampler(tic,tsc,4096,1048575,&c,&t));
    t.width++;
    CHECK(!gp107_sampler(tic,tsc,4096,1048576,&c,&t));
    return 0;
}
#ifdef _WIN32
void __stdcall ExitProcess(unsigned);
void start(void) { ExitProcess(test()); }
#else
int main(void) { return test(); }
#endif
