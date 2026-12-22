/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Bare-metal AMD-Vi (ACPI IVRS) IOMMU manager for Fenix86 universal GPU driver.
 * References: AMD I/O Virtualization Technology (IOMMU) Specification Rev 3.09 (48882)
 * and Linux drivers/iommu/amd/{init.c,iommu.c,amd_iommu_types.h}.
 *
 * Security invariants:
 *   - NEVER disables an enabled IOMMU (never clears MMIO_CONTROL.IommuEn).
 *   - NEVER takes over or trusts foreign active AMD-Vi tables (IommuEn == 1 ALWAYS fails closed, even with IVMD).
 *   - NEVER takes over a shared IVHD (ALL, multi-device range, alias/special, >1 endpoint) with a GPU-only DTE table.
 *   - Only claims a dedicated single-endpoint GPU IVHD with IommuEn == 0, isolating all other BDFs (DTE.V=0). */
#include "iommu_amdvi.h"
#include "x86.h"
#include <stddef.h>
#include <stdlib.h>

/* AMD IOMMU MMIO register offsets (Spec Section 3.2) */
#define AMDVI_DEVTAB_BASE_REG    0x0000u
#define AMDVI_CMDBUF_BASE_REG    0x0008u
#define AMDVI_EVTLOG_BASE_REG    0x0010u
#define AMDVI_CONTROL_REG        0x0018u
#define AMDVI_EXT_FEATURES_REG   0x0030u
#define AMDVI_CMDBUF_HEAD_REG    0x2000u
#define AMDVI_CMDBUF_TAIL_REG    0x2008u
#define AMDVI_EVTLOG_HEAD_REG    0x2010u
#define AMDVI_EVTLOG_TAIL_REG    0x2018u
#define AMDVI_STATUS_REG         0x2020u

#define AMDVI_CTRL_IOMMU_EN      (1ull << 0)
#define AMDVI_CTRL_EVTLOG_EN     (1ull << 2)
#define AMDVI_CTRL_CMDBUF_EN     (1ull << 12)

#define AMDVI_CMD_COMPLETION_WAIT    0x01u
#define AMDVI_CMD_INVAL_DEVTAB_ENTRY 0x02u
#define AMDVI_CMD_INVAL_IOMMU_PAGES  0x03u
#define AMDVI_CMD_INVAL_IOMMU_ALL    0x08u

#define AMDVI_DOMAIN_ID          1u
#define AMDVI_POLL_LIMIT         10000u

/* 256 MiB 32-bit-safe IOVA aperture: 0x80000000..0x8FFFFFFF (L3[2] -> L2[0..127] -> L1[0..511]) */
#define AMDVI_IOVA_BASE          UINT64_C(0x80000000)
#define AMDVI_IOVA_PD_SLOTS      128u
#define AMDVI_IOVA_MAX_PAGES     (AMDVI_IOVA_PD_SLOTS * 512u)

/* Static Device Table covers Bus 0 & Bus 1 (4 x 4 KiB = 512 DTEs) with zero heap overhead;
 * discrete PCIe GPUs on Bus 2..255 dynamically allocate up to 512 x 4 KiB (2 MiB, all 65536 BDFs)
 * and verify physical contiguity across every 4 KiB page before programming MMIO_DEVTAB_BASE[8:0]. */
#define AMDVI_DEVTAB_STATIC_PAGES 4u
#define AMDVI_DEVTAB_MAX_PAGES    512u

/* AMD IOMMU v1 PTE bits (Spec Table 12): PR=bit0, NextLevel=bits[11:9], IR=bit61, IW=bit62 */
#define AMDVI_PTE_PR             (1ull << 0)
#define AMDVI_PTE_IR             (1ull << 61)
#define AMDVI_PTE_IW             (1ull << 62)
#define AMDVI_PTE_RW             (AMDVI_PTE_PR | AMDVI_PTE_IR | AMDVI_PTE_IW)

/* AMD IOMMU DTE bits (Spec Table 7): V=bit0, TV=bit1, Mode=bits[11:9] (3 = 3-level), IR=bit61, IW=bit62 */
#define AMDVI_DTE_V              (1ull << 0)
#define AMDVI_DTE_TV             (1ull << 1)
#define AMDVI_DTE_MODE_3LVL      (3ull << 9)

static const BareGpuMmioHooks *amdvi_mmio_hooks;
static BareIommuAmdViMode amdvi_mode = BARE_AMDVI_MODE_NONE;
static uintptr_t amdvi_reg_base;
static uint16_t amdvi_target_bdf;
static uint32_t amdvi_target_pci_addr;
static uint32_t amdvi_cmd_tail;
static uint32_t amdvi_wait_seq;
#if UINTPTR_MAX > UINT32_MAX
static const BareBoot *amdvi_boot;
#endif

/* Guaranteed 4 KiB-aligned static pool:
 *   pages 0..3: Device Table (16 KiB, 512 x 32B DTE)
 *   page  4:    Command Buffer (4 KiB, 256 x 16B)
 *   page  5:    Event Log (4 KiB, 256 x 16B)
 *   page  6:    Host Page Table L3 (4 KiB)
 *   page  7:    Host Page Table L2 (4 KiB)
 *   page  8:    Completion Wait Store Page (4 KiB) */
