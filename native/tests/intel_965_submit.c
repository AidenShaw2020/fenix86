/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "../gpu_universal/intel_965_bind.h"
#include <assert.h>
#include <string.h>

static _Alignas(4096) uint32_t bar[I965_BAR_BYTES/4];
static _Alignas(4096) uint32_t ring[1024], a[1024], b[1024], status[1024];
static const I965Probe plan = {
    .bpp = 4, .ring = 0x300000, .src = 0x100000, .dst = 0x200000, .aperture = 1u << 27,
    .sequence = 123, .table = 0x80000001u, .ring_phys = 0x400000,
    .src_phys = 0x500000, .dst_phys = 0x600000, .hws_phys = 0x700000
};
enum Scenario { GOOD, NO_LEASE, LOST_LEASE, STALE, BUSY, BAD_PIXEL, HANG, NO_CLOCK,
                NO_HEAD, NO_FENCE, FAULT, REMAP, BAD_STOP, BAD_ALIAS, SHORT_BAR, COUNT };
static enum Scenario scenario;
static unsigned time_calls, barriers;

static bool owns(void *owner, const I965Probe *p)
{
    assert(owner == &scenario && p == &plan);
    return scenario != NO_LEASE && !(scenario == LOST_LEASE && barriers);
}

static void sync_pages(void *owner)
{
    assert(owner == &scenario);
    ++barriers;
    if (barriers == 1) {
        assert(!bar[I965_RING_CONTROL/4] && !bar[I965_RING_TAIL/4]);
        assert(!status[32] && ring[20] == plan.sequence);
        if (scenario == STALE) status[32] = plan.sequence;
    } else if (barriers == 3) {
        assert(bar[I965_RING_CONTROL/4] == 0 && !bar[I965_RING_START/4]);
        /* Model the reset of HEAD when START is programmed. */
        if (scenario != BAD_STOP) bar[I965_RING_HEAD/4] = 0;
    }
}

static uint64_t tick(void *owner)
{
    assert(owner == &scenario && bar[I965_RING_CONTROL/4] == 1);
    assert(bar[I965_RING_START/4] == plan.ring);
    if (++time_calls == 1) assert(!bar[I965_RING_TAIL/4]);
    else assert(bar[I965_RING_TAIL/4] == 88);
    if (time_calls == 3 && scenario != HANG && scenario != NO_CLOCK) {
        if (scenario == FAULT) bar[I965_EIR/4] = 1;
        if (scenario == REMAP) bar[I965_GTT_OFFSET/4 + 0x100] ^= 4096;
        if (scenario != NO_HEAD) bar[I965_RING_HEAD/4] = 88;
        if (scenario != NO_FENCE) status[32] = ring[20];
        for (unsigned y = 0; y < 16; ++y)
            for (unsigned x = 0; x < 16; ++x) {
                a[(y+4)*32+x+4] = ring[5];
                b[(y+8)*32+x+8] = ring[5];
            }
        if (scenario == BAD_PIXEL) b[0] ^= 1;
    }
    return scenario == NO_CLOCK ? 0 : time_calls * 1000ull;
}

static unsigned sync_count;
static void transaction_sync(void *owner)
{
    sync_count++;
    if (sync_count > 1 && sync_count <= 4) sync_pages(owner);
}

static unsigned transfers, fail_at;
static bool transfer(void *owner, const I965Probe *p, bool to_gpu)
{
    assert(owner == &scenario && p == &plan);
    assert(to_gpu == (transfers == 0));
    assert(!bar[I965_RING_CONTROL/4] && bar[I965_HWS_PGA/4] == 0x800000);
    assert(bar[I965_GTT_OFFSET/4+0x100] == 0x901001);
    return ++transfers != fail_at;
}

