/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Fenix86 Production Intel VT-d (DMAR) Bare-Metal IOMMU Manager (P75 Security-Hardened)
 *
 * Strictly follows Intel VT-d 4.0 Architecture Specification (Chapters 8, 9, 10) & Linux drivers/iommu/intel/:
 *  1. Foreign active VT-d (GSTS.TES == 1) on ANY DRHD covering the GPU ALWAYS fails closed
 *     (BARE_VTD_MODE_BLOCKED). ACPI DMAR RMRR does NOT prove that foreign active page tables currently
 *     map those ranges with R/W permissions, and Fenix86 NEVER overwrites foreign RTADDR_REG or disables GCMD.TE.
 *  2. Shared DRHD (INCLUDE_PCI_ALL == 1, multiple device scopes, or PCI-PCI bridge scope) with GSTS.TES == 0
 *     is NEVER claimed by the GPU-only VT-d manager (claiming it with a GPU-only Context Table would break DMA
 *     for AHCI/NVMe/USB/NIC/HDA on the same DRHD). It is left untouched (BARE_VTD_MODE_NONE).
 *  3. Only a dedicated single-endpoint DRHD (INCLUDE_PCI_ALL == 0, exactly 1 direct PCI Endpoint Scope
 *     matching the GPU BDF with 0 bridge hops) with GSTS.TES == 0 is safely claimed (BARE_VTD_MODE_OWNED):
 *     preserves non-oneshot GSTS bits (IRE/QIE/CFI) when writing GCMD, honors CAP.RWBF (GCMD.WBF),
 *     enforces bounded timeouts on RTPS/CCMD/IOTLB/TES, and keeps GCMD.TE enabled on detach.
 *  4. AMD-Vi (ACPI IVRS) always fails closed (BARE_VTD_MODE_BLOCKED). */

#include "iommu_vtd.h"
#include "acpi.h"
#include "display.h"
#include "x86.h"
#include <stdlib.h>

#define VTD_GCMD_TE           0x80000000u
#define VTD_GCMD_SRTP         0x40000000u
#define VTD_GCMD_WBF          0x08000000u
#define VTD_GSTS_TES          0x80000000u
#define VTD_GSTS_RTPS         0x40000000u
#define VTD_GSTS_WBFS         0x08000000u
/* Persistent GCMD bits that MUST be preserved from GSTS per Intel VT-d 4.0 Section 10.4.4 (TE, QIE, IRE, CFI) */
#define VTD_GSTS_PRESERVE     0x86800000u
#define VTD_IOVA_BASE         UINT64_C(0x80000000)

enum {
    VTD_CAP_REG     = 0x08u,
    VTD_ECAP_REG    = 0x10u,
    VTD_GCMD_REG    = 0x18u,
    VTD_GSTS_REG    = 0x1Cu,
    VTD_RTADDR_REG  = 0x20u,
    VTD_CCMD_REG    = 0x28u,

    VTD_IOVA_MAX_PAGES  = 65536u,
    VTD_IOVA_PD_SLOTS   = 128u,
    VTD_POLL_LIMIT      = 10000u,
};

static const BareGpuMmioHooks *vtd_mmio_hooks;
static BareIommuVtdMode vtd_mode = BARE_VTD_MODE_NONE;
static uintptr_t vtd_reg_base;
static uint32_t vtd_iotlb_off;
static uint8_t vtd_target_bus;
static uint8_t vtd_target_devfn;
static uint32_t vtd_target_pci_addr;
static uint32_t display_pages;
static bool vtd_use_4level;
static bool vtd_needs_wbf; /* CAP_REG.RWBF (bit 4): Required Write-Buffer Flushing */
#if UINTPTR_MAX > UINT32_MAX
static const BareBoot *vtd_boot;
#endif

/* Guaranteed 4 KiB-aligned VT-d hardware tables (5 x 4 KiB inside a 6-page static pool,
 * independent of linker COFF/PE .bss alignment limits) */
static uint8_t vtd_table_pool[6u * 4096u];
static uint64_t *vtd_root_tbl;
static uint64_t *vtd_ctx_tbl;
static uint64_t *vtd_pml4_tbl;
static uint64_t *vtd_pdpt_tbl;
static uint64_t *vtd_pd_tbl;

static void *vtd_pt_raw[VTD_IOVA_PD_SLOTS];
static uint64_t *vtd_pt_aligned[VTD_IOVA_PD_SLOTS];
static uint32_t vtd_next_iova_page;

