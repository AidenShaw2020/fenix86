/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gpu_universal/gp107_transfer.h"
#define CHECK(e) do { if (!(e)) return __LINE__; } while (0)
static int test(void)
{
    uint32_t p[25];
    for (unsigned i = 0; i < 25; ++i) p[i] = 123;
#define TRY(n,t,l,s,w,h,u,f,q) gp107_encode_transfer(p,n,t,l,s,w,h,u,f,q)
    CHECK(!TRY(23,4096,16384,256,256,32,1,4,1));
    CHECK(!TRY(24,4097,16384,256,256,32,1,4,1));
    CHECK(!TRY(24,4096,8192,256,256,32,1,4,1));
    CHECK(!TRY(24,4096,16384,256,256,32,1,12284,1));
    CHECK(!TRY(24,4096,16384,256,256,32,1,24572,1));
    CHECK(!TRY(24,4096,16384,256,258,32,1,4,1));
    CHECK(!TRY(24,4096,16384,256,0,32,1,4,1));
    CHECK(!TRY(24,4096,16384,256,256,0,1,4,1));
    CHECK(!TRY(24,4096,16384,256,256,32,1,4,0));
    CHECK(!TRY(24,0xfffff000u,16384,256,256,32,1,4,1));
    CHECK(!TRY(24,4096,0xfffff000u,256,256,32,1,4,1));
    CHECK(!TRY(24,4096,8192,256,194,17,1,4,1));
    for (unsigned i=0;i<25;++i) CHECK(p[i]==123);
    for (unsigned up=0;up<2;++up) {
        CHECK(TRY(24,4096,16384,320,252,31,up,4,1234));
        CHECK(p[0]==0x20018000 && p[1]==0xc0b5 && p[4]==4 && p[5]==1234);
        CHECK(p[6]==(up?0x200681c3u:0x200681cau) && p[8]==256 && p[9]==31);
        CHECK(p[15]==(up?16384u:4096u) && p[17]==(up?4096u:16384u));
        CHECK(p[18]==(up?320u:256u) && p[19]==(up?256u:320u));
        CHECK(p[20]==252 && p[21]==31 && p[23]==(up?0x28eu:0x30eu));
        CHECK(p[24]==123);
    }
    return 0;
}
#ifdef _WIN32
void __stdcall ExitProcess(unsigned);
void start(void) { ExitProcess(test()); }
#else
int main(void) { return test(); }
#endif