static void test_transaction(void)
{
    I965Reservation lease = {{0x900001, 0x901001, 0x902001}, 0x800000, 0x2a028086, transfer, 0};
    const unsigned idx[] = {I965_GTT_OFFSET/4+0x300, I965_GTT_OFFSET/4+0x100,
                            I965_GTT_OFFSET/4+0x200};
    I965ProbeIo io = {bar, ring, a, b, status, sizeof(bar), &scenario, owns, transaction_sync, tick};
    for (unsigned test = 0; test < 13; ++test) {
        memset(bar, 0, sizeof(bar));
        bar[I965_PGETBL_CTL/4] = plan.table;
        bar[I965_HWS_PGA/4] = lease.previous_hws;
        for (unsigned i = 0; i < 3; ++i) bar[idx[i]] = lease.previous[i];
        time_calls = barriers = sync_count = 0;
        transfers = 0;
        fail_at = test == 10 ? 1 : test == 11 ? 2 : 0;
        lease.transfer = test == 12 ? NULL : transfer;
        scenario = GOOD;
        switch (test) {
        case 0: break;
        case 1: scenario = BAD_PIXEL; break;
        case 2: scenario = HANG; break;
        case 3: scenario = REMAP; break;
        case 4: scenario = NO_LEASE; break;
        case 5: bar[idx[1]] = 0x999001; break;
        case 6: bar[I965_HWS_PGA/4] = 0x801000; break;
        case 7:
            bar[0x70180/4] = 0x98000000;
            bar[0x70188/4] = 4096;
            bar[0x6001c/4] = 0x3ff02ff;
            break;
        case 8: scenario = LOST_LEASE; break;
        case 9: scenario = BAD_STOP; break;
        }
        static uint32_t original[I965_BAR_BYTES/4];
        memcpy(original, bar, sizeof(bar));
        I965ProbeRun run = {0};
        I965ProbeResult r = i965_probe_transaction(&plan, &io, &lease, &run);
        unsigned saved = sync_count;
        assert(i965_probe_transaction(&plan, &io, &lease, &run) == r && sync_count == saved);
        if (test >= 10) {
            assert(r == (test == 12 ? I965_DECLINED : I965_FAULT));
            assert(run.pinned == (test != 12) && transfers == fail_at);
            assert(run.submitted == (test == 11));
            assert(!memcmp(original, bar, sizeof(bar)));
        } else if (test < 2) {
            assert(transfers == 2);
            assert(r == (test == 0 ? I965_VERIFIED : I965_BAD_PIXELS));
            assert(!run.pinned && run.submitted == 1 && run.completed == 1 && sync_count == 5);
            assert(!memcmp(original, bar, sizeof(bar)));
        } else if (test >= 4 && test <= 7) {
            assert(r == I965_DECLINED && !run.pinned && !sync_count && !run.submitted);
            assert(!memcmp(original, bar, sizeof(bar)));
        } else {
            assert(transfers == 1);
            assert(run.pinned && r == (test == 2 ? I965_TIMEOUT : I965_FAULT));
            assert(bar[I965_HWS_PGA/4] == plan.hws_phys);
            assert(bar[idx[0]] == (plan.ring_phys | 1));
            if (test == 3) assert(bar[idx[1]] == ((plan.src_phys | 1) ^ 4096));
        }
    }
}

int main(void)
{
    for (scenario = GOOD; scenario < COUNT; scenario++) {
        memset(bar, 0, sizeof(bar));
        bar[I965_PGETBL_CTL/4] = plan.table;
        bar[I965_HWS_PGA/4] = plan.hws_phys;
        bar[I965_GTT_OFFSET/4+0x100] = plan.src_phys | 1;
        bar[I965_GTT_OFFSET/4+0x200] = plan.dst_phys | 1;
        bar[I965_GTT_OFFSET/4+0x300] = plan.ring_phys | 1;
        if (scenario == BUSY) bar[I965_RING_TAIL/4] = 16;
        time_calls = barriers = 0;
        status[32] = 123;
        I965ProbeRun run = {0};
        I965ProbeIo io = {bar, ring, a, b, status, sizeof(bar), &scenario, owns, sync_pages, tick};
        if (scenario == BAD_ALIAS) io.src = ring;
        if (scenario == SHORT_BAR) io.bytes--;
        I965ProbeResult result = i965_probe_submit(&plan, &io, &run);
        unsigned ticks = time_calls;
        assert(result == i965_probe_submit(&plan, &io, &run) && ticks == time_calls);
        switch (scenario) {
        case GOOD:
        case BAD_PIXEL:
            assert(result == (scenario == GOOD ? I965_VERIFIED : I965_BAD_PIXELS));
            assert(run.submitted == 1 && run.completed == 1 && run.pinned && barriers == 3);
            break;
        case HANG:
        case NO_CLOCK:
        case NO_HEAD:
        case NO_FENCE:
            assert(result == I965_TIMEOUT && ticks == (scenario == NO_CLOCK ? 1000001u : 101u));
            assert(run.pinned && run.submitted == 1 && !run.completed && bar[I965_RING_CONTROL/4]);
            break;
        case FAULT:
        case REMAP:
        case BAD_STOP:
            assert(result == I965_FAULT && run.pinned && run.submitted == 1);
            if (scenario != BAD_STOP) assert(bar[I965_RING_CONTROL/4] && !run.completed);
            break;
        default:
            assert(result == I965_DECLINED && !run.submitted && !run.pinned && !ticks);
            assert(!bar[I965_RING_START/4] && !bar[I965_RING_CONTROL/4]);
            assert(bar[I965_RING_TAIL/4] == (scenario == BUSY ? 16u : 0u));
        }
    }
    test_transaction();
    return 0;
}