static void vtd_init_aligned_tables(void)
{
    uintptr_t base = ((uintptr_t)vtd_table_pool + 4095u) & ~(uintptr_t)4095u;
    vtd_root_tbl = (uint64_t *)(base + 0u * 4096u);
    vtd_ctx_tbl  = (uint64_t *)(base + 1u * 4096u);
    vtd_pml4_tbl = (uint64_t *)(base + 2u * 4096u);
    vtd_pdpt_tbl = (uint64_t *)(base + 3u * 4096u);
    vtd_pd_tbl   = (uint64_t *)(base + 4u * 4096u);
}

static void vtd_zero(void *p, size_t n)
{
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0; i < n; ++i) b[i] = 0u;
}

static void vtd_clflush(const void *ptr, size_t bytes)
{
    if (!ptr || bytes == 0u) return;
    __atomic_thread_fence(__ATOMIC_RELEASE);
#if defined(__x86_64__)
    const uintptr_t s = (uintptr_t)ptr & ~(uintptr_t)63u;
    const uintptr_t e = (uintptr_t)ptr + bytes;
    for (uintptr_t p = s; p < e; p += 64u)
        __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
    __asm__ volatile("sfence" ::: "memory");
#elif defined(__i386__)
    static int clfsh = -1;
    if (clfsh < 0) {
        uint32_t a = 1u, b = 0u, c = 0u, d = 0u;
        __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
        clfsh = (d & (1u << 19)) ? 1 : 0;
    }
    if (clfsh > 0) {
        const uintptr_t s = (uintptr_t)ptr & ~(uintptr_t)63u;
        const uintptr_t e = (uintptr_t)ptr + bytes;
        for (uintptr_t p = s; p < e; p += 64u)
            __asm__ volatile(".byte 0x0f, 0xae, 0x38" :: "a"(p) : "memory");
    }
    __asm__ volatile("lock addl $0, (%%esp)" ::: "memory", "cc");
#endif
}

static uint32_t vtd_r32_at(uintptr_t base, uint32_t off)
{
    if (vtd_mmio_hooks && vtd_mmio_hooks->read32)
        return vtd_mmio_hooks->read32(vtd_mmio_hooks->ctx, base, off);
    return *(const volatile uint32_t *)(base + off);
}

static uint32_t vtd_r32(uint32_t off) { return vtd_r32_at(vtd_reg_base, off); }