static uint8_t amdvi_table_pool[10u * 4096u];
static uint64_t *amdvi_devtab;
static void *amdvi_devtab_dyn_raw;
static uint32_t amdvi_devtab_pages;
static uint32_t *amdvi_cmdbuf;
static uint32_t *amdvi_evtlog;
static uint64_t *amdvi_l3_tbl;
static uint64_t *amdvi_l2_tbl;
static volatile uint64_t *amdvi_comp_page;

static void *amdvi_l1_raw[AMDVI_IOVA_PD_SLOTS];
static uint64_t *amdvi_l1_aligned[AMDVI_IOVA_PD_SLOTS];
static uint32_t amdvi_next_iova_page;

static void amdvi_init_aligned_tables(void)
{
    uintptr_t base = ((uintptr_t)amdvi_table_pool + 4095u) & ~(uintptr_t)4095u;
    if (!amdvi_devtab_dyn_raw) {
        amdvi_devtab = (uint64_t *)(base + 0u * 4096u);
        amdvi_devtab_pages = AMDVI_DEVTAB_STATIC_PAGES;
    }
    amdvi_cmdbuf    = (uint32_t *)(base + 4u * 4096u);
    amdvi_evtlog    = (uint32_t *)(base + 5u * 4096u);
    amdvi_l3_tbl    = (uint64_t *)(base + 6u * 4096u);
    amdvi_l2_tbl    = (uint64_t *)(base + 7u * 4096u);
    amdvi_comp_page = (volatile uint64_t *)(base + 8u * 4096u);
}

static void amdvi_zero(void *p, size_t n)
{
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0; i < n; ++i) b[i] = 0u;
}

static uint32_t amdvi_r32_at(uintptr_t base, uint32_t off)
{
    if (amdvi_mmio_hooks && amdvi_mmio_hooks->read32)
        return amdvi_mmio_hooks->read32(amdvi_mmio_hooks->ctx, base, off);
    return *(const volatile uint32_t *)(base + off);
}

static void amdvi_w32_at(uintptr_t base, uint32_t off, uint32_t val)
{
    if (amdvi_mmio_hooks && amdvi_mmio_hooks->write32) {
        amdvi_mmio_hooks->write32(amdvi_mmio_hooks->ctx, base, off, val);
        return;
    }
    *(volatile uint32_t *)(base + off) = val;
}

