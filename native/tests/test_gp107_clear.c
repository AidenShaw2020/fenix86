/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gpu_universal/gp107_clear.h"
#define CHECK(e) do { if (!(e)) return __LINE__; } while (0)
static int test(void)
{
    uint32_t buf[38];
    for (unsigned i = 0; i < 38; ++i) buf[i] = 123;
#define TRY(n,s,r,t,x,y,w,h) gp107_encode_clear(buf+1,n,s,r,t,x,y,w,h,0,0x3f800000,0)
    CHECK(!TRY(35,8192,4,1,0,0,64,32));
    CHECK(!TRY(36,8192,8192,1,0,0,64,32));
    CHECK(!TRY(36,8192,16380,1,0,0,64,32));
    CHECK(!TRY(36,8192,4,0,0,0,64,32));
    CHECK(!TRY(36,8192,4,1,0,0,65,32));
    CHECK(!TRY(36,8192,4,1,0,0,64,33));
    CHECK(!TRY(36,8192,4,1,0,2,64,2));
    CHECK(!TRY(36,8192,4,1,32,0,32,32));
    CHECK(!TRY(36,8193,4,1,0,0,64,32));
    CHECK(!TRY(36,0xfffff000u,4,1,0,0,64,32));
    CHECK(!TRY(36,8192,5,1,0,0,64,32));
    for (unsigned i = 0; i < 38; ++i) CHECK(buf[i] == 123);
    CHECK(TRY(36,8192,4,77,32,1,64,32));
    CHECK(buf[0] == 123 && buf[37] == 123);
    const unsigned methods[] = {0,0x800,0x121c,0xff4,0xd6c,0x10f8,0xd80,0x19d0,0x110,0x1b00};
    unsigned j = 1;
    for (unsigned i = 0; i < 10; ++i) {
        CHECK(j <= 36 && (buf[j] & 0xf000ffffu) == (0x20000000u | (methods[i] >> 2)));
        j += 1 + ((buf[j] >> 16) & 0xfff);
    }
    CHECK(j == 37 && buf[2] == 0xc197 && buf[5] == 8192);
    CHECK(buf[19] == 0x400020 && buf[20] == 0x200001);
    CHECK(buf[34] == 4 && buf[35] == 77 && buf[36] == 0x1000f000);
    return 0;
}
#ifdef _WIN32
void __stdcall ExitProcess(unsigned);
void start(void) { ExitProcess(test()); }
#else
int main(void) { return test(); }
#endif
