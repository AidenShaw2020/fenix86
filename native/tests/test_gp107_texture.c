/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gpu_universal/gp107_texture.h"
#define CHECK(e) do { if (!(e)) return __LINE__; } while (0)
static uint32_t page[1024];
static int test(void)
{
    uint32_t t[9]={1}, s[9]={2};
    t[8]=s[8]=15;
    CHECK(!gp107_texture_state(t,s,4096,0,1,4096));
    CHECK(!gp107_texture_state(t,s,4096,17,9,2047));
    CHECK(!gp107_texture_state(t,s,4097,16,16,4096));
    CHECK(!gp107_texture_state(t,s,0xfffff000,64,32,8192));
    CHECK(!gp107_texture_state(t,t,4096,16,16,4096));
    CHECK(t[0]==1 && s[0]==2);
    CHECK(gp107_texture_state(t,s,4096,17,9,2048));
    CHECK(t[1]==4096 && t[2]==0x600000 && !t[3]);
    CHECK(t[4]==0xe0800010 && t[5]==0x80000008 && !t[6] && !t[7]);
    CHECK(s[0]==0x92 && s[1]==0x51 && t[8]==15 && s[8]==15);
    CHECK(!gp107_texture_programs(page,559));
    CHECK(gp107_texture_programs(page,560));
    const uint32_t *f=page+524;
    CHECK(f[6]==15 && f[18]==15 && (f[22]&255)==6);
    CHECK((f[24]&255)==4 && (f[26]&255)==5);
    CHECK(f[30]==0xa0670400 && f[31]==0xdeb80027 && f[33]==0xe3000000);
    return 0;
}
#ifdef _WIN32
void __stdcall ExitProcess(unsigned);
void start(void) { ExitProcess(test()); }
#else
int main(void) { return test(); }
#endif