static uint64_t amdvi_r64_at(uintptr_t base, uint32_t off)
{
    const uint32_t lo = amdvi_r32_at(base, off);
    const uint32_t hi = amdvi_r32_at(base, off + 4u);
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static void amdvi_w64_at(uintptr_t base, uint32_t off, uint64_t val)
{
    amdvi_w32_at(base, off, (uint32_t)val);
    amdvi_w32_at(base, off + 4u, (uint32_t)(val >> 32));
}

static void amdvi_clflush(const void *ptr, uint32_t bytes)
{
    if (amdvi_mmio_hooks != NULL) {
        __asm__ volatile("" ::: "memory");
        return;
    }
    const uintptr_t start = (uintptr_t)ptr & ~(uintptr_t)63u;
    const uintptr_t end = (uintptr_t)ptr + (uintptr_t)bytes;
    for (uintptr_t a = start; a < end; a += 64u)
        __asm__ volatile("clflush (%0)" :: "r"(a) : "memory");
#if defined(__x86_64__)
    __asm__ volatile("mfence" ::: "memory");
#else
    __asm__ volatile("lock addl $0, (%%esp)" ::: "memory", "cc");
#endif
}

static bool amdvi_cpu_to_phys(const void *cpu_ptr, uint64_t *out_pa)
{
    if (!cpu_ptr || !out_pa) return false;
#if UINTPTR_MAX > UINT32_MAX
    if (amdvi_boot != NULL && amdvi_mmio_hooks == NULL) {
        const uint64_t va = (uint64_t)(uintptr_t)cpu_ptr;
        const uint64_t cr3 = (uint64_t)(bare_page_root() & ~(uintptr_t)0xFFFu);
        if (!cr3) return false;
        const uint64_t *pml4 = (const uint64_t *)(uintptr_t)cr3;
        const uint64_t e4 = pml4[(va >> 39) & 0x1FFu];
        if (!(e4 & 1ull)) return false;
        const uint64_t *pdpt = (const uint64_t *)(uintptr_t)(e4 & 0x000FFFFFFFFFF000ull);
        const uint64_t e3 = pdpt[(va >> 30) & 0x1FFu];
        if (!(e3 & 1ull)) return false;
        if (e3 & (1ull << 7)) {
            *out_pa = (e3 & 0x000FFFFFC0000000ull) | (va & 0x3FFFFFFFull);
            return true;
        }
        const uint64_t *pd = (const uint64_t *)(uintptr_t)(e3 & 0x000FFFFFFFFFF000ull);
        const uint64_t e2 = pd[(va >> 21) & 0x1FFu];
        if (!(e2 & 1ull)) return false;
        if (e2 & (1ull << 7)) {
            *out_pa = (e2 & 0x000FFFFFFFE00000ull) | (va & 0x1FFFFFull);
            return true;
        }
        const uint64_t *pt = (const uint64_t *)(uintptr_t)(e2 & 0x000FFFFFFFFFF000ull);
        const uint64_t e1 = pt[(va >> 12) & 0x1FFu];
        if (!(e1 & 1ull)) return false;
        *out_pa = (e1 & 0x000FFFFFFFFFF000ull) | (va & 0xFFFull);
        return true;
    }
#endif
    *out_pa = (uint64_t)(uintptr_t)cpu_ptr;
    return true;
}

static void amdvi_cmd_push(uint32_t dw0, uint32_t dw1, uint32_t dw2, uint32_t dw3)
{
    const uint32_t idx = (amdvi_cmd_tail >> 2) & 0x3FCu; /* 256 entries x 4 dwords = 1024 dwords */
    amdvi_cmdbuf[idx + 0u] = dw0;
    amdvi_cmdbuf[idx + 1u] = dw1;
    amdvi_cmdbuf[idx + 2u] = dw2;
    amdvi_cmdbuf[idx + 3u] = dw3;
    amdvi_clflush(&amdvi_cmdbuf[idx], 16u);
    amdvi_cmd_tail = (amdvi_cmd_tail + 16u) & 0xFFFu;
}

static bool amdvi_cmd_flush_and_wait(void)
{
    uint64_t comp_pa = 0ull;
    if (!amdvi_cpu_to_phys((const void *)amdvi_comp_page, &comp_pa))
        return false;
    amdvi_wait_seq++;
    if (amdvi_wait_seq == 0u) amdvi_wait_seq = 1u;
    const uint32_t seq = amdvi_wait_seq;
    *amdvi_comp_page = 0ull;
    amdvi_clflush((const void *)amdvi_comp_page, 64u);

    /* COMPLETION_WAIT (Opcode 0x01): S=1 (bit 0) -> write seq to comp_pa */
    const uint32_t dw0 = ((uint32_t)comp_pa & 0xFFFFFFF8u) | 1u;
    const uint32_t dw1 = (AMDVI_CMD_COMPLETION_WAIT << 28) | ((uint32_t)(comp_pa >> 32) & 0xFFFFFu);
    amdvi_cmd_push(dw0, dw1, seq, 0u);
    amdvi_w64_at(amdvi_reg_base, AMDVI_CMDBUF_TAIL_REG, (uint64_t)amdvi_cmd_tail);

    for (uint32_t i = 0u; i < AMDVI_POLL_LIMIT; ++i) {
        amdvi_clflush((const void *)amdvi_comp_page, 64u);
        const uint64_t got = __atomic_load_n(amdvi_comp_page, __ATOMIC_ACQUIRE);
        const uint64_t head = amdvi_r64_at(amdvi_reg_base, AMDVI_CMDBUF_HEAD_REG) & 0x7FF0ull;
        if ((uint32_t)got == seq && head == (uint64_t)amdvi_cmd_tail)
            return true;
    }
    return false;
}

static bool amdvi_inval_devtab_and_all_pages(uint16_t bdf)
{
    amdvi_cmd_push((uint32_t)bdf, AMDVI_CMD_INVAL_DEVTAB_ENTRY << 28, 0u, 0u);
    /* Spec Section 3.4.3: full-domain flush with S=1 (bit 0) and PDE=1 (bit 1) -> 0xFFFFF003 */
    amdvi_cmd_push(0u, (AMDVI_CMD_INVAL_IOMMU_PAGES << 28) | AMDVI_DOMAIN_ID, 0xFFFFF003u, 0x7FFFFFFFu);
    return amdvi_cmd_flush_and_wait();
}

static bool amdvi_inval_all(void)
{
    amdvi_cmd_push(0u, AMDVI_CMD_INVAL_IOMMU_ALL << 28, 0u, 0u);
    return amdvi_cmd_flush_and_wait();
}

static bool amdvi_inval_page(uint64_t iova, bool flush_pde)
{
    const uint32_t flags = flush_pde ? 2u : 0u; /* PDE=bit1 when a new L2->L1 PDE was populated */
    amdvi_cmd_push(0u, (AMDVI_CMD_INVAL_IOMMU_PAGES << 28) | AMDVI_DOMAIN_ID,
                   (uint32_t)(iova & ~0xFFFull) | flags, (uint32_t)(iova >> 32));
    return amdvi_cmd_flush_and_wait();
}

/* BareGpuDmaOps callbacks */
static bool amdvi_ops_iommu_active(void *ctx)
{
    (void)ctx;
    return (amdvi_mode == BARE_AMDVI_MODE_OWNED);
}

static bool amdvi_ops_translate_dma(void *ctx, const void *cpu_ptr, size_t len, uint64_t *out_dma)
{
    (void)ctx; (void)len;
    if (amdvi_mode == BARE_AMDVI_MODE_OWNED)
        return false; /* Must use map_dma to obtain IOVA */
    return amdvi_cpu_to_phys(cpu_ptr, out_dma);
}

static bool amdvi_ensure_l1_slot(uint32_t pd_slot, bool *out_created)
{
    if (amdvi_l1_aligned[pd_slot])
        return true;
    void *raw = malloc(8192u);
    if (!raw) return false;
    uintptr_t al = ((uintptr_t)raw + 4095u) & ~(uintptr_t)4095u;
    uint64_t *l1 = (uint64_t *)al;
    amdvi_zero(l1, 4096u);
    uint64_t l1_pa = 0ull;
    if (!amdvi_cpu_to_phys(l1, &l1_pa)) {
        free(raw);
        return false;
    }
    amdvi_clflush(l1, 4096u);
    amdvi_l1_raw[pd_slot] = raw;
    amdvi_l1_aligned[pd_slot] = l1;
    /* L2 entry -> L1 table: NextLevel = 1 (bits [11:9]) | IR | IW | PR */
    amdvi_l2_tbl[pd_slot] = (l1_pa & 0x000FFFFFFFFFF000ull) | (1ull << 9) | AMDVI_PTE_RW;
    amdvi_clflush(&amdvi_l2_tbl[pd_slot], 64u);
    if (out_created) *out_created = true;
    return true;
}

static bool amdvi_ops_map_dma(void *ctx, uint32_t pci_address, const void *cpu_ptr, size_t len,
                              uint32_t dma_flags, uint64_t *out_iova, uint64_t *out_handle)
{
    (void)ctx;
    if (!cpu_ptr || len == 0u || len > 256u * 4096u || !out_iova || !out_handle)
        return false;
    if (pci_address != amdvi_target_pci_addr || amdvi_mode != BARE_AMDVI_MODE_OWNED)
        return false;

    /* Enforce least-privilege IR/IW leaf permissions from dma_flags (reject 0 / unknown flags) */
    if ((dma_flags & ~(uint32_t)(BARE_GPU_DMA_READ | BARE_GPU_DMA_WRITE)) != 0u ||
        (dma_flags & (BARE_GPU_DMA_READ | BARE_GPU_DMA_WRITE)) == 0u)
        return false;
    uint64_t pte_perm = AMDVI_PTE_PR;
    if (dma_flags & BARE_GPU_DMA_READ)  pte_perm |= AMDVI_PTE_IR;
    if (dma_flags & BARE_GPU_DMA_WRITE) pte_perm |= AMDVI_PTE_IW;

    const uint32_t pages = (uint32_t)((len + 4095u) >> 12);
    if (pages == 0u || pages > 256u)
        return false;

    uint32_t start_pg = AMDVI_IOVA_MAX_PAGES;
    for (uint32_t probe = 0u; probe + pages <= AMDVI_IOVA_MAX_PAGES; ) {
        const uint32_t cand = (amdvi_next_iova_page + probe) % (AMDVI_IOVA_MAX_PAGES - pages + 1u);
        bool all_free = true;
        for (uint32_t j = 0u; j < pages; ++j) {
            const uint32_t pg = cand + j;
            const uint32_t pd_i = pg >> 9, pt_i = pg & 0x1FFu;
            if (amdvi_l1_aligned[pd_i] && (amdvi_l1_aligned[pd_i][pt_i] & AMDVI_PTE_PR) != 0ull) {
                all_free = false;
                probe += j + 1u;
                break;
            }
        }
        if (all_free) { start_pg = cand; break; }
    }
    if (start_pg >= AMDVI_IOVA_MAX_PAGES)
        return false;

    bool created_pde = false;
    for (uint32_t j = 0u; j < pages; ++j) {
        const uint32_t pg = start_pg + j;
        const uint32_t pd_i = pg >> 9, pt_i = pg & 0x1FFu;
        uint64_t pa = 0ull;
        if (!amdvi_cpu_to_phys((const uint8_t *)cpu_ptr + (size_t)j * 4096u, &pa) ||
            (pa & 0xFFFull) != 0ull || !amdvi_ensure_l1_slot(pd_i, &created_pde)) {
            for (uint32_t k = 0u; k < j; ++k) {
                const uint32_t rpg = start_pg + k;
                amdvi_l1_aligned[rpg >> 9][rpg & 0x1FFu] = 0ull;
                amdvi_clflush(&amdvi_l1_aligned[rpg >> 9][rpg & 0x1FFu], 64u);
            }
            return false;
        }
        amdvi_l1_aligned[pd_i][pt_i] = (pa & 0x000FFFFFFFFFF000ull) | pte_perm;
        amdvi_clflush(&amdvi_l1_aligned[pd_i][pt_i], 64u);
    }

    const uint64_t iova_base = AMDVI_IOVA_BASE + (uint64_t)start_pg * 4096ull;
    const bool inv_ok = (pages == 1u) ? amdvi_inval_page(iova_base, created_pde)
                                      : amdvi_inval_devtab_and_all_pages(amdvi_target_bdf);
    if (!inv_ok) {
        for (uint32_t j = 0u; j < pages; ++j) {
            const uint32_t rpg = start_pg + j;
            amdvi_l1_aligned[rpg >> 9][rpg & 0x1FFu] = 0ull;
            amdvi_clflush(&amdvi_l1_aligned[rpg >> 9][rpg & 0x1FFu], 64u);
        }
        return false;
    }

    amdvi_next_iova_page = (start_pg + pages) % AMDVI_IOVA_MAX_PAGES;
    *out_iova = iova_base;
    *out_handle = ((uint64_t)pages << 32) | (uint64_t)(start_pg + 1u);
    return true;
}

static void amdvi_ops_unmap_dma(void *ctx, uint64_t handle)
{
    (void)ctx;
    if (amdvi_mode != BARE_AMDVI_MODE_OWNED || handle == 0ull)
        return;
    const uint32_t raw_lo = (uint32_t)(handle & 0xFFFFFFFFull);
    const uint32_t pages  = (uint32_t)(handle >> 32);
    if (raw_lo == 0u || pages == 0u || pages > 256u)
        return;
    const uint32_t start_pg = raw_lo - 1u;
    if (start_pg >= AMDVI_IOVA_MAX_PAGES || pages > AMDVI_IOVA_MAX_PAGES - start_pg)
        return;
    for (uint32_t j = 0u; j < pages; ++j) {
        const uint32_t pg = start_pg + j;
        const uint32_t pd_i = pg >> 9, pt_i = pg & 0x1FFu;
        if (amdvi_l1_aligned[pd_i]) {
            amdvi_l1_aligned[pd_i][pt_i] = 0ull;
            amdvi_clflush(&amdvi_l1_aligned[pd_i][pt_i], 64u);
        }
    }
    if (pages == 1u)
        (void)amdvi_inval_page(AMDVI_IOVA_BASE + (uint64_t)start_pg * 4096ull, false);
    else
        (void)amdvi_inval_devtab_and_all_pages(amdvi_target_bdf);
}

static BareGpuDmaOps amdvi_dma_ops = {
    .ctx           = NULL,
    .translate_dma = amdvi_ops_translate_dma,
    .iommu_active  = amdvi_ops_iommu_active,
    .map_dma       = amdvi_ops_map_dma,
    .unmap_dma     = amdvi_ops_unmap_dma,
    .max_dma_addr  = 0xFFFFFFFFull,
    .iommu_managed = true,
};

void bare_iommu_amdvi_set_mmio_hooks(const BareGpuMmioHooks *hooks)
{
    amdvi_mmio_hooks = hooks;
}

bool bare_iommu_amdvi_using_hooks(void)
{
    return amdvi_mmio_hooks != NULL;
}

BareIommuAmdViMode bare_iommu_amdvi_mode(void)
{
    return amdvi_mode;
}

static void amdvi_fill_block_all_devtab(uint64_t *dt, uint32_t pages)
{
    /* AMD IOMMU Spec 3.09 Section 2.2.2.1:
     * V=0 means translation disabled (PASSTHROUGH!), whereas V=1 | TV=1 | Mode=0 | IR=0 | IW=0 (0x3)
     * strictly BLOCKS all DMA reads and writes from the device! */
    const uint32_t dte_count = pages * 128u;
    for (uint32_t i = 0u; i < dte_count; ++i) {
        dt[i * 4u + 0u] = AMDVI_DTE_V | AMDVI_DTE_TV;
        dt[i * 4u + 1u] = 0ull;
        dt[i * 4u + 2u] = 0ull;
        dt[i * 4u + 3u] = 0ull;
    }
}

void bare_iommu_amdvi_detach(void)
{
    amdvi_init_aligned_tables();
    bool hw_flushed = true;
    if (amdvi_mode == BARE_AMDVI_MODE_OWNED && amdvi_reg_base != 0u) {
        /* Set GPU DTE to block-all (V=1, TV=1, Mode=0, IR=0, IW=0), flush DTE + pages, NEVER disable IommuEn! */
        uint64_t *dte = &amdvi_devtab[(uint32_t)amdvi_target_bdf * 4u];
        dte[0] = AMDVI_DTE_V | AMDVI_DTE_TV; dte[1] = 0ull; dte[2] = 0ull; dte[3] = 0ull;
        amdvi_clflush(dte, 64u);
        hw_flushed = amdvi_inval_devtab_and_all_pages(amdvi_target_bdf);

        /* Security: Before freeing any dynamic Device Table while IommuEn stays 1, repoint
         * MMIO_DEVTAB_BASE back to the block-all static table and flush with INVALIDATE_IOMMU_ALL
         * so hardware can NEVER experience use-after-free on a freed heap Device Table! */
        if (amdvi_devtab_dyn_raw != NULL) {
            uintptr_t base = ((uintptr_t)amdvi_table_pool + 4095u) & ~(uintptr_t)4095u;
            uint64_t *static_dt = (uint64_t *)base;
            amdvi_fill_block_all_devtab(static_dt, AMDVI_DEVTAB_STATIC_PAGES);
            amdvi_clflush(static_dt, AMDVI_DEVTAB_STATIC_PAGES * 4096u);
            uint64_t static_pa = 0ull;
            if (amdvi_cpu_to_phys(static_dt, &static_pa)) {
                amdvi_w64_at(amdvi_reg_base, AMDVI_DEVTAB_BASE_REG,
                             (static_pa & 0x000FFFFFFFFFF000ull) | (uint64_t)(AMDVI_DEVTAB_STATIC_PAGES - 1u));
                hw_flushed = amdvi_inval_all() && hw_flushed;
            } else {
                hw_flushed = false;
            }
        }
    }
    /* Only free heap tables if hardware confirmed completion (or IOMMU was never armed). */
    if (hw_flushed || amdvi_mode != BARE_AMDVI_MODE_OWNED) {
        for (uint32_t i = 0u; i < AMDVI_IOVA_PD_SLOTS; ++i) {
            if (amdvi_l1_raw[i]) {
                free(amdvi_l1_raw[i]);
                amdvi_l1_raw[i] = NULL;
                amdvi_l1_aligned[i] = NULL;
            }
        }
        if (amdvi_devtab_dyn_raw) {
            amdvi_zero(amdvi_devtab, (size_t)amdvi_devtab_pages * 4096u);
            free(amdvi_devtab_dyn_raw);
            amdvi_devtab_dyn_raw = NULL;
        }
    }
    uintptr_t sbase = ((uintptr_t)amdvi_table_pool + 4095u) & ~(uintptr_t)4095u;
    amdvi_devtab = (uint64_t *)sbase;
    amdvi_fill_block_all_devtab(amdvi_devtab, AMDVI_DEVTAB_STATIC_PAGES);
    amdvi_clflush(amdvi_devtab, AMDVI_DEVTAB_STATIC_PAGES * 4096u);
    amdvi_devtab_pages = AMDVI_DEVTAB_STATIC_PAGES;
    amdvi_zero(amdvi_l3_tbl, 4096u);
    amdvi_zero(amdvi_l2_tbl, 4096u);
    *amdvi_comp_page = 0ull;
    amdvi_next_iova_page = 0u;
    amdvi_reg_base = 0u;
    amdvi_mode = BARE_AMDVI_MODE_NONE;
}

/* Parse IVHD Device Table Entries (AMD IOMMU Spec Section 5.2.2.1).
 * Returns false on malformed entry length.
 * Sets *out_covers_gpu = true if target_bdf is covered by this IVHD.
 * Sets *out_dedicated  = true ONLY if this IVHD covers exclusively the single direct endpoint target_bdf. */
static bool parse_ivhd_entries(const uint8_t *entries, uint32_t len, uint16_t target_bdf,
                               bool *out_covers_gpu, bool *out_dedicated)
{
    bool covers = false;
    bool has_shared = false;
    bool in_range = false;
    uint16_t range_start = 0u;
    uint32_t single_count = 0u;
    bool single_matched = false;

    uint32_t off = 0u;
    while (off < len) {
        const uint8_t type = entries[off];
        uint32_t elen = 0u;
        if (type < 0x40u) {
            elen = 4u;
        } else if (type < 0x80u) {
            elen = 8u;
        } else if (type == 0xF0u) { /* ACPI HID (variable length) */
            if (off + 22u > len) return false;
            elen = 22u + (uint32_t)entries[off + 21u];
        } else {
            return false; /* Unknown IVHD entry type -> fail-closed */
        }
        if (elen == 0u || off + elen > len)
            return false;

        const uint16_t devid = (uint16_t)(entries[off + 1u] | ((uint16_t)entries[off + 2u] << 8));
        if (type == 0x00u) {
            /* Padding */
        } else if (type == 0x01u) { /* ALL */
            covers = true;
            has_shared = true;
        } else if (type == 0x02u || type == 0x46u) { /* SELECT or EXT_SELECT */
            single_count++;
            if (devid == target_bdf) {
                covers = true;
                single_matched = true;
            } else {
                has_shared = true;
            }
        } else if (type == 0x03u || type == 0x43u || type == 0x47u) { /* START_OF_RANGE */
            in_range = true;
            range_start = devid;
            if (type == 0x43u) has_shared = true; /* ALIAS_START_OF_RANGE */
        } else if (type == 0x04u) { /* END_OF_RANGE */
            if (!in_range || devid < range_start)
                return false;
            if (target_bdf >= range_start && target_bdf <= devid)
                covers = true;
            if (devid != range_start || range_start != target_bdf)
                has_shared = true;
            else {
                single_count++;
                single_matched = true;
            }
            in_range = false;
        } else if (type == 0x42u) { /* ALIAS_SELECT */
            has_shared = true;
            const uint16_t alias_id = (uint16_t)(entries[off + 5u] | ((uint16_t)entries[off + 6u] << 8));
            if (devid == target_bdf || alias_id == target_bdf) covers = true;
        } else if (type == 0x48u || type == 0xF0u) { /* SPECIAL_DEVICE / ACPI_HID */
            has_shared = true;
        } else {
            return false; /* Unrecognized IVHD entry subtype -> fail-closed */
        }
        off += elen;
    }
    if (in_range)
        return false;

    *out_covers_gpu = covers;
    *out_dedicated = (!has_shared && single_count == 1u && single_matched);
    return true;
}

bool bare_iommu_amdvi_attach(const BareBoot *boot, uint32_t pci_address, const BareGpuDmaOps **out_ops)
{
    bare_iommu_amdvi_detach();
    if (out_ops) *out_ops = NULL;
#if UINTPTR_MAX > UINT32_MAX
    amdvi_boot = boot;
#endif
    if (!boot || !boot->rsdp) return true;

    const uint8_t *ivrs = bare_acpi_table(boot, "IVRS");
    if (!ivrs) return true;

    const uint32_t ivrs_len = (uint32_t)ivrs[4] | ((uint32_t)ivrs[5] << 8) |
                              ((uint32_t)ivrs[6] << 16) | ((uint32_t)ivrs[7] << 24);
    if (ivrs_len < 48u) {
        amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
        return false;
    }

    const uint8_t bus  = (uint8_t)((pci_address >> 16) & 0xFFu);
    const uint8_t dev  = (uint8_t)((pci_address >> 11) & 0x1Fu);
    const uint8_t func = (uint8_t)((pci_address >> 8) & 0x07u);
    amdvi_target_bdf = (uint16_t)(((uint16_t)bus << 8) | ((uint16_t)dev << 3) | (uint16_t)func);
    amdvi_target_pci_addr = pci_address;

    uint64_t dedicated_ivhd_base = 0ull;
    bool any_shared_covers_gpu = false;
    bool multiple_ivhds_cover_gpu = false;
    bool ivmd_covers_gpu = false;
    uint32_t off = 48u;
    while (off + 4u <= ivrs_len) {
        const uint8_t type = ivrs[off];
        const uint16_t slen = (uint16_t)(ivrs[off + 2u] | ((uint16_t)ivrs[off + 3u] << 8));
        if (slen < 4u || off + slen > ivrs_len) {
            amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
            return false;
        }
        if (type == 0x10u || type == 0x11u || type == 0x40u) {
            const uint32_t hdr_len = (type == 0x10u) ? 24u : 40u;
            if (slen < hdr_len) {
                amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
                return false;
            }
            const uint16_t seg = (uint16_t)(ivrs[off + 16u] | ((uint16_t)ivrs[off + 17u] << 8));
            if (seg == 0u) {
                uint64_t reg_base = 0ull;
                for (unsigned b = 0u; b < 8u; ++b)
                    reg_base |= (uint64_t)ivrs[off + 8u + b] << (b * 8u);
                /* AMD IOMMU MMIO base MUST be non-zero and 16 KiB-aligned (Spec Section 3.2) */
                if (reg_base == 0ull || (reg_base & 0x3FFFull) != 0ull ||
                    (sizeof(uintptr_t) == 4u && reg_base >= 0x100000000ull && amdvi_mmio_hooks == NULL)) {
                    amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
                    return false;
                }
                bool covers_gpu = false, is_dedicated = false;
                if (!parse_ivhd_entries(ivrs + off + hdr_len, (uint32_t)(slen - hdr_len),
                                        amdvi_target_bdf, &covers_gpu, &is_dedicated)) {
                    amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
                    return false;
                }
                if (covers_gpu) {
                    const uint64_t ctrl = amdvi_r64_at((uintptr_t)reg_base, AMDVI_CONTROL_REG);
                    /* Rule 1: ANY IVHD covering the GPU with foreign active IommuEn=1 (or CmdBufEn/EvtLogEn
                     * already armed by foreign firmware, or dead MMIO) MUST fail closed, even with IVMD! */
                    if (ctrl == 0xFFFFFFFFFFFFFFFFull ||
                        (ctrl & (AMDVI_CTRL_IOMMU_EN | AMDVI_CTRL_CMDBUF_EN | AMDVI_CTRL_EVTLOG_EN)) != 0ull) {
                        amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
                        return false;
                    }
                    if (!is_dedicated) {
                        any_shared_covers_gpu = true;
                    } else if (dedicated_ivhd_base == 0ull) {
                        dedicated_ivhd_base = reg_base;
                    } else if (dedicated_ivhd_base != reg_base) {
                        multiple_ivhds_cover_gpu = true;
                    }
                }
            }
        } else if (type == 0x20u || type == 0x21u || type == 0x22u) {
            /* IVMD (Spec Section 5.2.3): unity/exclusion memory block required by firmware.
             * Never proves foreign table validity, and if we would enable IommuEn=1 without
             * mapping an IVMD covering the GPU, we could break firmware/PSP regions -> refuse claim! */
            if (slen < 32u) {
                amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
                return false;
            }
            const uint16_t devid = (uint16_t)(ivrs[off + 4u] | ((uint16_t)ivrs[off + 5u] << 8));
            const uint16_t aux   = (uint16_t)(ivrs[off + 6u] | ((uint16_t)ivrs[off + 7u] << 8));
            if (type == 0x20u ||
                (type == 0x21u && devid == amdvi_target_bdf) ||
                (type == 0x22u && amdvi_target_bdf >= devid && amdvi_target_bdf <= aux)) {
                ivmd_covers_gpu = true;
            }
        }
        off += slen;
    }

    /* Rule 2: If ANY shared IVHD covers the GPU, or no dedicated single-GPU IVHD exists,
     * leave all shared IVHDs completely untouched (BARE_AMDVI_MODE_NONE). */
    if (any_shared_covers_gpu || dedicated_ivhd_base == 0ull)
        return true;

    /* Rule 3: Ambiguous multiple distinct dedicated IVHDs or unmapped firmware IVMD -> fail-closed! */
    if (multiple_ivhds_cover_gpu || ivmd_covers_gpu) {
        amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
        return false;
    }

    const uint32_t needed_pages = ((uint32_t)amdvi_target_bdf / 128u) + 1u;
    if (needed_pages > AMDVI_DEVTAB_MAX_PAGES) {
        amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
        return false;
    }

    amdvi_reg_base = (uintptr_t)dedicated_ivhd_base;
    const uint64_t ext_feat = amdvi_r64_at(amdvi_reg_base, AMDVI_EXT_FEATURES_REG);
    if (ext_feat == 0xFFFFFFFFFFFFFFFFull) {
        amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
        return false;
    }

    amdvi_init_aligned_tables();
    if (needed_pages > AMDVI_DEVTAB_STATIC_PAGES) {
        void *raw = malloc((size_t)needed_pages * 4096u + 4096u);
        if (!raw) {
            amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
            return false;
        }
        amdvi_devtab_dyn_raw = raw;
        amdvi_devtab = (uint64_t *)(((uintptr_t)raw + 4095u) & ~(uintptr_t)4095u);
        amdvi_devtab_pages = needed_pages;
    } else {
        amdvi_devtab_pages = AMDVI_DEVTAB_STATIC_PAGES;
    }
    amdvi_fill_block_all_devtab(amdvi_devtab, amdvi_devtab_pages);
    amdvi_zero(amdvi_cmdbuf, 4096u);
    amdvi_zero(amdvi_evtlog, 4096u);
    amdvi_zero(amdvi_l3_tbl, 4096u);
    amdvi_zero(amdvi_l2_tbl, 4096u);
    *amdvi_comp_page = 0ull;
    amdvi_cmd_tail = 0u;

    uint64_t devtab_pa = 0ull, cmdbuf_pa = 0ull, evtlog_pa = 0ull, l3_pa = 0ull, l2_pa = 0ull;
    if (!amdvi_cpu_to_phys(amdvi_devtab, &devtab_pa) ||
        !amdvi_cpu_to_phys(amdvi_cmdbuf, &cmdbuf_pa) ||
        !amdvi_cpu_to_phys(amdvi_evtlog, &evtlog_pa) ||
        !amdvi_cpu_to_phys(amdvi_l3_tbl, &l3_pa) ||
        !amdvi_cpu_to_phys(amdvi_l2_tbl, &l2_pa)) {
        bare_iommu_amdvi_detach();
        amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
        return false;
    }
    /* AMD IOMMU requires the Device Table to be physically contiguous across all DevTab pages. */
    for (uint32_t p = 1u; p < amdvi_devtab_pages; ++p) {
        uint64_t page_pa = 0ull;
        if (!amdvi_cpu_to_phys((const uint8_t *)amdvi_devtab + (size_t)p * 4096u, &page_pa) ||
            page_pa != devtab_pa + (uint64_t)p * 4096ull) {
            bare_iommu_amdvi_detach();
            amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
            return false;
        }
    }

    /* 3-level Host Page Table for IOVA 0x80000000..0x8FFFFFFF:
     * L3[2] (2 GiB..3 GiB) -> L2 (NextLevel = 2) */
    amdvi_l3_tbl[2] = (l2_pa & 0x000FFFFFFFFFF000ull) | (2ull << 9) | AMDVI_PTE_RW;

    /* Program ONLY target GPU DTE (all other DTEs remain V=0 for strict isolation) */
    uint64_t *dte = &amdvi_devtab[(uint32_t)amdvi_target_bdf * 4u];
    dte[0] = (l3_pa & 0x000FFFFFFFFFF000ull) | AMDVI_DTE_MODE_3LVL | AMDVI_DTE_TV | AMDVI_DTE_V |
             AMDVI_PTE_IR | AMDVI_PTE_IW;
    dte[1] = (uint64_t)AMDVI_DOMAIN_ID;
    dte[2] = 0ull;
    dte[3] = 0ull;

    amdvi_clflush(amdvi_l2_tbl, 4096u);
    amdvi_clflush(amdvi_l3_tbl, 4096u);
    amdvi_clflush(amdvi_devtab, amdvi_devtab_pages * 4096u);

    /* Program MMIO base registers (Spec Section 3.2):
     * DevTabBase[8:0] = Size in 4 KiB blocks - 1; CmdBufBase/EvtLogBase[59:56] = 8 (256 entries = 4 KiB) */
    amdvi_w64_at(amdvi_reg_base, AMDVI_DEVTAB_BASE_REG,
                 (devtab_pa & 0x000FFFFFFFFFF000ull) | (uint64_t)(amdvi_devtab_pages - 1u));
    amdvi_w64_at(amdvi_reg_base, AMDVI_CMDBUF_BASE_REG,
                 (cmdbuf_pa & 0x000FFFFFFFFFF000ull) | (8ull << 56));
    amdvi_w64_at(amdvi_reg_base, AMDVI_EVTLOG_BASE_REG,
                 (evtlog_pa & 0x000FFFFFFFFFF000ull) | (8ull << 56));
    amdvi_w64_at(amdvi_reg_base, AMDVI_CMDBUF_HEAD_REG, 0ull);
    amdvi_w64_at(amdvi_reg_base, AMDVI_CMDBUF_TAIL_REG, 0ull);
    amdvi_w64_at(amdvi_reg_base, AMDVI_EVTLOG_HEAD_REG, 0ull);
    amdvi_w64_at(amdvi_reg_base, AMDVI_EVTLOG_TAIL_REG, 0ull);

    /* Enable Command Buffer, Event Log, and IOMMU while preserving other Control bits */
    const uint64_t orig_ctrl = amdvi_r64_at(amdvi_reg_base, AMDVI_CONTROL_REG);
    amdvi_w64_at(amdvi_reg_base, AMDVI_CONTROL_REG,
                 orig_ctrl | AMDVI_CTRL_IOMMU_EN | AMDVI_CTRL_EVTLOG_EN | AMDVI_CTRL_CMDBUF_EN);

    const uint64_t new_ctrl = amdvi_r64_at(amdvi_reg_base, AMDVI_CONTROL_REG);
    if ((new_ctrl & (AMDVI_CTRL_IOMMU_EN | AMDVI_CTRL_CMDBUF_EN)) != (AMDVI_CTRL_IOMMU_EN | AMDVI_CTRL_CMDBUF_EN)) {
        amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
        return false;
    }

    if (!amdvi_inval_devtab_and_all_pages(amdvi_target_bdf)) {
        amdvi_mode = BARE_AMDVI_MODE_OWNED; /* allow detach to clear DTE without disabling IommuEn */
        bare_iommu_amdvi_detach();
        amdvi_mode = BARE_AMDVI_MODE_BLOCKED;
        return false;
    }

    amdvi_mode = BARE_AMDVI_MODE_OWNED;
    amdvi_dma_ops.max_dma_addr = 0xFFFFFFFFull;
    if (out_ops) *out_ops = &amdvi_dma_ops;
    return true;
}
