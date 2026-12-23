/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gpu_universal/gp107_draw.h"
#define CHECK(e) do { if (!(e)) return __LINE__; } while (0)
static uint32_t buf[1024];
static int test(void)
{
    struct gp107_draw d={0x100000,0x300000,0x500000,0x600000,0x700000,0x710000,0x72000c,7,640,480,6,true,2,true,0,0,false,4};
    CHECK(gp107_extent(64)==0x42000000 && gp107_extent(1)==0x3f000000);
    CHECK(gp107_extent(640)==0x43a00000 && gp107_extent(480)==0x43700000);
    CHECK(!gp107_encode_draw(buf,32,&d) && !buf[0]);
    unsigned n=gp107_encode_draw(buf,256,&d);
    CHECK(n>120 && n<256 && buf[n-2]==7 && buf[n-3]==d.report);
    CHECK(buf[4]==d.color && buf[5]==640 && buf[6]==480);
    for (unsigned i=0;i<n;) {
        unsigned count=(buf[i]>>16)&8191;
        CHECK(count && i+count<n && buf[i]>>29==1);
        i+=count+1;
    }
    struct gp107_draw pair[2]={d,d};
    pair[1].sequence++;
    pair[1].clear=false;
    pair[1].vertex+=96*2;
    CHECK(!gp107_encode_batch(buf,1024,pair,0));
    CHECK(!gp107_encode_batch(buf,1024,pair,25));
    CHECK(!gp107_encode_batch(buf,2*n-6,pair,2));
    unsigned len=gp107_encode_batch(buf,2*n-5,pair,2);
    CHECK(len==2*n-5 && buf[len-2]==8 && buf[n-5]==0x20010000);
    pair[1].clear=true;
    CHECK(!gp107_encode_batch(buf,1024,pair,2));
    pair[1].clear=false;
    pair[1].report+=4;
    CHECK(!gp107_encode_batch(buf,1024,pair,2));
    for (unsigned f=0;f<=8;++f) {
        d.depth_func=f;
        d.depth_write=f && !(f&1);
        CHECK(gp107_encode_draw(buf,256,&d)==n);
        unsigned seen=0;
        for (unsigned i=0;i<n;i+=1+((buf[i]>>16)&8191)) {
            unsigned method=(buf[i]&8191)*4;
            if (method==0x130c) { CHECK(buf[i+1]==(f ? 0x1ff+f : 0x207)); seen|=1; }
            if (method==0x12cc) { CHECK(buf[i+1]==(f!=0)); seen|=2; }
            if (method==0x12e8) { CHECK(buf[i+1]==d.depth_write); seen|=4; }
        }
        CHECK(seen==7);
    }
    CHECK(buf[7]==0xcf && buf[10]==640*480);
    d.color_bytes=2;
    CHECK(gp107_encode_draw(buf,256,&d)==n && buf[7]==0xe8 && buf[10]==640*480/2);
    d.color_bytes=3;
    CHECK(!gp107_encode_draw(buf,256,&d));
    d.color_bytes=4;
    d.alpha_func=9;
    CHECK(!gp107_encode_draw(buf,256,&d));
    d.alpha_func=5;
    d.alpha_ref_f32=0x7f800000;
    CHECK(!gp107_encode_draw(buf,256,&d));
    d.alpha_ref_f32=0x3f000000;
    d.blend_alpha=true;
    CHECK(gp107_encode_draw(buf,256,&d)==n);
    d.depth_func=9;
    CHECK(!gp107_encode_draw(buf,256,&d));
    d.depth_func=0;
    CHECK(!gp107_encode_draw(buf,256,&d));
    d.depth_func=2;
    d.depth=d.color+4096;
    CHECK(!gp107_encode_draw(buf,256,&d));
    d.depth=0xfffff000;
    CHECK(!gp107_encode_draw(buf,256,&d));
    d.depth=0x300000; d.count=4;
    CHECK(!gp107_encode_draw(buf,256,&d));
    d.count=3; d.report=d.vertex+4;
    CHECK(!gp107_encode_draw(buf,256,&d));
    return 0;
}
#ifdef _WIN32
void __stdcall ExitProcess(unsigned);
void start(void) { ExitProcess(test()); }
#else
int main(void) { return test(); }
#endif
