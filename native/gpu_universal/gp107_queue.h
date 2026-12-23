/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX_GP107_QUEUE_H
#define FENIX_GP107_QUEUE_H

/* Internal to render_universal.c. Single owner of channel 0, TSG 0, runlist 0.
 * A failed transition may leave DMA active. Callers must quarantine the
 * backend, retaining its backing pages until shutdown has been verified. */
enum {
    GP107_PREEMPT = 0x2634,
    GP107_LIST_STATUS = 0x2284,
    GP107_PENDING = 1u << 20,
    GP107_CH_CONTROL = NV_PCCSR_CHANNEL_INST0 + 4,
    GP107_CH_BUSY = 0x1f00000f,
    GP107_RAMFC_PUT = 0,
    GP107_RAMFC_GET = 5,
    GP107_QUEUE_MASK = 511
};

static bool gp107_wait_idle(uint32_t reg)
{
    for (unsigned i = 0; i < 2000; ++i) {
        if (!(mmio_r32(reg) & GP107_PENDING))
            return true;
        gpu_delay_us(10);
    }
    return !(mmio_r32(reg) & GP107_PENDING);
}

static bool gp107_detach(uint32_t binding, uint32_t expected_get)
{
    if (!(binding & 0x80000000u) || expected_get > GP107_QUEUE_MASK ||
        mmio_r32(NV_PCCSR_CHANNEL_INST0) != binding ||
        !gp107_wait_idle(GP107_LIST_STATUS) || !gp107_wait_idle(GP107_PREEMPT))
        return false;

    mmio_w32(GP107_CH_CONTROL, 0x800u);
    mmio_w32(GP107_PREEMPT, 1u << 24); /* preempt the group, not just its member */
    if (!gp107_wait_idle(GP107_PREEMPT) ||
        (mmio_r32(GP107_CH_CONTROL) & GP107_CH_BUSY))
        return false;

    mmio_w32(NV_PFIFO_RUNLIST_SUBMIT, 0);
    if (!gp107_wait_idle(GP107_LIST_STATUS) ||
        (mmio_r32(GP107_CH_CONTROL) & GP107_CH_BUSY))
        return false;
    flush_dma_range(nv_inst_block, 256);
    if (((volatile uint32_t *)nv_inst_block)[GP107_RAMFC_GET] != expected_get)
        return false;
    mmio_w32(NV_PCCSR_CHANNEL_INST0, 0);
    return mmio_r32(NV_PCCSR_CHANNEL_INST0) == 0;
}

/* The previous fence must have completed. Only update the saved producer
 * while unbound. The CPU writes USERD in system memory, outside BAR1. */
static bool gp107_requeue(uint32_t binding, uint32_t put, uint64_t va, uint32_t words)
{
    if (!words || words > 0x1fffffu || (va & 3u) ||
        va >= (1ull << 40) || words * 4ull > (1ull << 40) - va ||
        !gp107_detach(binding, put))
        return false;
    const uint32_t next = (put + 1u) & GP107_QUEUE_MASK;
    nv_inst_block[GP107_RAMFC_PUT] = next;
    flush_dma_range(nv_inst_block, 256);
    nv_gpfifo_ring[2 * put] = (uint32_t)va;
    nv_gpfifo_ring[2 * put + 1] = (uint32_t)(va >> 32) | (words << 10) | (1u << 31);
    flush_dma_range(nv_gpfifo_ring + (put & ~7u) * 2, 64);
    nv_userd_page[NV_RAMUSERD_GP_PUT_DWORD] = next;
    flush_dma_range(nv_userd_page, 256);
    if ((mmio_r32(GP107_LIST_STATUS) & GP107_PENDING) ||
        mmio_r32(NV_PCCSR_CHANNEL_INST0))
        return false;
    mmio_w32(NV_PCCSR_CHANNEL_INST0, binding);
    if (mmio_r32(NV_PCCSR_CHANNEL_INST0) != binding)
        return false;
    mmio_w32(GP107_CH_CONTROL, 0x400u);
    mmio_w32(NV_PFIFO_RUNLIST_SUBMIT, 2);
    return true;
}
#endif