static uint64_t vtd_r64(uint32_t off)
{
    const uint32_t lo = vtd_r32(off);
    const uint32_t hi = vtd_r32(off + 4u);
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static void vtd_w32(uint32_t off, uint32_t val)
{
    if (vtd_mmio_hooks && vtd_mmio_hooks->write32) {
        vtd_mmio_hooks->write32(vtd_mmio_hooks->ctx, vtd_reg_base, off, val);
        return;
    }
    *(volatile uint32_t *)(vtd_reg_base + off) = val;
}

static void vtd_w64(uint32_t off, uint64_t val)
{
    if (vtd_mmio_hooks && vtd_mmio_hooks->write64) {
        vtd_mmio_hooks->write64(vtd_mmio_hooks->ctx, vtd_reg_base, off, val);
        return;
    }
    vtd_w32(off, (uint32_t)val);
    vtd_w32(off + 4u, (uint32_t)(val >> 32));
}

static bool vtd_cpu_to_phys(const void *cpu_ptr, uint64_t *out_phys)
{
    if (!cpu_ptr || !out_phys) return false;
#if UINTPTR_MAX > UINT32_MAX
    if (vtd_boot != NULL && vtd_mmio_hooks == NULL) {
        const uint64_t va = (uint64_t)(uintptr_t)cpu_ptr;
        const uint64_t cr3 = (uint64_t)(bare_page_root() & ~(uintptr_t)0xFFFu);
        if (!cr3) return false;
        const uint64_t *pml4 = (const uint64_t *)(uintptr_t)cr3;
        const uint64_t e4 = pml4[(va >> 39) & 0x1FFu];
        if (!(e4 & 1ull)) return false;
        const uint64_t *pdpt = (const uint64_t *)(uintptr_t)(e4 & 0x000FFFFFFFFFF000ull);
        const uint64_t e3 = pdpt[(va >> 30) & 0x1FFu];
        if (!(e3 & 1ull)) return false;
        if (e3 & (1ull << 7)) { *out_phys = (e3 & 0x000FFFFFC0000000ull) | (va & 0x3FFFFFFFull); return true; }
        const uint64_t *pd = (const uint64_t *)(uintptr_t)(e3 & 0x000FFFFFFFFFF000ull);
        const uint64_t e2 = pd[(va >> 21) & 0x1FFu];
        if (!(e2 & 1ull)) return false;
        if (e2 & (1ull << 7)) { *out_phys = (e2 & 0x000FFFFFFFE00000ull) | (va & 0x1FFFFFull); return true; }
        const uint64_t *pt = (const uint64_t *)(uintptr_t)(e2 & 0x000FFFFFFFFFF000ull);
        const uint64_t e1 = pt[(va >> 12) & 0x1FFu];
        if (!(e1 & 1ull)) return false;
        *out_phys = (e1 & 0x000FFFFFFFFFF000ull) | (va & 0xFFFull);
        return true;
    }
#endif
    *out_phys = (uint64_t)(uintptr_t)cpu_ptr;
    return true;
}

static bool vtd_wait_gsts(uint32_t mask, uint32_t want)
{
    for (unsigned i = 0u; i < VTD_POLL_LIMIT; ++i) {
        if ((vtd_r32(VTD_GSTS_REG) & mask) == want)
            return true;
    }
    return false;
}

/* Write GCMD while preserving persistent GSTS bits (IRE, QIE, CFI, TE) per Intel VT-d 4.0 Section 10.4.4. */
static void vtd_issue_gcmd(uint32_t set_bit)
{
    const uint32_t cur = vtd_r32(VTD_GSTS_REG) & VTD_GSTS_PRESERVE;
    vtd_w32(VTD_GCMD_REG, cur | set_bit);
}

static bool vtd_flush_write_buffers(void)
{
    if (!vtd_needs_wbf) return true;
    vtd_issue_gcmd(VTD_GCMD_WBF);
    return vtd_wait_gsts(VTD_GSTS_WBFS, 0u);
}

static bool vtd_invalidate_context_global(void)
{
    if (!vtd_flush_write_buffers()) return false;
    vtd_w64(VTD_CCMD_REG, (1ull << 63) | (1ull << 61));
    for (unsigned i = 0u; i < VTD_POLL_LIMIT; ++i) {
        if ((vtd_r64(VTD_CCMD_REG) & (1ull << 63)) == 0ull)
            return true;
    }
    return false;
}

static bool vtd_invalidate_iotlb_global(void)
{
    if (vtd_iotlb_off == 0u || !vtd_flush_write_buffers()) return false;
    vtd_w64(vtd_iotlb_off + 8u, (1ull << 63) | (1ull << 60) | (1ull << 49) | (1ull << 48));
    for (unsigned i = 0u; i < VTD_POLL_LIMIT; ++i) {
        if ((vtd_r64(vtd_iotlb_off + 8u) & (1ull << 63)) == 0ull)
            return true;
    }
    return false;
}

/* Check whether a DRHD's Device Scope list contains EXCLUSIVELY a single direct PCI Endpoint
 * matching (bus, dev, func) with zero bridge hops and zero other devices. */
static bool drhd_is_dedicated_single_gpu(const uint8_t *scope_buf, uint32_t scope_len,
                                         uint8_t bus, uint8_t dev, uint8_t func,
                                         bool *out_any_match)
{
    *out_any_match = false;
    unsigned total_scopes = 0u;
    bool exact_direct_match = false;
    uint32_t off = 0u;
    while (off + 6u <= scope_len) {
        const uint8_t stype = scope_buf[off + 0u];
        const uint8_t slen  = scope_buf[off + 1u];
        if (slen < 6u || off + slen > scope_len)
            return false; /* Malformed scope */
        total_scopes++;
        if (stype == 1u && slen == 8u) { /* Direct PCI Endpoint Device (no PCI-PCI bridge hops) */
            if (scope_buf[off + 5u] == bus && scope_buf[off + 6u] == dev && scope_buf[off + 7u] == func) {
                exact_direct_match = true;
                *out_any_match = true;
            }
        } else if (stype == 2u) { /* PCI Sub-hierarchy / Bridge: never dedicated single endpoint */
            *out_any_match = true;
        }
        off += slen;
    }
    return (total_scopes == 1u) && exact_direct_match;
}

static bool vtd_ensure_pt_slot(uint32_t pd_idx)
{
    if (pd_idx >= VTD_IOVA_PD_SLOTS) return false;
    if (vtd_pt_aligned[pd_idx]) return true;
    void *raw = malloc(8192u);
    if (!raw) return false;
    uintptr_t aligned = ((uintptr_t)raw + 4095u) & ~(uintptr_t)4095u;
    uint64_t *pt = (uint64_t *)aligned;
    vtd_zero(pt, 4096u);
    vtd_clflush(pt, 4096u);
    uint64_t pt_phys = 0ull;
    if (!vtd_cpu_to_phys(pt, &pt_phys) || (pt_phys & 0xFFFull) != 0ull) {
        free(raw);
        return false;
    }
    vtd_pt_raw[pd_idx] = raw;
    vtd_pt_aligned[pd_idx] = pt;
    vtd_pd_tbl[pd_idx] = (pt_phys & ~0xFFFull) | 3ull;
    vtd_clflush(&vtd_pd_tbl[pd_idx], 64u);
    return true;
}

static bool vtd_ops_iommu_active(void *ctx) { (void)ctx; return vtd_mode == BARE_VTD_MODE_OWNED; }

static bool vtd_ops_translate_dma(void *ctx, const void *cpu_ptr, size_t len, uint64_t *out_dma)
{
    (void)ctx; (void)len;
    return vtd_cpu_to_phys(cpu_ptr, out_dma);
}

static bool vtd_ops_map_dma(void *ctx, uint32_t pci_address, const void *cpu_ptr, size_t len,
                            uint32_t dma_flags, uint64_t *out_iova, uint64_t *out_handle)
{
    (void)ctx;
    if (vtd_mode != BARE_VTD_MODE_OWNED || !cpu_ptr || len == 0u || len > 256u * 4096u ||
        !out_iova || !out_handle || pci_address != vtd_target_pci_addr)
        return false;
    /* P168: Enforce least-privilege R/W permissions from dma_flags (reject 0 / unknown flags) */
    if ((dma_flags & ~(uint32_t)(BARE_GPU_DMA_READ | BARE_GPU_DMA_WRITE)) != 0u ||
        (dma_flags & (BARE_GPU_DMA_READ | BARE_GPU_DMA_WRITE)) == 0u)
        return false;

    const uint32_t pages = (uint32_t)((len + 4095u) >> 12);
    if (pages == 0u || pages > 256u) return false;

    uint32_t start_pg = VTD_IOVA_MAX_PAGES;
    for (uint32_t probe = 0u; probe + pages <= VTD_IOVA_MAX_PAGES; ) {
        const uint32_t cand = (vtd_next_iova_page + probe) % (VTD_IOVA_MAX_PAGES - pages + 1u);
        bool all_free = true;
        for (uint32_t j = 0u; j < pages; ++j) {
            const uint32_t pg = cand + j;
            const uint32_t pd_i = pg >> 9, pt_i = pg & 0x1FFu;
            if (vtd_pt_aligned[pd_i] && (vtd_pt_aligned[pd_i][pt_i] & 3ull) != 0ull) {
                all_free = false;
                probe += j + 1u;
                break;
            }
        }
        if (all_free) { start_pg = cand; break; }
    }
    if (start_pg >= VTD_IOVA_MAX_PAGES) return false;

    const uint64_t perm = (uint64_t)(dma_flags & 3u);
    for (uint32_t j = 0u; j < pages; ++j) {
        const uint32_t pg = start_pg + j;
        const uint32_t pd_i = pg >> 9, pt_i = pg & 0x1FFu;
        uint64_t phys = 0ull;
        if (!vtd_cpu_to_phys((const uint8_t *)cpu_ptr + (size_t)j * 4096u, &phys) ||
            (phys & 0xFFFull) != 0ull || !vtd_ensure_pt_slot(pd_i)) {
            for (uint32_t k = 0u; k < j; ++k) {
                const uint32_t rpg = start_pg + k;
                vtd_pt_aligned[rpg >> 9][rpg & 0x1FFu] = 0ull;
                vtd_clflush(&vtd_pt_aligned[rpg >> 9][rpg & 0x1FFu], 64u);
            }
            return false;
        }
        vtd_pt_aligned[pd_i][pt_i] = (phys & ~0xFFFull) | perm;
        vtd_clflush(&vtd_pt_aligned[pd_i][pt_i], 64u);
    }
    if (!vtd_invalidate_iotlb_global()) {
        for (uint32_t j = 0u; j < pages; ++j) {
            const uint32_t rpg = start_pg + j;
            vtd_pt_aligned[rpg >> 9][rpg & 0x1FFu] = 0ull;
            vtd_clflush(&vtd_pt_aligned[rpg >> 9][rpg & 0x1FFu], 64u);
        }
        return false;
    }

    vtd_next_iova_page = (start_pg + pages) % VTD_IOVA_MAX_PAGES;
    *out_iova = VTD_IOVA_BASE + (uint64_t)start_pg * 4096ull;
    *out_handle = ((uint64_t)pages << 32) | (uint64_t)(start_pg + 1u);
    return true;
}

static void vtd_ops_unmap_dma(void *ctx, uint64_t handle)
{
    (void)ctx;
    if (vtd_mode != BARE_VTD_MODE_OWNED || handle == 0ull) return;
    const uint32_t raw_lo = (uint32_t)(handle & 0xFFFFFFFFull);
    const uint32_t pages  = (uint32_t)(handle >> 32);
    if (raw_lo == 0u || pages == 0u || pages > 256u) return;
    const uint32_t start_pg = raw_lo - 1u;
    if (start_pg >= VTD_IOVA_MAX_PAGES || pages > VTD_IOVA_MAX_PAGES - start_pg ||
        start_pg + pages > VTD_IOVA_MAX_PAGES - display_pages) return;
    for (uint32_t j = 0u; j < pages; ++j) {
        const uint32_t pg = start_pg + j;
        const uint32_t pd_i = pg >> 9, pt_i = pg & 0x1FFu;
        if (vtd_pt_aligned[pd_i]) {
            vtd_pt_aligned[pd_i][pt_i] = 0ull;
            vtd_clflush(&vtd_pt_aligned[pd_i][pt_i], 64u);
        }
    }
    (void)vtd_invalidate_iotlb_global();
}

static BareGpuDmaOps vtd_dma_ops = {
    vtd_ops_translate_dma,
    vtd_ops_iommu_active,
    NULL,
    vtd_ops_map_dma,
    vtd_ops_unmap_dma,
    0xFFFFFFFFull,
    true,
};

void bare_iommu_vtd_set_mmio_hooks(const BareGpuMmioHooks *hooks) { vtd_mmio_hooks = hooks; }
BareIommuVtdMode bare_iommu_vtd_mode(void) { return vtd_mode; }

/* A Skylake display shares its requester with rendering. Reserve private
 * pages at the top of our IOVA window for the lifetime of the console.
 * Never grant access to stolen RAM or firmware page tables. */
static void *display_allocation;
static const BareBoot *display_owner;

static bool vtd_display_valid(const BareBoot *boot)
{
    const BareFramebuffer *fb = &boot->framebuffer;
    const uint64_t bytes = (uint64_t)fb->stride_bytes * fb->height;
    return boot->display_kind == BARE_DISPLAY_INTEL_DDI &&
           boot->display_ddi_ggtt && boot->display_mmio &&
           (boot->display_fb_offset & 4095u) == 0 &&
           bytes && bytes <= fb->span.size && bytes <= (32u << 20) &&
           boot->display_fb_offset <= (32u << 20) - bytes &&
           bare_display_ddi_ggtt_capture(boot, fb);
}

static bool vtd_prepare_display(const BareBoot *boot)
{
    const BareFramebuffer *fb = &boot->framebuffer;
    const size_t bytes = (size_t)fb->stride_bytes * fb->height;
    const unsigned pages = (unsigned)((bytes + 4095u) >> 12);
    display_allocation = malloc((pages + 1u) * 4096u);
    if (!display_allocation) return false;
    uint8_t *base = (void *)(((uintptr_t)display_allocation + 4095u) & ~(uintptr_t)4095u);
    vtd_zero(base, pages * 4096u);
    vtd_clflush(base, pages * 4096u);
    for (unsigned j = 0; j < pages; ++j) {
        const unsigned pg = VTD_IOVA_MAX_PAGES - pages + j;
        uint64_t phys;
        if (!vtd_cpu_to_phys(base + j * 4096u, &phys) || (phys & 4095u) ||
            !vtd_ensure_pt_slot(pg >> 9)) return false;
        uint64_t *pte = &vtd_pt_aligned[pg >> 9][pg & 511u];
        *pte = phys | 3ull;
        vtd_clflush(pte, sizeof(*pte));
    }
    display_pages = pages;
    return true;
}

static void vtd_activate_display(const BareBoot *boot)
{
    volatile uint64_t *ggtt = (volatile uint64_t *)(uintptr_t)boot->display_ddi_ggtt;
    const unsigned first = boot->display_fb_offset >> 12;
    const uint64_t addr = VTD_IOVA_BASE + (VTD_IOVA_MAX_PAGES - display_pages) * 4096ull;
    for (unsigned j = 0; j < display_pages; ++j)
        ggtt[first + j] = (addr + j * 4096ull) | 1ull;
    (void)ggtt[first + display_pages - 1u];
    *(volatile uint32_t *)((uintptr_t)boot->display_mmio + 0x101008u) = 1u;
    display_owner = boot;
    (void)bare_display_ddi_ggtt_capture(boot, &boot->framebuffer);
}

static bool display_domain_owned(void)
{
    uint64_t root;
    return vtd_mode == BARE_VTD_MODE_OWNED && vtd_reg_base &&
           (vtd_r32(VTD_GSTS_REG) & VTD_GSTS_TES) &&
           vtd_cpu_to_phys(vtd_root_tbl, &root) && vtd_r64(VTD_RTADDR_REG) == root;
}

void bare_iommu_vtd_detach(void)
{
    if (display_owner) {
        /* Resume may have replaced the translation root. Never issue
         * commands against a domain we can no longer identify. */
        if (!display_domain_owned()) {
            vtd_mode = BARE_VTD_MODE_BLOCKED;
            return;
        }
        /* Detach the renderer, keeping only the dedicated console pages. */
        for (unsigned i = 0; i < VTD_IOVA_PD_SLOTS; ++i) {
            if (!vtd_pt_aligned[i]) continue;
            for (unsigned j = 0; j < 512u && i * 512u + j < VTD_IOVA_MAX_PAGES - display_pages; ++j)
                vtd_pt_aligned[i][j] = 0;
            vtd_clflush(vtd_pt_aligned[i], 4096u);
        }
        if (!vtd_invalidate_iotlb_global()) vtd_mode = BARE_VTD_MODE_BLOCKED;
        return;
    }
    if (display_allocation) free(display_allocation);
    display_allocation = NULL;
    display_pages = 0;
    vtd_init_aligned_tables();
    if (vtd_mode == BARE_VTD_MODE_OWNED && vtd_reg_base != 0u) {
        vtd_ctx_tbl[(uint32_t)vtd_target_devfn * 2u + 0u] = 0ull;
        vtd_ctx_tbl[(uint32_t)vtd_target_devfn * 2u + 1u] = 0ull;
        vtd_root_tbl[(uint32_t)vtd_target_bus * 2u + 0u] = 0ull;
        vtd_clflush(&vtd_ctx_tbl[(uint32_t)vtd_target_devfn * 2u], 64u);
        vtd_clflush(&vtd_root_tbl[(uint32_t)vtd_target_bus * 2u], 64u);
        (void)vtd_invalidate_context_global();
        (void)vtd_invalidate_iotlb_global();
    }
    for (uint32_t i = 0u; i < VTD_IOVA_PD_SLOTS; ++i) {
        if (vtd_pt_raw[i]) {
            free(vtd_pt_raw[i]);
            vtd_pt_raw[i] = NULL;
            vtd_pt_aligned[i] = NULL;
        }
    }
    vtd_zero(vtd_pd_tbl, 4096u);
    vtd_zero(vtd_pdpt_tbl, 4096u);
    vtd_zero(vtd_pml4_tbl, 4096u);
    vtd_zero(vtd_ctx_tbl, 4096u);
    vtd_zero(vtd_root_tbl, 4096u);
    vtd_next_iova_page = 0u;
    vtd_reg_base = 0u;
    vtd_iotlb_off = 0u;
    vtd_needs_wbf = false;
    vtd_mode = BARE_VTD_MODE_NONE;
}

bool bare_iommu_vtd_attach(const BareBoot *boot, uint32_t pci_address, const BareGpuDmaOps **out_ops)
{
    if (out_ops) *out_ops = NULL;
    if (display_owner) {
        if (boot != display_owner || pci_address != vtd_target_pci_addr ||
            !display_domain_owned() || !bare_display_ddi_ggtt_retained(boot)) return false;
        bare_iommu_vtd_detach();
        if (vtd_mode != BARE_VTD_MODE_OWNED) return false;
        if (out_ops) *out_ops = &vtd_dma_ops;
        return true;
    }
    bare_iommu_vtd_detach();
#if UINTPTR_MAX > UINT32_MAX
    vtd_boot = boot;
#endif
    if (!boot || !boot->rsdp) return true;

    const uint8_t *dmar = bare_acpi_table(boot, "DMAR");
    if (!dmar) return true;

    const uint32_t dmar_len = (uint32_t)dmar[4] | ((uint32_t)dmar[5] << 8) |
                              ((uint32_t)dmar[6] << 16) | ((uint32_t)dmar[7] << 24);
    if (dmar_len < 48u) {
        vtd_mode = BARE_VTD_MODE_BLOCKED;
        return false;
    }

    const uint8_t bus  = (uint8_t)((pci_address >> 16) & 0xFFu);
    const uint8_t dev  = (uint8_t)((pci_address >> 11) & 0x1Fu);
    const uint8_t func = (uint8_t)((pci_address >> 8) & 0x07u);
    vtd_target_bus = bus;
    vtd_target_devfn = (uint8_t)((dev << 3) | func);
    vtd_target_pci_addr = pci_address;

    uint64_t dedicated_gpu_drhd = 0ull;
    uint32_t off = 48u;
    while (off + 4u <= dmar_len) {
        const uint16_t type = (uint16_t)(dmar[off] | ((uint16_t)dmar[off + 1u] << 8));
        const uint16_t slen = (uint16_t)(dmar[off + 2u] | ((uint16_t)dmar[off + 3u] << 8));
        if (slen < 4u || off + slen > dmar_len) {
            vtd_mode = BARE_VTD_MODE_BLOCKED;
            return false;
        }
        if (type == 0u && slen >= 16u) { /* DRHD */
            const uint8_t flags = dmar[off + 4u];
            const bool include_all = (flags & 1u) != 0u;
            uint64_t reg_base = 0ull;
            for (unsigned b = 0u; b < 8u; ++b)
                reg_base |= (uint64_t)dmar[off + 8u + b] << (b * 8u);
            if (reg_base == 0ull || (sizeof(uintptr_t) == 4u && reg_base >= 0x100000000ull && vtd_mmio_hooks == NULL)) {
                vtd_mode = BARE_VTD_MODE_BLOCKED;
                return false;
            }
            bool any_scope_match = false;
            const bool is_dedicated = !include_all && (slen > 16u) &&
                drhd_is_dedicated_single_gpu(dmar + off + 16u, (uint32_t)(slen - 16u), bus, dev, func, &any_scope_match);
            const bool covers_gpu = include_all || any_scope_match || is_dedicated;
            if (covers_gpu) {
                const uint32_t gsts = vtd_r32_at((uintptr_t)reg_base, VTD_GSTS_REG);
                /* Rule 1: ANY DRHD covering the GPU with foreign active TES=1 (or dead MMIO) MUST fail-closed! */
                if (gsts == 0xFFFFFFFFu || (gsts & VTD_GSTS_TES) != 0u) {
                    vtd_mode = BARE_VTD_MODE_BLOCKED;
                    return false;
                }
                if (is_dedicated && dedicated_gpu_drhd == 0ull)
                    dedicated_gpu_drhd = reg_base;
            }
        }
        off += slen;
    }

    /* Rule 2: If no dedicated single-endpoint GPU DRHD exists (e.g. only shared INCLUDE_PCI_ALL=1 DRHD
     * with TES=0, or multi-device/bridge DRHD with TES=0), NEVER claim it with a GPU-only Context Table
     * (doing so would block AHCI/NVMe/USB/NIC DMA). Leave the inactive shared DRHD untouched. */
    if (dedicated_gpu_drhd == 0ull) {
        vtd_mode = BARE_VTD_MODE_NONE;
        return true;
    }

    const bool display = boot->framebuffer.span.size &&
                         (!boot->display_pci || boot->display_pci == pci_address);
    if (display && (!boot->display_pci || !vtd_display_valid(boot))) {
        vtd_mode = BARE_VTD_MODE_BLOCKED;
        return false;
    }

    /* Rule 3: Claim ONLY the dedicated single-endpoint GPU DRHD (TES=0 -> TES=1). */
    vtd_reg_base = (uintptr_t)dedicated_gpu_drhd;
    const uint64_t cap  = vtd_r64(VTD_CAP_REG);
    const uint64_t ecap = vtd_r64(VTD_ECAP_REG);
    const uint32_t sagaw = (uint32_t)((cap >> 8) & 0x1Fu);
    const uint32_t iro   = (uint32_t)((ecap >> 8) & 0x3FFu);
    if (iro == 0u || ((sagaw & (1u << 2)) == 0u && (sagaw & (1u << 1)) == 0u)) {
        vtd_mode = BARE_VTD_MODE_BLOCKED;
        return false;
    }
    vtd_use_4level = ((sagaw & (1u << 2)) != 0u);
    vtd_needs_wbf  = ((cap & (1ull << 4)) != 0ull);
    vtd_iotlb_off  = iro * 16u;

    uint64_t root_phys = 0ull, ctx_phys = 0ull, pml4_phys = 0ull, pdpt_phys = 0ull, pd_phys = 0ull;
    if (!vtd_cpu_to_phys(vtd_root_tbl, &root_phys) ||
        !vtd_cpu_to_phys(vtd_ctx_tbl,  &ctx_phys)  ||
        !vtd_cpu_to_phys(vtd_pml4_tbl, &pml4_phys) ||
        !vtd_cpu_to_phys(vtd_pdpt_tbl, &pdpt_phys) ||
        !vtd_cpu_to_phys(vtd_pd_tbl,   &pd_phys)) {
        vtd_mode = BARE_VTD_MODE_BLOCKED;
        return false;
    }

    vtd_pdpt_tbl[2] = (pd_phys & ~0xFFFull) | 3ull;
    if (vtd_use_4level)
        vtd_pml4_tbl[0] = (pdpt_phys & ~0xFFFull) | 3ull;

    const uint64_t slptptr = vtd_use_4level ? pml4_phys : pdpt_phys;
    const uint64_t aw_bits = vtd_use_4level ? 2ull : 1ull;
    vtd_root_tbl[(uint32_t)bus * 2u + 0u] = (ctx_phys & ~0xFFFull) | 1ull;
    vtd_root_tbl[(uint32_t)bus * 2u + 1u] = 0ull;
    vtd_ctx_tbl[(uint32_t)vtd_target_devfn * 2u + 0u] = (slptptr & ~0xFFFull) | 1ull;
    vtd_ctx_tbl[(uint32_t)vtd_target_devfn * 2u + 1u] = (1ull << 8) | aw_bits;

    if (display && !vtd_prepare_display(boot)) {
        bare_iommu_vtd_detach();
        vtd_mode = BARE_VTD_MODE_BLOCKED;
        return false;
    }
    vtd_clflush(vtd_pd_tbl, 4096u);
    vtd_clflush(vtd_pdpt_tbl, 4096u);
    vtd_clflush(vtd_pml4_tbl, 4096u);
    vtd_clflush(vtd_ctx_tbl, 4096u);
    vtd_clflush(vtd_root_tbl, 4096u);

    vtd_w64(VTD_RTADDR_REG, root_phys & ~0xFFFull);
    vtd_issue_gcmd(VTD_GCMD_SRTP);
    if (!vtd_wait_gsts(VTD_GSTS_RTPS, VTD_GSTS_RTPS) ||
        !vtd_invalidate_context_global() ||
        !vtd_invalidate_iotlb_global()) {
        bare_iommu_vtd_detach();
        vtd_mode = BARE_VTD_MODE_BLOCKED;
        return false;
    }
    vtd_issue_gcmd(VTD_GCMD_TE);
    if (!vtd_wait_gsts(VTD_GSTS_TES, VTD_GSTS_TES)) {
        bare_iommu_vtd_detach();
        vtd_mode = BARE_VTD_MODE_BLOCKED;
        return false;
    }

    if (display) vtd_activate_display(boot);
    vtd_mode = BARE_VTD_MODE_OWNED;
    vtd_dma_ops.max_dma_addr = 0xFFFFFFFFull;
    if (out_ops) *out_ops = &vtd_dma_ops;
    return true;
}

bool bare_iommu_vtd_using_hooks(void)
{
    return vtd_mmio_hooks != NULL;
}
