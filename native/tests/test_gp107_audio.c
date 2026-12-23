/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdbool.h>
#include <stdint.h>
static unsigned writes, state, ctrl, other, hdmi, mask, err;
static unsigned mmio_r32(unsigned reg)
{
    switch(reg) {
    case 0x612004:return 0x30700f0f;
    case 0x08a15c:return mask;
    case 0x640200:return other;
    case 0x640220:return ctrl;
    case 0x640240:case 0x640260:return 0;
    case 0x616798:return hdmi;
    case 0x616548:return 0x1070;
    case 0x10ec40:return state;
    default:err++;return ~0u;
    }
}
static void mmio_w32(unsigned reg,unsigned val)
{
    ++writes;
    if(reg==0x616548){if(val!=0x1000||writes!=1)++err;}
    else if(reg==0x10ec40){state=val&3;if(val!=(writes==2?0x80000001u:0x80000003u))++err;}
    else if(reg!=0x10ec30 || (val>>8)!=writes-3 || ((val>>8)>=24 && (val&255)))++err;
}
#include "gpu_universal/gp107_audio.h"
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
static unsigned char e[256];
static void checksum(unsigned char *p){
    unsigned sum=0;
    for(unsigned i=0;i<127;i++)sum+=p[i];
    p[127]=(unsigned char)(0-sum);
}
static int test(void)
{
    uint8_t eld[24];
    for(unsigned i=1;i<7;i++)e[i]=255;
    e[8]=42;e[20]=128;e[126]=1;checksum(e);
    e[128]=2;e[129]=3;e[130]=8;e[132]=35;e[133]=9;e[134]=4;e[135]=1;checksum(e+128);
    CHECK(gp107_stereo_eld(e,256,eld)&&eld[16]==42&&eld[22]==1);
    ctrl=0x101;mask=0x40000007;hdmi=0x41020030;
    CHECK(!gp107_publish_hdmi(e,128));
    for(unsigned i=0;i<256;i++){e[i]^=1;CHECK(!gp107_publish_hdmi(e,256));e[i]^=1;}
    e[134]=2;checksum(e+128);CHECK(!gp107_publish_hdmi(e,256));
    e[134]=4;e[132]=36;checksum(e+128);CHECK(!gp107_publish_hdmi(e,256));
    e[132]=35;checksum(e+128);
    other=0x102;CHECK(!gp107_publish_hdmi(e,256));other=0;
    ctrl=0x801;CHECK(!gp107_publish_hdmi(e,256));ctrl=0x101;
    mask=0x40000001;CHECK(!gp107_publish_hdmi(e,256));mask=0x40000007;
    hdmi=0;CHECK(!gp107_publish_hdmi(e,256));hdmi=0x41020030;
    CHECK(writes==0 && !err);
    CHECK(gp107_publish_hdmi(e,256)&&writes==99&&state==3&&!err);
    CHECK(!gp107_publish_hdmi(e,256)&&writes==99);
    return 0;
}
#ifdef _WIN32
void __stdcall ExitProcess(unsigned);
void start(void) { ExitProcess(test()); }
#else
int main(void) { return test(); }
#endif
