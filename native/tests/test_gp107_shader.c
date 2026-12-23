/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gpu_universal/gp107_shader.h"
#define CHECK(e) do { if (!(e)) return __LINE__; } while (0)
static uint32_t page[1024];
static int test(void)
{
    for (unsigned i = 0; i < 1024; ++i) page[i] = 123;
    CHECK(!gp107_color_programs(NULL,1024));
    CHECK(!gp107_color_programs(page,GP107_FP/4+35));
    for (unsigned i = 0; i < 1024; ++i) CHECK(page[i] == 123);
    CHECK(gp107_color_programs(page,1024));
    for (unsigned i = 0; i < 1024; ++i)
        if (i-12u >= 36 && i-524u >= 36) CHECK(page[i] == 123);
    const uint32_t *v = page+12, *f = page+524;
    CHECK(v[0]==0x20461 && v[6]==255 && v[13]==0xff000);
    CHECK(f[0]==0x21462 && f[5]==0x80000000 && f[6]==255 && f[18]==15);
    for (unsigned i=0; i<4; ++i) {
        unsigned j = 22 + 2*i + 2*(i/3);
        uint64_t a = v[j] | ((uint64_t)v[j+1]<<32);
        uint64_t p = f[j] | ((uint64_t)f[j+1]<<32);
        CHECK((a>>52)==((i&1)?0xeff:0xefd));
        CHECK(((a>>20)&1023)==0x80+16*(i/2)-16*(i&1));
        CHECK((a&255)==4*(i/2) && ((a>>47)&3)==3);
        CHECK((p>>56)==0xe0 && ((p>>28)&1023)==128+4*i && (p&255)==i);
    }
    CHECK(v[33]==0xe3000000 && f[33]==0xe3000000);
    return 0;
}
#ifdef _WIN32
void __stdcall ExitProcess(unsigned);
void start(void) { ExitProcess(test()); }
#else
int main(void) { return test(); }
#endif
