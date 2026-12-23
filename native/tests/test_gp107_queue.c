/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

enum { NV_PCCSR_CHANNEL_INST0 = 0x800000, NV_PFIFO_RUNLIST_SUBMIT = 0x2274,
       NV_RAMUSERD_GP_PUT_DWORD = 0x8c / 4 };
static uint32_t nv_inst_block[64], nv_userd_page[64], nv_gpfifo_ring[1024];
static uint32_t binding, writes, delays, runs, mode, invalid;
static const uint32_t owner = 0xa0001234u;
static void gpu_delay_us(unsigned us) { delays += us; }
static void flush_dma_range(const void *p, size_t n) {
    if (p == nv_inst_block || p == nv_userd_page) {
        if (n != 256) invalid++;
    } else if (p != nv_gpfifo_ring + (nv_inst_block[5] & ~7u) * 2 || n != 64) invalid++;
}
static uint32_t mmio_r32(unsigned r) {
    switch (r) {
    case 0x800000: return binding;
    case 0x800004: return mode == 2 ? 1 : 0;
    case 0x2634: return mode == 1 && writes >= 2 ? 0x100000 : 0;
    case 0x2284: return mode == 3 && writes >= 3 ? 0x100000 : 0;
    default: invalid++; return 0;
    }
}
static void mmio_w32(unsigned r, unsigned v) {
    static const unsigned regs[] = {0x800004,0x2634,0x2274,0x800000,0x800000,0x800004,0x2274};
    static const unsigned vals[] = {0x800,0x1000000,0,0,0xa0001234u,0x400,2};
    if (writes >= 7 || regs[writes] != r || vals[writes] != v) invalid++;
    ++writes;
    if (r == 0x800000 && !(v ? mode == 5 : mode == 4)) binding = v;
    if (r == 0x2274 && v) ++runs;
}
#include "../gpu_universal/gp107_queue.h"
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
static int test(void)
{
    binding = owner;
    CHECK(!gp107_requeue(owner, 0, 0, 0));
    CHECK(!gp107_requeue(owner, 0, 1, 8));
    CHECK(!gp107_requeue(owner, 0, (1ull << 40) - 4, 2));
    CHECK(!gp107_requeue(owner, 0, 0, 0x200000));
    CHECK(!gp107_requeue(owner, 512, 0, 8));
    CHECK(!gp107_requeue(owner + 1, 0, 0, 8));
    CHECK(!writes);
    for (unsigned i = 0; i < 1024; ++i) {
        unsigned put = i & 511, next = (put + 1) & 511;
        nv_inst_block[5] = put;
        writes = 0;
        CHECK(gp107_requeue(owner, put, 0x1234567800ull, 16));
        CHECK(writes == 7 && runs == i + 1 && binding == owner);
        CHECK(nv_inst_block[0] == next && nv_userd_page[35] == next);
        CHECK(nv_gpfifo_ring[2*put] == 0x34567800);
        CHECK(nv_gpfifo_ring[2*put+1] == 0x80004012);
    }
    for (mode = 1; mode <= 6; ++mode) {
        binding = owner;
        nv_inst_block[5] = mode == 6 ? 1 : 0;
        nv_inst_block[0] = nv_userd_page[35] = 0;
        writes = delays = 0;
        CHECK(!gp107_requeue(owner, 0, 0x1000, 16));
        CHECK(runs == 1024 && writes <= 5);
        CHECK(delays == (mode == 1 || mode == 3 ? 20000u : 0u));
        if (mode != 5) CHECK(!nv_inst_block[0] && !nv_userd_page[35]);
    }
    CHECK(!invalid);
    return 0;
}
#ifdef _WIN32
void __stdcall ExitProcess(unsigned);
void start(void) { ExitProcess(test()); }
#else
int main(void) { return test(); }
#endif
