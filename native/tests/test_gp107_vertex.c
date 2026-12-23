/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gpu_universal/gp107_guest.h"
#define CHECK(e) do { if (!(e)) return __LINE__; } while (0)
static int test(void)
{
    WgpuTriangleCommand c = {.width=640,.height=480,.pixel_bytes=2,.color=0xf800};
    WgpuTriangleTexture t = { .vertices={{0,0,3},{65536,0,3},{0,65536,3}} };
    c.vertices[1]=(WgpuTriangleVertex){10240,0,65535};
    c.vertices[2]=(WgpuTriangleVertex){5120,7680,0};
    uint32_t v[25]={0};
    v[24]=123;
    CHECK(gp107_vertices(v,24,&c,&t));
    CHECK(v[0]==0xbf800000 && v[1]==v[0] && !v[2] && v[3]==0x3f800000);
    CHECK(v[8]==v[3] && v[10]==v[3] && v[12]==v[3] && !v[16] && v[17]==v[3] && v[21]==v[3]);
    CHECK(v[24]==123);
    CHECK(gp107_vertices(v,24,&c,NULL));
    CHECK(v[4]==v[3] && !v[5] && !v[6] && v[20]==v[4]);
    c.flags=WGPU_TRIANGLE_GOURAUD;
    c.color1=0x00ff00; c.color2=255;
    CHECK(gp107_vertices(v,24,&c,NULL) && v[13]==v[3] && v[22]==v[3]);
    CHECK(!gp107_vertices(v,23,&c,NULL));
    struct gp107_draw d={.width=640,.height=480,.color_bytes=2};
    CHECK(gp107_prepare_triangle(&d,v,24,&c,NULL));
    CHECK(!d.depth_func && !d.depth_write && d.count==3);
    CHECK(!gp107_encode_draw(NULL,0,&d));
    c.flags=WGPU_TRIANGLE_DEPTH_TEST;
    CHECK(gp107_prepare_triangle(&d,v,24,&c,&t));
    CHECK(d.depth_func==WGPU_DEPTH_LESS && d.depth_write);
    c.flags|=WGPU_TRIANGLE_DEPTH_READ_ONLY | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_COMPARE_SHIFT);
    CHECK(gp107_prepare_triangle(&d,v,24,&c,&t));
    CHECK(d.depth_func==WGPU_DEPTH_GREATER && !d.depth_write);
    c.flags=WGPU_TRIANGLE_DEPTH_READ_ONLY;
    CHECK(!gp107_prepare_triangle(&d,v,24,&c,NULL));
    c.flags=WGPU_TRIANGLE_DEPTH_TEST | (9u << WGPU_TRIANGLE_COMPARE_SHIFT);
    CHECK(!gp107_prepare_triangle(&d,v,24,&c,NULL));
    c.flags=WGPU_TRIANGLE_ALPHA_TEST;
    CHECK(!gp107_prepare_triangle(&d,v,24,&c,NULL));
    t.vertices[2].q=4;
    v[0]=42;
    CHECK(!gp107_vertices(v,24,&c,&t) && v[0]==42);
    t.vertices[2].q=3;
    c.vertices[2].z=65536;
    CHECK(!gp107_vertices(v,24,&c,&t) && v[0]==42);
    return 0;
}
#ifdef _WIN32
void __stdcall ExitProcess(unsigned);
void start(void) { ExitProcess(test()); }
#else
int main(void) { return test(); }
#endif
