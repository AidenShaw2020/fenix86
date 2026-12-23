/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Independent hardware-spec MMU & pixel-executing verification of active native/render_universal.c.
 * ZERO shared software translation table. Every GPU memory access walks raw hardware PTEs:
 *   - Intel Gen 4.5-5:   32-bit BAR0 GGTT (0x200000) + GFX_FLSH_CNTL (0x2170), unified RCS (0x02030)
 *   - Intel Gen 6-7.5:   32-bit BAR0 GGTT (0x200000) + GFX_FLSH_CNTL_GEN6 (0x101008), BCS + RCS
 *   - Intel Gen 8-Xe3:   64-bit BAR0 GGTT (0x800000) + GFX_FLSH_CNTL_GEN6 (0x101008), BCS + RCS
 *   - AMD TeraScale-Pol: mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR (0x153C) + START/END (0x155C/0x157C) + VM_INV (0x1478) + CP_ME_CNTL (0x86D8)
 *   - AMD Vega-RDNA 4:   mmGCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR (0x1540/0x1544) + START/END (0x1548/0x1550) + GCVM_INV (0x14A0)
 *   - NVIDIA Tesla-Blk:  NV_PBUS_BAR2_BLOCK (0x1714) -> RAMIN (0x200/0x204) -> 2-level PD->PT (v1/v2) + NV_PFB_PRI_MMU_INVALIDATE (0x100CB0)
 *                        + NV_PGRAPH_PRI_FECS_CTXSW_MB0 (0x409800) / NV_PGSP_FALCON_MAILBOX0 (0x110040) */
#include "render.h"
#include "render_universal.h"
#include "gpu_esp_loader.h"
#include "gpu_gfx7_depth.h"
#include "iommu_vtd.h"
#include "iommu_amdvi.h"
#include "render_virgl.h"
#include "wgpu.h"
#include "pci_host.h"
#include "boot.h"
#include <stddef.h>
#include <stdint.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);
__declspec(dllimport) void *__stdcall VirtualAlloc(void *addr, size_t size, uint32_t type, uint32_t prot);
__declspec(dllimport) int __stdcall VirtualFree(void *addr, size_t size, uint32_t type);

static void zero_mem(void *p, size_t n) {
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0; i < n; ++i) b[i] = 0u;
}
void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d > s && d < s + n) {
        for (size_t i = n; i--;) d[i] = s[i];
    } else {
        for (size_t i = 0; i < n; ++i) d[i] = s[i];
    }
    return dst;
}

static _Alignas(4096) uint8_t g_wgpu_aperture[1024u * 1024u];
void *aligned_alloc(size_t alignment, size_t bytes) {
    return alignment == 4096 && bytes <= sizeof(g_wgpu_aperture) ? g_wgpu_aperture : NULL;
}
void *calloc(size_t count, size_t size) {
    const size_t total = count * size;
    if (total > sizeof(g_wgpu_aperture)) return NULL;
    zero_mem(g_wgpu_aperture, total);
    return g_wgpu_aperture;
}
static int g_live_allocs;
static bool g_fail_malloc;
static int g_fail_malloc_after = -1;
#if defined(__x86_64__)
static uintptr_t g_alloc_hint = (uintptr_t)0x200000000ull;
#endif
void *malloc(size_t n) {
    if (g_fail_malloc || n == 0u) return NULL;
    if (g_fail_malloc_after == 0) return NULL;
    if (g_fail_malloc_after > 0) g_fail_malloc_after--;
    void *p = NULL;
#if defined(__x86_64__)
    {
        const size_t step = (n + 0xFFFFu) & ~(size_t)0xFFFFu;
        for (unsigned tries = 0u; tries < 64u && !p; ++tries) {
            if (g_alloc_hint < (uintptr_t)0x200000000ull || g_alloc_hint >= (uintptr_t)0x600000000ull)
                g_alloc_hint = (uintptr_t)0x200000000ull;
            p = VirtualAlloc((void *)g_alloc_hint, n, 0x3000u, 0x04u);
            g_alloc_hint += (uintptr_t)step;
        }
    }
#endif
    if (!p)
        p = VirtualAlloc(NULL, n, 0x3000u, 0x04u); /* MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE */
    if (p) g_live_allocs++;
    return p;
}
void free(void *p) {
    if (!p) return;
    if (VirtualFree(p, 0u, 0x8000u)) /* MEM_RELEASE */
        g_live_allocs--;
}
void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}
void *memset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) d[i] = (uint8_t)c;
    return dst;
}
int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    }
    return 0;
}
static uint8_t g_pcmalloc_buf[4096];
void *pcmalloc(long size) {
    if (size <= 0 || (size_t)size > sizeof(g_pcmalloc_buf)) return NULL;
    return g_pcmalloc_buf;
}
static int g_dummy_pci_dev;
PCIDevice *pci_register_device(PCIBus *b, const char *name, int devfn, uint16_t vid, uint16_t did, uint8_t rev, uint16_t cc) {
    (void)b; (void)name; (void)devfn; (void)vid; (void)did; (void)rev; (void)cc;
    return (PCIDevice *)&g_dummy_pci_dev;
}
void pci_device_set_config16(PCIDevice *d, uint8_t addr, uint16_t val) { (void)d; (void)addr; (void)val; }
void pci_register_bar(PCIDevice *d, unsigned int bar, uint32_t size, int type, void *opaque, PCIBarSetFunc *cb) {
    (void)d; (void)bar; (void)size; (void)type; (void)opaque; (void)cb;
}
#if UINTPTR_MAX == UINT32_MAX
uint64_t __udivdi3(uint64_t n, uint64_t d) {
    uint64_t q = 0u, r = 0u;
    for (int i = 63; i >= 0; --i) {
        r = (r << 1) | ((n >> i) & 1u);
        if (r >= d) { r -= d; q |= 1ull << i; }
    }
    return q;
}
uint64_t __umoddi3(uint64_t n, uint64_t d) {
    uint64_t r = 0u;
    for (int i = 63; i >= 0; --i) {
        r = (r << 1) | ((n >> i) & 1u);
        if (r >= d) r -= d;
    }
    return r;
}
int64_t __divdi3(int64_t n, int64_t d) {
    uint64_t un = n < 0 ? 0ull - (uint64_t)n : (uint64_t)n;
    uint64_t ud = d < 0 ? 0ull - (uint64_t)d : (uint64_t)d;
    uint64_t q = __udivdi3(un, ud);
    return (n < 0) != (d < 0) ? (int64_t)(0ull - q) : (int64_t)q;
}
#endif

bool bare_virgl_prepare_direct_scanout(void) { return false; }
bool bare_virgl_resident_begin(void *o, const WgpuColorWindow *w) { (void)o; (void)w; return false; }
bool bare_virgl_resident_switch(void *o, const WgpuColorWindow *w) { (void)o; (void)w; return false; }
bool bare_virgl_resident_draw(void *o, const WgpuTextureTriangleCommand *c, unsigned n) { (void)o; (void)c; (void)n; return false; }
bool bare_virgl_resident_end(void *o) { (void)o; return false; }
bool bare_virgl_resident_flat(void *o, const WgpuTriangleCommand *c) { (void)o; (void)c; return false; }
bool bare_virgl_resident_fill(void *o, const WgpuRectCommand *c) { (void)o; (void)c; return false; }
bool bare_virgl_resident_present(void *o) { (void)o; return false; }
bool bare_virgl_resident_release(void *o) { (void)o; return false; }

static uint64_t fake_us = 1000ull;
void bare_serial(const char *s) { (void)s; }
uint64_t bare_time_us(void) { fake_us += 1000ull; return fake_us; }
static const uint8_t *g_mock_dmar_tbl;
static const uint8_t *g_mock_ivrs_tbl;
const uint8_t *bare_acpi_table(const BareBoot *boot, const char *signature) {
    (void)boot;
    if (signature && signature[0] == 'D' && signature[1] == 'M' && signature[2] == 'A' && signature[3] == 'R')
        return g_mock_dmar_tbl;
    if (signature && signature[0] == 'I' && signature[1] == 'V' && signature[2] == 'R' && signature[3] == 'S')
        return g_mock_ivrs_tbl;
    return NULL;
}

static unsigned staged_packets, stable_starts;
bool bare_gen8_window_has_depth(void) { return false; }
void bare_gen8_forget_samplers(void) {}
bool bare_gen8_window_stable(void *p, const WgpuColorWindow *w) {
    ++stable_starts;
    return p && w && w->width == 1024 && w->height == 768;
}
bool bare_gen8_window_available(void) { return false; }
bool bare_gen8_window_begin(void *p, const WgpuColorWindow *w) {
    return p && w && w->width == 1024 && w->height == 768;
}
bool bare_gen8_window_draw(void *p, const WgpuTextureTriangleCommand *c, unsigned n) {
    if (!p || !c || !n) return false;
    staged_packets += n;
    return true;
}
bool bare_gen8_window_flat(void *p, const WgpuTriangleCommand *c) { return p && c; }
bool bare_gen8_window_fill(void *p, const WgpuRectCommand *cmd) { return p && cmd; }
bool bare_gen8_window_end(void *p) { return p != NULL; }
bool bare_gen8_fill(uint8_t *d, uint32_t p, unsigned w, unsigned h, uint32_t pb, uint32_t c) {
    (void)d; (void)p; (void)w; (void)h; (void)pb; (void)c; return false;
}
int bare_gen8_texture_prefix(uint8_t *l, const WgpuTextureTriangleCommand *c, unsigned n) {
    (void)l; (void)c; (void)n; return 0;
}
bool bare_gen8_triangle(uint8_t *l, const WgpuTriangleCommand *c, const WgpuTriangleTexture *t) {
    (void)l; (void)c; (void)t; return false;
}
bool bare_virgl_fill(uint8_t *d, uint32_t p, unsigned w, unsigned h, uint32_t c) {
    (void)d; (void)p; (void)w; (void)h; (void)c; return true;
}
bool bare_virgl_triangle(uint8_t *l, const WgpuTriangleCommand *c, const WgpuTriangleTexture *t) {
    (void)l; (void)c; (void)t; return true;
}
int bare_virgl_texture_prefix(uint8_t *l, const WgpuTextureTriangleCommand *c, unsigned n) {
    (void)l; (void)c; return (int)n;
}

typedef struct {
    uint16_t pci_class, vendor, device;
    bool mmio_ok, mmio_dead, amd_cp_halted, nv_gsp_ready, nv_fecs_ready, intel_guc_ready;
    bool suppress_doorbell, ignore_tlb_flush;
    bool stale_fence_on_drop, intel_ring_stop_ignore;
    uint32_t stale_fence_val;
    uint32_t intel_bcs_ctl, intel_bcs_start, intel_bcs_tail, intel_bcs_head;
    uint32_t intel_rcs_ctl, intel_rcs_start, intel_rcs_tail, intel_rcs_head;
    uint32_t amd_vm0_base, amd_vm0_start, amd_vm0_end;
    uint32_t amd_gcvm0_base_lo, amd_gcvm0_base_hi, amd_gcvm0_start_lo, amd_gcvm0_end_lo;
    uint32_t amd_vm_l2_cntl, amd_vm_l2_cntl2, amd_vm_l2_cntl3, amd_vm_l1_cntl;
    uint32_t amd_vm_ctx0_cntl, amd_vm_ctx1_cntl, amd_vm_fault_def_lo, amd_vm_fault_def_hi;
    uint32_t amd_vm_inv_lo, amd_vm_inv_hi, amd_vm_inv_req, amd_vm_inv_resp;
    uint32_t amd_vm_inv_range_lo, amd_vm_inv_range_hi, amd_vm_inv_count;
    bool     amd_vm_hdp_flushed, amd_tlb_flush_hang, amd_tlb_flush_err2;
    /* P233c: Separate GPU VRAM (MM_INDEX/MM_DATA + MC_VM_FB_LOCATION) vs host PCI DMA simulation */
    uint32_t amd_mm_index, amd_mm_index_hi;
    uint32_t amd_fb_location, amd_config_memsize;
    uint32_t amd_sys_aper_lo, amd_sys_aper_hi, amd_sys_aper_def;
    uint64_t amd_vram_win_base;
    bool     amd_vram_win_set, amd_vram_hdp_readback_seen, amd_vram_read_fault;
    uint32_t amd_vram_writes, amd_vram_reads, amd_vram_protected_faults;
    /* P233b: Real Linux v6.14 PSP v13/v14 KM GPCOM ring & MES v11/v12 simulator */
    uint32_t amd_psp_c2pmsg35, amd_psp_c2pmsg36, amd_psp_c2pmsg67, amd_psp_c2pmsg68;
    uint32_t amd_psp_c2pmsg69, amd_psp_c2pmsg70, amd_psp_c2pmsg71, amd_psp_c2pmsg81;
    uint32_t amd_psp_ring_created, amd_psp_ring_destroyed, amd_psp_cmd_submits;
    uint32_t amd_psp_last_fw_type, amd_psp_last_fw_size;
    uint32_t amd_psp_seen_mes_code, amd_psp_seen_mes_data;
    uint32_t amd_psp_seen_cp_mask;     /* bit0=PFP(2), bit1=ME(1), bit2=87, bit3=90, bit4=91, bit5=88, bit6=92, bit7=93 */
    uint32_t amd_psp_fw_count;
    uint32_t amd_psp_fw_types[32];
    uint32_t amd_psp_fw_sizes[32];
    uint32_t amd_psp_fw_fnvs[32];
    uint32_t amd_psp_autoload_count;
    uint32_t amd_rlc_cntl, amd_rlc_srm_cntl, amd_rlc_boot_stat;
    bool     amd_cp_stat_busy, amd_rlc_boot_hang, amd_rlc_srm_fault;
    bool     amd_rlc_cntl_read_fault, amd_rlc_stop_ignore;
    uint32_t amd_psp_fail_cmd_idx;     /* 1-based PSP submit index to return TEE error 0xFFFF0002 (0=off) */
    uint32_t amd_psp_timeout_cmd_idx;  /* 1-based PSP submit index to simulate fence timeout (0=off) */
    uint32_t amd_psp_c2p64_fault;      /* 0=normal, non-zero=forced C2PMSG_64 response (e.g. 0x80000001 / 0xFFFFFFFF) */
    uint32_t amd_psp_destroy_fault;    /* 0=normal, non-zero=forced C2PMSG_64 response on DESTROY_RINGS (0x30000) */
    uint32_t amd_psp_cmd_status_fault; /* 0=TEE_SUCCESS, non-zero=forced resp.status in cmd_buf */
    uint32_t amd_psp_bl_loaded_mask;   /* bits 1..12 for enum psp_fw_type loaded via C2PMSG_35 */
    uint32_t amd_psp_bl_sys_first_dw;  /* first DWORD staged to GPU VA for PSP_BL__LOAD_SYSDRV */
    uint32_t amd_psp_bl_sos_first_dw;  /* first DWORD staged to GPU VA for PSP_BL__LOAD_SOSDRV */
    bool     amd_psp_fence_timeout, amd_psp_bl_fault;
    bool     amd_psp_ring_live;
    bool     amd_psp_bl_timeout, amd_psp_bl_sos_timeout, amd_psp_init_timeout;
    bool     amd_psp_tlb_hang_on_cmd;
    uint64_t amd_psp_last_fw_gva;
    const uint8_t *amd_psp_last_fw_page;
    uint32_t amd_psp_destroy_fw_alive;
    uint32_t *amd_psp_pending_fence_ptr;
    uint32_t amd_psp_pending_fence_val;
    uint32_t amd_grbm_gfx_cntl, amd_mes_pc_grbm_lo, amd_mes_pc_grbm_hi;
    uint32_t amd_mes_cntl, amd_mes_prgrm_lo, amd_mes_prgrm_hi;
    uint32_t amd_pfp_prgrm_lo[2], amd_pfp_prgrm_hi[2];
    uint32_t amd_me_prgrm_lo[2], amd_me_prgrm_hi[2];
    uint32_t amd_gc11_pipe_rst_latched, amd_gc11_pfp_rst_done, amd_gc11_me_rst_done;
    uint32_t amd_rb_wptr_delay, amd_rb_vmid, amd_rb_active, amd_cp_max_context, amd_cp_device_id;
    bool     amd_mes_enable_fault, amd_mes_halt_fault;
    uint32_t amd_rb_base, amd_rb_base_hi, amd_rb_cntl, amd_rb_wptr, amd_rb_wptr_hi, amd_rb_rptr;
    uint32_t amd_rb_rptr_addr_lo, amd_rb_rptr_addr_hi;
    uint32_t amd_rb_wptr_poll_cntl, amd_rb_wptr_poll_lo, amd_rb_wptr_poll_hi;
    uint32_t amd_rb_doorbell_cntl, amd_rb_doorbell_lo, amd_rb_doorbell_hi;
    uint64_t amd_rb_wptr64_prev;
    uint32_t amd_rb_rptr_wb_writes;
    bool     amd_rptr_addr_fault;
    uint32_t nv_bar2_block, nv_mmu_inv_pdb, nv_runlist_base, nv_rl_submit;
    uint32_t nv_nv50_chan0, nv_nv50_rl_base, nv_nv50_rl_submit;
    uint32_t nv_gf100_chan0, nv_pccsr_chan0;
    uint32_t nv_gp_base, nv_gp_base_hi, nv_gp_put, nv_gp_get;
    uint32_t nv_local_mem_range, nv_vga_ws_base, nv_wpr2_lo, nv_wpr2_hi;
    bool tlb_flushed;
    uint32_t intel_flush_reg_written;
    uint32_t mmu_faults, engine_rejects, spec_rejects, exec_2d_count, exec_3d_count;
    uint32_t intel_elsp_writes, intel_elsp_valid_submits;
    uint32_t intel_elsq_lo, intel_elsq_valid_submits;
    uint32_t intel_guc_wopcm_size, intel_guc_dma_ctrl, intel_guc_h2g_ints;
    uint32_t intel_guc_scratch0;
    uint32_t intel_guc_scratch[16];
    uint32_t intel_guc_vf_sw_flag[4];
    bool     intel_guc_vf_sw_dirty;
    uint32_t intel_guc_mmio_busy_polls;
    uint32_t intel_guc_mmio_busy_left;
    uint32_t intel_guc_mmio_force_reply;
    uint32_t intel_guc_self_cfg_mask; /* bits 0..5 for KLVs 0x0902..0x0907 */
    uint64_t intel_guc_h2g_desc_gva, intel_guc_h2g_buf_gva;
    uint64_t intel_guc_g2h_desc_gva, intel_guc_g2h_buf_gva;
    uint32_t intel_guc_h2g_size, intel_guc_g2h_size;
    uint32_t intel_guc_ads_gva;
    bool     intel_guc_ads_verified;
    bool     intel_guc_ctb_enabled;
    bool     intel_guc_ctx_registered;
    bool     intel_guc_ctx_enabled;
    uint32_t intel_guc_ctx_id;
    uint32_t intel_guc_ctx_lrca;
    uint32_t intel_guc_sched_submits;
    uint32_t intel_guc_dereg_count;
    uint32_t intel_guc_mode_done_mode; /* 0=normal EVENT(ndw=3,state=1), 1=drop, 2=wrong_ctx, 3=truncated_g2h, 4=fake_resp, 5=state0, 6=state2, 7=no_state(ndw=2), 8=wrap_ok */
    bool     intel_guc_ctb_stall;
    uint32_t intel_guc_dma_src_lo, intel_guc_dma_src_hi;
    uint32_t intel_guc_dma_dst_lo, intel_guc_dma_dst_hi, intel_guc_dma_size;
    uint32_t intel_guc_rsa_scratch[64];
    uint32_t intel_guc_rsa_writes;
    uint32_t intel_guc_status_override;
    uint32_t intel_guc_xfer_fnv;
    uint32_t intel_guc_xfer_bytes;
    uint32_t intel_guc_rsa_fnv;
    bool     intel_guc_dma_hang;
    bool     intel_guc_dma_disable_seen;
    bool     intel_guc_reject_ctb;
    bool     amd_legacy_unhalt_fail, amd_legacy_rptr_stall, amd_legacy_halt_fail;
    uint32_t amd_legacy_partial_halt; /* 0=off, 1=PFP_HALT only (0x04000000), 2=ME_HALT only (0x10000000) */
    uint32_t amd_grbm_soft_reset, amd_grbm_cp_reset_pulses, amd_grbm_last_reset_mask;
    uint32_t amd_pfp_ucode_addr, amd_legacy_me_waddr, amd_legacy_me_raddr, amd_legacy_first_port;
    uint32_t amd_legacy_pfp_dwords, amd_legacy_me_dwords, amd_legacy_unhalt_count;
    uint32_t amd_legacy_pfp_buf[2176], amd_legacy_me_buf[5376];
    uint32_t nv_usermode_notifies, nv_falcon_dmatrfbase, nv_falcon_cpuctl, nv_fecs_dmatrf;
    uint32_t nv_fecs_dmatrf1, nv_fecs_dmatrfmoffs, nv_fecs_dmatrffboffs;
    uint32_t nv_fecs_imem_blocks, nv_fecs_dmem_blocks, nv_fecs_dmemc;
    uint32_t nv_fecs_imem_max_end, nv_fecs_dmem_max_end;
    bool     nv_fecs_sig_transferred, nv_fecs_dma_hang, nv_fecs_fail_boot;
    bool     nv_fecs_internal_ready, nv_fecs_bit0_only, nv_fecs_zero_ctx_size;
    uint32_t nv_fecs_startcpu_count, nv_fecs_ctx_size_reads;
    uint8_t  nv_fecs_imem[32768];
    uint8_t  nv_fecs_dmem[32768];
    uint32_t nv_gpccs_dmatrf, nv_gpccs_dmatrf1, nv_gpccs_dmatrfmoffs, nv_gpccs_dmatrffboffs;
    uint32_t nv_gpccs_imem_blocks, nv_gpccs_dmem_blocks, nv_gpccs_dmemc;
    bool     nv_gpccs_started;
    uint8_t  nv_gpccs_imem[32768];
    uint8_t  nv_gpccs_dmem[32768];
    /* P230c: Independent PMU (0x10A000, v0) & SEC2 (0x084000, v1) HS ACR + VRAM WPR1 + SEC2 RTOS + FECS ext simulator */
    uint32_t nv_bar0_window;
    uint64_t nv_vram_wpr_base;
    uint32_t nv_pmu_mbox0, nv_pmu_cpuctl, nv_pmu_bootvec, nv_pmu_imemc, nv_pmu_imem_start, nv_pmu_dmemc, nv_pmu_bind_inst;
    uint32_t nv_pmu_bind_phase, nv_pmu_reg48, nv_pmu_reg90, nv_pmu_reg604, nv_pmu_irqsclr;
    uint32_t nv_pmu_imem_dw, nv_pmu_imem_tags;
    uint8_t  nv_pmu_dmem[4096];
    uint32_t nv_sec_mbox0, nv_sec_cpuctl, nv_sec_bootvec, nv_sec_bind_inst;
    uint32_t nv_sec_bind_phase, nv_sec_reg48, nv_sec_reg90, nv_sec_reg604, nv_sec_irqsclr;
    uint32_t nv_sec_imem_start;
    bool     nv_acr_is_v1_session;
    uint8_t  nv_sec_dmem[4096];
    uint8_t  nv_sec2_emem[4096];
    uint32_t nv_sec2_ememc, nv_sec2_cmdq_head, nv_sec2_cmdq_tail, nv_sec2_msgq_head, nv_sec2_msgq_tail;
    uint32_t nv_sec2_bootstrapped_mask;
    bool     nv_sec2_rtos_running, nv_sec2_unloaded, nv_sec2_fail_bootstrap, nv_sec2_drop_reply;
    uint32_t nv_wpr_info_sel;
    uint64_t nv_wpr1_start, nv_wpr1_limit;
    bool     nv_acr_authenticated;
    bool     nv_acr_fail_mbox, nv_acr_no_wpr_lock, nv_acr_hang;
    uint32_t nv_acr_wpr_fault; /* 0=exact, 1=short WPR, 2=long WPR */
    uint32_t gp107_pmc, gp107_sec_reset, gp107_fifo, gp107_control, gp107_ctx;
    uint32_t gp107_bundles, gp107_methods, gp107_saved[32], gp107_clears;
    bool gp107_corrupt_clear, gp107_drop_depth_report, gp107_report_dropped;
    uint32_t nv_acr_boot_count, nv_acr_unload_count;
    uint32_t nv_fecs_method_data, nv_fecs_method_mask, nv_fecs_ext_mb0_reply, nv_fecs_ext_fault;
    bool     nv_fecs_mb0_cleared, nv_fecs_watchdog_set;
    /* Scattered physical-page translation test hooks (P230) */
    bool     scatter_dma_active;
    uint32_t scatter_fail_on_call;
    uint32_t scatter_calls;
    uint64_t scatter_force_high;
    const uint8_t *scatter_cpu[64];
    uint64_t       scatter_phys[64];
    size_t         scatter_len[64];
    uint32_t       scatter_count;
    uint32_t nv_sec_wpr_lo, nv_sec_wpr_hi, nv_sec_dmatrf, nv_sec_dmatrf1;
    uint32_t nv_sec_imemc, nv_sec_imem_nonsec_dw, nv_sec_imem_sec_dw, nv_sec_imem_tags;
    uint32_t nv_sec_dmemc, nv_sec_dmem_dw;
    bool     nv_sec_bootvec_set;
    uint64_t nv_gsp_wpr_img_sz, nv_gsp_wpr_bt_sz, nv_gsp_wpr_code_off, nv_gsp_wpr_data_off, nv_gsp_wpr_manifest_off;
    uint32_t nv_gsp_libos_lo, nv_gsp_libos_hi, nv_gsp_engine_reset, nv_gsp_os_reg;
    uint32_t nv_gsp_rpc_allocs, nv_gsp_rpc_frees, nv_gsp_doorbells, nv_gsp_prequeued_cmds;
    uint64_t nv_gsp_shared_pte0_dma;
    uint32_t nv_gsp_handles[16];
    uint32_t nv_gsp_handle_classes[16];
    uint32_t nv_gsp_handle_cnt;
    bool nv_gsp_riscv_active;
    bool nv_gsp_rpc_fail;
    bool nv_gsp_fail_free;
    bool nv_gsp_drop_rpc;
    bool nv_gsp_drop_init_done;
    bool nv_gsp_has_delayed_reply;
    uint32_t nv_gsp_fail_on_seq;
    uint32_t nv_gsp_diag_before_init;
    uint32_t nv_gsp_delay_polls;
    uint32_t nv_gsp_delay_left;
    uint32_t nv_gsp_corrupt_mode; /* 1=bad_csum, 2=wrong_fn, 3=wrong_seq, 4=wrong_tuple, 5=stale_msgq, 6=bad_alloc_status */
    uint32_t nv_gsp_delayed_slot;
    uint8_t  nv_gsp_delayed_buf[4096];
    bool nv_gsp_halted_on_teardown;
    bool nv_break_runlist;
    bool nv_reject_ramht_handle;
    const void *flush_ptrs[64];
    size_t      flush_lens[64];
    uint32_t    flush_count;
    uint32_t amd_gcvm_hi_seq, amd_gcvm_lo_seq, mmio_seq;
    uint32_t amd_pfp_ucode_dwords, amd_me_ucode_dwords, amd_ce_ucode_dwords;
    uint32_t amd_psp_c2pmsg64, amd_psp_dma_lo, amd_mes_cntl_writes;
    uint32_t fw_ready_delay;
    uint64_t nv_gsp_last_wpr_rev;
    bool exec_uploaded_shader_pixels;
    bool force_corrupt_uploaded_shader_cmp;
    uint64_t last_depth_gva, last_tex_gva;
    uint64_t dma_bias; /* Non-zero when testing non-identity physical DMA translation! */
    bool iommu_active;
    uint16_t pci_cmd;
    bool pci_bme_blocked;
    uint64_t pci_bar0, pci_bar1, pci_bar2;
    uint32_t pci_subsys;
    uint8_t  pci_rev;
    uint32_t pci_bar_bad_mode; /* 1=zero_bar1, 2=unaligned_bar1, 3=overlap_bar1_bar2, 4=io_bar1, 5=bad_subsys */
    uint32_t nv_gsp_boot_mutate; /* 1=short_info, 2=bad_pci_id, 3=unaligned_bar1, 4=bad_reg_sz, 5=swap_order, 6=bad_csum */
    uint32_t mmio_reads, mmio_writes;
} MockGpu;

static MockGpu g_mock;
/* 9 MiB Guest VGA Linear Framebuffer (holds 2048x2048 RGB565 = 8 MiB + disjoint windows/depth/textures) */
static _Alignas(4096) uint8_t g_lfb[9u * 1024u * 1024u];
static _Alignas(4096) uint8_t g_ext_voodoo_fb[65536];
static _Alignas(4096) uint8_t g_scratch_page[4096];
/* Independent simulated Intel BAR0 GGTT RAM (39424 entries = 154 MiB aperture) */
static uint32_t g_intel_ggtt32[39424];
static uint64_t g_intel_ggtt64[39424];

static bool mock_translate_dma(void *ctx, const void *cpu_ptr, size_t len, uint64_t *out_dma)
{
    MockGpu *m = (MockGpu *)ctx;
    if (m->scatter_dma_active && !m->nv_fecs_ready) {
        m->scatter_calls++;
        if (m->scatter_fail_on_call != 0u && m->scatter_calls == m->scatter_fail_on_call)
            return false;
        /* Strictly enforce single 4 KiB page non-crossing! */
        if (len == 0u || (((uintptr_t)cpu_ptr & 0xFFFu) + len) > 4096u) {
            m->spec_rejects++;
            return false;
        }
        /* Assign a completely non-contiguous, scrambled physical page for each distinct virtual 4 KiB page */
        const uint8_t *pg_cpu = (const uint8_t *)((uintptr_t)cpu_ptr & ~(uintptr_t)4095u);
        const uintptr_t pg_off = (uintptr_t)cpu_ptr & 0xFFFu;
        uint64_t pg_phys = 0ull;
        bool found = false;
        for (uint32_t i = 0u; i < m->scatter_count; ++i) {
            if (m->scatter_cpu[i] == pg_cpu) { pg_phys = m->scatter_phys[i]; found = true; break; }
        }
        if (!found) {
            if (m->scatter_count >= 64u) return false;
            /* Disjoint physical page addresses spaced by 17 pages (non-contiguous!) */
            pg_phys = (m->scatter_force_high != 0ull ? m->scatter_force_high : 0x20000000ull) +
                      (uint64_t)((63u - m->scatter_count) * 17u) * 4096ull;
            m->scatter_cpu[m->scatter_count]  = pg_cpu;
            m->scatter_phys[m->scatter_count] = pg_phys;
            m->scatter_len[m->scatter_count]  = 4096u;
            m->scatter_count++;
        }
        *out_dma = pg_phys + (uint64_t)pg_off;
        return true;
    }
    (void)len;
    *out_dma = (uint64_t)(uintptr_t)cpu_ptr + m->dma_bias;
    return true;
}

static bool mock_iommu_active(void *ctx)
{
    return ((MockGpu *)ctx)->iommu_active;
}

/* Independent simulated IOMMU IOVA translation table (when g_iova_active == true,
 * bus_phys_to_host() STRICTLY refuses raw physical addresses and translates ONLY mapped IOVAs!) */
static const void *g_iova_map[16384];
static uint32_t g_iova_next_slot;
static uint32_t g_iova_live;
static uint64_t g_iova_base;
static int g_iova_fail_after = -1;
static bool g_iova_active;

static void iova_reset(uint64_t base, int fail_after)
{
    zero_mem(g_iova_map, sizeof(g_iova_map));
    g_iova_next_slot = 0u;
    g_iova_live = 0u;
    g_iova_base = base;
    g_iova_fail_after = fail_after;
    g_iova_active = true;
}

static bool mock_iova_map_dma(void *ctx, uint32_t pci_addr, const void *cpu_ptr, size_t len,
                              uint32_t dma_flags, uint64_t *out_iova, uint64_t *out_handle)
{
    (void)ctx; (void)pci_addr; (void)dma_flags;
    if (g_iova_fail_after == 0) return false;
    if (g_iova_fail_after > 0) g_iova_fail_after--;
    const uint32_t pages = (len == 0u) ? 1u : (uint32_t)((len + 4095u) >> 12);
    if (pages == 0u || pages > 1024u) return false;
    for (uint32_t probe = 0u; probe + pages <= 16384u; ++probe) {
        const uint32_t s = (g_iova_next_slot + probe) % (16384u - pages + 1u);
        bool ok = true;
        for (uint32_t j = 0u; j < pages; ++j) {
            if (g_iova_map[s + j] != NULL) { ok = false; break; }
        }
        if (ok) {
            const uint8_t *base_ptr = (const uint8_t *)((uintptr_t)cpu_ptr & ~(uintptr_t)4095u);
            const uintptr_t off = (uintptr_t)cpu_ptr & (uintptr_t)4095u;
            for (uint32_t j = 0u; j < pages; ++j)
                g_iova_map[s + j] = base_ptr + (size_t)j * 4096u;
            g_iova_next_slot = (s + pages) & 16383u;
            g_iova_live++;
            *out_iova = g_iova_base + (uint64_t)s * 4096ull + (uint64_t)off;
            *out_handle = ((uint64_t)pages << 32) | ((uint64_t)s + 1ull);
            return true;
        }
    }
    return false;
}

static void mock_iova_unmap_dma(void *ctx, uint64_t handle)
{
    (void)ctx;
    const uint32_t s_plus_1 = (uint32_t)(handle & 0xFFFFFFFFull);
    const uint32_t pages = (uint32_t)(handle >> 32);
    if (s_plus_1 == 0u || s_plus_1 > 16384u || pages == 0u) return;
    const uint32_t s = s_plus_1 - 1u;
    if (s + pages > 16384u) return;
    if (g_iova_map[s] != NULL) {
        for (uint32_t j = 0u; j < pages; ++j)
            g_iova_map[s + j] = NULL;
        if (g_iova_live > 0u) g_iova_live--;
    }
}

/* Independent Intel VT-d 4.0 Hardware Register Model + 4-Level Root->Context->PML4->PDPT->PD->PT Walker */
typedef struct {
    bool walk_enabled;
    bool fail_rtps;
    bool fail_iotlb;
    uint64_t cap;
    uint64_t ecap;
    uint32_t gsts;
    uint64_t rtaddr;
    uint32_t ccmd_invs;
    uint32_t iotlb_invs;
    uint32_t wbf_flushes;
    uint8_t  target_bus;
    uint8_t  target_devfn;
} MockVtdHw;

static MockVtdHw g_vtd_hw;

static uint32_t vtd_hw_r32(void *ctx, uintptr_t base, uint32_t off) {
    MockVtdHw *v = (MockVtdHw *)ctx;
    (void)base;
    if (off == 0x08u) return (uint32_t)v->cap;
    if (off == 0x0Cu) return (uint32_t)(v->cap >> 32);
    if (off == 0x10u) return (uint32_t)v->ecap;
    if (off == 0x14u) return (uint32_t)(v->ecap >> 32);
    if (off == 0x1Cu) return v->gsts;
    if (off == 0x20u) return (uint32_t)v->rtaddr;
    if (off == 0x24u) return (uint32_t)(v->rtaddr >> 32);
    if (off == 0x28u || off == 0x2Cu) return 0u;
    if (off == 0x10Cu && v->fail_iotlb) return (1u << 31); /* IVT stuck = timeout */
    if (off == 0x108u || off == 0x10Cu) return 0u;
    return 0u;
}
static void vtd_hw_w32(void *ctx, uintptr_t base, uint32_t off, uint32_t val) {
    MockVtdHw *v = (MockVtdHw *)ctx;
    (void)base;
    if (off == 0x18u) { /* GCMD_REG: update persistent bits (TE, IRE, QIE, CFI) + one-shot SRTP/WBF */
        v->gsts = (v->gsts & ~0x86800000u) | (val & 0x86800000u);
        if ((val & (1u << 30)) && !v->fail_rtps) v->gsts |= (1u << 30); /* SRTP -> RTPS */
        if (val & (1u << 27)) v->wbf_flushes++;                         /* WBF -> WBFS clears immediately */
    } else if (off == 0x20u) {
        v->rtaddr = (v->rtaddr & 0xFFFFFFFF00000000ull) | (uint64_t)val;
    } else if (off == 0x24u) {
        v->rtaddr = (v->rtaddr & 0x00000000FFFFFFFFull) | ((uint64_t)val << 32);
    } else if (off == 0x2Cu && (val & (1u << 31))) {
        v->ccmd_invs++;
    } else if (off == 0x10Cu && (val & (1u << 31))) {
        if (!v->fail_iotlb) v->iotlb_invs++;
    }
}
static void vtd_hw_w64(void *ctx, uintptr_t base, uint32_t off, uint64_t val) {
    MockVtdHw *v = (MockVtdHw *)ctx;
    (void)base;
    if (off == 0x20u) { v->rtaddr = val; return; }
    if (off == 0x28u && (val & (1ull << 63))) { v->ccmd_invs++; return; }
    if (off == 0x108u && (val & (1ull << 63))) { if (!v->fail_iotlb) v->iotlb_invs++; return; }
    vtd_hw_w32(ctx, base, off, (uint32_t)val);
    vtd_hw_w32(ctx, base, off + 4u, (uint32_t)(val >> 32));
}
static const BareGpuMmioHooks g_vtd_mmio_hooks = { vtd_hw_r32, vtd_hw_w32, vtd_hw_w64, &g_vtd_hw, NULL };

/* Independent AMD-Vi (Spec Rev 3.09) Hardware Register Model + Command Buffer + 3-Level DTE->L3->L2->L1 Walker */
typedef struct {
    bool walk_enabled;
    bool fail_cmd_wait;
    uint64_t devtab_base;
    uint64_t cmdbuf_base;
    uint64_t evtlog_base;
    uint64_t control;
    uint64_t ext_features;
    uint64_t cmd_head;
    uint64_t cmd_tail;
    uint32_t devtab_invs;
    uint32_t page_invs;
    uint32_t pde_invs;
    uint32_t inval_all_invs;
    uint32_t comp_waits;
    uint16_t target_bdf;
} MockAmdViHw;

static MockAmdViHw g_amdvi_hw;

static void amdvi_hw_process_cmds(MockAmdViHw *a) {
    if (a->fail_cmd_wait || (a->control & (1ull << 12)) == 0ull || a->cmdbuf_base == 0ull)
        return;
    const uint32_t *ring = (const uint32_t *)(uintptr_t)(a->cmdbuf_base & 0x000FFFFFFFFFF000ull);
    while ((a->cmd_head & 0xFF0ull) != (a->cmd_tail & 0xFF0ull)) {
        const uint32_t idx = (uint32_t)((a->cmd_head & 0xFF0ull) >> 2);
        const uint32_t dw0 = ring[idx + 0u];
        const uint32_t dw1 = ring[idx + 1u];
        const uint32_t dw2 = ring[idx + 2u];
        const uint32_t dw3 = ring[idx + 3u];
        const uint32_t op = (dw1 >> 28) & 0xFu;
        if (op == 0x02u) {
            a->devtab_invs++;
        } else if (op == 0x03u) {
            a->page_invs++;
            if (dw2 & 2u) a->pde_invs++; /* PDE=1 bit verified */
        } else if (op == 0x08u) {
            a->inval_all_invs++;
        } else if (op == 0x01u) { /* COMPLETION_WAIT */
            a->comp_waits++;
            if (dw0 & 1u) { /* S=1: store dw2..dw3 to StoreAddr */
                const uint64_t pa = ((uint64_t)(dw1 & 0xFFFFFu) << 32) | (uint64_t)(dw0 & 0xFFFFFFF8u);
                volatile uint64_t *dst = (volatile uint64_t *)(uintptr_t)pa;
                *dst = ((uint64_t)dw3 << 32) | (uint64_t)dw2;
            }
        }
        a->cmd_head = (a->cmd_head + 16ull) & 0xFF0ull;
    }
}

static uint32_t amdvi_hw_r32(void *ctx, uintptr_t base, uint32_t off) {
    MockAmdViHw *a = (MockAmdViHw *)ctx;
    (void)base;
    uint64_t v = 0ull;
    const uint32_t reg = off & ~7u;
    if (reg == 0x0000u) v = a->devtab_base;
    else if (reg == 0x0008u) v = a->cmdbuf_base;
    else if (reg == 0x0010u) v = a->evtlog_base;
    else if (reg == 0x0018u) v = a->control;
    else if (reg == 0x0030u) v = a->ext_features;
    else if (reg == 0x2000u) v = a->cmd_head;
    else if (reg == 0x2008u) v = a->cmd_tail;
    return (off & 4u) ? (uint32_t)(v >> 32) : (uint32_t)v;
}

static void amdvi_hw_w32(void *ctx, uintptr_t base, uint32_t off, uint32_t val) {
    MockAmdViHw *a = (MockAmdViHw *)ctx;
    (void)base;
    const uint32_t reg = off & ~7u;
    uint64_t *dst = NULL;
    if (reg == 0x0000u) dst = &a->devtab_base;
    else if (reg == 0x0008u) dst = &a->cmdbuf_base;
    else if (reg == 0x0010u) dst = &a->evtlog_base;
    else if (reg == 0x0018u) dst = &a->control;
    else if (reg == 0x2000u) dst = &a->cmd_head;
    else if (reg == 0x2008u) dst = &a->cmd_tail;
    if (!dst) return;
    if (off & 4u)
        *dst = (*dst & 0x00000000FFFFFFFFull) | ((uint64_t)val << 32);
    else
        *dst = (*dst & 0xFFFFFFFF00000000ull) | (uint64_t)val;
    if (reg == 0x2008u && (off & 4u))
        amdvi_hw_process_cmds(a);
}

static void amdvi_hw_w64(void *ctx, uintptr_t base, uint32_t off, uint64_t val) {
    amdvi_hw_w32(ctx, base, off, (uint32_t)val);
    amdvi_hw_w32(ctx, base, off + 4u, (uint32_t)(val >> 32));
}

static const BareGpuMmioHooks g_amdvi_mmio_hooks = { amdvi_hw_r32, amdvi_hw_w32, amdvi_hw_w64, &g_amdvi_hw, NULL };

static void *amdvi_hw_walk_iova(uint16_t bdf, uint64_t iova) {
    if ((g_amdvi_hw.control & 1ull) == 0ull || g_amdvi_hw.devtab_base == 0ull || g_amdvi_hw.page_invs == 0u)
        return NULL;
    const uint32_t max_dte = (uint32_t)(((g_amdvi_hw.devtab_base & 0x1FFull) + 1ull) * 128ull);
    if ((uint32_t)bdf >= max_dte) return NULL;
    const uint64_t *devtab = (const uint64_t *)(uintptr_t)(g_amdvi_hw.devtab_base & 0x000FFFFFFFFFF000ull);
    const uint64_t d0 = devtab[(uint32_t)bdf * 4u];
    /* AMD IOMMU Spec 3.09 Section 2.2.2.1: V=0 is UNTRANSLATED PASSTHROUGH (not blocked!).
     * Only V=1 | TV=1 | Mode=0 | IR=0 | IW=0 strictly blocks DMA! */
    if ((d0 & 1ull) == 0ull)
        return (void *)(uintptr_t)iova;
    /* Require V=1, TV=1, Mode=3 (3-level), IR=1, IW=1 for translated access */
    if ((d0 & 3ull) != 3ull || ((d0 >> 9) & 7ull) != 3ull || ((d0 >> 61) & 3ull) != 3ull)
        return NULL;
    const uint64_t *l3 = (const uint64_t *)(uintptr_t)(d0 & 0x000FFFFFFFFFF000ull);
    const uint64_t e3 = l3[(iova >> 30) & 0x1FFu];
    if ((e3 & 1ull) == 0ull || ((e3 >> 9) & 7ull) != 2ull || ((e3 >> 61) & 3ull) != 3ull) return NULL;
    const uint64_t *l2 = (const uint64_t *)(uintptr_t)(e3 & 0x000FFFFFFFFFF000ull);
    const uint64_t e2 = l2[(iova >> 21) & 0x1FFu];
    if ((e2 & 1ull) == 0ull || ((e2 >> 9) & 7ull) != 1ull || ((e2 >> 61) & 3ull) != 3ull) return NULL;
    const uint64_t *l1 = (const uint64_t *)(uintptr_t)(e2 & 0x000FFFFFFFFFF000ull);
    const uint64_t e1 = l1[(iova >> 12) & 0x1FFu];
    if ((e1 & 1ull) == 0ull || ((e1 >> 9) & 7ull) != 0ull || ((e1 >> 61) & 3ull) == 0ull) return NULL;
    return (void *)(uintptr_t)((e1 & 0x000FFFFFFFFFF000ull) | (iova & 0xFFFull));
}

static void *vtd_hw_walk_iova(uint8_t bus, uint8_t devfn, uint64_t iova) {
    if ((g_vtd_hw.gsts & (1u << 31)) == 0u || g_vtd_hw.rtaddr == 0ull || g_vtd_hw.iotlb_invs == 0u)
        return NULL;
    const uint64_t *root = (const uint64_t *)(uintptr_t)(g_vtd_hw.rtaddr & ~0xFFFull);
    const uint64_t rlo = root[(uint32_t)bus * 2u];
    if ((rlo & 1ull) == 0ull) return NULL;
    const uint64_t *ctx = (const uint64_t *)(uintptr_t)(rlo & ~0xFFFull);
    const uint64_t clo = ctx[(uint32_t)devfn * 2u];
    const uint64_t chi = ctx[(uint32_t)devfn * 2u + 1u];
    if ((clo & 1ull) == 0ull) return NULL;
    const uint32_t aw = (uint32_t)(chi & 7u);
    const uint64_t *tbl = (const uint64_t *)(uintptr_t)(clo & ~0xFFFull);
    if (aw == 2u) { /* 4-level 48-bit: PML4 -> PDPT */
        const uint64_t e4 = tbl[(iova >> 39) & 0x1FFu];
        if ((e4 & 3ull) == 0ull) return NULL;
        tbl = (const uint64_t *)(uintptr_t)(e4 & ~0xFFFull);
    } else if (aw != 1u) {
        return NULL;
    }
    const uint64_t e3 = tbl[(iova >> 30) & 0x1FFu];
    if ((e3 & 3ull) == 0ull) return NULL;
    const uint64_t *pd = (const uint64_t *)(uintptr_t)(e3 & ~0xFFFull);
    const uint64_t e2 = pd[(iova >> 21) & 0x1FFu];
    if ((e2 & 3ull) == 0ull) return NULL;
    const uint64_t *pt = (const uint64_t *)(uintptr_t)(e2 & ~0xFFFull);
    const uint64_t e1 = pt[(iova >> 12) & 0x1FFu];
    if ((e1 & 3ull) == 0ull) return NULL;
    return (void *)(uintptr_t)((e1 & ~0xFFFull) | (iova & 0xFFFull));
}

/* Mock PCIe bus reverse-maps a physical/IOVA DMA address back to host RAM pointer. */
static void *bus_phys_to_host(uint64_t phys)
{
    if (g_vtd_hw.walk_enabled) {
        return vtd_hw_walk_iova(g_vtd_hw.target_bus, g_vtd_hw.target_devfn, phys);
    }
    if (g_amdvi_hw.walk_enabled) {
        return amdvi_hw_walk_iova(g_amdvi_hw.target_bdf, phys);
    }
    if (g_iova_active) {
        if (phys < g_iova_base) return NULL;
        const uint64_t idx = (phys - g_iova_base) >> 12;
        if (idx >= 16384ull || g_iova_map[idx] == NULL) return NULL;
        return (void *)((const uint8_t *)g_iova_map[idx] + (phys & 0xFFFull));
    }
    if (g_mock.scatter_dma_active) {
        const uint64_t pg = phys & ~0xFFFull;
        const uint64_t off = phys & 0xFFFull;
        for (uint32_t i = 0u; i < g_mock.scatter_count; ++i) {
            if (g_mock.scatter_phys[i] == pg)
                return (void *)(g_mock.scatter_cpu[i] + off);
        }
        if (!g_mock.nv_fecs_ready)
            return NULL;
    }
    if (phys < g_mock.dma_bias)
        return NULL;
    const uint64_t host = phys - g_mock.dma_bias;
    if (host == 0ull || host > (uint64_t)UINTPTR_MAX || (host >> 47) != 0ull)
        return NULL;
    return (void *)(uintptr_t)host;
}

static bool g_prepend_intel;
static uint32_t g_mock_pci_addr = 0x80001000u;
bool bare_pci_next(uint16_t cc, unsigned *cursor, BarePci *dev) {
    if (g_prepend_intel && cc == g_mock.pci_class) {
        if (*cursor >= 2u) return false;
        dev->address = (*cursor)++ ? g_mock_pci_addr : 0x80001000u;
        return true;
    }
    if (*cursor == 0u && cc == g_mock.pci_class) { *cursor = 1u; dev->address = g_mock_pci_addr; return true; }
    return false;
}
uint32_t bare_pci_read(BarePci dev, unsigned off) {
    (void)dev;
    if (g_prepend_intel && dev.address == 0x80001000u && off == 0u) return 0x3e928086u;
    if (off == 0u) return (uint32_t)g_mock.vendor | ((uint32_t)g_mock.device << 16);
    if (off == 4u) return (uint32_t)g_mock.pci_cmd;
    if (off == 8u) return ((uint32_t)g_mock.pci_class << 16) | (uint32_t)g_mock.pci_rev;
    if (off == 0x10u) return (uint32_t)(g_mock.pci_bar0 & ~15ull); /* 32-bit MMIO BAR0 */
    if (off == 0x14u) {
        if (g_mock.pci_bar_bad_mode == 1u) return 4u; /* zero 64-bit BAR1 */
        if (g_mock.pci_bar_bad_mode == 2u) return (uint32_t)((g_mock.pci_bar1 + 0x100ull) & ~15ull) | 4u;
        if (g_mock.pci_bar_bad_mode == 4u) return (uint32_t)(g_mock.pci_bar1 & ~3ull) | 1u; /* I/O BAR */
        return (uint32_t)(g_mock.pci_bar1 & ~15ull) | 4u; /* 64-bit MMIO BAR1 low */
    }
    if (off == 0x18u) {
        if (g_mock.pci_bar_bad_mode == 1u) return 0u;
        return (uint32_t)(g_mock.pci_bar1 >> 32); /* 64-bit MMIO BAR1 high */
    }
    if (off == 0x1Cu) {
        const uint64_t b2 = (g_mock.pci_bar_bad_mode == 3u) ? g_mock.pci_bar1 : g_mock.pci_bar2;
        return (uint32_t)(b2 & ~15ull) | 4u; /* 64-bit MMIO BAR3 low */
    }
    if (off == 0x20u) {
        const uint64_t b2 = (g_mock.pci_bar_bad_mode == 3u) ? g_mock.pci_bar1 : g_mock.pci_bar2;
        return (uint32_t)(b2 >> 32); /* 64-bit MMIO BAR3 high */
    }
    if (off == 0x2Cu) return (g_mock.pci_bar_bad_mode == 5u) ? 0xFFFFFFFFu : g_mock.pci_subsys;
    return 0u;
}
void bare_pci_write(BarePci dev, unsigned off, uint32_t val) { (void)dev; (void)off; (void)val; }
uintptr_t bare_pci_mmio(BarePci dev, unsigned off, unsigned bytes, bool high) {
    (void)dev; (void)off; (void)bytes; (void)high;
    if (g_prepend_intel && dev.address == 0x80001000u) return 0xD0000000u;
    return g_mock.mmio_ok ? (uintptr_t)0xF0000000u : 0u;
}
uintptr_t bare_pci_mmio32(BarePci dev, unsigned off, unsigned bytes) {
    return bare_pci_mmio(dev, off, bytes, false);
}
void bare_pci_enable_dma(BarePci dev) {
    (void)dev;
    if (!g_mock.pci_bme_blocked)
        g_mock.pci_cmd |= 0x0006u;
}

/* Exact AMD VM/MC/GFXHUB register class matching Linux v6.14 (1=R600, 2=RV770, 3=Evergreen,
 * 4=Cayman, 5=GMC6/7/8, 6=GFXHUB9/10, 7=GFXHUB11, 8=GFXHUB12). */
static unsigned mock_amd_vm_class(void)
{
    BareGpuProfile p;
    if (g_mock.vendor != 0x1002u || !bare_gpu_classify(g_mock.vendor, g_mock.device, &p))
        return 0u;
    if (p.submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY) {
        if (p.fw_chip >= BARE_GPU_FW_CHIP_AMD_R600 && p.fw_chip <= BARE_GPU_FW_CHIP_AMD_RS780)
            return 1u;
        if (p.fw_chip == BARE_GPU_FW_CHIP_AMD_RV770 || p.fw_chip == BARE_GPU_FW_CHIP_AMD_RV730 ||
            p.fw_chip == BARE_GPU_FW_CHIP_AMD_RV710)
            return 2u;
        if (p.fw_chip == BARE_GPU_FW_CHIP_AMD_CAYMAN || p.fw_chip == BARE_GPU_FW_CHIP_AMD_ARUBA)
            return 4u;
        return 3u;
    }
    if (p.arch <= BARE_GPU_AMD_POLARIS) return 5u;
    if (p.arch <= BARE_GPU_AMD_RDNA2)   return 6u;
    if (p.arch == BARE_GPU_AMD_RDNA3)   return 7u;
    if (p.arch == BARE_GPU_AMD_RDNA4)   return 8u;
    return 0u;
}

static _Alignas(4096) uint8_t g_amd_vram_win[512u * 1024u]; /* 512 KiB simulated GPU VRAM GART window (separate from PCI DMA!) */

/* ---- 100% INDEPENDENT SPEC-VERIFIED HARDWARE MMU WALKERS ---- */
static uint8_t *hw_mmu_walk(uint64_t gva)
{
    if (!g_mock.tlb_flushed) { g_mock.mmu_faults++; return NULL; }
    const uint64_t page_idx = gva >> 12;
    const uint64_t page_off = gva & 0xFFFull;
    if (page_idx >= 39424ull) { g_mock.mmu_faults++; return NULL; }

    BareGpuProfile prof;
    if (!bare_gpu_classify(g_mock.vendor, g_mock.device, &prof)) return NULL;

    if (prof.vendor == BARE_GPU_VENDOR_INTEL) {
        uint64_t phys = 0u;
        if (prof.submit_model == BARE_GPU_SUBMIT_INTEL_RING_BLT) {
            uint32_t pte = g_intel_ggtt32[page_idx];
            if (!(pte & 1u)) { g_mock.mmu_faults++; return NULL; }
            phys = (uint64_t)(pte & ~0xFFFu) | ((uint64_t)((pte >> 4) & 0xFu) << 32);
        } else {
            uint64_t pte = g_intel_ggtt64[page_idx];
            if (!(pte & 1ull)) { g_mock.mmu_faults++; return NULL; }
            phys = pte & ~0xFFFull;
        }
        void *h = bus_phys_to_host(phys);
        return h ? ((uint8_t *)h + page_off) : NULL;
    }

    if (prof.vendor == BARE_GPU_VENDOR_AMD) {
        const unsigned cls = mock_amd_vm_class();
        if (!cls || (g_mock.amd_vm_l2_cntl & 1u) == 0u ||
            (g_mock.amd_vm_l1_cntl & 1u) == 0u || (g_mock.amd_vm_ctx0_cntl & 1u) == 0u) {
            g_mock.mmu_faults++;
            return NULL;
        }
        uint64_t pt_phys = 0u;
        uint32_t start = 0u, end = 0u;
        if (cls >= 6u) {
            /* Linux v6.14 amdgpu_gmc.c:133 & gfxhub_v{1,2,3,12}_0.c:
             * GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32/HI32 holds full 48-bit physical addr | VALID(0). */
            if ((g_mock.amd_gcvm0_base_lo & 1u) == 0u || (g_mock.amd_gcvm0_base_hi >> 16) != 0u) {
                g_mock.mmu_faults++;
                return NULL;
            }
            pt_phys = (((uint64_t)g_mock.amd_gcvm0_base_hi << 32) | (uint64_t)g_mock.amd_gcvm0_base_lo) & 0x0000FFFFFFFFF000ull;
            start = g_mock.amd_gcvm0_start_lo;
            end   = g_mock.amd_gcvm0_end_lo;
        } else {
            if (!g_mock.amd_vm_hdp_flushed || !g_mock.amd_vram_hdp_readback_seen) {
                g_mock.mmu_faults++;
                return NULL;
            }
            const uint64_t fb_base = (uint64_t)(g_mock.amd_fb_location & 0xFFFFu) << 24;
            const uint64_t fb_top  = (((uint64_t)((g_mock.amd_fb_location >> 16) & 0xFFFFu)) << 24) | 0xFFFFFFull;
            pt_phys = (uint64_t)g_mock.amd_vm0_base << 12;
            if ((pt_phys >> 40) != 0ull || pt_phys < fb_base || pt_phys + (uint64_t)page_idx * 8ull + 7ull > fb_top) {
                g_mock.mmu_faults++;
                return NULL;
            }
            start = g_mock.amd_vm0_start;
            end   = g_mock.amd_vm0_end;
            if (!pt_phys || page_idx < start || page_idx > end) { g_mock.mmu_faults++; return NULL; }
            const uint64_t vram_off = (pt_phys - fb_base) + (uint64_t)page_idx * 8ull;
            if (!g_mock.amd_vram_win_set || vram_off < g_mock.amd_vram_win_base ||
                vram_off + 8ull > g_mock.amd_vram_win_base + sizeof(g_amd_vram_win)) {
                g_mock.mmu_faults++;
                return NULL;
            }
            const uint8_t *vp = g_amd_vram_win + (size_t)(vram_off - g_mock.amd_vram_win_base);
            const uint32_t plo = (uint32_t)vp[0] | ((uint32_t)vp[1] << 8) | ((uint32_t)vp[2] << 16) | ((uint32_t)vp[3] << 24);
            const uint32_t phi = (uint32_t)vp[4] | ((uint32_t)vp[5] << 8) | ((uint32_t)vp[6] << 16) | ((uint32_t)vp[7] << 24);
            const uint64_t pte = (uint64_t)plo | ((uint64_t)phi << 32);
            if ((pte & 0x67ull) != 0x67ull) { g_mock.mmu_faults++; return NULL; }
            const uint64_t phys = pte & 0x000000FFFFFFF000ull;
            void *h = bus_phys_to_host(phys);
            return h ? ((uint8_t *)h + page_off) : NULL;
        }
        if (!pt_phys || page_idx < start || page_idx > end) { g_mock.mmu_faults++; return NULL; }
        const uint64_t *pt = (const uint64_t *)bus_phys_to_host(pt_phys);
        if (!pt) { g_mock.mmu_faults++; return NULL; }
        const uint64_t pte = pt[page_idx];
        if ((pte & 0x67ull) != 0x67ull) { g_mock.mmu_faults++; return NULL; }
        const uint64_t phys = pte & 0x0000FFFFFFFFF000ull;
        void *h = bus_phys_to_host(phys);
        return h ? ((uint8_t *)h + page_off) : NULL;
    }

    if (prof.vendor == BARE_GPU_VENDOR_NVIDIA) {
        /* 3-hop hardware walk: NV_PBUS_BAR2_BLOCK -> RAMIN[0x200] -> PDE -> PTE */
        if ((g_mock.nv_bar2_block & (1u << 30)) == 0u) { g_mock.mmu_faults++; return NULL; }
        const uint64_t inst_phys = (uint64_t)(g_mock.nv_bar2_block & 0x0FFFFFFFu) << 12;
        const uint32_t *ramin = (const uint32_t *)bus_phys_to_host(inst_phys);
        if (!ramin) { g_mock.mmu_faults++; return NULL; }
        const uint32_t pdb_lo = ramin[0x200u / 4u];
        const uint32_t pdb_hi = ramin[0x204u / 4u];
        if ((pdb_lo & 2u) == 0u) { g_mock.mmu_faults++; return NULL; }
        const uint64_t pd_phys = ((uint64_t)pdb_hi << 32) | (pdb_lo & ~0xFFFu);
        const uint64_t *pd = (const uint64_t *)bus_phys_to_host(pd_phys);
        if (!pd) { g_mock.mmu_faults++; return NULL; }
        /* GP107 uses three upper directories and paired large/small page entries. */
        if (prof.fw_chip == BARE_GPU_FW_CHIP_NV_GP107) {
            if ((pdb_lo & 0xfffu) != 0xc06) { g_mock.mmu_faults++; return NULL; }
            for (unsigned level = 0; level < 3; ++level) {
                if ((pd[0] & 255) != 12) { g_mock.mmu_faults++; return NULL; }
                pd = bus_phys_to_host((pd[0] & ~255ull) << 4);
                if (!pd) { g_mock.mmu_faults++; return NULL; }
            }
            unsigned pair = (unsigned)(page_idx >> 9) * 2;
            if (pd[pair] || (pd[pair+1] & 255) != 12) { g_mock.mmu_faults++; return NULL; }
            const uint64_t *small = bus_phys_to_host((pd[pair+1] & ~255ull) << 4);
            if (!small) { g_mock.mmu_faults++; return NULL; }
            uint64_t leaf = small[page_idx & 511];
            if ((leaf & 255) != 13) { g_mock.mmu_faults++; return NULL; }
            return bus_phys_to_host(((leaf & 0x0000ffffffffff00ull) << 4) + page_off);
        }
        const uint64_t pde = pd[page_idx >> 9];
        uint64_t pt_phys = 0ull;
        if (prof.arch >= BARE_GPU_NV_VOLTA) {
            /* MMU v2 PDE: IS_PTE(bit 0)==0, APERTURE([2:1])==SYS_COH(2), PFN in [47:8] */
            if ((pde & 1ull) != 0ull || ((pde >> 1) & 3ull) != 2ull) { g_mock.mmu_faults++; return NULL; }
            pt_phys = ((pde >> 8) & 0x0000000FFFFFFFFFull) << 12;
        } else {
            /* MMU v1 PDE: DW0==0 (no large PT), DW1 APERTURE([33:32])==SYS_COH(2), PFN in [63:36] */
            if ((pde & 0xFFFFFFFFull) != 0ull || ((pde >> 32) & 3ull) != 2ull) { g_mock.mmu_faults++; return NULL; }
            pt_phys = ((pde >> 36) & 0x0FFFFFFFull) << 12;
        }
        const uint64_t *pt = (const uint64_t *)bus_phys_to_host(pt_phys);
        if (!pt) { g_mock.mmu_faults++; return NULL; }
        const uint64_t pte = pt[page_idx & 0x1FFu];
        if (!(pte & 1ull)) { g_mock.mmu_faults++; return NULL; }
        uint64_t phys = 0u;
        if (prof.arch >= BARE_GPU_NV_VOLTA) {
            if (((pte >> 1) & 3ull) != 2ull) { g_mock.mmu_faults++; return NULL; }
            phys = ((pte >> 8) & 0x0000000FFFFFFFFFull) << 12;
        } else {
            if (((pte >> 32) & 3ull) != 2ull) { g_mock.mmu_faults++; return NULL; }
            phys = ((pte >> 4) & 0x0FFFFFFFull) << 12;
        }
        void *h = bus_phys_to_host(phys);
        return h ? ((uint8_t *)h + page_off) : NULL;
    }
    return NULL;
}

static void write_fence_gva(uint64_t fence_gva, uint32_t val)
{
    uint32_t *fp = (uint32_t *)hw_mmu_walk(fence_gva);
    if (fp) __atomic_store_n(fp, val, __ATOMIC_RELEASE);
}

typedef struct {
    uint64_t color_gva, depth_gva, tex_gva;
    uint32_t width, height, bpp, color_pitch, depth_pitch, wgpu_flags;
    uint32_t tex_w, tex_h, tex_pitch, tex_bpp, tex_flags;
    uint32_t vx[3], vy[3], vz[3], vcol[3], vu[3], vv[3], vq[3];
} DecodedHwTri;

static uint32_t f32_bits_to_scaled_u32(uint32_t bits, uint32_t scale)
{
    if ((bits & 0x7FFFFFFFu) == 0u) return 0u;
    if ((bits & 0x80000000u) != 0u) return 0u;
    const int exp = (int)((bits >> 23) & 0xFFu) - 127;
    if (exp < -24 || exp > 24) return 0u;
    const uint64_t mant = 0x800000ull | (bits & 0x7FFFFFull); /* 24-bit significand * 2^(exp-23) */
    const uint64_t prod = mant * (uint64_t)scale;
    const int sh = 23 - exp;
    if (sh > 0) {
        if (sh >= 63) return 0u;
        return (uint32_t)((prod + (1ull << (sh - 1))) >> sh);
    }
    return (uint32_t)(prod << (-sh));
}

/* Software-only |num_f32 / den_f32| * scale -> uint32_t (no x87/SSE) */
static uint32_t f32_div_scaled_u32(uint32_t num_bits, uint32_t den_bits, uint32_t scale)
{
    const uint32_t an = num_bits & 0x7FFFFFFFu, ad = den_bits & 0x7FFFFFFFu;
    if (an == 0u || ad == 0u) return 0u;
    const int en = (int)((an >> 23) & 0xFFu) - 127;
    const int ed = (int)((ad >> 23) & 0xFFu) - 127;
    const uint64_t mn = (1ull << 23) | (uint64_t)(an & 0x7FFFFFu);
    const uint64_t md = (1ull << 23) | (uint64_t)(ad & 0x7FFFFFu);
    /* ratio = (mn / md) * 2^(en - ed); compute ((mn * scale << 24) / md) then shift by (en - ed - 24) */
    const uint64_t q = ((mn * (uint64_t)scale) << 16) / md;
    const int sh = (en - ed) - 16;
    if (sh >= 0) {
        if (sh >= 32) return 0xFFFFFFFFu;
        return (uint32_t)(q << (unsigned)sh);
    }
    const unsigned rsh = (unsigned)(-sh);
    if (rsh >= 63u) return 0u;
    return (uint32_t)((q + (1ull << (rsh - 1u))) >> rsh);
}

static bool decode_ieee754_vbo(const uint32_t *vb, DecodedHwTri *dt)
{
    for (unsigned v = 0; v < 3u; ++v) {
        /* Reject NaN/Inf in any of the 10 IEEE-754 float attributes */
        for (unsigned a = 0; a < 10u; ++a) {
            if (((vb[v * 10u + a] >> 23) & 0xFFu) == 0xFFu) return false;
        }
        /* P43/P178: Decode homogeneous clip_pos (cx, cy, cz, cw) -> NDC (cx/cw, cy/cw, cz/cw) in [-1,+1]x[0,1] */
        const uint32_t bx = vb[v * 10u + 0u], by = vb[v * 10u + 1u];
        const uint32_t bz = vb[v * 10u + 2u], bw = vb[v * 10u + 3u];
        if ((bw & 0x80000000u) != 0u || bw == 0u) return false; /* clip_w must be > 0 */
        const uint32_t ax = bx & 0x7FFFFFFFu, ay = by & 0x7FFFFFFFu;
        if (ax > bw || ay > bw) return false; /* Outside [-clip_w, +clip_w] -> clipped! */
        const uint32_t half_w = dt->width * 8u, half_h = dt->height * 8u;
        const uint32_t dx = f32_div_scaled_u32(ax, bw, half_w);
        const uint32_t dy = f32_div_scaled_u32(ay, bw, half_h);
        dt->vx[v] = (bx & 0x80000000u) ? (half_w - dx) : (half_w + dx);
        dt->vy[v] = (by & 0x80000000u) ? (half_h - dy) : (half_h + dy);
        dt->vz[v] = f32_div_scaled_u32(bz, bw, 65535u);
        const uint32_t r = f32_bits_to_scaled_u32(vb[v * 10u + 4u], 255u) & 0xFFu;
        const uint32_t g = f32_bits_to_scaled_u32(vb[v * 10u + 5u], 255u) & 0xFFu;
        const uint32_t b = f32_bits_to_scaled_u32(vb[v * 10u + 6u], 255u) & 0xFFu;
        const uint32_t a = f32_bits_to_scaled_u32(vb[v * 10u + 7u], 255u) & 0xFFu;
        dt->vcol[v] = (a << 24) | (r << 16) | (g << 8) | b;
        dt->vu[v] = f32_bits_to_scaled_u32(vb[v * 10u + 8u], 65536u);
        dt->vv[v] = f32_bits_to_scaled_u32(vb[v * 10u + 9u], 65536u);
        dt->vq[v] = f32_div_scaled_u32(0x3F800000u, bw, 65535u);
        if (dt->vq[v] == 0u) dt->vq[v] = 1u;
    }
    return true;
}

/* Execute a fully decoded hardware 3D triangle packet by walking its color, depth, and texture
 * GPU VAs through the independent hardware MMU walker and rasterizing the entire triangle. */
static uint8_t g_res_scratch[256u * 1024u];

static void execute_decoded_hw_tri(const DecodedHwTri *t)
{
    g_mock.last_depth_gva = t->depth_gva;
    g_mock.last_tex_gva = t->tex_gva;
    uint8_t *cp = hw_mmu_walk(t->color_gva);
    if (!cp) return;
    uint8_t *base_lfb = NULL;
    size_t base_size = 0u;
    bool is_resident_ext = false;
    if (cp >= g_lfb && cp < g_lfb + sizeof(g_lfb)) {
        base_lfb = g_lfb; base_size = sizeof(g_lfb);
    } else if (cp >= g_ext_voodoo_fb && cp < g_ext_voodoo_fb + sizeof(g_ext_voodoo_fb)) {
        base_lfb = g_ext_voodoo_fb; base_size = sizeof(g_ext_voodoo_fb);
    } else {
        is_resident_ext = true;
    }

    uint8_t *dp = NULL;
    if (t->wgpu_flags & WGPU_TRIANGLE_DEPTH_TEST) {
        dp = hw_mmu_walk(t->depth_gva);
        if (!dp) return;
        if (dp < base_lfb || dp >= base_lfb + base_size) is_resident_ext = true;
    }
    uint8_t *tp = NULL;
    if (t->tex_gva != 0u) {
        tp = hw_mmu_walk(t->tex_gva);
        if (!tp) return;
        if (tp < base_lfb || tp >= base_lfb + base_size) is_resident_ext = true;
    }

    WgpuTriangleCommand dec_cmd;
    zero_mem(&dec_cmd, sizeof(dec_cmd));
    uint32_t c_bytes = 0u, d_bytes = 0u, t_bytes = 0u;
    uint32_t d_off = 0u, t_off = 0u;
    bool used_scratch = false;
    uint8_t *dyn_scratch = NULL;
    if (is_resident_ext && !dp && !tp) {
        /* Large untextured/no-depth resident surfaces (up to 2048x2048 = 8 MiB) render directly into cp! */
        base_lfb = cp;
        dec_cmd.color_offset = 0u;
        dec_cmd.depth_offset = 0u;
    } else if (is_resident_ext) {
        c_bytes = t->height * t->color_pitch;
        d_bytes = dp ? (t->height * t->depth_pitch) : 0u;
        t_bytes = tp ? (t->tex_h * t->tex_pitch) : 0u;
        d_off = (c_bytes + 63u) & ~63u;
        t_off = (d_off + d_bytes + 63u) & ~63u;
        uint8_t *scratch = g_res_scratch;
        if (t_off + t_bytes > sizeof(g_res_scratch)) {
            dyn_scratch = (uint8_t *)VirtualAlloc(NULL, (size_t)t_off + t_bytes, 0x3000u, 0x04u);
            if (!dyn_scratch) return;
            scratch = dyn_scratch;
        }
        memcpy(scratch, cp, c_bytes);
        if (dp) memcpy(scratch + d_off, dp, d_bytes);
        if (tp) memcpy(scratch + t_off, tp, t_bytes);
        base_lfb = scratch;
        dec_cmd.color_offset = 0u;
        dec_cmd.depth_offset = dp ? d_off : 0u;
        used_scratch = true;
    } else {
        dec_cmd.color_offset = (uint32_t)(cp - base_lfb);
        dec_cmd.depth_offset = dp ? (uint32_t)(dp - base_lfb) : 0u;
    }
    dec_cmd.color_pitch  = t->color_pitch;
    dec_cmd.depth_pitch  = t->depth_pitch;
    dec_cmd.width        = t->width;
    dec_cmd.height       = t->height;
    dec_cmd.pixel_bytes  = t->bpp;
    const bool is_gouraud = ((t->wgpu_flags & WGPU_TRIANGLE_GOURAUD) != 0u) ||
                            (t->vcol[0] != t->vcol[1] || t->vcol[0] != t->vcol[2]);
    /* P130: VBO carries normalized ARGB8888 floats; pack to RGB565 for flat 16-bit bare_render_triangle(). */
    const uint32_t v0_c = t->vcol[0];
    dec_cmd.color        = (!is_gouraud && t->bpp == 2u)
        ? (((v0_c >> 8) & 0xF800u) | ((v0_c >> 5) & 0x07E0u) | ((v0_c >> 3) & 0x001Fu))
        : v0_c;
    dec_cmd.color1       = is_gouraud ? t->vcol[1] : 0u;
    dec_cmd.color2       = is_gouraud ? t->vcol[2] : 0u;
    dec_cmd.flags        = t->wgpu_flags | (is_gouraud ? WGPU_TRIANGLE_GOURAUD : 0u);
    for (unsigned i = 0; i < 3u; ++i) {
        dec_cmd.vertices[i].x = t->vx[i];
        dec_cmd.vertices[i].y = t->vy[i];
        dec_cmd.vertices[i].z = t->vz[i];
    }

    WgpuTriangleTexture dec_tex;
    if (tp) {
        zero_mem(&dec_tex, sizeof(dec_tex));
        dec_tex.offset      = is_resident_ext ? t_off : (uint32_t)(tp - base_lfb);
        dec_tex.pitch       = t->tex_pitch;
        dec_tex.width       = t->tex_w;
        dec_tex.height      = t->tex_h;
        dec_tex.pixel_bytes = t->tex_bpp;
        dec_tex.flags       = t->tex_flags;
        for (unsigned i = 0; i < 3u; ++i) {
            dec_tex.vertices[i].u = t->vu[i];
            dec_tex.vertices[i].v = t->vv[i];
            dec_tex.vertices[i].q = t->vq[i];
        }
    }
    bare_render_commit_shaded(base_lfb, &dec_cmd, tp ? &dec_tex : NULL, NULL, 0u, false);
    if (used_scratch) {
        memcpy(cp, base_lfb, c_bytes);
        if (dp) memcpy(dp, base_lfb + d_off, d_bytes);
        if (dyn_scratch) VirtualFree(dyn_scratch, 0u, 0x8000u);
    }
    g_mock.exec_3d_count++;
}

/* Full-range page-table-walked 2D memory helpers (walk real HW PTEs across 4 KiB boundaries). */
static bool mmu_copy_span(uint64_t dst_gva, uint64_t src_gva, uint32_t len)
{
    while (len > 0u) {
        const uint32_t doff = (uint32_t)(dst_gva & 4095ull);
        const uint32_t soff = (uint32_t)(src_gva & 4095ull);
        uint32_t chunk = 4096u - ((doff > soff) ? doff : soff);
        if (chunk > len) chunk = len;
        uint8_t *dp = (uint8_t *)hw_mmu_walk(dst_gva);
        const uint8_t *sp = (const uint8_t *)hw_mmu_walk(src_gva);
        if (!dp || !sp) return false;
        memcpy(dp, sp, chunk);
        dst_gva += chunk;
        src_gva += chunk;
        len -= chunk;
    }
    return true;
}

static bool mmu_fill_dwords(uint64_t dst_gva, uint32_t dw, uint32_t bytes)
{
    if ((dst_gva & 3ull) != 0ull || (bytes & 3u) != 0u)
        return false;
    while (bytes > 0u) {
        const uint32_t off = (uint32_t)(dst_gva & 4095ull);
        uint32_t chunk = 4096u - off;
        if (chunk > bytes) chunk = bytes;
        uint32_t *dp = (uint32_t *)hw_mmu_walk(dst_gva);
        if (!dp) return false;
        for (uint32_t i = 0u; i < chunk / 4u; ++i)
            dp[i] = dw;
        dst_gva += chunk;
        bytes -= chunk;
    }
    return true;
}

static bool mmu_fill_pixels(uint64_t base_gva, uint32_t pitch, uint32_t x1, uint32_t y1,
                            uint32_t x2, uint32_t y2, uint32_t bpp, uint32_t fill_dw)
{
    for (uint32_t y = y1; y < y2; ++y) {
        uint64_t row_gva = base_gva + (uint64_t)y * pitch + (uint64_t)x1 * bpp;
        uint32_t rem_px = x2 - x1;
        while (rem_px > 0u) {
            const uint32_t off = (uint32_t)(row_gva & 4095ull);
            uint32_t chunk_px = (4096u - off) / bpp;
            if (chunk_px == 0u) return false;
            if (chunk_px > rem_px) chunk_px = rem_px;
            uint8_t *p = (uint8_t *)hw_mmu_walk(row_gva);
            if (!p) return false;
            if (bpp == 4u) {
                uint32_t *p32 = (uint32_t *)p;
                for (uint32_t i = 0u; i < chunk_px; ++i) p32[i] = fill_dw;
            } else {
                uint16_t *p16 = (uint16_t *)p;
                for (uint32_t i = 0u; i < chunk_px; ++i) {
                    const uint32_t px_idx = (uint32_t)((row_gva / 2ull) + i);
                    p16[i] = (uint16_t)((px_idx & 1u) ? (fill_dw >> 16) : (fill_dw & 0xFFFFu));
                }
            }
            row_gva += (uint64_t)chunk_px * bpp;
            rem_px -= chunk_px;
        }
    }
    return true;
}

static void execute_intel_ring(bool is_rcs, uint32_t ring_gva, uint32_t head_b, uint32_t tail_b)
{
    uint32_t *ring = (uint32_t *)hw_mmu_walk(ring_gva);
    if (!ring) return;
    BareGpuProfile prof;
    bare_gpu_classify(g_mock.vendor, g_mock.device, &prof);
    const bool has_bcs = (prof.arch >= BARE_GPU_INTEL_GEN6);

    /* P113a: Intel PRM Vol. 2c RING_BUFFER_TAIL bits [2:0] are MBZ (must be QWORD-aligned)! */
    if ((tail_b & 7u) != 0u) { g_mock.spec_rejects++; return; }
    uint32_t idx = (head_b / 4u) % 1024u;
    const uint32_t end = (tail_b / 4u) % 1024u;
    uint64_t surf_base = 0u, dyn_base = 0u, inst_base = 0u, vb_gva = 0u;
    uint32_t bt_off = 0u, smp_off = 0u, bld_off = 0u;
    bool have_sba = false, have_bt = false, have_smp = false, have_bld = false;
    bool have_ps = false, have_ps_extra = false, have_vb = false, have_ve = false, have_rect = false, depth_wr_en = true;
    bool have_urb_vs = false, have_vf_topo = false, have_sbe = false, have_wm = false, have_vp = false, have_cc_vp = false;
    DecodedHwTri dt; zero_mem(&dt, sizeof(dt));

    while (idx != end) {
        uint32_t hdr = ring[idx];
        uint32_t client = (hdr >> 29) & 7u;
        uint32_t op = (hdr >> 22) & 0x7Fu;
        if (client == 2u && (op == 0x50u || op == 0x53u || op == 0x42u || op == 0x44u)) {
            if (is_rcs && has_bcs) { g_mock.engine_rejects++; return; }
            uint32_t dwords = (hdr & 0xFFu) + 2u;
            /* Strict PRM/genxml length validation for 2D BLT commands */
            if (op == 0x44u) {
                const uint32_t cdepth = (hdr >> 19) & 7u;
                /* P112/P164: Linux intel_migrate.c: XY_FAST_COLOR_BLT is Xe-HPG+ (16 DW), DW1 MOCS[27:21]!=0, DW6 SYS(bit 31)=1 */
                if (prof.arch < BARE_GPU_INTEL_XE_HPG || dwords != 16u || (cdepth != 1u && cdepth != 2u)) {
                    g_mock.spec_rejects++; return;
                }
            } else if (op == 0x42u && dwords != 10u) {
                g_mock.spec_rejects++; return;
            }
            uint32_t pkt[20];
            for (uint32_t k = 0; k < dwords && k < 20u; ++k) pkt[k] = ring[(idx + k) % 1024u];
            if (op == 0x44u) {
                if (((pkt[1] >> 21) & 0x7Fu) == 0u || (pkt[6] & (1u << 31)) == 0u) { g_mock.spec_rejects++; return; }
            }
            if (op == 0x50u) {
                const uint32_t exp_dw = (prof.arch >= BARE_GPU_INTEL_GEN8) ? 7u : 6u;
                const uint32_t fmt = (pkt[1] >> 24) & 3u;
                const uint32_t bpp = (fmt == 3u) ? 4u : ((fmt == 1u) ? 2u : 0u);
                const uint32_t dpitch = pkt[1] & 0xFFFFu;
                const uint32_t x1 = pkt[2] & 0xFFFFu, y1 = pkt[2] >> 16;
                const uint32_t x2 = pkt[3] & 0xFFFFu, y2 = pkt[3] >> 16;
                uint64_t dst = pkt[4]; if (dwords >= 7u) dst |= (uint64_t)pkt[5] << 32;
                const uint32_t col = pkt[dwords - 1u];
                if (dwords != exp_dw || !bpp || dpitch == 0u || dpitch > 0x7FFCu || (dpitch & 3u) != 0u ||
                    (dst & 3ull) != 0ull || x2 <= x1 || y2 <= y1 || (uint64_t)x2 * bpp > dpitch) {
                    g_mock.spec_rejects++; return;
                }
                if (!mmu_fill_pixels(dst, dpitch, x1, y1, x2, y2, bpp, col)) return;
                g_mock.exec_2d_count++;
            } else if (op == 0x53u || op == 0x42u) {
                const uint32_t exp_dw = (op == 0x42u || prof.arch >= BARE_GPU_INTEL_GEN8) ? 10u : 8u;
                const uint32_t fmt = (pkt[1] >> 24) & 3u;
                const uint32_t bpp = (fmt == 3u) ? 4u : ((fmt == 1u) ? 2u : 0u);
                const uint32_t dpitch = pkt[1] & 0xFFFFu;
                const uint32_t x1 = pkt[2] & 0xFFFFu, y1 = pkt[2] >> 16;
                const uint32_t x2 = pkt[3] & 0xFFFFu, y2 = pkt[3] >> 16;
                uint64_t dst = pkt[4]; if (dwords >= 10u) dst |= (uint64_t)pkt[5] << 32;
                const uint32_t sx_dw = (dwords >= 10u) ? pkt[6] : pkt[5];
                const uint32_t spitch = ((dwords >= 10u) ? pkt[7] : pkt[6]) & 0xFFFFu;
                const uint32_t sx1 = sx_dw & 0xFFFFu, sy1 = sx_dw >> 16;
                const uint64_t src = (dwords >= 10u) ? (((uint64_t)pkt[9] << 32) | pkt[8]) : pkt[7];
                if (dwords != exp_dw || !bpp || dpitch == 0u || dpitch > 0x7FFCu || (dpitch & 3u) != 0u ||
                    spitch == 0u || spitch > 0x7FFCu || (spitch & 3u) != 0u ||
                    (dst & 3ull) != 0ull || (src & 3ull) != 0ull ||
                    x2 <= x1 || y2 <= y1 || (uint64_t)x2 * bpp > dpitch ||
                    (uint64_t)(sx1 + (x2 - x1)) * bpp > spitch) {
                    g_mock.spec_rejects++; return;
                }
                const uint32_t row_bytes = (x2 - x1) * bpp;
                for (uint32_t row = 0u; row < (y2 - y1); ++row) {
                    const uint64_t dg = dst + (uint64_t)(y1 + row) * dpitch + (uint64_t)x1 * bpp;
                    const uint64_t sg = src + (uint64_t)(sy1 + row) * spitch + (uint64_t)sx1 * bpp;
                    if (!mmu_copy_span(dg, sg, row_bytes)) return;
                }
                g_mock.exec_2d_count++;
            } else if (op == 0x44u) {
                const uint32_t cdepth = (pkt[0] >> 19) & 7u;
                const uint32_t bpp = (cdepth == 2u) ? 4u : ((cdepth == 1u) ? 2u : 0u);
                const uint32_t dpitch = (pkt[1] & 0x3FFFFu) + 1u;
                const uint32_t x1 = pkt[2] & 0xFFFFu, y1 = pkt[2] >> 16;
                const uint32_t x2 = pkt[3] & 0xFFFFu, y2 = pkt[3] >> 16;
                const uint64_t dst = ((uint64_t)pkt[5] << 32) | pkt[4];
                if (!bpp || (dpitch & 3u) != 0u || (dst & 3ull) != 0ull ||
                    x2 <= x1 || y2 <= y1 || (uint64_t)x2 * bpp > dpitch ||
                    pkt[7] != pkt[8] || pkt[8] != pkt[9] || pkt[9] != pkt[10]) {
                    g_mock.spec_rejects++; return;
                }
                if (!mmu_fill_pixels(dst, dpitch, x1, y1, x2, y2, bpp, pkt[7])) return;
                g_mock.exec_2d_count++;
            }
            idx = (idx + dwords) % 1024u;
        } else if (client == 3u) {
            if (!is_rcs) { g_mock.engine_rejects++; return; }
            uint32_t subop = (hdr >> 16) & 0xFFFFu;
            /* PIPELINE_SELECT (0x6904) is a 1-dword command (no length field in bits [7:0]) */
            if (subop == 0x6904u) {
                idx = (idx + 1u) % 1024u;
                continue;
            }
            uint32_t dwords = (hdr & 0xFFu) + 2u;
            uint32_t pkt[24];
            for (uint32_t k = 0; k < dwords && k < 24u; ++k) pkt[k] = ring[(idx + k) % 1024u];

            if (subop == 0x6101u) { /* STATE_BASE_ADDRESS: exact per-gen length (8/10/16/19/22 DW) + nonzero MOCS */
                const uint32_t exp_sba = (prof.arch <= BARE_GPU_INTEL_GEN5) ? 8u :
                                         (prof.arch <= BARE_GPU_INTEL_GEN7_5) ? 10u :
                                         (prof.arch == BARE_GPU_INTEL_GEN8) ? 16u :
                                         (prof.arch <= BARE_GPU_INTEL_GEN11) ? 19u : 22u;
                if (dwords != exp_sba) { g_mock.spec_rejects++; return; }
                if (prof.arch <= BARE_GPU_INTEL_GEN5) {
                    surf_base = pkt[2] & ~0xFFFu; dyn_base = pkt[3] & ~0xFFFu; inst_base = pkt[4] & ~0xFFFu;
                } else if (prof.arch <= BARE_GPU_INTEL_GEN7_5) {
                    surf_base = pkt[2] & ~0xFFFu; dyn_base = pkt[3] & ~0xFFFu; inst_base = pkt[5] & ~0xFFFu;
                } else {
                    if (((pkt[1] >> 4) & 0x7Fu) == 0u || ((pkt[3] >> 16) & 0x7Fu) == 0u ||
                        ((pkt[4] >> 4) & 0x7Fu) == 0u || ((pkt[6] >> 4) & 0x7Fu) == 0u ||
                        ((pkt[10] >> 4) & 0x7Fu) == 0u) {
                        g_mock.spec_rejects++; return; /* Gen8..Xe3 SBA MOCS fields are nonzero="true"! */
                    }
                    surf_base = ((uint64_t)pkt[5] << 32) | (pkt[4] & ~0xFFFull);
                    dyn_base  = ((uint64_t)pkt[7] << 32) | (pkt[6] & ~0xFFFull);
                    inst_base = ((uint64_t)pkt[11] << 32) | (pkt[10] & ~0xFFFull);
                }
                have_sba = true;
            } else if (subop == 0x7801u) { /* Gen4.5-5 (6 DW) / Gen6 (4 DW) 3DSTATE_BINDING_TABLE_POINTERS */
                const uint32_t exp_bt = (prof.arch <= BARE_GPU_INTEL_GEN5) ? 6u : 4u;
                if (dwords != exp_bt) { g_mock.spec_rejects++; return; }
                bt_off = pkt[dwords - 1u] & 0xFFE0u;
                have_bt = true;
            } else if (subop == 0x7800u && prof.arch <= BARE_GPU_INTEL_GEN5) {
                if (dwords != 7u || pkt[1] == 0u || pkt[4] == 0u || pkt[5] == 0u || (pkt[3] & 1u) == 0u) {
                    g_mock.spec_rejects++; return;
                }
                const uint32_t *vs_st = (const uint32_t *)hw_mmu_walk(dyn_base + (pkt[1] & ~0x1Fu));
                const uint32_t *wm_st = (const uint32_t *)hw_mmu_walk(dyn_base + (pkt[5] & ~0x1Fu));
                if (!vs_st || !wm_st || (vs_st[0] & ~0x3Fu) != 0x800u || (vs_st[6] & 1u) == 0u ||
                    (wm_st[5] & ((1u << 19) | (1u << 1))) != ((1u << 19) | (1u << 1))) {
                    g_mock.spec_rejects++; return;
                }
                smp_off = wm_st[4] & 0xFFE0u; bld_off = pkt[6] & ~0x3Fu;
                have_smp = true; have_bld = true; have_ps = true;
            } else if (subop == 0x7802u && prof.arch == BARE_GPU_INTEL_GEN6) {
                if (dwords != 4u) { g_mock.spec_rejects++; return; }
                smp_off = pkt[3] & 0xFFE0u; have_smp = true;
            } else if (subop == 0x780Eu && prof.arch == BARE_GPU_INTEL_GEN6) {
                if (dwords != 4u) { g_mock.spec_rejects++; return; }
                bld_off = pkt[1] & ~0x3Fu; have_bld = true;
            } else if (subop == 0x7814u && prof.arch == BARE_GPU_INTEL_GEN6) {
                if (dwords != 9u || ((pkt[4] >> 16) & 0x7Fu) != 6u ||
                    (pkt[5] & ((1u << 19) | (1u << 1))) != ((1u << 19) | (1u << 1))) {
                    g_mock.spec_rejects++; return;
                }
                have_ps = true;
            } else if (subop == 0x7830u) { /* 3DSTATE_URB_VS: 2 DW, num_entries > 0 */
                if (dwords != 2u || (pkt[1] & 0xFFFFu) == 0u) { g_mock.spec_rejects++; return; }
                have_urb_vs = true;
            } else if (subop == 0x7831u || subop == 0x7832u || subop == 0x7833u) {
                if (dwords != 2u) { g_mock.spec_rejects++; return; }
            } else if (subop == 0x784Bu) { /* 3DSTATE_VF_TOPOLOGY: 2 DW on Gen8+, TRILIST=4 */
                if (dwords != 2u || prof.arch < BARE_GPU_INTEL_GEN8 || pkt[1] != 0x04u) { g_mock.spec_rejects++; return; }
                have_vf_topo = true;
            } else if (subop == 0x784Au) { /* P162: 3DSTATE_VF_SGVS: 2 DW on Gen8+, VertexID/InstanceID=0 */
                if (dwords != 2u || prof.arch < BARE_GPU_INTEL_GEN8 || pkt[1] != 0u) { g_mock.spec_rejects++; return; }
            } else if (subop == 0x7849u) { /* P162: 3DSTATE_VF_INSTANCING: 3 DW on Gen8+, InstancingEnable=0 */
                if (dwords != 3u || prof.arch < BARE_GPU_INTEL_GEN8 || (pkt[1] & (1u << 8)) != 0u || pkt[2] != 0u) {
                    g_mock.spec_rejects++; return;
                }
            } else if (subop == 0x7810u) { /* 3DSTATE_VS: 6 DW Gen7-7.5, 9 DW Gen8+, KSP=0x800 & Enable=1 */
                const uint32_t exp = (prof.arch >= BARE_GPU_INTEL_GEN8) ? 9u : 6u;
                const uint32_t en_dw = (prof.arch >= BARE_GPU_INTEL_GEN8) ? pkt[7] : pkt[5];
                if (dwords != exp || pkt[1] != 0x800u || (en_dw & 1u) == 0u) { g_mock.spec_rejects++; return; }
            } else if (subop == 0x781Bu) { /* 3DSTATE_HS: 7 DW Gen7-7.5, 9 DW Gen8+ */
                const uint32_t exp = (prof.arch >= BARE_GPU_INTEL_GEN8) ? 9u : 7u;
                if (dwords != exp) { g_mock.spec_rejects++; return; }
            } else if (subop == 0x781Cu) { /* 3DSTATE_TE: 4 DW */
                if (dwords != 4u) { g_mock.spec_rejects++; return; }
            } else if (subop == 0x781Du) { /* 3DSTATE_DS: 6 DW Gen7-7.5, 9 DW Gen8+ */
                const uint32_t exp = (prof.arch >= BARE_GPU_INTEL_GEN8) ? 9u : 6u;
                if (dwords != exp) { g_mock.spec_rejects++; return; }
            } else if (subop == 0x7811u) { /* 3DSTATE_GS: 7 DW Gen7-7.5, 10 DW Gen8+ */
                const uint32_t exp = (prof.arch >= BARE_GPU_INTEL_GEN8) ? 10u : 7u;
                if (dwords != exp) { g_mock.spec_rejects++; return; }
            } else if (subop == 0x781Eu) { /* 3DSTATE_STREAMOUT: 3 DW Gen7-7.5, 5 DW Gen8+ */
                const uint32_t exp = (prof.arch >= BARE_GPU_INTEL_GEN8) ? 5u : 3u;
                if (dwords != exp) { g_mock.spec_rejects++; return; }
            } else if (subop == 0x7823u) { /* CC viewport for Gen9 and Gen9.5 D3D depth */
                if ((prof.arch != BARE_GPU_INTEL_GEN9 && prof.arch != BARE_GPU_INTEL_GEN9_5) || dwords != 2u || !dyn_base ||
                    (pkt[1] & 31u) || pkt[1] > 4096u - 8u) { g_mock.spec_rejects++; return; }
                const uint32_t *vp = (const uint32_t *)hw_mmu_walk(dyn_base + pkt[1]);
                if (!vp || vp[0] != 0u || vp[1] != 0x3f800000u) { g_mock.spec_rejects++; return; }
                have_cc_vp = true;
            } else if (subop == 0x7821u) { /* 3DSTATE_VIEWPORT_STATE_POINTERS_SF_CLIP: 2 DW */
                if (dwords != 2u || pkt[1] == 0u) { g_mock.spec_rejects++; return; }
                have_vp = true;
            } else if (subop == 0x7812u) { /* 3DSTATE_CLIP: 4 DW, must set ClipEnable(31) | APIMode=D3D(30) | VPXYClip(28) */
                if (dwords != 4u || (pkt[2] & ((1u << 31) | (1u << 30) | (1u << 28))) != ((1u << 31) | (1u << 30) | (1u << 28))) {
                    g_mock.spec_rejects++; return;
                }
            } else if (subop == 0x7813u) { /* 3DSTATE_SF: 20 DW Gen6, 7 DW Gen7-7.5, 4 DW Gen8+ */
                const uint32_t exp = (prof.arch == BARE_GPU_INTEL_GEN6) ? 20u :
                                     (prof.arch >= BARE_GPU_INTEL_GEN8) ? 4u : 7u;
                if (dwords != exp) { g_mock.spec_rejects++; return; }
            } else if (subop == 0x781Fu) { /* 3DSTATE_SBE: 14 DW Gen7-7.5, 4 DW Gen8, 6 DW Gen9+ */
                const uint32_t exp = (prof.arch <= BARE_GPU_INTEL_GEN7_5) ? 14u :
                                     (prof.arch == BARE_GPU_INTEL_GEN8) ? 4u : 6u;
                if (dwords != exp || ((pkt[1] >> 22) & 0x3Fu) < 2u) { g_mock.spec_rejects++; return; }
                have_sbe = true;
            } else if (subop == 0x7814u && prof.arch >= BARE_GPU_INTEL_GEN7) { /* 3DSTATE_WM: 3 DW Gen7-7.5, 2 DW Gen8+ */
                const uint32_t exp = (prof.arch >= BARE_GPU_INTEL_GEN8) ? 2u : 3u;
                if (dwords != exp || (pkt[1] & (1u << 11)) == 0u) { g_mock.spec_rejects++; return; }
                have_wm = true;
            } else if (subop == 0x782Au) { /* 3DSTATE_BINDING_TABLE_POINTERS_PS: MUST be 2 DW per Intel PRM p.19 & genxml! */
                if (dwords != 2u || prof.arch < BARE_GPU_INTEL_GEN7) { g_mock.spec_rejects++; return; }
                bt_off = pkt[1] & 0xFFE0u; have_bt = true;
            } else if (subop == 0x782Fu) { /* 3DSTATE_SAMPLER_STATE_POINTERS_PS: MUST be 2 DW */
                if (dwords != 2u) { g_mock.spec_rejects++; return; }
                smp_off = pkt[1] & 0xFFE0u; have_smp = true;
            } else if (subop == 0x7824u) { /* 3DSTATE_BLEND_STATE_POINTERS: MUST be 2 DW */
                if (dwords != 2u) { g_mock.spec_rejects++; return; }
                bld_off = pkt[1] & ~0x3Fu; have_bld = true;
            } else if (subop == 0x7825u) { /* 3DSTATE_DEPTH_STENCIL_STATE_POINTERS: 2 DW on Gen7-7.5 */
                if (dwords != 2u || prof.arch < BARE_GPU_INTEL_GEN7 || prof.arch > BARE_GPU_INTEL_GEN7_5 ||
                    pkt[1] != (0x1C0u | 1u)) { g_mock.spec_rejects++; return; }
            } else if (subop == 0x780Eu && prof.arch >= BARE_GPU_INTEL_GEN7) { /* 3DSTATE_CC_STATE_POINTERS: 2 DW on Gen7+ */
                if (dwords != 2u || (pkt[1] & ~0x3Fu) != 0x180u) { g_mock.spec_rejects++; return; }
            } else if (subop == 0x784Eu) { /* 3DSTATE_WM_DEPTH_STENCIL: 3 DW Gen8-11, 4 DW Xe */
                const uint32_t exp_wmds = (prof.arch >= BARE_GPU_INTEL_XE_LP) ? 4u : 3u;
                if (dwords != exp_wmds) { g_mock.spec_rejects++; return; }
            } else if (subop == 0x7905u && prof.arch <= BARE_GPU_INTEL_GEN6) {
                const uint32_t exp_d = (prof.arch <= BARE_GPU_INTEL_GEN5) ? 6u : 7u;
                if (dwords != exp_d) { g_mock.spec_rejects++; return; }
                if (((pkt[1] >> 29) & 7u) == 1u) {
                    dt.depth_pitch = (pkt[1] & 0x1FFFFu) + 1u;
                    dt.depth_gva = pkt[2];
                    depth_wr_en = (pkt[1] & (1u << 28)) != 0u;
                } else { dt.depth_gva = 0u; depth_wr_en = false; }
            } else if (subop == 0x7805u) { /* 3DSTATE_DEPTH_BUFFER: 7 DW Gen7-7.5, 8 DW Gen8-12.0, 10 DW Gen12.5+ */
                const uint32_t exp_d = (prof.arch <= BARE_GPU_INTEL_GEN7_5) ? 7u :
                                       (prof.arch >= BARE_GPU_INTEL_XE_HPG) ? 10u : 8u;
                if (dwords != exp_d) { g_mock.spec_rejects++; return; }
                if (((pkt[1] >> 29) & 7u) == 1u) {
                    const uint32_t fmt_ok = (prof.arch >= BARE_GPU_INTEL_XE_LP)
                        ? (((pkt[1] >> 24) & 7u) == 5u && ((pkt[1] >> 18) & 7u) == 0u)
                        : (((pkt[1] >> 18) & 7u) == 5u);
                    if (!fmt_ok) { g_mock.spec_rejects++; return; }
                    dt.depth_pitch = (pkt[1] & 0x3FFFFu) + 1u;
                    dt.depth_gva = (exp_d >= 8u) ? (((uint64_t)pkt[3] << 32) | pkt[2]) : pkt[2];
                    depth_wr_en = (pkt[1] & (1u << 28)) != 0u;
                } else { dt.depth_gva = 0u; depth_wr_en = false; }
            } else if (subop == 0x7820u) { /* 3DSTATE_PS: 8 DW Gen7-7.5, 12 DW Gen8..Xe3 */
                const uint32_t exp_ps = (prof.arch <= BARE_GPU_INTEL_GEN7_5) ? 8u : 12u;
                if (dwords != exp_ps) { g_mock.spec_rejects++; return; }
                const uint32_t disp_dw = (exp_ps == 8u) ? pkt[4] : pkt[6];
                const uint32_t grf_dw  = (exp_ps == 8u) ? pkt[5] : pkt[7];
                /* Require 16-Pixel Dispatch Enable (bit 1) and DispatchGRFStartReg0 == g6 */
                if ((disp_dw & (1u << 1)) == 0u || ((grf_dw >> 16) & 0x7Fu) != 6u) {
                    g_mock.spec_rejects++; return;
                }
                have_ps = true;
            } else if (subop == 0x784Du) { /* 3DSTATE_PS_BLEND: 2 DW on Gen8..Xe3, HasWriteableRT bit 30 */
                if (dwords != 2u || prof.arch < BARE_GPU_INTEL_GEN8 || (pkt[1] & (1u << 30)) == 0u) {
                    g_mock.spec_rejects++; return;
                }
            } else if (subop == 0x784Fu) { /* 3DSTATE_PS_EXTRA: 2 DW on Gen8..Xe3, Pixel Shader Valid bit 31 | AttributeEnable bit 8 */
                if (dwords != 2u || prof.arch < BARE_GPU_INTEL_GEN8 ||
                    (pkt[1] & ((1u << 31) | (1u << 8))) != ((1u << 31) | (1u << 8))) {
                    g_mock.spec_rejects++; return;
                }
                have_ps_extra = true;
            } else if (subop == 0x780Du) { /* Gen6: 3DSTATE_VIEWPORT_STATE_POINTERS (4 DW); Gen8+: 3DSTATE_MULTISAMPLE (2 DW) */
                if (prof.arch == BARE_GPU_INTEL_GEN6) {
                    if (dwords != 4u || pkt[1] != 0x160u || pkt[2] != 0x140u) { g_mock.spec_rejects++; return; }
                } else if (dwords != 2u || prof.arch < BARE_GPU_INTEL_GEN8) {
                    g_mock.spec_rejects++; return;
                }
            } else if (subop == 0x7818u) { /* 3DSTATE_SAMPLE_MASK: 2 DW on Gen7+, SampleMask=1 */
                if (dwords != 2u || pkt[1] != 1u) { g_mock.spec_rejects++; return; }
            } else if (subop == 0x7850u) { /* 3DSTATE_RASTER: 5 DW on Gen8+, CullMode=NONE(1) */
                if (dwords != 5u || prof.arch < BARE_GPU_INTEL_GEN8 || (pkt[1] & (3u << 16)) != (1u << 16)) {
                    g_mock.spec_rejects++; return;
                }
            } else if (subop == 0x7808u) {
                if (dwords != 5u) { g_mock.spec_rejects++; return; }
                if (prof.arch >= BARE_GPU_INTEL_GEN8 && (pkt[1] & (1u << 14)) == 0u) {
                    g_mock.spec_rejects++; return; /* Gen8+ MUST set AddressModifyEnable bit 14! */
                }
                vb_gva = (prof.arch >= BARE_GPU_INTEL_GEN8) ? (((uint64_t)pkt[3] << 32) | pkt[2]) : pkt[2];
                have_vb = true;
            } else if (subop == 0x7809u) {
                /* Strict PRM check: Slot 0 VUE Header + pos + color + uv (Gen4.5-5 require DestOffset 0/4/8/12 in DW1[7:0]) */
                const uint32_t d1 = (prof.arch <= BARE_GPU_INTEL_GEN5) ? 4u : 0u;
                const uint32_t d2 = (prof.arch <= BARE_GPU_INTEL_GEN5) ? 8u : 0u;
                const uint32_t d3 = (prof.arch <= BARE_GPU_INTEL_GEN5) ? 12u : 0u;
                const uint32_t valid = d1 ? 0x04000000u : 0x02000000u;
                if (dwords != 9u || pkt[1] != valid || pkt[3] != valid ||
                    pkt[5] != (valid | 16u) || pkt[7] != (valid | 0x00850020u) ||
                    pkt[2] != 0x22220000u || pkt[4] != (0x11110000u | d1) ||
                    pkt[6] != (0x11110000u | d2) || pkt[8] != (0x11230000u | d3)) {
                    g_mock.spec_rejects++; return;
                }
                have_ve = true;
            } else if (subop == 0x7900u) {
                if (dwords != 4u || pkt[1] != 0u || pkt[2] == 0u) { g_mock.spec_rejects++; return; }
                have_rect = true;
            } else if (subop == 0x7B00u) { /* 3DPRIMITIVE: 6 DW Gen4.5-6, 7 DW Gen7..Xe3 (ZERO inline vertices!) */
                const uint32_t exp_p = (prof.arch <= BARE_GPU_INTEL_GEN6) ? 6u : 7u;
                const bool need_gen7_pipe = (prof.arch >= BARE_GPU_INTEL_GEN7);
                const bool need_ps_extra  = (prof.arch >= BARE_GPU_INTEL_GEN8);
                if (dwords != exp_p || !have_sba || !have_bt || !have_smp || !have_bld ||
                    !have_ps || (need_ps_extra && (!have_ps_extra || !have_vf_topo)) ||
                    ((prof.arch == BARE_GPU_INTEL_GEN9 || prof.arch == BARE_GPU_INTEL_GEN9_5) && !have_cc_vp) ||
                    (need_gen7_pipe && (!have_urb_vs || !have_sbe || !have_wm || !have_vp)) ||
                    !have_vb || !have_ve || !have_rect) {
                    g_mock.spec_rejects++; return;
                }
                const uint32_t *sh = (const uint32_t *)hw_mmu_walk(inst_base);
                if (!sh || (sh[0] == 0u && sh[1] == 0u)) { g_mock.spec_rejects++; return; }
                /* Verify uploaded Intel EU shader in hw_shader_page has valid EOT RTW SEND (opcode 0x31) */
                bool found_eot_send = false;
                for (unsigned si = 0; si < 32u; ++si) {
                    const uint32_t *iw = &sh[si * 4u];
                    if ((iw[0] & 0x7Fu) == 0x31u) {
                        const bool is_xe = (prof.arch >= BARE_GPU_INTEL_XE_LP);
                        const bool eot = is_xe ? ((iw[1] & 4u) != 0u) : ((iw[3] & 0x80000000u) != 0u);
                        if (eot) { found_eot_send = true; break; }
                    }
                }
                if (!found_eot_send) { g_mock.spec_rejects++; return; }
                {
                    /* P66 + P67: Verify uploaded Intel EU Vertex Shader at inst_base + 0x800 has valid URB SEND + EOT
                     * across ALL 13 Intel architectures (Gen 4.5-6 MRF URB write & Gen 7..Xe3 GRF URB write)! */
                    const uint32_t *vs = (const uint32_t *)hw_mmu_walk(inst_base + 0x800ull);
                    bool found_vs_eot = false;
                    if (vs) {
                        for (unsigned si = 0; si < 8u; ++si) {
                            const uint32_t *iw = &vs[si * 4u];
                            if ((iw[0] & 0x7Fu) == 0x31u) {
                                const bool is_xe = (prof.arch >= BARE_GPU_INTEL_XE_LP);
                                const bool eot = is_xe ? ((iw[1] & 4u) != 0u) : ((iw[3] & 0x80000000u) != 0u);
                                if (eot) { found_vs_eot = true; break; }
                            }
                        }
                    }
                    if (!found_vs_eot) { g_mock.spec_rejects++; return; }
                }
                const uint32_t *bt = (const uint32_t *)hw_mmu_walk(surf_base + bt_off);
                if (!bt) return;
                const uint32_t *ss_rt = (const uint32_t *)hw_mmu_walk(surf_base + bt[0]);
                if (!ss_rt || ((ss_rt[0] >> 29) & 7u) != 1u) { g_mock.spec_rejects++; return; }
                if (prof.arch <= BARE_GPU_INTEL_GEN6) {
                    dt.color_gva = ss_rt[1]; dt.width = ((ss_rt[2] >> 6) & 0x1FFFu) + 1u;
                    dt.height = ((ss_rt[2] >> 19) & 0x1FFFu) + 1u; dt.color_pitch = ((ss_rt[3] >> 1) & 0x1FFFFu) + 1u;
                } else if (prof.arch <= BARE_GPU_INTEL_GEN7_5) {
                    dt.color_gva = ss_rt[1]; dt.width = (ss_rt[2] & 0x3FFFu) + 1u;
                    dt.height = ((ss_rt[2] >> 16) & 0x3FFFu) + 1u; dt.color_pitch = (ss_rt[3] & 0x3FFFFu) + 1u;
                } else {
                    dt.color_gva = ((uint64_t)ss_rt[9] << 32) | ss_rt[8]; dt.width = (ss_rt[2] & 0x3FFFu) + 1u;
                    dt.height = ((ss_rt[2] >> 16) & 0x3FFFu) + 1u; dt.color_pitch = (ss_rt[3] & 0x3FFFFu) + 1u;
                }
                dt.bpp = (((ss_rt[0] >> 18) & 0x1FFu) == 0x100u) ? 2u : 4u;
                if (bt[1] != 0u) {
                    const uint32_t *ss_tx = (const uint32_t *)hw_mmu_walk(surf_base + bt[1]);
                    if (!ss_tx || ((ss_tx[0] >> 29) & 7u) != 1u) { g_mock.spec_rejects++; return; }
                    const uint32_t tfmt = (ss_tx[0] >> 18) & 0x1FFu;
                    if (prof.arch <= BARE_GPU_INTEL_GEN6) {
                        dt.tex_gva = ss_tx[1]; dt.tex_w = ((ss_tx[2] >> 6) & 0x1FFFu) + 1u;
                        dt.tex_h = ((ss_tx[2] >> 19) & 0x1FFFu) + 1u; dt.tex_pitch = ((ss_tx[3] >> 1) & 0x1FFFFu) + 1u;
                    } else if (prof.arch <= BARE_GPU_INTEL_GEN7_5) {
                        dt.tex_gva = ss_tx[1]; dt.tex_w = (ss_tx[2] & 0x3FFFu) + 1u;
                        dt.tex_h = ((ss_tx[2] >> 16) & 0x3FFFu) + 1u; dt.tex_pitch = (ss_tx[3] & 0x3FFFFu) + 1u;
                    } else {
                        dt.tex_gva = ((uint64_t)ss_tx[9] << 32) | ss_tx[8]; dt.tex_w = (ss_tx[2] & 0x3FFFu) + 1u;
                        dt.tex_h = ((ss_tx[2] >> 16) & 0x3FFFu) + 1u; dt.tex_pitch = (ss_tx[3] & 0x3FFFFu) + 1u;
                    }
                    dt.tex_bpp = (tfmt == 0x0C0u || tfmt == 0x0E9u) ? 4u : 2u;
                } else dt.tex_gva = 0u;
                const uint32_t *smp = (const uint32_t *)hw_mmu_walk(dyn_base + smp_off);
                const uint32_t *bld = (const uint32_t *)hw_mmu_walk(dyn_base + bld_off);
                const uint32_t *cc  = (const uint32_t *)hw_mmu_walk(dyn_base + 0x180u);
                const bool is_gen45 = (prof.arch <= BARE_GPU_INTEL_GEN5);
                const bool is_gen6_75 = (prof.arch >= BARE_GPU_INTEL_GEN6 && prof.arch <= BARE_GPU_INTEL_GEN7_5);
                if (!smp || !bld || !cc || smp[2] != 0u) { g_mock.spec_rejects++; return; }
                if (is_gen45) {
                    if ((bld[6] & (1u << 1)) == 0u) { g_mock.spec_rejects++; return; }
                } else if (is_gen6_75) {
                    if ((bld[1] & (1u << 1)) == 0u || bld[2] != 0u) { g_mock.spec_rejects++; return; }
                } else {
                    if (bld[2] != (1u << 1) || (bld[0] & (1u << 31)) != 0u) { g_mock.spec_rejects++; return; }
                }
                /* Reconstruct sampler/blend/format state strictly from REAL Intel HW PRM bitfields! */
                dt.tex_flags = 0u;
                if (prof.arch >= BARE_GPU_INTEL_GEN7) {
                    if ((smp[0] & (7u << 27)) != 0u) { g_mock.spec_rejects++; return; } /* Reject Gen5/6 bits on Gen7+! */
                    if (((smp[0] >> 17) & 7u) == 1u) {
                        if (((smp[3] >> 13) & 0x3Fu) != 0x3Fu) { g_mock.spec_rejects++; return; }
                        dt.tex_flags |= WGPU_TEXTURE_FILTER_LINEAR;
                    }
                } else {
                    if (((smp[0] >> 27) & 7u) == 1u) dt.tex_flags |= WGPU_TEXTURE_FILTER_LINEAR;
                }
                const uint32_t tcx = (smp[3] >> 6) & 7u, tcy = (smp[3] >> 3) & 7u;
                if (tcx > 2u || tcy > 2u) { g_mock.spec_rejects++; return; } /* Reject CUBE=3! */
                if (tcx == 0u && tcy == 0u) dt.tex_flags |= WGPU_TEXTURE_REPEAT;
                if (tcx == 1u) dt.tex_flags |= WGPU_TEXTURE_MIRROR_U;
                if (tcy == 1u) dt.tex_flags |= WGPU_TEXTURE_MIRROR_V;
                if (bt[1] != 0u) {
                    const uint32_t *ss_tx = (const uint32_t *)hw_mmu_walk(surf_base + bt[1]);
                    const uint32_t tfmt = (ss_tx[0] >> 18) & 0x1FFu;
                    if (tfmt == 0x104u) dt.tex_flags |= WGPU_TEXTURE_ARGB4444 | WGPU_TEXTURE_SAMPLE_ALPHA;
                    else if (tfmt == 0x102u) dt.tex_flags |= WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_SAMPLE_ALPHA;
                }
                dt.wgpu_flags = 0u;
                const bool bld_en = is_gen45 ? ((bld[3] & (1u << 12)) != 0u)
                                             : (((is_gen6_75 ? bld[0] : bld[1]) & (1u << 31)) != 0u);
                if (bld_en) {
                    const uint32_t sf = is_gen45 ? ((bld[6] >> 24) & 0x1Fu)
                                      : is_gen6_75 ? ((bld[0] >> 5) & 0x1Fu) : ((bld[1] >> 26) & 0x1Fu);
                    const uint32_t df = is_gen45 ? ((bld[6] >> 19) & 0x1Fu)
                                      : is_gen6_75 ? (bld[0] & 0x1Fu) : ((bld[1] >> 21) & 0x1Fu);
                    if (sf == 0x05u && df == 0x11u) dt.wgpu_flags |= WGPU_TRIANGLE_BLEND_MULTIPLY;
                    else if (sf == 0x03u && df == 0x01u) dt.wgpu_flags |= WGPU_TRIANGLE_BLEND_ADDITIVE;
                    else if (sf == 0x03u && df == 0x13u) dt.tex_flags |= WGPU_TEXTURE_BLEND_ALPHA;
                    else { g_mock.spec_rejects++; return; }
                }
                if (dt.depth_gva) {
                    dt.wgpu_flags |= WGPU_TRIANGLE_DEPTH_TEST;
                    if (!depth_wr_en) dt.wgpu_flags |= WGPU_TRIANGLE_DEPTH_READ_ONLY;
                }
                const bool bld_at_en = is_gen45 ? ((bld[3] & (1u << 11)) != 0u)
                                     : is_gen6_75 ? ((bld[1] & (1u << 16)) != 0u) : ((bld[0] & (1u << 27)) != 0u);
                if (bld_at_en) {
                    const uint32_t acmp_raw = is_gen45 ? ((bld[3] >> 8) & 7u)
                                            : is_gen6_75 ? ((bld[1] >> 13) & 7u) : ((bld[0] >> 24) & 7u);
                    const uint32_t acmp = (acmp_raw == 0u) ? WGPU_DEPTH_ALWAYS : acmp_raw;
                    uint32_t aref = 0u;
                    if (is_gen45) {
                        if ((bld[3] & (1u << 15)) != 0u || bld[7] > 255u) { g_mock.spec_rejects++; return; }
                        aref = bld[7] & 0xFFu;
                    } else {
                        if ((cc[0] & 1u) != 0u || cc[1] > 255u) { g_mock.spec_rejects++; return; }
                        aref = cc[1] & 0xFFu;
                    }
                    dt.wgpu_flags |= WGPU_TRIANGLE_ALPHA_TEST | (acmp << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | (aref << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
                }
                const uint32_t *vb = (const uint32_t *)hw_mmu_walk(vb_gva);
                if (!vb || !decode_ieee754_vbo(vb, &dt)) { g_mock.spec_rejects++; return; }
                if (g_mock.exec_uploaded_shader_pixels) {
                    /* P21/P126: Execute the ACTUAL uploaded Intel EU binary in hw_shader_page (sh) +
                     * hardware fixed-function COLOR_CALC_STATE (cc_state[1] UNORM8 alpha_ref) in GPU RAM! */
                    uint32_t *sh_mut = (uint32_t *)hw_mmu_walk(inst_base);
                    uint32_t *cc_mut = (uint32_t *)hw_mmu_walk(dyn_base + 0x180ull);
                    bool has_pln = false, has_smpl = false, has_mul = false, has_cmp = false, has_and = false, has_rtw = false;
                    uint32_t cmp_thr_f32 = 0x3F000000u;
                    for (unsigned si = 0; si < 32u; ++si) {
                        const uint32_t *iw = &sh[si * 4u];
                        const uint32_t op = iw[0] & 0x7Fu;
                        if (op == 0x5Au) has_pln = true;
                        else if (op == 0x41u) has_mul = true;
                        else if (op == 0x10u) { has_cmp = true; cmp_thr_f32 = iw[3]; }
                        else if (op == 0x05u) has_and = true;
                        else if (op == 0x31u) {
                            const uint32_t sfid = (iw[0] >> 24) & 0xFu;
                            if (sfid == 2u) has_smpl = true;
                            else if (sfid == 5u && (iw[3] & 0x80000000u)) { has_rtw = true; break; }
                        }
                    }
                    if (!has_rtw || !has_pln || !has_smpl || !has_mul) { g_mock.spec_rejects++; return; }
                    if (g_mock.force_corrupt_uploaded_shader_cmp) {
                        if (has_cmp && sh_mut) {
                            for (unsigned si = 0; si < 32u; ++si) {
                                if ((sh_mut[si * 4u] & 0x7Fu) == 0x10u) {
                                    sh_mut[si * 4u + 3u] = 0x3F7D70A4u;
                                    cmp_thr_f32 = 0x3F7D70A4u;
                                    break;
                                }
                            }
                        } else if (cc_mut) {
                            cc_mut[1] = 250u; /* Mutate COLOR_CALC_STATE AlphaTestRef 128 -> 250 in GPU state RAM! */
                        }
                    }
                    uint32_t eff_alpha_ref = cc_mut ? (cc_mut[1] & 0xFFu) : 0u;
                    if (has_cmp && has_and) {
                        eff_alpha_ref = (cmp_thr_f32 >= 0x3F700000u) ? 250u : 128u;
                    }
                    dt.wgpu_flags = (dt.wgpu_flags & ~(0xFFu << WGPU_TRIANGLE_ALPHA_REF_SHIFT)) |
                                    (eff_alpha_ref << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
                }
                execute_decoded_hw_tri(&dt);
            } else if (subop == 0x7A00u) { /* PIPE_CONTROL: 4 DW Gen4.5-5, 5 DW Gen6-7.5, 6 DW Gen8..Xe3 */
                const uint32_t exp_pc = (prof.arch <= BARE_GPU_INTEL_GEN5) ? 4u :
                                        (prof.arch <= BARE_GPU_INTEL_GEN7_5) ? 5u : 6u;
                if (dwords != exp_pc) { g_mock.spec_rejects++; return; }
                uint64_t faddr = 0ull;
                uint32_t fval = 0u;
                if (prof.arch <= BARE_GPU_INTEL_GEN5) {
                    if ((pkt[0] & ((1u << 14) | (1u << 12))) != ((1u << 14) | (1u << 12)) || (pkt[1] & (1u << 2)) == 0u) {
                        g_mock.spec_rejects++; return;
                    }
                    faddr = (uint64_t)(pkt[1] & ~7u);
                    fval  = pkt[2];
                } else if (prof.arch == BARE_GPU_INTEL_GEN6) {
                    if ((pkt[2] & (1u << 2)) == 0u) { g_mock.spec_rejects++; return; }
                    faddr = (uint64_t)(pkt[2] & ~7u);
                    fval  = pkt[3];
                } else {
                    if ((pkt[1] & (1u << 24)) == 0u) { g_mock.spec_rejects++; return; } /* MUST set DAT_GGTT(1<<24)! */
                    faddr = (exp_pc == 6u) ? (((uint64_t)pkt[3] << 32) | pkt[2]) : pkt[2];
                    fval  = (exp_pc == 6u) ? pkt[4] : pkt[3];
                }
                write_fence_gva(faddr, fval);
            } else {
                g_mock.spec_rejects++; return;
            }
            idx = (idx + dwords) % 1024u;
        } else if (client == 0u && ((hdr >> 23) & 0x3Fu) == 0x26u) {
            if (prof.arch <= BARE_GPU_INTEL_GEN5) { g_mock.spec_rejects++; return; } /* P163: MI_FLUSH_DW invalid on Gen4.5-5! */
            uint32_t dwords = (hdr & 0x3Fu) + 2u;
            uint32_t pkt[8];
            for (uint32_t k = 0; k < dwords && k < 8u; ++k) pkt[k] = ring[(idx + k) % 1024u];
            uint64_t faddr = (dwords >= 5u) ? (((uint64_t)pkt[2] << 32) | (pkt[1] & ~7u)) : (pkt[1] & ~7u);
            write_fence_gva(faddr, (dwords >= 5u) ? pkt[3] : pkt[2]);
            idx = (idx + dwords) % 1024u;
        } else if (hdr == (0x0Au << 23) || hdr == 0u) { /* MI_BATCH_BUFFER_END or MI_NOOP */
            idx = (idx + 1u) % 1024u;
        } else {
            g_mock.spec_rejects++; return;
        }
    }
}

static void execute_amd_ring(void)
{
    const uint64_t rb_gva = (((uint64_t)g_mock.amd_rb_base_hi << 32) | g_mock.amd_rb_base) << 8;
    uint32_t *ring = (uint32_t *)hw_mmu_walk(rb_gva);
    if (!ring) return;
    uint32_t idx = g_mock.amd_rb_rptr % 1024u;
    const uint32_t end = g_mock.amd_rb_wptr % 1024u;
    if (mock_amd_vm_class() >= 6u) {
        const uint64_t wptr64 = ((uint64_t)g_mock.amd_rb_wptr_hi << 32) | (uint64_t)g_mock.amd_rb_wptr;
        if (wptr64 < g_mock.amd_rb_wptr64_prev) { g_mock.spec_rejects++; return; }
        if (mock_amd_vm_class() >= 8u && (wptr64 & 255ull) != 0ull) { g_mock.spec_rejects++; return; }
        g_mock.amd_rb_wptr64_prev = wptr64;
    }
    if ((g_mock.amd_rb_cntl & 0x08000000u) == 0u) {
        const uint64_t rptr_wb = ((uint64_t)g_mock.amd_rb_rptr_addr_hi << 32) | (uint64_t)g_mock.amd_rb_rptr_addr_lo;
        if (rptr_wb == 0ull || (rptr_wb & 3ull) != 0ull || !hw_mmu_walk(rptr_wb)) {
            g_mock.spec_rejects++;
            return;
        }
    }
    uint64_t ps_pgm_gva = 0u, rsrc_gva = 0u, samp_gva = 0u, vbr_gva = 0u;
    uint32_t ts_tex[8], ts_smp[3], ts_vbo[8];
    bool have_ts_tex = false, have_ts_smp = false, have_ts_vbo = false;
    bool have_amd_rsrc = false, have_amd_vs = false, have_vgt_stages = false;
    bool have_scissor = false, have_vport = false;
    bool have_cb_mask = false, have_spi_ena = false, have_vgt_prim = false;
    DecodedHwTri dt; zero_mem(&dt, sizeof(dt));
    while (idx != end) {
        uint32_t hdr = ring[idx];
        if ((hdr >> 30) != 3u || hdr == 0xFFFF1000u) { idx = (idx + 1u) % 1024u; continue; }
        uint32_t cnt = ((hdr >> 16) & 0x3FFFu) + 2u;
        uint32_t op = (hdr >> 8) & 0xFFu;
        uint32_t pkt[16];
        for (uint32_t k = 0; k < cnt && k < 16u; ++k) pkt[k] = ring[(idx + k) % 1024u];
        if (op == 0x50u && cnt >= 7u) {
            BareGpuProfile ap50;
            if (!bare_gpu_classify(g_mock.vendor, g_mock.device, &ap50) ||
                ap50.arch <= BARE_GPU_AMD_GCN1 || cnt != 7u) {
                g_mock.spec_rejects++; return;
            }
            /* Enforce real per-gen BYTE_COUNT width (cikd.h/vid.h: [20:0], bit 21=DIS_WC; soc15d.h/nvd.h: [25:0])! */
            const uint32_t count_mask = (ap50.arch >= BARE_GPU_AMD_VEGA) ? 0x3FFFFFFu : 0x1FFFFFu;
            const uint32_t bytes = pkt[6] & count_mask;
            if (bytes == 0u || (pkt[6] & ~count_mask) != 0u) { g_mock.spec_rejects++; return; }
            const uint64_t src = ((uint64_t)pkt[3] << 32) | pkt[2];
            const uint64_t dst = ((uint64_t)pkt[5] << 32) | pkt[4];
            if (((pkt[1] >> 29) & 3u) == 2u) {
                if ((dst & 3ull) != 0ull || (bytes & 3u) != 0u) { g_mock.spec_rejects++; return; }
                if (!mmu_fill_dwords(dst, pkt[2], bytes)) return;
            } else {
                if (!mmu_copy_span(dst, src, bytes)) return;
            }
            g_mock.exec_2d_count++;
        } else if (op == 0x41u && cnt >= 6u) {
            BareGpuProfile ap41;
            if (!bare_gpu_classify(g_mock.vendor, g_mock.device, &ap41) ||
                ap41.arch > BARE_GPU_AMD_GCN1 || cnt != 6u) {
                g_mock.spec_rejects++; return;
            }
            const uint32_t bytes = pkt[5] & 0x1FFFFFu;
            if (bytes == 0u || (pkt[5] & ~0x1FFFFFu) != 0u) { g_mock.spec_rejects++; return; }
            const uint64_t src = ((uint64_t)(pkt[2] & 0xFFu) << 32) | pkt[1];
            const uint64_t dst = ((uint64_t)(pkt[4] & 0xFFu) << 32) | pkt[3];
            if (((pkt[2] >> 29) & 3u) == 2u) {
                if ((dst & 3ull) != 0ull || (bytes & 3u) != 0u) { g_mock.spec_rejects++; return; }
                if (!mmu_fill_dwords(dst, pkt[1], bytes)) return;
            } else {
                if (!mmu_copy_span(dst, src, bytes)) return;
            }
            g_mock.exec_2d_count++;
        } else if (op == 0x68u && cnt == 3u) { /* SET_CONFIG_REG: TeraScale VGT_PRIMITIVE_TYPE (0x0256) */
            if (pkt[1] == 0x0256u && pkt[2] == 4u) have_vgt_prim = true;
        } else if (op == 0x69u && cnt >= 3u) {
            if ((pkt[1] == 0x000Cu || pkt[1] == 0x0060u) && cnt == 4u) {
                BareGpuProfile ap_sc; bare_gpu_classify(g_mock.vendor, g_mock.device, &ap_sc);
                const bool g12 = (ap_sc.arch == BARE_GPU_AMD_RDNA4);
                if (pkt[1] != (g12 ? 0x0060u : 0x000Cu)) { g_mock.spec_rejects++; return; }
                have_scissor = (pkt[3] != 0u);
                dt.width  = pkt[3] & 0xFFFFu;
                dt.height = (pkt[3] >> 16) & 0xFFFFu;
            } else if (pkt[1] == 0x010Fu && cnt == 8u) {
                have_vport = (pkt[2] != 0u && pkt[4] != 0u);
            } else if ((pkt[1] == 0x008Eu && cnt == 4u) || (pkt[1] == 0x0214u && cnt == 5u)) {
                have_cb_mask = ((pkt[2] & 0xFu) == 0xFu && (pkt[3] & 0xFu) == 0xFu);
            } else if (pkt[1] == 0x01E0u && cnt == 3u) { /* CB_BLEND0_CONTROL (AMD sid.h / gfx_8_0_d.h) */
                if (pkt[2] & (1u << 30)) {
                    const uint32_t sf = pkt[2] & 0x1Fu, df = (pkt[2] >> 8) & 0x1Fu;
                    if (sf == 8u && df == 0u) dt.wgpu_flags |= WGPU_TRIANGLE_BLEND_MULTIPLY;
                    else if (sf == 4u && df == 1u) dt.wgpu_flags |= WGPU_TRIANGLE_BLEND_ADDITIVE;
                    else if (sf == 4u && df == 5u) dt.tex_flags |= WGPU_TEXTURE_BLEND_ALPHA;
                    else { g_mock.spec_rejects++; return; }
                }
            } else if (pkt[1] == 0x0104u && cnt == 4u) { /* TeraScale ONLY SX_ALPHA_TEST_CONTROL + SX_ALPHA_REF */
                BareGpuProfile ap_at; bare_gpu_classify(g_mock.vendor, g_mock.device, &ap_at);
                if (ap_at.arch > BARE_GPU_AMD_TERASCALE3) {
                    g_mock.spec_rejects++; return; /* 0xa104/0xa105 is invalid/mmCB_BLEND_RED on GCN/RDNA! */
                }
                if (pkt[2] & (1u << 3)) {
                    const uint32_t acmp = (pkt[2] & 7u) + 1u;
                    const uint32_t aref = f32_bits_to_scaled_u32(pkt[3], 255u) & 0xFFu;
                    dt.wgpu_flags |= WGPU_TRIANGLE_ALPHA_TEST | (acmp << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | (aref << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
                }
            } else if ((pkt[1] == 0x0200u && cnt == 3u) || (pkt[1] == 0x001Bu && cnt == 4u)) {
                const uint32_t dc = (pkt[1] == 0x001Bu) ? pkt[3] : pkt[2];
                if (dc & 2u) {
                    const uint32_t zf = ((dc >> 4) & 7u) + 1u;
                    dt.wgpu_flags |= WGPU_TRIANGLE_DEPTH_TEST | (zf << WGPU_TRIANGLE_COMPARE_SHIFT);
                    if (!(dc & 4u)) dt.wgpu_flags |= WGPU_TRIANGLE_DEPTH_READ_ONLY;
                }
            } else if (pkt[1] == 0x0202u && cnt == 6u) { /* CB_COLOR_CONTROL + DB_SHADER_CONTROL + PA_CL_CLIP_CNTL + PA_SU_SC_MODE_CNTL */
                if ((pkt[5] & 3u) != 0u) { g_mock.spec_rejects++; return; } /* CULL_FRONT/CULL_BACK must be 0 */
            } else if (pkt[1] == 0x0207u && cnt == 3u) { /* GFX12 PA_SU_SC_MODE_CNTL */
                if ((pkt[2] & 3u) != 0u) { g_mock.spec_rejects++; return; }
            } else if (pkt[1] == 0x01B1u && cnt == 3u) { /* SPI_VS_OUT_CONFIG: VS_EXPORT_COUNT >= 1 (2 params) */
                if (((pkt[2] >> 1) & 0x1Fu) < 1u) { g_mock.spec_rejects++; return; }
            } else if ((pkt[1] == 0x01B3u && cnt == 4u) || (pkt[1] == 0x0197u && cnt == 6u)) {
                have_spi_ena = (pkt[2] != 0u && pkt[3] != 0u);
            } else if ((pkt[1] == 0x02D5u || pkt[1] == 0x02A6u) && cnt == 3u) { /* VGT_SHADER_STAGES_EN */
                BareGpuProfile ap_vgt; bare_gpu_classify(g_mock.vendor, g_mock.device, &ap_vgt);
                if (ap_vgt.arch == BARE_GPU_AMD_RDNA4) {
                    if (pkt[1] != 0x02A6u) { g_mock.spec_rejects++; return; }
                    have_vgt_stages = (pkt[2] == (1u << 5));
                } else {
                    if (pkt[1] != 0x02D5u) { g_mock.spec_rejects++; return; }
                    have_vgt_stages = (pkt[2] == ((ap_vgt.arch == BARE_GPU_AMD_RDNA3) ? 0x00002030u : 0u));
                }
            } else if (pkt[1] == 0x0210u && cnt == 4u) { /* TeraScale SQ_PGM_START_PS */
                ps_pgm_gva = (uint64_t)pkt[2] << 8;
                have_amd_rsrc = (pkt[3] != 0u);
                have_ts_tex = false; have_ts_smp = false; have_ts_vbo = false;
            } else if (pkt[1] == 0x0217u && cnt == 4u) { /* TeraScale SQ_PGM_START_VS (+0x800!) */
                have_amd_vs = (((uint64_t)pkt[2] << 8) == ps_pgm_gva + 0x800ull && pkt[3] != 0u);
            } else if (pkt[1] == 0x0220u) { /* Fake 0x0220 MUST be rejected on TeraScale (evergreend.h uses 0x6D/0x6E)! */
                g_mock.spec_rejects++; return;
            } else if (pkt[1] == 0x0318u && cnt == 7u) { /* P160: GFX12 CB_COLOR0_BASE..FDCC_CONTROL (gc_12_0_0_offset.h) */
                BareGpuProfile ap_cb; bare_gpu_classify(g_mock.vendor, g_mock.device, &ap_cb);
                if (ap_cb.arch != BARE_GPU_AMD_RDNA4 || pkt[3] != 0u || pkt[4] != 0u || pkt[5] != 0u || pkt[6] != 0u) {
                    g_mock.spec_rejects++; return;
                }
                dt.color_gva = (uint64_t)pkt[2] << 8;
            } else if (pkt[1] == 0x031Eu && cnt == 4u) { /* P160: GFX12 CB_COLOR0_ATTRIB2..ATTRIB3 */
                dt.color_pitch = (((pkt[2] >> 14) & 0x3FFFu) + 1u) * (dt.bpp ? dt.bpp : 4u);
            } else if (pkt[1] == 0x03B0u && cnt == 3u) { /* GFX9-11 CB_COLOR0_ATTRIB2 or GFX12 CB_COLOR0_INFO */
                BareGpuProfile ap_cb; bare_gpu_classify(g_mock.vendor, g_mock.device, &ap_cb);
                if (ap_cb.arch == BARE_GPU_AMD_RDNA4) {
                    const uint32_t fmt = pkt[2] & 0x1Fu;
                    const uint32_t exp_swap = (fmt == 10u) ? 1u : 2u; /* P173: Mesa ac_formats.c */
                    if ((pkt[2] & 0x60u) != 0u || (fmt != 10u && fmt != 4u) || ((pkt[2] >> 11) & 3u) != exp_swap) {
                        g_mock.spec_rejects++; return;
                    }
                    const uint32_t prev_bpp = dt.bpp ? dt.bpp : 4u;
                    dt.bpp = (fmt == 10u) ? 4u : 2u;
                    if (dt.color_pitch) dt.color_pitch = (dt.color_pitch / prev_bpp) * dt.bpp;
                }
            } else if (pkt[1] == 0x0318u && cnt == 8u) {
                BareGpuProfile ap_cb; bare_gpu_classify(g_mock.vendor, g_mock.device, &ap_cb);
                const bool is_ts = (ap_cb.arch <= BARE_GPU_AMD_TERASCALE3);
                const bool is_gfx11p = (ap_cb.arch >= BARE_GPU_AMD_RDNA3);
                const uint32_t fmt = is_gfx11p ? (pkt[6] & 0x1Fu) : ((pkt[6] >> 2) & (is_ts ? 0x3Fu : 0x1Fu));
                if (pkt[5] != 0u || pkt[7] != 0u) { g_mock.spec_rejects++; return; }
                if (is_gfx11p && (pkt[6] & 0x60u) != 0u) { g_mock.spec_rejects++; return; }
                if (is_ts) {
                    const uint32_t exp_swap = (fmt == 0x1Au) ? 1u : 2u; /* P173: Mesa ac_formats.c */
                    if ((fmt != 0x1Au && fmt != 0x08u) || ((pkt[6] >> 15) & 3u) != exp_swap) { g_mock.spec_rejects++; return; }
                    dt.bpp = (fmt == 0x1Au) ? 4u : 2u;
                } else {
                    const uint32_t exp_swap = (fmt == 10u) ? 1u : 2u; /* P173: Mesa ac_formats.c */
                    if ((fmt != 10u && fmt != (ap_cb.arch == BARE_GPU_AMD_GCN2 ? 16u : 4u)) || ((pkt[6] >> 11) & 3u) != exp_swap) { g_mock.spec_rejects++; return; }
                    dt.bpp = (fmt == 10u) ? 4u : 2u;
                }
                dt.color_gva   = (uint64_t)pkt[2] << 8;
                dt.color_pitch = ((pkt[3] & 0x7FFu) + 1u) * 8u * dt.bpp;
            } else if (pkt[1] == 0x0005u && cnt == 9u) { /* P160: GFX12 DB_DEPTH_SIZE_XY..DB_Z_WRITE_BASE_HI */
                if (pkt[4] != 0u || pkt[5] != pkt[7] || pkt[6] != pkt[8] || ((pkt[3] >> 4) & 3u) != 0u) { g_mock.spec_rejects++; return; }
                dt.depth_gva   = (pkt[3] & 1u) ? ((((uint64_t)pkt[6] << 32) | pkt[5]) << 8) : 0ull;
                dt.depth_pitch = ((pkt[2] & 0x3FFFu) + 1u) * 2u;
            } else if (pkt[1] == 0x0010u && cnt == 9u) {
                /* Linux amdgpu sid.h/gfx_8_0_d.h: 0x10 DB_Z_INFO, 0x11 DB_STENCIL_INFO(0), 0x12 DB_Z_READ_BASE,
                 * 0x13 DB_STENCIL_READ_BASE(0), 0x14 DB_Z_WRITE_BASE, 0x15 DB_STENCIL_WRITE_BASE(0), 0x16 DB_DEPTH_SIZE */
                if (pkt[3] != 0u || pkt[5] != 0u || pkt[7] != 0u || pkt[4] != pkt[6] || ((pkt[2] >> 4) & 3u) != 0u) { g_mock.spec_rejects++; return; }
                dt.depth_gva   = (pkt[2] & 1u) ? ((uint64_t)pkt[4] << 8) : 0ull;
                dt.depth_pitch = ((pkt[8] & 0x7FFu) + 1u) * 8u * 2u;
            }
        } else if (op == 0x6Du && cnt == 10u) { /* TeraScale PACKET3_SET_RESOURCE (evergreend.h) */
            BareGpuProfile ap_r; bare_gpu_classify(g_mock.vendor, g_mock.device, &ap_r);
            if (ap_r.arch > BARE_GPU_AMD_TERASCALE3) { g_mock.spec_rejects++; return; }
            if (pkt[1] == 0u) { for (unsigned w = 0u; w < 8u; ++w) ts_tex[w] = pkt[2u + w]; have_ts_tex = true; }
            else if (pkt[1] == 8u) { for (unsigned w = 0u; w < 8u; ++w) ts_vbo[w] = pkt[2u + w]; have_ts_vbo = true; }
        } else if (op == 0x6Eu && cnt == 5u) { /* TeraScale PACKET3_SET_SAMPLER (evergreend.h) */
            BareGpuProfile ap_s; bare_gpu_classify(g_mock.vendor, g_mock.device, &ap_s);
            if (ap_s.arch > BARE_GPU_AMD_TERASCALE3) { g_mock.spec_rejects++; return; }
            if (pkt[1] == 0u) { ts_smp[0] = pkt[2]; ts_smp[1] = pkt[3]; ts_smp[2] = pkt[4]; have_ts_smp = true; }
        } else if (op == 0x79u && cnt == 3u) { /* SET_UCONFIG_REG: VGT_PRIMITIVE_TYPE (0x0242) */
            BareGpuProfile profile;
            if (bare_gpu_classify(g_mock.vendor, g_mock.device, &profile) &&
                pkt[1] == (profile.arch == BARE_GPU_AMD_GCN2 ? 0x10000242u : 0x0242u) && pkt[2] == 4u) have_vgt_prim = true;
        } else if (op == 0x76u && cnt >= 4u) {
            if (pkt[1] == 0x0008u && cnt == 6u) {
                ps_pgm_gva = (((uint64_t)pkt[3] << 32) | pkt[2]) << 8;
                const uint32_t rsrc1 = pkt[4], rsrc2 = pkt[5];
                /* Require non-zero VGPRS/SGPRS in RSRC1_PS and USER_SGPR >= 6 in RSRC2_PS */
                if ((rsrc1 & 0x3Fu) == 0u || ((rsrc1 >> 6) & 0xFu) == 0u || ((rsrc2 >> 1) & 0x1Fu) < 6u) {
                    g_mock.spec_rejects++; return;
                }
                have_amd_rsrc = true;
            } else if ((pkt[1] == 0x0048u || pkt[1] == 0x0088u) && cnt == 6u) { /* SPI_SHADER_PGM_LO_VS (0x48 GFX6-10) or NGG GS (0x88 GFX11) */
                BareGpuProfile ap; bare_gpu_classify(g_mock.vendor, g_mock.device, &ap);
                if (ap.arch == BARE_GPU_AMD_RDNA4) { g_mock.spec_rejects++; return; }
                const uint32_t want_reg = (ap.arch == BARE_GPU_AMD_RDNA3) ? 0x0088u : 0x0048u;
                if (pkt[1] != want_reg || (pkt[4] & 0x3Fu) == 0u || ((pkt[5] >> 1) & 0x1Fu) < 2u) { g_mock.spec_rejects++; return; }
                have_amd_vs = true;
            } else if (pkt[1] == 0x0084u && cnt == 4u) { /* P160: GFX12 SPI_SHADER_PGM_LO/HI_GS (0x1A24 - 0x19A0 = 0x0084) */
                BareGpuProfile ap; bare_gpu_classify(g_mock.vendor, g_mock.device, &ap);
                if (ap.arch != BARE_GPU_AMD_RDNA4) { g_mock.spec_rejects++; return; }
                have_amd_vs = true;
            } else if (pkt[1] == 0x00C8u) {
                /* Wrong SH offset 0x00C8 (LS/HS, not VS 0x0048) MUST be rejected! */
                g_mock.spec_rejects++; return;
            } else if ((pkt[1] == 0x004Cu || pkt[1] == 0x008Cu) && cnt == 4u) {
                /* P158/P191: SPI_SHADER_USER_DATA_VS_0..1 (0x004C) / GS_0..1 (0x008C) carries 64-bit vbr_gpu */
                vbr_gva = ((uint64_t)pkt[3] << 32) | pkt[2];
            } else if (pkt[1] == 0x008Au && cnt == 6u) {
                /* P160/P191: GFX12 RSRC1/RSRC2_GS (0x008A..0x008B) + USER_DATA_GS_0..1 (0x008C..0x008D) */
                vbr_gva = ((uint64_t)pkt[5] << 32) | pkt[4];
            } else if (pkt[1] == 0x000Cu && cnt == 10u) {
                rsrc_gva = ((uint64_t)pkt[3] << 32) | pkt[2];
                samp_gva = ((uint64_t)pkt[5] << 32) | pkt[4];
                if (pkt[8] & (1u << 3)) {
                    const uint32_t acmp = (pkt[8] & 7u) + 1u;
                    uint32_t aref = 0u;
                    if (acmp == WGPU_DEPTH_EQUAL || acmp == WGPU_DEPTH_NOT_EQUAL) {
                        aref = f32_bits_to_scaled_u32(pkt[6], 255u) & 0xFFu;
                    } else if (acmp == WGPU_DEPTH_LESS || acmp == WGPU_DEPTH_GEQUAL) {
                        const uint32_t mag = pkt[9] & 0x7FFFFFFFu;
                        aref = (mag >= 0x40000000u || mag == 0u) ? 0u : ((f32_bits_to_scaled_u32(mag, 510u) + 1u) / 2u);
                    } else if (acmp == WGPU_DEPTH_GREATER || acmp == WGPU_DEPTH_LEQUAL) {
                        const uint32_t mag = pkt[9] & 0x7FFFFFFFu;
                        aref = (mag >= 0x40000000u) ? 255u : (f32_bits_to_scaled_u32(mag, 510u) / 2u);
                    }
                    dt.wgpu_flags |= WGPU_TRIANGLE_ALPHA_TEST | (acmp << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | ((aref & 0xFFu) << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
                }
            }
        } else if (op == 0x2Du) { /* PACKET3_DRAW_INDEX_AUTO: MUST be EXACTLY 3 DW + full 3D pipeline state! */
            BareGpuProfile amd_prof; bare_gpu_classify(g_mock.vendor, g_mock.device, &amd_prof);
            const bool is_ts = (amd_prof.arch <= BARE_GPU_AMD_TERASCALE3);
            if (cnt != 3u || pkt[1] != 3u || pkt[2] != 2u || !ps_pgm_gva || !have_amd_rsrc || !have_amd_vs || !have_vgt_stages ||
                (!is_ts && !vbr_gva) || (is_ts && !have_ts_vbo) ||
                !have_scissor || !have_vport || !have_cb_mask || !have_spi_ena || !have_vgt_prim) {
                g_mock.spec_rejects++; return;
            }
            const uint32_t *sh = (const uint32_t *)hw_mmu_walk(ps_pgm_gva);
            if (!sh || (sh[0] == 0u && sh[1] == 0u)) { g_mock.spec_rejects++; return; }
            if (amd_prof.arch == BARE_GPU_AMD_GCN2) {
                /* Compare the actual upload at VS +0x800 against llvm-mc -mcpu=gfx700. */
                static const uint32_t expected_vs[] = {
                    0xc0820100u, 0xbf8c007fu, 0xe0382010u, 0x80010400u,
                    0xe0342020u, 0x80010800u, 0xe0382000u, 0x80010000u,
                    0xbf8c0f70u, 0xf800020fu, 0x07060504u, 0xf8000213u,
                    0x00000908u, 0xf80008cfu, 0x03020100u, 0xbf810000u,
                };
                if (memcmp(sh + 512, expected_vs, sizeof(expected_vs))) { g_mock.spec_rejects++; return; }
            }
            /* Verify uploaded AMD shader in hw_shader_page:
             *   - TeraScale 1-3: CF_ALU (hi>>24==0xA0) + EXPORT T0 (0xC0000000 / 0x94|0x95) + CF_END
             *   - GCN 1..RDNA 4: s_mov_b32 m0, s0 + s_endpgm */
            if (is_ts) {
                /* TeraScale 1-3 real CF sequence:
                 *   - flat:    EXPORT T0 + CF_END
                 *   - gouraud: CF_ALU + EXPORT T0 + CF_END
                 *   - mod/alpha: CF_TEX (TEX_SAMPLE) + CF_ALU + EXPORT T0 + CF_END */
                const uint32_t tex_hi = (amd_prof.arch == BARE_GPU_AMD_TERASCALE1) ? 0x80800000u : 0x80400000u;
                const uint32_t exp_hi = (amd_prof.arch == BARE_GPU_AMD_TERASCALE1) ? 0x94200688u : 0x95200688u;
                const uint32_t end_hi = (amd_prof.arch == BARE_GPU_AMD_TERASCALE3) ? 0x88000000u : 0x80200000u;
                bool saw_ts_tex = false, saw_ts_exp = false, saw_ts_end = false;
                for (unsigned cf = 0u; cf < 8u; ++cf) {
                    const uint32_t clo = sh[cf * 2u], chi = sh[cf * 2u + 1u];
                    if (clo == 0u && chi == end_hi) { saw_ts_end = true; break; }
                    if (clo == 0xC0000000u && chi == exp_hi) { saw_ts_exp = true; continue; }
                    if (chi == tex_hi) {
                        const uint32_t tdw = (clo & 0x3FFFFFu) * 2u;
                        if (tdw >= 48u || (sh[tdw] & 0x1Fu) != 0x10u) { g_mock.spec_rejects++; return; }
                        saw_ts_tex = true; continue;
                    }
                    if ((chi >> 24) == 0xA0u) continue;
                    g_mock.spec_rejects++; return;
                }
                if (!saw_ts_exp || !saw_ts_end || (have_ts_tex && have_ts_smp && !saw_ts_tex)) {
                    g_mock.spec_rejects++; return;
                }
            } else {
                if (amd_prof.arch == BARE_GPU_AMD_GCN2 ? sh[0] != 0xBEFC0308u :
                    (sh[0] != 0xBEFC0300u && sh[0] != 0xBEFC0000u && sh[0] != 0xBEFD0000u)) {
                    g_mock.spec_rejects++; return;
                }
                bool found_endpgm = false;
                for (unsigned si = 1u; si < 48u; ++si) {
                    if (sh[si] == 0xBF810000u || sh[si] == 0xBFB00000u) { found_endpgm = true; break; }
                }
                if (!found_endpgm) { g_mock.spec_rejects++; return; }
            }
            if (is_ts) {
                if (have_ts_tex && have_ts_smp) {
                    if ((ts_tex[0] & 7u) != 1u || (ts_tex[7] >> 30) != 2u || (ts_smp[2] >> 31) != 1u) {
                        g_mock.spec_rejects++; return;
                    }
                    const uint32_t tfmt = ts_tex[7] & 0x3Fu;
                    if (tfmt != 0x1Au && tfmt != 0x08u && tfmt != 0x0Bu && tfmt != 0x0Au) { g_mock.spec_rejects++; return; }
                    dt.tex_bpp = (tfmt == 0x1Au) ? 4u : 2u;
                    dt.tex_gva = (uint64_t)ts_tex[2] << 8;
                    dt.tex_w = ((ts_tex[0] >> 18) & 0x3FFFu) + 1u;
                    dt.tex_h = (ts_tex[1] & 0x3FFFu) + 1u;
                    const uint32_t ptiles = ((ts_tex[0] >> 6) & 0xFFFu) + 1u;
                    dt.tex_pitch = ptiles * 8u * dt.tex_bpp;
                    dt.tex_flags = 0u;
                    if (((ts_smp[0] >> 9) & 3u) == 1u) dt.tex_flags |= WGPU_TEXTURE_FILTER_LINEAR;
                    const uint32_t cx = ts_smp[0] & 7u, cy = (ts_smp[0] >> 3) & 7u;
                    if (cx == 0u && cy == 0u) dt.tex_flags |= WGPU_TEXTURE_REPEAT;
                    if (cx == 1u) dt.tex_flags |= WGPU_TEXTURE_MIRROR_U;
                    if (cy == 1u) dt.tex_flags |= WGPU_TEXTURE_MIRROR_V;
                    if (tfmt == 0x0Bu) dt.tex_flags |= WGPU_TEXTURE_ARGB4444 | WGPU_TEXTURE_SAMPLE_ALPHA | WGPU_TEXTURE_BLEND_ALPHA;
                    else if (tfmt == 0x0Au) dt.tex_flags |= WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_SAMPLE_ALPHA | WGPU_TEXTURE_BLEND_ALPHA;
                } else dt.tex_gva = 0u;
                if ((ts_vbo[7] >> 30) != 3u || ((ts_vbo[2] >> 8) & 0x7FFu) != 40u) { g_mock.spec_rejects++; return; }
                const uint64_t vb_gva = ((uint64_t)(ts_vbo[2] & 0xFFu) << 32) | ts_vbo[0];
                const uint32_t *vb = (const uint32_t *)hw_mmu_walk(vb_gva);
                if (!vb || !decode_ieee754_vbo(vb, &dt)) { g_mock.spec_rejects++; return; }
                execute_decoded_hw_tri(&dt);
            } else {
                if (rsrc_gva && samp_gva) {
                const uint32_t *img = (const uint32_t *)hw_mmu_walk(rsrc_gva);
                const uint32_t *smp = (const uint32_t *)hw_mmu_walk(samp_gva);
                const bool is_rdna = (amd_prof.arch >= BARE_GPU_AMD_RDNA1);
                if (!img || !smp || smp[3] != 0u || (img[3] >> 28) != 9u) {
                    g_mock.spec_rejects++; return;
                }
                const uint32_t dfmt = (img[1] >> 20) & (is_rdna ? 0x1FFu : 0x3Fu);
                if (is_rdna) {
                    if (dfmt != 0x39u && dfmt != 0x16u && dfmt != 0x18u && dfmt != 0x15u) { g_mock.spec_rejects++; return; }
                    dt.tex_bpp = (dfmt == 0x39u) ? 4u : 2u;
                } else {
                    if (amd_prof.arch == BARE_GPU_AMD_GCN2 ?
                        (dfmt != 10u && dfmt != 19u && dfmt != 17u && dfmt != 16u) :
                        (dfmt != 10u && dfmt != 3u && dfmt != 4u && dfmt != 2u)) { g_mock.spec_rejects++; return; }
                    dt.tex_bpp = (dfmt == 10u) ? 4u : 2u;
                }
                const bool gfx7 = amd_prof.arch == BARE_GPU_AMD_GCN2;
                const bool is_rgb565 = is_rdna ? (dfmt == 0x15u) : (dfmt == (gfx7 ? 16u : 2u));
                if ((img[3] & 0xFFFu) != (is_rgb565 ? 0x32Eu : 0xF2Eu)) { g_mock.spec_rejects++; return; }
                dt.tex_gva   = (((uint64_t)(img[1] & 0xFFu) << 32) | img[0]) << 8;
                dt.tex_h     = ((img[2] >> 14) & 0x3FFFu) + 1u;
                if (is_rdna) {
                    if (((img[4] >> 16) & 0x1FFFu) != 0u) { g_mock.spec_rejects++; return; } /* BASE_ARRAY must be 0! */
                    dt.tex_w     = (((img[2] & 0xFFFu) << 2) | ((img[1] >> 30) & 3u)) + 1u;
                    dt.tex_pitch = ((img[4] & 0x3FFFu) + 1u) * dt.tex_bpp;
                } else {
                    if ((img[4] & 0x1FFFu) != 0u) { g_mock.spec_rejects++; return; } /* DEPTH[12:0] must be 0 for 2D! */
                    dt.tex_w     = (img[2] & 0x3FFFu) + 1u;
                    dt.tex_pitch = (((img[4] >> 13) & 0x3FFFu) + 1u) * dt.tex_bpp;
                }
                dt.tex_flags = 0u;
                if (((smp[2] >> 20) & 3u) == 1u) dt.tex_flags |= WGPU_TEXTURE_FILTER_LINEAR;
                const uint32_t cx = smp[0] & 7u, cy = (smp[0] >> 3) & 7u;
                if (cx == 0u && cy == 0u) dt.tex_flags |= WGPU_TEXTURE_REPEAT;
                if (cx == 1u) dt.tex_flags |= WGPU_TEXTURE_MIRROR_U;
                if (cy == 1u) dt.tex_flags |= WGPU_TEXTURE_MIRROR_V;
                if (dfmt == (is_rdna ? 0x16u : gfx7 ? 19u : 3u)) dt.tex_flags |= WGPU_TEXTURE_ARGB4444 | WGPU_TEXTURE_SAMPLE_ALPHA | WGPU_TEXTURE_BLEND_ALPHA;
                else if (dfmt == (is_rdna ? 0x18u : gfx7 ? 17u : 4u)) dt.tex_flags |= WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_SAMPLE_ALPHA | WGPU_TEXTURE_BLEND_ALPHA;
            } else dt.tex_gva = 0u;
            const uint32_t *vbr = (const uint32_t *)hw_mmu_walk(vbr_gva);
            if (!vbr || (vbr[3] & 0xFFFu) != 0xFACu) { g_mock.spec_rejects++; return; }
            const uint64_t vb_gva = ((uint64_t)(vbr[1] & 0xFFFFu) << 32) | vbr[0];
                const uint32_t *vb = (const uint32_t *)hw_mmu_walk(vb_gva);
                if (!vb || !decode_ieee754_vbo(vb, &dt)) { g_mock.spec_rejects++; return; }
                execute_decoded_hw_tri(&dt);
            }
        } else if (op == 0x47u && cnt == 6u) {
            write_fence_gva(((uint64_t)(pkt[3] & 0xFFu) << 32) | pkt[2], pkt[4]);
        } else if (op == 0x49u) {
            BareGpuProfile ap49;
            if (!bare_gpu_classify(g_mock.vendor, g_mock.device, &ap49)) { g_mock.spec_rejects++; return; }
            const uint32_t exp_rel = (ap49.arch >= BARE_GPU_AMD_VEGA) ? 8u : 7u;
            if (ap49.arch <= BARE_GPU_AMD_GCN1 || cnt != exp_rel) { g_mock.spec_rejects++; return; }
            write_fence_gva(((uint64_t)pkt[4] << 32) | pkt[3], pkt[5]);
        }
        idx = (idx + cnt) % 1024u;
    }
    g_mock.amd_rb_rptr = g_mock.amd_rb_wptr;
    if ((g_mock.amd_rb_cntl & 0x08000000u) == 0u) {
        const uint64_t rptr_wb = ((uint64_t)g_mock.amd_rb_rptr_addr_hi << 32) | (uint64_t)g_mock.amd_rb_rptr_addr_lo;
        uint8_t *wb = hw_mmu_walk(rptr_wb);
        if (wb) {
            const uint32_t rv = g_mock.amd_rb_rptr % 1024u;
            wb[0] = (uint8_t)rv; wb[1] = (uint8_t)(rv >> 8);
            wb[2] = (uint8_t)(rv >> 16); wb[3] = (uint8_t)(rv >> 24);
            g_mock.amd_rb_rptr_wb_writes++;
        }
    }
}

/* GP107 channel self-test only. Decode pitch, clipping, colour and release
 * independently. Never infer pixel values from the fence sequence. */
/* Cold-probe draw fixture: one cropped 8x8 right triangle in a padded
 * RGB565 or XRGB8888 framebuffer. Model a logical tile, not its VRAM layout.
 * Check the transfer directions, bindings and vertices independently before
 * allowing the draw to change any data. */
static bool mock_gp107_transfer(const uint32_t *p, unsigned n)
{
    if (n != 24 || p[1] != 0xc0b5 || p[2] != 0x20038090 || p[3] ||
        p[4] != 24578u*4096u+12 || p[7] != 0x1000 || p[8] != 64 || p[9] != 8 ||
        p[13] != 0x20088100 || p[14] || p[16] || (p[20] != 16 && p[20] != 32) ||
        p[21] != 8 || p[22] != 0x200180c0) return false;
    const bool upload = p[23] == 0x28e;
    const bool depth = p[5] == (upload ? 0x4abc8302u : 0x4abc7801u);
    const bool tex = upload && p[5] == 0x4abc8300u;
    if ((depth && p[20] != 16) || (tex && p[20] != 32)) return false;
    const uint32_t linear = g_mock.gp107_ctx + (tex ? 1600 : depth ? 1404 : 1100)*4096;
    const uint32_t tiled = g_mock.gp107_ctx + (tex ? 1856 : depth ? 944 : 640)*4096;
    if (upload ? (p[6] != 0x200681c3 || p[15] != linear || p[17] != tiled ||
                  p[18] != p[20] || p[19] != 64 || (p[5] != 0x4abc8301 && !depth && !tex)) :
                 (p[6] != 0x200681ca || p[15] != tiled || p[17] != linear ||
                  p[18] != 64 || p[19] != p[20] || (p[5] != 0x4abc7800 && !depth) || p[23] != 0x30e))
        return false;
    uint8_t *dst = hw_mmu_walk(p[17]);
    const uint8_t *src = hw_mmu_walk(p[15]);
    if (!src || !dst) return false;
    for (unsigned y=0; y<8; ++y)
        memcpy(dst+y*p[19], src+y*p[18], p[20]);
    if (depth && !upload && g_mock.gp107_drop_depth_report)
        g_mock.gp107_report_dropped = true;
    else
        write_fence_gva(p[4], p[5]);
    return true;
}

static bool mock_gp107_triangle(const uint32_t *p, unsigned n)
{
    const uint32_t base = g_mock.gp107_ctx;
    if (n < 32 || p[1] != 0xc197 || p[2] != 0x20090200 || p[3] ||
        p[4] != base+640*4096 || p[5] != 8 || p[6] != 8 ||
        (p[7] != 0xe8 && p[7] != 0xcf) || p[n-5] != 0x200406c0 || p[n-4] ||
        p[n-3] != 24578u*4096u+12 || p[n-2] != 0x4abc8601 || p[n-1] != 0x1000f000)
        return false;
    unsigned seen = 0;
    bool textured = false, depth_test = false, depth_write = false, less = false;
    for (unsigned i=0; i<n; ) {
        const uint32_t hdr = p[i++];
        const unsigned count = (hdr >> 16) & 8191;
        if ((hdr >> 29) != 1 || !count || count > n-i) return false;
        if (hdr == 0x20020582 && !p[i] && p[i+1] == base+530*4096) seen |= 1;
        if (hdr == 0x20020582 && !p[i] && p[i+1] == base+528*4096) {
            textured = true;
            seen |= 1;
        }
        if (hdr == 0x200104b3) depth_test = p[i] == 1;
        if (hdr == 0x200104ba) depth_write = p[i] == 1;
        if (hdr == 0x200104c3) less = p[i] == 0x201;
        if (hdr == 0x20030700 && p[i] == 0x1020 && !p[i+1] && p[i+2] == base+529*4096) seen |= 2;
        if (hdr == 0x20010586 && p[i] == 4) seen |= 4;
        if (hdr == 0x2002035d && !p[i] && p[i+1] == 3 && seen == 7) seen |= 8;
        i += count;
    }
    const uint32_t *v = (const uint32_t *)hw_mmu_walk(base+529*4096);
    uint8_t *dst = hw_mmu_walk(p[4]);
    if (!v || !dst || seen != 15) return false;
    for (unsigned i=0; i<3; ++i, v+=8)
        if (v[0] != (i==1 ? 0x3f800000u : 0xbf800000u) ||
            v[1] != (i==2 ? 0x3f800000u : 0xbf800000u) ||
            v[3] != 0x3f800000u || v[4] != (textured ? 0u : v[3]) || v[5] || v[6] || v[2]) return false;
    /* The textured fixture samples (0,0) at z=0 with LESS. */
    uint32_t color = 0xffff0000u;
    uint8_t *depth = NULL;
    if (textured) {
        const uint32_t *tic = (const uint32_t *)hw_mmu_walk(base+576*4096);
        if (!depth_test || !less || p[7] != 0xcf || p[14] != base+944*4096 ||
            !tic || tic[1] != base+1856*4096 || (tic[0]&127) != 8) return false;
        const uint32_t *texel = (const uint32_t *)hw_mmu_walk(tic[1]);
        depth = hw_mmu_walk(p[14]);
        if (!texel || !depth) return false;
        color = *texel;
    } else if (depth_test || depth_write) return false;
    for (unsigned y=0; y<8; ++y) {
        for (unsigned x=0; x+y<7; ++x) {
            if (depth) {
                uint16_t *z = (uint16_t *)(depth+y*64)+x;
                if (!*z) continue;
                if (depth_write) *z = 0;
            }
            if (p[7] == 0xe8) ((uint16_t *)(dst+y*64))[x] = 0xf800;
            else ((uint32_t *)(dst+y*64))[x] = color;
        }
    }
    ++g_mock.exec_3d_count;
    write_fence_gva(p[n-3], p[n-2]);
    return true;
}

static bool mock_gp107_clear(const uint32_t *p, unsigned n)
{
    if (n != 36 || p[0]!=0x20010000 || p[1]!=0xc197 || p[2]!=0x20090200 ||
        p[3] || p[4]!=g_mock.gp107_ctx+0x200000 || p[5]!=256 || p[6]!=32 ||
        p[7]!=0xcf || p[8]!=0x1000 || p[9]!=1 || p[10] || p[11] ||
        p[12]!=0x20010487 || p[13]!=1 || p[14]!=0x200203fd || p[15]!=64u<<16 ||
        p[16]!=32u<<16 || p[17]!=0x2002035b || p[20]!=0x2001043e || p[21]!=16 ||
        p[22]!=0x20040360 || p[27]!=0x20010674 || p[28]!=0x3c ||
        p[29]!=0x20010044 || p[30] || p[31]!=0x200406c0 || p[32] ||
        p[33]!=24578u*4096u+12 || !p[34] || p[35]!=0x1000f000) return false;
    unsigned x=p[18]&65535, y=p[19]&65535, right=p[18]>>16, bottom=p[19]>>16;
    if (x>=right || right>64 || y>=bottom || bottom>32) return false;
    unsigned pixel=0;
    for (unsigned i=0;i<4;i++) {
        if (!p[23+i]) continue;
        if (p[23+i]!=0x3f800000) return false;
        pixel |= 255u << (i==3 ? 24 : 16-8*i);
    }
    if (!mmu_fill_pixels(p[4],p[5],x,y,right,bottom,4,pixel)) return false;
    if (g_mock.gp107_corrupt_clear) {
        uint8_t *pixel0 = hw_mmu_walk(p[4]);
        if (!pixel0) return false;
        *pixel0 ^= 1;
    }
    g_mock.gp107_clears++;
    write_fence_gva(p[33],p[34]);
    return true;
}

static void execute_nvidia_ring(void)
{
    /* Walk real 64-bit NV506F/C96F GPFIFO entries at GP_BASE -> fetch pushbuffer segment(s) via MMU! */
    const uint64_t gp_gva = ((uint64_t)g_mock.nv_gp_base_hi << 32) | g_mock.nv_gp_base;
    const uint32_t *gpfifo = (const uint32_t *)hw_mmu_walk(gp_gva);
    if (!gpfifo) return;
    uint32_t gp_idx = g_mock.nv_gp_get & 511u;
    const uint32_t gp_end = g_mock.nv_gp_put & 511u;
    uint64_t src = 0u, dst = 0u, sem = 0u, tic_gva = 0u, tsc_gva = 0u, pgm_gva = 0u, vb_gva = 0u;
    uint32_t fill_col = 0u;
    bool in_begin = false, nv_vs_enabled = false, nv_ps_enabled = false, nv_rt_ctrl = false, nv_vp = false, nv_vtx_fmt = false;
    BareGpuProfile nv_prof; bare_gpu_classify(g_mock.vendor, g_mock.device, &nv_prof);
    const bool is_tesla = (nv_prof.arch == BARE_GPU_NV_TESLA);
    const uint32_t *tesla_inst = NULL;
    /* P225c: Independently validate generation-accurate PFIFO channel bind & runlist publication! */
    if (is_tesla) {
        const bool is_nv50_g80 = (g_mock.device >= 0x0190u && g_mock.device <= 0x019Fu);
        if (g_mock.nv_break_runlist || g_mock.nv_nv50_rl_submit == 0u || g_mock.nv_nv50_rl_base == 0u ||
            (g_mock.nv_nv50_chan0 & (1u << 31)) == 0u) {
            g_mock.spec_rejects++; return;
        }
        const uint32_t *rl = (const uint32_t *)bus_phys_to_host((uint64_t)g_mock.nv_nv50_rl_base << 12);
        if (!rl || rl[0] != 0u) { g_mock.spec_rejects++; return; }
        const uint64_t inst_p = is_nv50_g80
            ? ((uint64_t)(g_mock.nv_nv50_chan0 & 0x0FFFFFFFu) << 12)
            : ((uint64_t)(g_mock.nv_nv50_chan0 & 0x7FFFFFFFu) << 8);
        const uint32_t bar_inst = g_mock.nv_bar2_block & 0x0FFFFFFFu;
        tesla_inst = (const uint32_t *)bus_phys_to_host(inst_p);
        if (!tesla_inst || tesla_inst[0x3Cu / 4u] != 0x403F6078u) {
            g_mock.spec_rejects++; return;
        }
        /* Independently dereference RAMFC +0x48 (chan->push->node->offset >> 4 per g84.c:68 & nv50.c:98)
         * and verify it points to a real 0x003D DMA object inside the 16 KiB instance block! */
        const uint32_t push_ptr = tesla_inst[0x48u / 4u];
        if (push_ptr == 0u || push_ptr >= (0x4000u / 16u) || (tesla_inst[push_ptr * 4u] & 0xFFFFu) != 0x003Du) {
            g_mock.spec_rejects++; return;
        }
        /* RAMHT at +0x80 on both NV50 (nv50.c:104) and G84/G98 (g84.c:73) */
        if (tesla_inst[0x80u / 4u] != ((4u << 24) | (0x2000u >> 4))) {
            g_mock.spec_rejects++; return;
        }
        if (!is_nv50_g80) {
            /* Linux nvkm/engine/fifo/g84.c:36,65-77 & g98.c: 0x2600>>8, +0x88 cache, +0x98 inst */
            if ((g_mock.nv_nv50_chan0 & 0x7FFFFFFFu) != (bar_inst << 4) ||
                tesla_inst[0x88u / 4u] == 0u ||
                tesla_inst[0x98u / 4u] != bar_inst) {
                g_mock.spec_rejects++; return;
            }
        }
    } else if (!(nv_prof.caps & BARE_GPU_CAP_REQUIRES_GSP)) {
        const uint32_t ch_bind = (nv_prof.arch == BARE_GPU_NV_FERMI) ? g_mock.nv_gf100_chan0 : g_mock.nv_pccsr_chan0;
        if (g_mock.nv_break_runlist || g_mock.nv_rl_submit == 0u || g_mock.nv_runlist_base == 0u ||
            (ch_bind & (1u << 31)) == 0u) {
            g_mock.spec_rejects++; return;
        }
        const bool pascal107 = nv_prof.fw_chip == BARE_GPU_FW_CHIP_NV_GP107;
        const uint32_t *rl = (const uint32_t *)bus_phys_to_host((uint64_t)(g_mock.nv_runlist_base & (pascal107 ? 0x0fffffffu : 0xffffffffu)) << 12);
        if (pascal107) {
            if (!rl || (g_mock.nv_runlist_base >> 28) != 2 || g_mock.nv_rl_submit != 2 ||
                rl[0] != 0x0600e000u || rl[1] || rl[2] || rl[3] != (ch_bind & 0x0fffffffu)) {
                g_mock.spec_rejects++; return;
            }
        } else if (!rl || (rl[0] & (1u << 31)) == 0u || rl[1] != (ch_bind & 0x0FFFFFFFu)) {
            g_mock.spec_rejects++; return;
        }
    }
    DecodedHwTri dt; zero_mem(&dt, sizeof(dt));
    /* Gather contiguous pushbuffer dwords referenced by GPFIFO entries [gp_idx .. gp_end) */
    uint32_t pb_buf[1024];
    uint32_t pb_total = 0u;
    while (gp_idx != gp_end) {
        const uint32_t e0 = gpfifo[gp_idx * 2u + 0u];
        const uint32_t e1 = gpfifo[gp_idx * 2u + 1u];
        const uint64_t seg_gva = ((uint64_t)(e1 & 0xFFu) << 32) | (uint64_t)(e0 & 0xFFFFFFFCu);
        const uint32_t seg_len = (e1 >> 10) & 0x1FFFFFu;
        const bool sync_bit = (e1 & (1u << 31)) != 0u;
        if ((e0 & 3u) != 0u || seg_len == 0u || !sync_bit || pb_total + seg_len > 1024u) {
            g_mock.spec_rejects++; return;
        }
        const uint32_t *seg = (const uint32_t *)hw_mmu_walk(seg_gva);
        if (!seg) { g_mock.spec_rejects++; return; }
        for (uint32_t k = 0u; k < seg_len; ++k) pb_buf[pb_total++] = seg[k];
        gp_idx = (gp_idx + 1u) & 511u;
    }
    uint32_t idx = 0u;
    const uint32_t end = pb_total;
    const uint32_t *ring = pb_buf;
    if (nv_prof.fw_chip == BARE_GPU_FW_CHIP_NV_GP107 && end &&
        (ring[0] == 0x20010000 || (ring[0] == 0x20018000 && (end == 24 || end == 48)))) {
        bool ok = ring[0] == 0x20018000 ? (mock_gp107_transfer(ring, 24) &&
                  (end == 24 || (ring[24] == 0x20018000 && mock_gp107_transfer(ring+24, 24)))) :
                  end == 36 ? mock_gp107_clear(ring, end) : mock_gp107_triangle(ring, end);
        if (!ok) { g_mock.spec_rejects++; return; }
        g_mock.nv_gp_get = g_mock.nv_gp_put;
        return;
    }
    uint32_t remap_comp = 0u;
    uint32_t ce_pitch_in = 0u, ce_pitch_out = 0u, ce_line_len = 0u, ce_line_cnt = 0u;
    uint32_t sem_val = 0u;
    bool have_sem = false;
    /* Tesla NV5039 (copy) & NV502D (solid fill) subchannel 4 state (validated against real RAMHT in tesla_inst+0x2000!) */
    uint32_t m2mf_obj = 0u, m2mf_dma_sem = 0u, m2mf_dma_in = 0u, m2mf_dma_out = 0u, m2mf_dma_not = 0u;
    bool m2mf_lin_in = false, m2mf_lin_out = false;
    uint32_t m2mf_src_hi = 0u, m2mf_dst_hi = 0u;
    uint32_t twod_dma_not = 0u, twod_dma_dst = 0u, twod_dst_fmt = 0u, twod_dst_layout = 0xFFFFFFFFu;
    uint32_t twod_dst_pitch = 0u, twod_dst_w = 0u, twod_dst_h = 0u;
    uint64_t twod_dst_gva = 0ull;
    uint32_t twod_clip_en = 0xFFFFFFFFu, twod_ck_en = 0xFFFFFFFFu, twod_op = 0xFFFFFFFFu;
    uint32_t twod_prim_mode = 0xFFFFFFFFu, twod_col_fmt = 0u, twod_col = 0u;
    bool nv_depth_en = false, nv_depth_wr = false, nv_alpha_en = false;
    uint32_t nv_blend_src = 0u, nv_blend_dst = 0u;
    while (idx < end) {
        uint32_t hdr = ring[idx];
        uint32_t cnt, sub, mth;
        if (is_tesla) {
            if ((hdr >> 29) != 0u) { g_mock.spec_rejects++; return; } /* Tesla MUST use NV506F header (top 3 bits == 0)! */
            cnt = (hdr >> 18) & 0x7FFu;
            sub = (hdr >> 13) & 7u;
            mth = hdr & 0x1FFCu;
        } else {
            if ((hdr >> 29) != 1u) { g_mock.spec_rejects++; return; } /* Fermi+ MUST use NV906F header (1<<29)! */
            cnt = (hdr >> 16) & 0x1FFFu;
            sub = (hdr >> 13) & 7u;
            mth = (hdr & 0x1FFFu) * 4u;
        }
        if (cnt == 0u || cnt > 16u || idx + 1u + cnt > end) { g_mock.spec_rejects++; return; }
        uint32_t data[16];
        for (uint32_t k = 0; k < cnt; ++k) data[k] = ring[idx + 1u + k];
        if (sub == 4u) {
            if (is_tesla) {
                /* Lookup helper in Tesla channel RAMHT (read offset from RAMFC +0x80 per nv50.c:104 & g84.c:73)! */
                const uint32_t ramht_reg = tesla_inst[0x80u / 4u];
                const uint32_t ramht_off = (ramht_reg & 0xFFFFu) << 4;
                if (ramht_off + 4096u > 16384u) { g_mock.spec_rejects++; return; }
                const uint32_t *ramht = tesla_inst + (ramht_off / 4u);
                if (mth == 0x0000u && cnt == 1u) { /* NV5039_SET_OBJECT or NV502D_SET_OBJECT */
                    uint32_t h = data[0], slot = 0u;
                    while (h) { slot ^= (h & 0x1FFu); h >>= 9; }
                    slot &= 0x1FFu;
                    bool found = false;
                    for (unsigned probe = 0u; probe < 512u && ramht[slot * 2u + 1u] != 0u; ++probe) {
                        if (ramht[slot * 2u] == data[0]) {
                            const uint32_t ooff = (ramht[slot * 2u + 1u] & 0xFFFFFu) << 4;
                            if (ooff + 8u <= 0x2000u &&
                                (tesla_inst[ooff / 4u] == 0x5039u || tesla_inst[ooff / 4u] == 0x502Du) &&
                                tesla_inst[ooff / 4u] == data[0])
                                found = true;
                            break;
                        }
                        slot = (slot + 1u) & 0x1FFu;
                    }
                    if (g_mock.nv_reject_ramht_handle || !found) { g_mock.spec_rejects++; return; }
                    m2mf_obj = data[0];
                } else if (mth == 0x0060u && cnt == 1u) { /* NV506F_SET_CONTEXT_DMA_SEMAPHORE */
                    uint32_t h = data[0], slot = 0u;
                    while (h) { slot ^= (h & 0x1FFu); h >>= 9; }
                    slot &= 0x1FFu;
                    bool found = false;
                    for (unsigned probe = 0u; probe < 512u && ramht[slot * 2u + 1u] != 0u; ++probe) {
                        if (ramht[slot * 2u] == data[0]) {
                            const uint32_t ooff = (ramht[slot * 2u + 1u] & 0xFFFFFu) << 4;
                            if (ooff + 16u <= 0x2000u && (tesla_inst[ooff / 4u] & 0xFFFFu) == 0x003Du) found = true;
                            break;
                        }
                        slot = (slot + 1u) & 0x1FFu;
                    }
                    if (!found) { g_mock.spec_rejects++; return; }
                    m2mf_dma_sem = data[0];
                } else if (mth == 0x0180u && cnt == 3u && m2mf_obj == 0x5039u) { /* NV5039 NOTIFY, BUFFER_IN, BUFFER_OUT */
                    for (unsigned j = 0u; j < 3u; ++j) {
                        uint32_t h = data[j], slot = 0u;
                        while (h) { slot ^= (h & 0x1FFu); h >>= 9; }
                        slot &= 0x1FFu;
                        bool found = false;
                        for (unsigned probe = 0u; probe < 512u && ramht[slot * 2u + 1u] != 0u; ++probe) {
                            if (ramht[slot * 2u] == data[j]) {
                                const uint32_t ooff = (ramht[slot * 2u + 1u] & 0xFFFFFu) << 4;
                                if (ooff + 16u <= 0x2000u && (tesla_inst[ooff / 4u] & 0xFFFFu) == 0x003Du) found = true;
                                break;
                            }
                            slot = (slot + 1u) & 0x1FFu;
                        }
                        if (!found) { g_mock.spec_rejects++; return; }
                    }
                    m2mf_dma_not = data[0]; m2mf_dma_in = data[1]; m2mf_dma_out = data[2];
                } else if (mth == 0x0180u && cnt == 2u && m2mf_obj == 0x502Du) { /* NV502D NOTIFY, DST_CONTEXT_DMA */
                    for (unsigned j = 0u; j < 2u; ++j) {
                        uint32_t h = data[j], slot = 0u;
                        while (h) { slot ^= (h & 0x1FFu); h >>= 9; }
                        slot &= 0x1FFu;
                        bool found = false;
                        for (unsigned probe = 0u; probe < 512u && ramht[slot * 2u + 1u] != 0u; ++probe) {
                            if (ramht[slot * 2u] == data[j]) {
                                const uint32_t ooff = (ramht[slot * 2u + 1u] & 0xFFFFFu) << 4;
                                if (ooff + 16u <= 0x2000u && (tesla_inst[ooff / 4u] & 0xFFFFu) == 0x003Du) found = true;
                                break;
                            }
                            slot = (slot + 1u) & 0x1FFu;
                        }
                        if (!found) { g_mock.spec_rejects++; return; }
                    }
                    twod_dma_not = data[0]; twod_dma_dst = data[1];
                } else if (mth == 0x0200u && cnt == 1u && m2mf_obj == 0x5039u) {
                    m2mf_lin_in = (data[0] == 1u);
                } else if (mth == 0x0200u && cnt == 2u && m2mf_obj == 0x502Du) { /* NV502D DST_FORMAT, DST_MEMORY_LAYOUT */
                    twod_dst_fmt = data[0];
                    twod_dst_layout = data[1];
                } else if (mth == 0x0214u && cnt == 5u && m2mf_obj == 0x502Du) { /* NV502D PITCH, WIDTH, HEIGHT, OFF_HI, OFF_LO */
                    twod_dst_pitch = data[0];
                    twod_dst_w = data[1];
                    twod_dst_h = data[2];
                    twod_dst_gva = ((uint64_t)(data[3] & 0xFFu) << 32) | data[4];
                } else if (mth == 0x0290u && cnt == 1u && m2mf_obj == 0x502Du) {
                    twod_clip_en = data[0];
                } else if (mth == 0x029Cu && cnt == 1u && m2mf_obj == 0x502Du) {
                    twod_ck_en = data[0];
                } else if (mth == 0x02ACu && cnt == 1u && m2mf_obj == 0x502Du) {
                    twod_op = data[0];
                } else if (mth == 0x0580u && cnt == 3u && m2mf_obj == 0x502Du) { /* NV502D SOLID_PRIM_MODE, COLOR_FORMAT, COLOR */
                    twod_prim_mode = data[0];
                    twod_col_fmt = data[1];
                    twod_col = data[2];
                } else if (mth == 0x0600u && cnt == 4u && m2mf_obj == 0x502Du) { /* NV502D POINT_SET_X/Y(0..1) -> trigger fill! */
                    const uint32_t x0 = data[0], y0 = data[1], x1 = data[2], y1 = data[3];
                    const uint32_t bpp = (twod_dst_fmt == 0xE8u) ? 2u :
                                         (twod_dst_fmt == 0xCFu || twod_dst_fmt == 0xE6u) ? 4u : 0u;
                    if (!twod_dma_not || !twod_dma_dst || bpp == 0u || twod_col_fmt != twod_dst_fmt ||
                        twod_dst_layout != 1u || twod_clip_en != 0u || twod_ck_en != 0u ||
                        twod_op != 3u || twod_prim_mode != 4u ||
                        twod_dst_w == 0u || twod_dst_h == 0u || twod_dst_w > 65535u || twod_dst_h > 65535u ||
                        x1 <= x0 || y1 <= y0 || x1 > twod_dst_w || y1 > twod_dst_h ||
                        (twod_dst_gva & (uint64_t)(bpp - 1u)) != 0ull ||
                        (uint64_t)twod_dst_w * bpp > twod_dst_pitch) {
                        g_mock.spec_rejects++; return;
                    }
                    const uint32_t fdw = (bpp == 2u)
                        ? ((twod_col & 0xFFFFu) | ((twod_col & 0xFFFFu) << 16))
                        : ((twod_dst_fmt == 0xE6u) ? (twod_col | 0xFF000000u) : twod_col);
                    if (!mmu_fill_pixels(twod_dst_gva, twod_dst_pitch, x0, y0, x1 - x0, y1 - y0, bpp, fdw))
                        return;
                    g_mock.exec_2d_count++;
                } else if (mth == 0x021Cu && cnt == 1u && m2mf_obj == 0x5039u) {
                    m2mf_lin_out = (data[0] == 1u);
                } else if (mth == 0x0238u && cnt == 2u && m2mf_obj == 0x5039u) {
                    m2mf_src_hi = data[0] & 0xFFu;
                    m2mf_dst_hi = data[1] & 0xFFu;
                } else if (mth == 0x030Cu && cnt == 8u && m2mf_obj == 0x5039u) { /* NV5039_OFFSET_IN .. BUFFER_NOTIFY */
                    const uint64_t m_src = ((uint64_t)m2mf_src_hi << 32) | data[0];
                    const uint64_t m_dst = ((uint64_t)m2mf_dst_hi << 32) | data[1];
                    const uint32_t pin = data[2], pout = data[3], llen = data[4], lcnt = data[5];
                    const uint32_t fmt = data[6], notify = data[7];
                    if (m2mf_obj != 0x5039u || !m2mf_dma_not || !m2mf_dma_in || !m2mf_dma_out ||
                        !m2mf_lin_in || !m2mf_lin_out || llen == 0u || llen > 0x3FFFFFu ||
                        lcnt == 0u || lcnt > 2047u || pin < llen || pout < llen ||
                        fmt != 0x0101u || notify != 0u) {
                        g_mock.spec_rejects++; return;
                    }
                    for (uint32_t row = 0u; row < lcnt; ++row) {
                        if (!mmu_copy_span(m_dst + (uint64_t)row * pout, m_src + (uint64_t)row * pin, llen))
                            return;
                    }
                    g_mock.exec_2d_count++;
                } else if (mth == 0x0010u && cnt == 4u) { /* NV826F/NV506F channel SEMAPHORE_A/B/C/D */
                    if (!m2mf_dma_sem || data[3] != 2u) { g_mock.spec_rejects++; return; }
                    write_fence_gva(((uint64_t)(data[0] & 0xFFu) << 32) | data[1], data[2]);
                } else {
                    g_mock.spec_rejects++; return; /* Reject bogus 0x50B5 methods (0x208/0x210/0x300/0x338) on Tesla! */
                }
            } else {
                if (mth == 0 && cnt == 1 && nv_prof.fw_chip == BARE_GPU_FW_CHIP_NV_GP107) {
                    if (data[0] != 0xc0b5) { g_mock.spec_rejects++; return; }
                } else if (mth == 0x25Cu && cnt == 1u) {
                    if (data[0] != 1u) { g_mock.spec_rejects++; return; }
                } else if (mth == 0x400u && cnt == 8u) {
                    src = ((uint64_t)data[0] << 32) | data[1];
                    dst = ((uint64_t)data[2] << 32) | data[3];
                    ce_pitch_in = data[4]; ce_pitch_out = data[5];
                    ce_line_len = data[6]; ce_line_cnt  = data[7];
                } else if (mth == 0x700u && cnt == 1u) { fill_col = data[0]; }
                else if (mth == 0x708u && cnt == 1u) { remap_comp = data[0]; }
                else if (mth == 0x240u && cnt == 3u) {
                    sem = ((uint64_t)data[0] << 32) | data[1];
                    sem_val = data[2];
                    have_sem = true;
                } else if (mth == 0x300u && cnt == 1u) {
                    if (ce_line_len == 0u || ce_line_cnt == 0u || ce_pitch_out == 0u) {
                        g_mock.spec_rejects++; return;
                    }
                    if (data[0] & (1u << 10)) {
                        const uint32_t csz = (remap_comp >> 16) & 3u;
                        if ((remap_comp & 0xFFFFu) != 0x6664u || (csz != 1u && csz != 3u)) {
                            g_mock.spec_rejects++; return;
                        }
                        const uint32_t bpp = (csz == 3u) ? 4u : 2u;
                        if ((dst & (uint64_t)(bpp - 1u)) != 0ull || (uint64_t)ce_line_len * bpp > ce_pitch_out) {
                            g_mock.spec_rejects++; return;
                        }
                        const uint32_t fdw = (bpp == 2u)
                            ? ((fill_col & 0xFFFFu) | ((fill_col & 0xFFFFu) << 16)) : fill_col;
                        if (!mmu_fill_pixels(dst, ce_pitch_out, 0u, 0u, ce_line_len, ce_line_cnt, bpp, fdw))
                            return;
                    } else {
                        if (ce_pitch_in < ce_line_len || ce_pitch_out < ce_line_len) {
                            g_mock.spec_rejects++; return;
                        }
                        for (uint32_t row = 0u; row < ce_line_cnt; ++row) {
                            if (!mmu_copy_span(dst + (uint64_t)row * ce_pitch_out,
                                               src + (uint64_t)row * ce_pitch_in, ce_line_len))
                                return;
                        }
                    }
                    g_mock.exec_2d_count++;
                    if (have_sem) { write_fence_gva(sem, sem_val); have_sem = false; }
                } else {
                    g_mock.spec_rejects++; return;
                }
            }
        } else if (sub == 0u) {
            if (mth == 0x0200u && cnt == 4u && is_tesla) { /* NV50_3D_RT_ADDRESS_HIGH(0) */
                if ((data[2] != 0xCFu && data[2] != 0xE8u) || data[3] != 0u) { g_mock.spec_rejects++; return; }
                dt.color_gva  = ((uint64_t)data[0] << 32) | data[1];
                dt.bpp        = (data[2] == 0xCFu) ? 4u : 2u;
                dt.wgpu_flags = 0u; dt.depth_gva = 0u; dt.tex_gva = 0u;
            } else if (mth == 0x1240u && cnt == 2u && is_tesla) { /* NV50_3D_RT_HORIZ/VERT(0) */
                if ((data[0] & (1u << 31)) == 0u) { g_mock.spec_rejects++; return; }
                dt.color_pitch = data[0] & 0x0FFFFFFFu;
                dt.height      = data[1];
            } else if (mth == 0x1AC0u && cnt == 3u && is_tesla) { /* NV50_3D_VERTEX_ARRAY_ATTRIB(0..2) */
                for (unsigned k = 0u; k < 3u; ++k) {
                    if ((data[k] & 0x7E000000u) != 0x7E000000u) { g_mock.spec_rejects++; return; }
                }
            } else if ((mth == 0x0F7Cu || mth == 0x0FA4u) && cnt == 2u && is_tesla) { /* VP/FP_ADDRESS_HIGH */
                pgm_gva = ((uint64_t)data[0] << 32) | data[1];
            } else if (mth == 0x140Cu && cnt == 1u && is_tesla) { /* VP_START_ID */
                if (data[0] == 0x800u) nv_vs_enabled = true;
            } else if (mth == 0x1414u && cnt == 1u && is_tesla) { /* FP_START_ID */
                if (data[0] == 0u) nv_ps_enabled = true;
            } else if (mth == 0x0900u && cnt == 3u && is_tesla) { /* NV50_3D_VERTEX_ARRAY_FETCH(0) + START */
                if ((data[0] & (1u << 29)) != 0u && (data[0] & 0xFFFu) == 40u) nv_vtx_fmt = true;
                vb_gva = ((uint64_t)data[1] << 32) | data[2];
            } else if (mth == 0x15DCu && cnt == 1u && is_tesla) { /* NV50_3D_VERTEX_BEGIN_GL */
                in_begin = true;
            } else if (mth == 0x0800u && cnt == 6u && !is_tesla) {
                /* SET_COLOR_TARGET_FORMAT must be 0xCF (A8R8G8B8) or 0xE8 (R5G6B5); MEMORY must be LAYOUT_PITCH (1<<12) */
                if ((data[4] != 0xCFu && data[4] != 0xE8u) || data[5] != (1u << 12)) { g_mock.spec_rejects++; return; }
                dt.color_gva   = ((uint64_t)data[0] << 32) | data[1];
                dt.color_pitch = data[2];
                dt.height      = data[3];
                dt.bpp         = (data[4] == 0xCFu) ? 4u : 2u;
                dt.wgpu_flags  = 0u;
                dt.depth_gva   = 0u; dt.tex_gva = 0u;
            } else if (mth == 0x0E00u && cnt == 3u) { /* SET_SCISSOR */
                dt.width  = (data[1] >> 16) & 0xFFFFu;
                dt.height = (data[2] >> 16) & 0xFFFFu;
            } else if (mth == 0x0FF4u && cnt == 2u) { /* NV9097_SET_SURFACE_CLIP_HORIZONTAL/VERTICAL */
                if ((data[0] >> 16) == 0u || (data[1] >> 16) == 0u) { g_mock.spec_rejects++; return; }
            } else if (mth == 0x1160u && cnt == 3u) { /* NV9097_SET_VERTEX_ATTRIBUTE_A(0..2) */
                for (unsigned k = 0u; k < 3u; ++k) {
                    if (((data[k] >> 27) & 7u) != 7u) { g_mock.spec_rejects++; return; } /* MUST be NUM_FLOAT(7)! */
                }
            } else if (mth == 0x12CCu && cnt == 1u) { /* NV9097_SET_DEPTH_TEST */
                nv_depth_en = (data[0] & 1u) != 0u;
            } else if (mth == 0x12E4u && cnt == 3u) { /* SET_BLEND_STATE_PER_TARGET, SET_DEPTH_WRITE, SET_ALPHA_TEST */
                nv_depth_wr = (data[1] & 1u) != 0u;
                nv_alpha_en = (data[2] & 1u) != 0u;
            } else if (mth == 0x130Cu && cnt == 3u) { /* SET_DEPTH_FUNC (0x130C), SET_ALPHA_REF (0x1310), SET_ALPHA_FUNC (0x1314) */
                if (nv_depth_en) {
                    const uint32_t dcmp = (data[0] & 7u) + 1u;
                    dt.wgpu_flags |= WGPU_TRIANGLE_DEPTH_TEST | (dcmp << WGPU_TRIANGLE_COMPARE_SHIFT);
                    if (!nv_depth_wr) dt.wgpu_flags |= WGPU_TRIANGLE_DEPTH_READ_ONLY;
                }
                if (nv_alpha_en) {
                    const uint32_t aref = f32_bits_to_scaled_u32(data[1], 255u) & 0xFFu;
                    const uint32_t acmp = (data[2] & 7u) + 1u;
                    dt.wgpu_flags |= WGPU_TRIANGLE_ALPHA_TEST | (acmp << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | (aref << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
                }
            } else if (mth == 0x1340u && cnt == 5u) { /* SET_BLEND_COLOR_OP/SRC/DST + ALPHA_OP/SRC */
                if (data[0] != 0x8006u || data[3] != 0x8006u) { g_mock.spec_rejects++; return; }
                nv_blend_src = data[1];
                nv_blend_dst = data[2];
            } else if (mth == 0x1358u && cnt == 1u) { /* SET_BLEND_ALPHA_DEST_COEFF */
                if (data[0] != nv_blend_dst) { g_mock.spec_rejects++; return; }
            } else if (mth == 0x1360u && cnt == 1u) { /* NV9097_SET_BLEND(0): strictly 0 or 1! */
                if (data[0] > 1u) { g_mock.spec_rejects++; return; }
                if (data[0] == 1u) {
                    if (nv_blend_src == 0x4306u && nv_blend_dst == 0x4000u) dt.wgpu_flags |= WGPU_TRIANGLE_BLEND_MULTIPLY;
                    else if (nv_blend_src == 0x4302u && nv_blend_dst == 0x4001u) dt.wgpu_flags |= WGPU_TRIANGLE_BLEND_ADDITIVE;
                    else if (nv_blend_src == 0x4302u && nv_blend_dst == 0x4303u) dt.tex_flags |= WGPU_TEXTURE_BLEND_ALPHA;
                    else { g_mock.spec_rejects++; return; }
                }
            } else if (mth == 0x133Cu || mth == 0x1140u || mth == 0x161Cu) {
                g_mock.spec_rejects++; return; /* Reject legacy/wrong cl9097 offsets! */
            } else if (mth == 0x0FE0u && cnt == 5u) {
                if (data[2] != 0x13u) { g_mock.spec_rejects++; return; }
                dt.depth_gva   = ((uint64_t)data[0] << 32) | data[1];
                dt.depth_pitch = data[4];
            } else if (mth == 0x1228u && cnt == 3u) { /* NV9097_SET_ZT_SIZE_A/B/C */
                if (data[0] == 0u || data[1] == 0u || data[2] != ((1u << 16) | 1u)) { g_mock.spec_rejects++; return; }
            } else if (mth == 0x1538u && cnt == 1u) { /* NV9097_SET_ZT_SELECT */
                if (data[0] > 1u || (nv_depth_en && data[0] != 1u) || (!nv_depth_en && data[0] != 0u)) {
                    g_mock.spec_rejects++; return;
                }
            } else if (mth == 0x155Cu && cnt == 3u) { /* NV9097_SET_TEX_SAMPLER_POOL_A/B/MAX -> TSC! */
                tsc_gva = data[2] ? (((uint64_t)data[0] << 32) | data[1]) : 0ull;
            } else if (mth == 0x1574u && cnt == 3u) { /* NV9097_SET_TEX_HEADER_POOL_A/B/MAX -> TIC! */
                tic_gva = data[2] ? (((uint64_t)data[0] << 32) | data[1]) : 0ull;
            } else if (mth == 0x121Cu && cnt == 1u) { /* SET_RT_CONTROL */
                if ((data[0] & 0xFu) == 1u) nv_rt_ctrl = true;
            } else if (mth == 0x0A00u && cnt == 3u) { /* SET_VIEWPORT_SCALE */
                if (data[0] != 0u && data[1] != 0u) nv_vp = true;
            } else if (mth == 0x1C00u && cnt == 1u) { /* SET_VERTEX_STREAM_A_FORMAT */
                if ((data[0] & (1u << 12)) != 0u && (data[0] & 0xFFFu) == 40u) nv_vtx_fmt = true;
            } else if (mth == 0x1608u && cnt == 2u) {
                if (nv_prof.arch >= BARE_GPU_NV_VOLTA) { g_mock.spec_rejects++; return; } /* Removed in Volta+ (clc397.h)! */
                pgm_gva = ((uint64_t)data[0] << 32) | data[1];
            } else if (mth == 0x2040u) { /* SET_PIPELINE_SHADER(1/VERTEX) */
                if (nv_prof.arch >= BARE_GPU_NV_VOLTA) {
                    if (cnt != 1u || (data[0] & 1u) == 0u || ((data[0] >> 4) & 0xFu) != 1u) { g_mock.spec_rejects++; return; }
                } else {
                    if (cnt != 2u || (data[0] & 1u) == 0u || ((data[0] >> 4) & 0xFu) != 1u || data[1] != 0x800u) { g_mock.spec_rejects++; return; }
                    nv_vs_enabled = true;
                }
            } else if (mth == 0x2054u && cnt == 2u) { /* Volta+ SET_PIPELINE_PROGRAM_ADDRESS_A/B(1/VS) */
                if (nv_prof.arch < BARE_GPU_NV_VOLTA) { g_mock.spec_rejects++; return; }
                const uint64_t vs_a = ((uint64_t)data[0] << 32) | data[1];
                if ((vs_a & 0xFFFull) == 0x800ull) nv_vs_enabled = true;
            } else if (mth == 0x2140u) { /* SET_PIPELINE_SHADER(5/PIXEL) */
                if (nv_prof.arch >= BARE_GPU_NV_VOLTA) {
                    if (cnt != 1u || (data[0] & 1u) == 0u || ((data[0] >> 4) & 0xFu) != 5u) { g_mock.spec_rejects++; return; }
                } else {
                    if (cnt != 2u || (data[0] & 1u) == 0u || ((data[0] >> 4) & 0xFu) != 5u || data[1] != 0u) { g_mock.spec_rejects++; return; }
                    nv_ps_enabled = true;
                }
            } else if (mth == 0x2154u && cnt == 2u) { /* Volta+ SET_PIPELINE_PROGRAM_ADDRESS_A/B(5/PS) */
                if (nv_prof.arch < BARE_GPU_NV_VOLTA) { g_mock.spec_rejects++; return; }
                pgm_gva = ((uint64_t)data[0] << 32) | data[1];
                if (pgm_gva != 0ull) nv_ps_enabled = true;
            } else if (mth == 0x1C04u && cnt == 2u) {
                vb_gva  = ((uint64_t)data[0] << 32) | data[1];
            } else if (mth == 0x1618u && cnt == 1u) {
                in_begin = true;
            } else if (mth == 0x0D74u && cnt == 2u) { /* DRAW_VERTEX_ARRAY: ZERO inline vertices + full 3D state! */
                if (!in_begin || !pgm_gva || !nv_vs_enabled || !nv_ps_enabled || !nv_rt_ctrl || !nv_vp || !nv_vtx_fmt ||
                    !vb_gva || data[1] != 3u) { g_mock.spec_rejects++; return; }
                const uint32_t *sh = (const uint32_t *)hw_mmu_walk(pgm_gva);
                if (!sh || (sh[0] == 0u && sh[1] == 0u)) { g_mock.spec_rejects++; return; }
                /* On Fermi..Pascal enforce 80B PS SPH v3 (+0x000) & 80B VS SPH v3 (+0x800);
                 * on Volta..Blackwell enforce 80B PS SPH v5 (+0x000) & 80B VS SPH v5 (+0x800) + real ALD.128/AST.128! */
                if (nv_prof.arch >= BARE_GPU_NV_FERMI) {
                    const uint32_t want_ver = (nv_prof.arch >= BARE_GPU_NV_VOLTA) ? 5u : 3u;
                    const uint32_t *vs_sh = sh + 512u;
                    if ((sh[0] & 0x1Fu) != 2u || ((sh[0] >> 5) & 0x1Fu) != want_ver ||
                        ((sh[0] >> 10) & 0xFu) != 5u || sh[18] != 0x0Fu ||
                        (vs_sh[0] & 0x1Fu) != 1u || ((vs_sh[0] >> 5) & 0x1Fu) != want_ver ||
                        ((vs_sh[0] >> 10) & 0xFu) != 1u) {
                        g_mock.spec_rejects++; return;
                    }
                    if (nv_prof.arch >= BARE_GPU_NV_VOLTA &&
                        ((vs_sh[20] & 0xFFFFu) != 0x7321u || (vs_sh[24] & 0xFFFFu) != 0x7322u ||
                         vs_sh[44] != 0x0000794Du)) {
                        g_mock.spec_rejects++; return;
                    }
                    if (nv_prof.arch == BARE_GPU_NV_FERMI &&
                        (vs_sh[21] != 0x04000080u || vs_sh[23] != 0x08000070u || vs_sh[32] != 0x00001DE7u)) {
                        g_mock.spec_rejects++; return;
                    }
                    if (nv_prof.arch == BARE_GPU_NV_KEPLER &&
                        ((vs_sh[23] >> 20) != 0x7ECu || (vs_sh[25] >> 20) != 0x7F0u)) {
                        g_mock.spec_rejects++; return;
                    }
                } else if (sh[512] != 0x10008000u || sh[524] != 0xF0000001u) {
                    g_mock.spec_rejects++; return;
                }
                if (tic_gva && tsc_gva) {
                    const uint32_t *tic = (const uint32_t *)hw_mmu_walk(tic_gva);
                    const uint32_t *tsc = (const uint32_t *)hw_mmu_walk(tsc_gva);
                    if (!tic || !tsc || tic[6] != 0u || tsc[2] != 0u) { g_mock.spec_rejects++; return; }
                    uint32_t csz = 0u;
                    if (nv_prof.arch >= BARE_GPU_NV_MAXWELL) {
                        /* P154: TIC v2 NVB097_TEXHEAD_PITCH (clb097tex.h) */
                        const uint32_t want_unorm4_v2 = (2u << 7) | (2u << 10) | (2u << 13) | (2u << 16);
                        if ((tic[0] & 0x7FF80u) != want_unorm4_v2 ||
                            ((tic[2] >> 21) & 7u) != 2u ||
                            ((tic[4] >> 23) & 0xFu) != 1u ||
                            (tic[5] & (1u << 31)) == 0u ||
                            (tic[1] & 31u) != 0u) {
                            g_mock.spec_rejects++; return;
                        }
                        csz = tic[0] & 0x7Fu;
                        dt.tex_gva   = ((uint64_t)(tic[2] & 0xFFFFu) << 32) | (tic[1] & ~31u);
                        dt.tex_pitch = (tic[3] & 0xFFFFu) << 5;
                        dt.tex_w     = (tic[4] & 0xFFFFu) + 1u;
                        dt.tex_h     = (tic[5] & 0xFFFFu) + 1u;
                    } else {
                        /* TIC v1 NV9097_TEXHEAD0..5 (cl9097tex.h) */
                        const uint32_t want_unorm4 = (2u << 6) | (2u << 9) | (2u << 12) | (2u << 15);
                        if ((tic[0] & 0x3FFC0u) != want_unorm4 ||
                            ((tic[2] >> 14) & 0xFu) != 1u ||
                            (tic[2] & ((1u << 18) | (1u << 31))) != ((1u << 18) | (1u << 31)) ||
                            (tic[4] & (1u << 31)) != 0u) {
                            g_mock.spec_rejects++; return;
                        }
                        csz = tic[0] & 0x3Fu;
                        dt.tex_gva   = ((uint64_t)(tic[2] & 0xFFu) << 32) | tic[1];
                        dt.tex_pitch = tic[3] & 0xFFFFFu;
                        dt.tex_w     = (tic[4] & 0x3FFFFFFFu) + 1u;
                        dt.tex_h     = (tic[5] & 0xFFFFu) + 1u;
                    }
                    if (csz != 0x08u && csz != 0x12u && csz != 0x14u && csz != 0x15u) { g_mock.spec_rejects++; return; }
                    dt.tex_bpp   = (csz == 0x08u) ? 4u : 2u;
                    dt.tex_flags = 0u;
                    if ((tsc[1] & 3u) == 2u) dt.tex_flags |= WGPU_TEXTURE_FILTER_LINEAR;
                    const uint32_t au = tsc[0] & 7u, av = (tsc[0] >> 3) & 7u;
                    if (au == 0u && av == 0u) dt.tex_flags |= WGPU_TEXTURE_REPEAT;
                    if (au == 1u) dt.tex_flags |= WGPU_TEXTURE_MIRROR_U;
                    if (av == 1u) dt.tex_flags |= WGPU_TEXTURE_MIRROR_V;
                    if (csz == 0x12u) dt.tex_flags |= WGPU_TEXTURE_ARGB4444 | WGPU_TEXTURE_SAMPLE_ALPHA | WGPU_TEXTURE_BLEND_ALPHA;
                    else if (csz == 0x14u) dt.tex_flags |= WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_SAMPLE_ALPHA | WGPU_TEXTURE_BLEND_ALPHA;
                } else dt.tex_gva = 0u;
                const uint32_t *vb = (const uint32_t *)hw_mmu_walk(vb_gva);
                if (!vb || !decode_ieee754_vbo(vb, &dt)) { g_mock.spec_rejects++; return; }
                execute_decoded_hw_tri(&dt);
            } else if (mth == 0x1614u && cnt == 1u && !is_tesla) { /* NV9097_END (0x1614 per cl9097.h) */
                in_begin = false;
            } else if (mth == 0x15E0u) {
                if (is_tesla && cnt == 1u) { in_begin = false; } /* NV50_3D_VERTEX_END_GL (0x15E0 per nv50_3d.xml.h) */
                else { g_mock.spec_rejects++; return; }          /* Reject invented 0x15E0 on Fermi+! */
            } else if (mth == 0x1B00u && cnt == 4u) {
                /* cl9097.h: MUST be OPERATION_RELEASE(0)|AFTER_WRITES(1<<4)|ALL(0xF<<12)|ONE_WORD(1<<28) = 0x1000F010u */
                if (data[3] != 0x1000F010u) { g_mock.spec_rejects++; return; }
                sem = ((uint64_t)data[0] << 32) | data[1];
                write_fence_gva(sem, data[2]);
            }
        }
        idx += 1u + cnt;
    }
    g_mock.nv_gp_get = g_mock.nv_gp_put;
}

static uint32_t mock_get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t mock_get64(const uint8_t *p) {
    return (uint64_t)mock_get32(p) | ((uint64_t)mock_get32(p + 4u) << 32);
}
static void mock_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t mock_gsp_csum(const uint8_t *p, size_t len) {
    uint32_t c = 0u;
    for (size_t i = 0u; i < len; ++i) c ^= (uint32_t)p[i] << ((i & 3u) * 8u);
    return c;
}
static uint8_t *mock_gsp_shared_page(uint32_t page_idx) {
    if (!g_mock.nv_gsp_shared_pte0_dma || page_idx >= 129u) return NULL;
    const uint8_t *pte_pg = (const uint8_t *)bus_phys_to_host(g_mock.nv_gsp_shared_pte0_dma);
    if (!pte_pg) return NULL;
    const uint64_t pdma = mock_get64(pte_pg + (size_t)page_idx * 8u);
    return (uint8_t *)bus_phys_to_host(pdma);
}
static void mock_gsp_push_msgq_now(const uint8_t elem[4096]) {
    uint8_t *msg_hdr = mock_gsp_shared_page(65u); /* +0x41000 */
    if (!msg_hdr) return;
    const uint32_t w = mock_get32(msg_hdr + 16u);
    if (w >= 63u) return;
    uint8_t *slot = mock_gsp_shared_page(66u + w);
    if (!slot) return;
    memcpy(slot, elem, 4096u);
    mock_put32(msg_hdr + 16u, (w + 1u) % 63u);
}
static void mock_gsp_post_event(uint32_t fn, uint32_t result) {
    uint8_t ev[4096]; zero_mem(ev, sizeof(ev));
    mock_put32(ev + 40u, 1u);
    mock_put32(ev + 48u, 0x03000000u);
    mock_put32(ev + 52u, 0x43505256u);
    mock_put32(ev + 56u, 32u);
    mock_put32(ev + 60u, fn);
    mock_put32(ev + 64u, result);
    mock_put32(ev + 68u, 0u);
    mock_put32(ev + 32u, mock_gsp_csum(ev, 80u));
    mock_gsp_push_msgq_now(ev);
}
static bool mock_gsp_has_handle(uint32_t h, uint32_t *out_cls) {
    for (uint32_t i = 0u; i < g_mock.nv_gsp_handle_cnt; ++i) {
        if (g_mock.nv_gsp_handles[i] == h) {
            if (out_cls) *out_cls = g_mock.nv_gsp_handle_classes[i];
            return true;
        }
    }
    return false;
}
static void mock_gsp_handle_add(uint32_t h, uint32_t cls) {
    if (g_mock.nv_gsp_handle_cnt < 16u) {
        g_mock.nv_gsp_handles[g_mock.nv_gsp_handle_cnt] = h;
        g_mock.nv_gsp_handle_classes[g_mock.nv_gsp_handle_cnt] = cls;
        g_mock.nv_gsp_handle_cnt++;
    }
}
static bool mock_gsp_handle_del(uint32_t h) {
    for (uint32_t i = 0u; i < g_mock.nv_gsp_handle_cnt; ++i) {
        if (g_mock.nv_gsp_handles[i] == h) {
            for (uint32_t j = i; j + 1u < g_mock.nv_gsp_handle_cnt; ++j) {
                g_mock.nv_gsp_handles[j] = g_mock.nv_gsp_handles[j + 1u];
                g_mock.nv_gsp_handle_classes[j] = g_mock.nv_gsp_handle_classes[j + 1u];
            }
            g_mock.nv_gsp_handle_cnt--;
            return true;
        }
    }
    return false;
}

static uint64_t mock_get64(const uint8_t *p);
static void mock_put32(uint8_t *p, uint32_t v);

static uint8_t g_nv_vram_wpr[0x80000]; /* Persistent GPU VRAM/INST WPR backing written via BAR0 PRAMIN (0x1700/0x700000) */

static void mock_sec2_post_msg(const uint8_t *msg, uint32_t bytes)
{
    const uint32_t qbase = 0x01000200u, qsz = 0x200u;
    uint32_t head = g_mock.nv_sec2_msgq_head;
    if (head < qbase || head + bytes > qbase + qsz)
        head = qbase;
    const uint32_t off = head - 0x01000000u;
    if (off + bytes <= sizeof(g_mock.nv_sec2_emem)) {
        for (uint32_t i = 0u; i < bytes; ++i)
            g_mock.nv_sec2_emem[off + i] = msg[i];
        g_mock.nv_sec2_msgq_head = head + bytes;
    }
}

static void mock_sec2_process_cmdq(uint32_t new_head)
{
    const uint32_t qbase = 0x01000100u, qsz = 0x100u;
    const uint32_t old_tail = g_mock.nv_sec2_cmdq_tail;
    g_mock.nv_sec2_cmdq_head = new_head;
    g_mock.nv_sec2_cmdq_tail = new_head;
    if (!g_mock.nv_sec2_rtos_running || old_tail < qbase || old_tail + 4u > qbase + qsz)
        return;
    const uint8_t *cmd = g_mock.nv_sec2_emem + (old_tail - 0x01000000u);
    const uint8_t unit_id = cmd[0];
    const uint8_t size    = cmd[1];
    const uint8_t cflags  = cmd[2];
    const uint8_t seq_id  = cmd[3];
    if (g_mock.nv_sec2_drop_reply)
        return;
    if (cflags != 3u) /* Must set CMD_FLAGS_STATUS | CMD_FLAGS_INTR = 3 (falcon614-cmdq.c:142) */
        g_mock.spec_rejects++;
    if (unit_id == 0x08u && size == 16u && cmd[4] == 0x00u) { /* NV_SEC2_UNIT_ACR / BOOTSTRAP_FALCON */
        const uint32_t flags = mock_get32(cmd + 8u);
        const uint32_t fid   = mock_get32(cmd + 12u);
        uint32_t err = g_mock.nv_sec2_fail_bootstrap ? 1u : 0u;
        if (flags != 0u || (fid != 2u && fid != 3u)) {
            g_mock.spec_rejects++;
            err = 2u;
        }
        if (err == 0u)
            g_mock.nv_sec2_bootstrapped_mask |= (1u << fid);
        uint8_t rep[16];
        zero_mem(rep, sizeof(rep));
        rep[0] = 0x08u; rep[1] = 16u; rep[3] = seq_id; rep[4] = 0x00u;
        mock_put32(rep + 8u, err);
        mock_put32(rep + 12u, fid);
        mock_sec2_post_msg(rep, sizeof(rep));
    } else if (unit_id == 0x06u && size == 4u) { /* Exact 4-byte NV_SEC2_UNIT_UNLOAD (sec2614-base.c:46-49) */
        g_mock.nv_sec2_unloaded = true;
        g_mock.nv_sec2_rtos_running = false;
        g_mock.nv_sec_cpuctl = 0x10u; /* HALTED (sec2614-base.c:61) */
        uint8_t rep[4];
        rep[0] = 0x06u; rep[1] = 4u; rep[2] = 0u; rep[3] = seq_id;
        mock_sec2_post_msg(rep, sizeof(rep));
    } else {
        g_mock.spec_rejects++;
    }
}

/* Independent P230c v2 NVIDIA HS ACR / VRAM WPR1 / SEC2 RTOS hardware verifier for PMU (v0) & SEC2 (v1):
 *   - Verifies Falcon BIND_CTX (0x054) matches active GPU instance block & walks ALL HS code+DMEM pages
 *     through REAL GPU page tables via hw_mmu_walk() (ctx_dma == 0 == FALCON_DMAIDX_VIRT)!
 *   - Reads WPR image from persistent GPU VRAM (g_nv_vram_wpr written via BAR0 PRAMIN 0x1700/0x700000).
 *   - Validates flcn_bl_dmem_desc_v1/v2 for FECS (fid=2), GPCCS (fid=3, FORCE_PRIV_LOAD=8), and on v1
 *     LS SEC2 RTOS (fid=7, lazy=0; FECS/GPCCS lazy=1), then posts SEC2 INIT message!
 *   - Handles PMU HS ACR unload (unlocks WPR1 & increments nv_acr_unload_count). */
static void mock_nv_acr_exec(bool is_v1)
{
    uint32_t *cpuctl = is_v1 ? &g_mock.nv_sec_cpuctl : &g_mock.nv_pmu_cpuctl;
    uint32_t *mbox0  = is_v1 ? &g_mock.nv_sec_mbox0  : &g_mock.nv_pmu_mbox0;
    const uint32_t bootvec   = is_v1 ? g_mock.nv_sec_bootvec : g_mock.nv_pmu_bootvec;
    const uint32_t bind_inst = is_v1 ? g_mock.nv_sec_bind_inst : g_mock.nv_pmu_bind_inst;
    const uint32_t imem_dw   = is_v1 ? g_mock.nv_sec_imem_nonsec_dw : g_mock.nv_pmu_imem_dw;
    const uint32_t imem_tg   = is_v1 ? g_mock.nv_sec_imem_tags : g_mock.nv_pmu_imem_tags;
    const uint8_t *dmem      = is_v1 ? g_mock.nv_sec_dmem : g_mock.nv_pmu_dmem;

    if (g_mock.nv_acr_hang)
        return; /* Leave HALTED bit 4 cleared -> driver must time out & fail closed! */

    /* 1. Verify acr/bl.bin loaded at physical IMEM (code_limit - boot_size) from HWCFG (0x108 -> 0x4000 = 16 KiB)
     *    AND Falcon completed full 5->0 instance bind handshake (gm200_flcn_fw_load) AND initial sentinel == 0xCAFEBEEF! */
    const uint32_t bind_phase = is_v1 ? g_mock.nv_sec_bind_phase : g_mock.nv_pmu_bind_phase;
    const uint32_t imem_start = is_v1 ? g_mock.nv_sec_imem_start : g_mock.nv_pmu_imem_start;
    if (bootvec == 0u || (bootvec & 0xFFu) != 0u || imem_dw < 64u || imem_tg == 0u ||
        imem_start + imem_dw * 4u != 0x4000u || *mbox0 != 0xCAFEBEEFu ||
        bind_phase != 2u || bind_inst == 0u || bind_inst != g_mock.nv_bar2_block) {
        g_mock.spec_rejects++;
        *mbox0 = 0x11u; *cpuctl = 0x10u; return;
    }
    /* 2. Parse flcn_bl_dmem_desc_v1/v2 in HS Falcon DMEM[0..] & walk ALL pages via GPU MMU (ctx_dma=FALCON_DMAIDX_VIRT=1)! */
    const uint32_t ctx_dma  = mock_get32(dmem + 32u);
    const uint64_t code_va  = mock_get64(dmem + 36u);
    const uint32_t nsec_sz  = mock_get32(dmem + 48u);
    const uint32_t sec_sz   = mock_get32(dmem + 56u);
    const uint64_t data_va  = mock_get64(dmem + 64u);
    const uint32_t data_sz  = mock_get32(dmem + 72u);
    if (ctx_dma != 1u || nsec_sz == 0u || sec_sz == 0u || data_sz == 0u) {
        g_mock.spec_rejects++;
        *mbox0 = 0x12u; *cpuctl = 0x10u; return;
    }
    const uint8_t *hs_code = (const uint8_t *)hw_mmu_walk(code_va);
    const uint8_t *hs_dmem = (const uint8_t *)hw_mmu_walk(data_va);
    if (!hs_code || !hs_dmem) {
        g_mock.spec_rejects++;
        *mbox0 = 0x12u; *cpuctl = 0x10u; return;
    }
    for (uint32_t off = 0u; off < nsec_sz + sec_sz; off += 4096u) {
        if (!hw_mmu_walk(code_va + off)) {
            g_mock.spec_rejects++;
            *mbox0 = 0x12u; *cpuctl = 0x10u; return;
        }
    }
    for (uint32_t off = 0u; off < data_sz; off += 4096u) {
        if (!hw_mmu_walk(data_va + off)) {
            g_mock.spec_rejects++;
            *mbox0 = 0x12u; *cpuctl = 0x10u; return;
        }
    }

    /* 2b. PMU HS ACR unload when ACR is already authenticated (acr614-base.c:75-86 & gp102_acr_unload_fwif: mbox0_ok=0x1D on v1, 0 on v0)! */
    if (!is_v1 && g_mock.nv_acr_authenticated) {
        if (g_mock.nv_acr_fail_mbox) {
            *mbox0 = 0x15u; /* Simulated HS ACR unload error; WPR1 remains locked! */
            *cpuctl = 0x10u;
            return;
        }
        const bool was_v1 = g_mock.nv_acr_is_v1_session;
        g_mock.nv_wpr1_start = 0ull;
        g_mock.nv_wpr1_limit = 0ull;
        g_mock.nv_acr_authenticated = false;
        g_mock.nv_sec2_rtos_running = false;
        g_mock.nv_sec2_bootstrapped_mask = 0u;
        g_mock.nv_acr_unload_count++;
        *mbox0 = was_v1 ? 0x1Du : 0u; /* acr614-gp102.c:192 mbox0_ok = 0x1d on v1, 0 on v0! */
        *cpuctl = 0x10u;
        return;
    }

    /* 3. Verify flcn_acr_desc (v0) or flcn_acr_desc_v1 (v1) inside GPU-MMU-mapped HS DMEM */
    if (data_sz < (is_v1 ? 0x260u : 0x240u)) {
        g_mock.spec_rejects++;
        *mbox0 = 0x12u; *cpuctl = 0x10u; return;
    }
    const uint32_t desc_off = is_v1 ? 0x210u : 0x200u;
    const uint32_t wpr_rid  = mock_get32(hs_dmem + desc_off + 0u);
    const uint32_t no_regs  = mock_get32(hs_dmem + desc_off + 12u);
    const uint64_t wpr_lo   = (uint64_t)mock_get32(hs_dmem + desc_off + 16u) << 8;
    const uint64_t wpr_hi   = (uint64_t)mock_get32(hs_dmem + desc_off + 20u) << 8;
    const uint32_t reg_id   = mock_get32(hs_dmem + desc_off + 24u);
    const uint32_t rmask    = mock_get32(hs_dmem + desc_off + 28u);
    const uint32_t wmask    = mock_get32(hs_dmem + desc_off + 32u);
    const uint32_t cmask    = mock_get32(hs_dmem + desc_off + 36u);
    const uint64_t sh_lo    = is_v1 ? ((uint64_t)mock_get32(hs_dmem + desc_off + 40u) << 8) : wpr_lo;
    if (wpr_rid != 1u || no_regs != 2u || reg_id != 1u || rmask != 0xFu || wmask != 0xCu || cmask != 0x2u ||
        wpr_lo == 0ull || (wpr_lo & 0x3FFFFull) != 0ull || wpr_hi != wpr_lo + 0x40000ull ||
        (is_v1 && (sh_lo == 0ull || (sh_lo & 0x3FFFFull) != 0ull || sh_lo == wpr_lo))) {
        g_mock.spec_rejects++;
        *mbox0 = 0x13u; *cpuctl = 0x10u; return;
    }
    /* 4. Read WPR image from persistent GPU VRAM/INST (g_nv_vram_wpr written via BAR0 PRAMIN)! */
    if (g_mock.nv_vram_wpr_base == 0ull || sh_lo < g_mock.nv_vram_wpr_base ||
        (sh_lo - g_mock.nv_vram_wpr_base) + 0x40000ull > sizeof(g_nv_vram_wpr)) {
        g_mock.spec_rejects++;
        *mbox0 = 0x14u; *cpuctl = 0x10u; return;
    }
    const uint8_t *wpr = g_nv_vram_wpr + (sh_lo - g_mock.nv_vram_wpr_base);
    const uint32_t wh_sz  = is_v1 ? 24u : 20u;
    const uint32_t sig_sz = is_v1 ? 192u : 76u;
    const uint32_t want_owner = is_v1 ? 7u : 0u;
    unsigned seen_mask = 0u;
    for (unsigned idx = 0u; idx < 11u; ++idx) {
        const uint8_t *wh = wpr + (size_t)idx * wh_sz;
        const uint32_t fid = mock_get32(wh + 0u);
        if (fid == 0xFFFFFFFFu) break;
        const uint32_t lsb_off = mock_get32(wh + 4u);
        const uint32_t owner   = mock_get32(wh + 8u);
        const uint32_t lazy    = mock_get32(wh + 12u);
        const uint32_t status  = mock_get32(wh + (is_v1 ? 20u : 16u));
        const bool ok_fid = (fid == 2u || fid == 3u || (is_v1 && fid == 7u));
        const uint32_t want_lazy = (is_v1 && fid != 7u) ? 1u : 0u;
        if (!ok_fid || owner != want_owner || lazy != want_lazy || status != 1u ||
            lsb_off + sig_sz + 48u > 0x40000u) {
            g_mock.spec_rejects++;
            *mbox0 = 0x16u; *cpuctl = 0x10u; return;
        }
        const uint8_t *lh = wpr + lsb_off;
        bool any_key = false;
        for (unsigned kb = 0u; kb < 32u; ++kb) if (lh[kb] != 0u) any_key = true;
        if (!any_key || mock_get32(lh + 64u) == 0u || mock_get32(lh + 72u) != fid) {
            g_mock.spec_rejects++;
            *mbox0 = 0x17u; *cpuctl = 0x10u; return;
        }
        const uint8_t *tl = lh + sig_sz;
        const uint32_t uc_off = mock_get32(tl + 0u);
        const uint32_t uc_sz  = mock_get32(tl + 4u);
        const uint32_t dt_sz  = mock_get32(tl + 8u);
        const uint32_t bl_csz = mock_get32(tl + 12u);
        const uint32_t bl_im  = mock_get32(tl + 16u);
        const uint32_t bld_o  = mock_get32(tl + 20u);
        const uint32_t ac_off = mock_get32(tl + 28u);
        const uint32_t ac_sz  = mock_get32(tl + 32u);
        const uint32_t ad_off = mock_get32(tl + 36u);
        const uint32_t ad_sz  = mock_get32(tl + 40u);
        const uint32_t lflags = mock_get32(tl + 44u);
        if (bl_csz == 0u || bl_im == 0u || uc_sz <= bl_csz || dt_sz == 0u ||
            uc_off + uc_sz + dt_sz > 0x40000u || bld_o + 84u > 0x40000u) {
            g_mock.spec_rejects++;
            *mbox0 = 0x18u; *cpuctl = 0x10u; return;
        }
        if (fid == 3u && (lflags & 8u) == 0u) { /* GPCCS MUST set NVKM_ACR_LSF_FORCE_PRIV_LOAD (8) */
            g_mock.spec_rejects++;
            *mbox0 = 0x18u; *cpuctl = 0x10u; return;
        }
        const uint8_t *bd = wpr + bld_o;
        const uint64_t bd_code = mock_get64(bd + 36u);
        const uint64_t bd_data = mock_get64(bd + 64u);
        const uint32_t bd_csz  = mock_get32(bd + 48u);
        const uint32_t bd_dsz  = mock_get32(bd + 72u);
        const uint32_t want_dmaidx = (fid == 7u) ? 6u : 0u; /* SEC2=6 (FALCON_SEC2_DMAIDX_UCODE), FECS/GPCCS=0 (FALCON_DMAIDX_UCODE) */
        if (mock_get32(bd + 32u) != want_dmaidx || bd_csz != ac_sz || bd_dsz != ad_sz ||
            bd_data != wpr_lo + (uint64_t)uc_off + (uint64_t)ad_off) {
            g_mock.spec_rejects++;
            *mbox0 = 0x19u; *cpuctl = 0x10u; return;
        }
        if (fid == 7u) {
            if (bd_code + (uint64_t)mock_get32(bd + 44u) != wpr_lo + (uint64_t)uc_off + (uint64_t)ac_off ||
                mock_get32(bd + 76u) != 1u || mock_get32(bd + 80u) != 0x01000000u) {
                g_mock.spec_rejects++;
                *mbox0 = 0x19u; *cpuctl = 0x10u; return;
            }
        } else if (bd_code != wpr_lo + (uint64_t)uc_off + (uint64_t)ac_off) {
            g_mock.spec_rejects++;
            *mbox0 = 0x19u; *cpuctl = 0x10u; return;
        }
        seen_mask |= (1u << fid);
    }
    const unsigned want_seen = is_v1 ? ((1u << 2) | (1u << 3) | (1u << 7)) : ((1u << 2) | (1u << 3));
    if (seen_mask != want_seen) {
        g_mock.spec_rejects++;
        *mbox0 = 0x1Au; *cpuctl = 0x10u; return;
    }
    if (g_mock.nv_acr_fail_mbox) {
        *mbox0 = 0x15u; /* Simulated HS signature/auth error */
        *cpuctl = 0x10u;
        return;
    }
    *mbox0 = 0u;
    *cpuctl = 0x10u; /* HALTED */
    g_mock.nv_acr_boot_count++;
    if (!g_mock.nv_acr_no_wpr_lock) {
        g_mock.nv_wpr1_start = wpr_lo;
        g_mock.nv_wpr1_limit = wpr_hi;
        g_mock.nv_acr_authenticated = true;
        g_mock.nv_acr_is_v1_session = is_v1;
        if (is_v1 && g_mock.device == 0x1b80u)
            *cpuctl |= 0x40u;
    }
}

/* Genuine LS SEC2 RTOS start on explicit STARTCPU (0x084100=2) AFTER HS ACR locked WPR1 (sec2614-base.c:91)! */
static void mock_sec2_rtos_start(void)
{
    g_mock.nv_sec2_rtos_running = true;
    g_mock.nv_sec2_unloaded = false;
    g_mock.nv_sec2_bootstrapped_mask = 0u;
    g_mock.nv_sec2_cmdq_head = 0x01000100u;
    g_mock.nv_sec2_cmdq_tail = 0x01000100u;
    g_mock.nv_sec2_msgq_head = 0x01000200u;
    g_mock.nv_sec2_msgq_tail = 0x01000200u;
    uint8_t init_msg[32]; /* Exact sizeof(struct nv_sec2_init_msg) == 32 B (nvfw614-sec2.h) */
    zero_mem(init_msg, sizeof(init_msg));
    init_msg[0] = 0x01u; /* NV_SEC2_UNIT_INIT */
    init_msg[1] = 32u;
    init_msg[4] = 0x00u; /* NV_SEC2_INIT_MSG_INIT */
    init_msg[5] = 2u;    /* num_queues */
    /* queue_info[0]: CMDQ (index 0, id 0) */
    mock_put32(init_msg + 8u, 0x01000100u);
    init_msg[12] = 0x00u; init_msg[13] = 0x01u; /* size = 256 */
    init_msg[14] = 0u; init_msg[15] = 0u;       /* index=0, id=CMDQ */
    /* queue_info[1]: MSGQ (index 0, id 1) */
    mock_put32(init_msg + 16u, 0x01000200u);
    init_msg[20] = 0x00u; init_msg[21] = 0x02u; /* size = 512 */
    init_msg[22] = 0u; init_msg[23] = 1u;       /* index=0, id=MSGQ */
    mock_sec2_post_msg(init_msg, sizeof(init_msg));
}

/* Validate 256-byte R570.144 GspFwWprMeta, 3-level Radix3 walk, LibOS args, RMARGS, 129 PTEs & boot! */
static void mock_gsp_boot_sec2(void) {
    const uint64_t wpr_dma = ((uint64_t)g_mock.nv_sec_wpr_hi << 32) | g_mock.nv_sec_wpr_lo;
    const uint64_t libos_dma = ((uint64_t)g_mock.nv_gsp_libos_hi << 32) | g_mock.nv_gsp_libos_lo;
    const uint64_t *wpr = (const uint64_t *)bus_phys_to_host(wpr_dma);
    const uint8_t *libos = (const uint8_t *)bus_phys_to_host(libos_dma);
    if (!wpr || !libos || wpr[0] != 0xDC3AAE21371A60B3ull || (wpr[1] != 1ull && wpr[1] != 2ull)) {
        g_mock.spec_rejects++; return;
    }
    /* Validate SEC2 HS IMEM (nonsecure + secure) + DMEM upload before CPUCTL=STARTCPU (non-Blackwell FMC). */
    if (g_mock.device < 0x2900u) {
        if (!g_mock.nv_sec_bootvec_set || g_mock.nv_sec_imem_nonsec_dw < 64u ||
            g_mock.nv_sec_imem_sec_dw < 64u || g_mock.nv_sec_imem_tags < 2u ||
            g_mock.nv_sec_dmem_dw < 64u) {
            g_mock.spec_rejects++; return;
        }
    }
    /* Validate 3-level Radix3 page table root at wpr[2] -> lvl1 -> lvl2 -> ELF page 0, plus signature at wpr[9..10] */
    const uint64_t *lvl0 = (const uint64_t *)bus_phys_to_host(wpr[2]);
    const uint64_t *lvl1 = lvl0 ? (const uint64_t *)bus_phys_to_host(lvl0[0]) : NULL;
    const uint64_t *lvl2 = lvl1 ? (const uint64_t *)bus_phys_to_host(lvl1[0]) : NULL;
    const uint8_t  *elf0 = lvl2 ? (const uint8_t  *)bus_phys_to_host(lvl2[0]) : NULL;
    const uint8_t  *sig  = (const uint8_t *)bus_phys_to_host(wpr[9]);
    const uint8_t  *boot = (const uint8_t *)bus_phys_to_host(wpr[4]);
    if (!elf0 || !sig || !boot || wpr[3] == 0ull || wpr[4] == 0ull || (wpr[4] & 0xFFFull) != 0ull ||
        wpr[5] == 0ull || wpr[10] == 0ull || wpr[10] > 4096ull) {
        g_mock.spec_rejects++; return;
    }
    if (wpr[1] == 1ull && (wpr[6] != 0ull || wpr[7] != 0ull || wpr[8] != 0ull)) {
        g_mock.spec_rejects++; return;
    }
    if (wpr[1] == 2ull && (wpr[6] > wpr[5] || wpr[7] > wpr[5] || wpr[8] > wpr[5])) {
        g_mock.spec_rejects++; return;
    }
    g_mock.nv_gsp_wpr_img_sz = wpr[3];
    g_mock.nv_gsp_wpr_bt_sz = wpr[5];
    g_mock.nv_gsp_wpr_code_off = wpr[6];
    g_mock.nv_gsp_wpr_data_off = wpr[7];
    g_mock.nv_gsp_wpr_manifest_off = wpr[8];
    /* Validate monotonic VRAM carveout hierarchy in GspFwWprMeta[11..24]! */
    if (!(wpr[11] > 0ull && wpr[11] == wpr[12] && wpr[13] == (1ull << 20) &&
          wpr[14] >= wpr[12] + wpr[13] && wpr[15] >= wpr[14] && wpr[16] > 0ull &&
          wpr[17] >= wpr[15] + wpr[16] && wpr[18] > wpr[17] && wpr[19] > wpr[18] &&
          wpr[20] == (1ull << 20) && wpr[21] >= wpr[19] + wpr[20] &&
          wpr[23] >= wpr[21] && wpr[22] == wpr[23] + wpr[24])) {
        g_mock.spec_rejects++; return;
    }
    /* Validate LibOS init args (LOGINIT, LOGINTR, LOGRM, RMARGS) & MESSAGE_QUEUE_INIT_ARGUMENTS */
    uint64_t rmargs_dma = 0ull;
    unsigned valid_regions = 0u;
    for (unsigned r = 0u; r < 4u; ++r) {
        const uint8_t *e = libos + (size_t)r * 32u;
        const uint64_t id = mock_get64(e);
        const uint64_t pa = mock_get64(e + 8u);
        const uint64_t sz = mock_get64(e + 16u);
        if (id && pa && sz && e[24] == 1u && e[25] == 1u) {
            valid_regions++;
            if (r == 3u && sz == 4096ull) rmargs_dma = pa;
        }
    }
    const uint8_t *rmargs = (const uint8_t *)bus_phys_to_host(rmargs_dma);
    if (valid_regions != 4u || !rmargs || mock_get32(rmargs + 8u) != 129u ||
        mock_get64(rmargs + 16u) != 0x1000ull || mock_get64(rmargs + 24u) != 0x41000ull || rmargs[48] != 1u) {
        g_mock.spec_rejects++; return;
    }
    g_mock.nv_gsp_shared_pte0_dma = mock_get64(rmargs + 0u);
    uint8_t *cmd_hdr = mock_gsp_shared_page(1u);
    uint8_t *msg_hdr = mock_gsp_shared_page(65u);
    if (!cmd_hdr || !msg_hdr || mock_get32(cmd_hdr + 4u) != 0x40000u || mock_get32(cmd_hdr + 8u) != 4096u ||
        mock_get32(cmd_hdr + 12u) != 63u || mock_get32(cmd_hdr + 20u) != 1u) {
        g_mock.spec_rejects++; return;
    }
    /* Consume and strictly validate pre-queued SET_SYSTEM_INFO (72, 928B) & SET_REGISTRY (73, >=8B) in order! */
    uint32_t cw = mock_get32(cmd_hdr + 16u);
    uint32_t cr = mock_get32(msg_hdr + 32u);
    if (g_mock.nv_gsp_boot_mutate != 0u && ((cw + 63u - cr) % 63u) == 2u) {
        uint8_t *s0 = mock_gsp_shared_page(2u + cr);
        uint8_t *s1 = mock_gsp_shared_page(2u + ((cr + 1u) % 63u));
        if (s0 && s1) {
            if (g_mock.nv_gsp_boot_mutate == 1u) {
                mock_put32(s0 + 56u, 32u + 64u); /* truncated GspSystemInfo */
            } else if (g_mock.nv_gsp_boot_mutate == 2u) {
                mock_put32(s0 + 80u + 88u, 0x0001u); /* bogus PCIDeviceID */
            } else if (g_mock.nv_gsp_boot_mutate == 3u) {
                const uint64_t bad_b1 = g_mock.pci_bar1 + 0x100ull;
                mock_put32(s0 + 80u + 8u, (uint32_t)bad_b1);
                mock_put32(s0 + 80u + 12u, (uint32_t)(bad_b1 >> 32)); /* unaligned BAR1 */
            } else if (g_mock.nv_gsp_boot_mutate == 4u) {
                mock_put32(s1 + 80u + 0u, 0u); /* invalid registry size */
            } else if (g_mock.nv_gsp_boot_mutate == 5u) {
                /* Swap fn=72 and fn=73 order while keeping valid checksums */
                uint8_t tmp_pg[4096];
                memcpy(tmp_pg, s0, 4096u);
                memcpy(s0, s1, 4096u);
                memcpy(s1, tmp_pg, 4096u);
            } else if (g_mock.nv_gsp_boot_mutate == 6u) {
                s0[80u] ^= 0xFFu; /* bad checksum */
            }
            if (g_mock.nv_gsp_boot_mutate <= 5u) {
                /* Recompute valid GSP XOR checksum so validator MUST catch semantic/order/length bugs! */
                mock_put32(s0 + 4u, 0u);
                mock_put32(s0 + 4u, mock_gsp_csum(s0, 4096u));
                mock_put32(s1 + 4u, 0u);
                mock_put32(s1 + 4u, mock_gsp_csum(s1, 4096u));
            }
        }
    }
    const uint64_t exp_bdf = (((uint64_t)((g_mock_pci_addr >> 16) & 0xFFu)) << 8) |
                             (((uint64_t)((g_mock_pci_addr >> 11) & 0x1Fu)) << 3) |
                             ((uint64_t)((g_mock_pci_addr >> 8) & 0x7u));
    const uint32_t exp_pci_id = ((uint32_t)g_mock.device << 16) | (uint32_t)g_mock.vendor;
    const uint8_t  exp_primary = (g_mock.pci_class == 0x0300u) ? 1u : 0u;
    unsigned pre_ok = 0u;
    while (cr != cw && pre_ok < 4u) {
        const uint8_t *slot = mock_gsp_shared_page(2u + cr);
        if (!slot || mock_get32(slot + 48u) != 0x03000000u || mock_get32(slot + 52u) != 0x43505256u ||
            mock_get32(slot + 40u) != 1u || mock_gsp_csum(slot, 4096u) != 0u) {
            g_mock.spec_rejects++; return;
        }
        const uint32_t rpc_len = mock_get32(slot + 56u);
        const uint32_t fn = mock_get32(slot + 60u);
        if (rpc_len < 32u || rpc_len > 4096u - 48u) { g_mock.spec_rejects++; return; }
        const uint32_t plen = rpc_len - 32u;
        const uint8_t *pay = slot + 80u;
        if (pre_ok == 0u) {
            if (fn != 72u || plen != 928u) { g_mock.spec_rejects++; return; }
            const uint64_t b0 = mock_get64(pay + 0u);
            const uint64_t b1 = mock_get64(pay + 8u);
            const uint64_t b2 = mock_get64(pay + 16u);
            if (b0 != g_mock.pci_bar0 || b1 != g_mock.pci_bar1 || b2 != g_mock.pci_bar2 ||
                (b0 & 0xFFFFFFull) != 0ull || (b1 & 0xFFFull) != 0ull || (b2 & 0xFFFull) != 0ull ||
                mock_get64(pay + 32u) != exp_bdf || mock_get64(pay + 72u) == 0ull ||
                mock_get32(pay + 80u) != 0x88000u || mock_get32(pay + 84u) != 0x1000u ||
                mock_get32(pay + 88u) != exp_pci_id || mock_get32(pay + 92u) != g_mock.pci_subsys ||
                mock_get32(pay + 96u) != (uint32_t)g_mock.pci_rev || pay[896u] != exp_primary) {
                g_mock.spec_rejects++; return;
            }
        } else if (pre_ok == 1u) {
            if (fn != 73u || plen < 8u) { g_mock.spec_rejects++; return; }
            const uint32_t rsz = mock_get32(pay + 0u);
            const uint32_t rcnt = mock_get32(pay + 4u);
            if (rsz != plen || rcnt == 0u || rcnt > (plen - 8u) / 16u) { g_mock.spec_rejects++; return; }
            const uint32_t str_base = 8u + rcnt * 16u;
            for (uint32_t ei = 0u; ei < rcnt; ++ei) {
                const uint8_t *ent = pay + 8u + (size_t)ei * 16u;
                const uint32_t noff = mock_get32(ent + 0u);
                const uint32_t rtype = mock_get32(ent + 4u);
                const uint32_t rlen = mock_get32(ent + 12u);
                if (noff < str_base || noff >= plen || rtype != 1u || rlen != 4u || pay[noff] == 0u) {
                    g_mock.spec_rejects++; return;
                }
                bool nul = false;
                for (uint32_t k = noff; k < plen; ++k) {
                    if (pay[k] == 0u) { nul = true; break; }
                }
                if (!nul) { g_mock.spec_rejects++; return; }
            }
        } else {
            g_mock.spec_rejects++; return;
        }
        cr = (cr + 1u) % 63u;
        pre_ok++;
    }
    if (pre_ok != 2u) { g_mock.spec_rejects++; return; }
    mock_put32(msg_hdr + 32u, cr);
    g_mock.nv_gsp_prequeued_cmds = pre_ok;
    g_mock.nv_gsp_last_wpr_rev = wpr[1];
    g_mock.nv_gsp_handle_cnt = 0u;
    g_mock.nv_gsp_ready = true;
    g_mock.nv_gsp_riscv_active = true;
    if (g_mock.nv_gsp_corrupt_mode == 5u) {
        /* Inject an extra stale/unsolicited foreign reply after INIT_DONE so queue_quiescent catches it! */
        mock_gsp_post_event(0x1001u, 0u);
        mock_gsp_post_event(0x1099u, 0u);
        return;
    }
    for (uint32_t d = 0u; d < g_mock.nv_gsp_diag_before_init; ++d)
        mock_gsp_post_event(0x100Cu, 0u); /* Nonfatal LibOS diagnostic print before INIT_DONE */
    if (!g_mock.nv_gsp_drop_init_done)
        mock_gsp_post_event(0x1001u, 0u); /* NV_VGPU_MSG_EVENT_GSP_INIT_DONE */
}

static void mock_gsp_process_doorbell(void) {
    g_mock.nv_gsp_doorbells++;
    if (g_mock.nv_gsp_drop_rpc) return; /* Simulate dropped/lost RPC (never consumes CMDQ or posts MSGQ!) */
    uint8_t *cmd_hdr = mock_gsp_shared_page(1u);
    uint8_t *msg_hdr = mock_gsp_shared_page(65u);
    if (!cmd_hdr || !msg_hdr) { g_mock.spec_rejects++; return; }
    const uint32_t cw = mock_get32(cmd_hdr + 16u);
    uint32_t cr = mock_get32(msg_hdr + 32u);
    if (cw >= 63u || cr >= 63u || cr == cw) { g_mock.spec_rejects++; return; }
    const uint8_t *req = mock_gsp_shared_page(2u + cr);
    if (!req) { g_mock.spec_rejects++; return; }
    const uint32_t ver     = mock_get32(req + 48u);
    const uint32_t sig     = mock_get32(req + 52u);
    const uint32_t rpc_len = mock_get32(req + 56u);
    const uint32_t fn      = mock_get32(req + 60u);
    const uint32_t rpc_seq = mock_get32(req + 72u);
    if (ver != 0x03000000u || sig != 0x43505256u || mock_get32(req + 40u) != 1u ||
        rpc_len < 32u || rpc_len > 4096u - 48u || mock_gsp_csum(req, 4096u) != 0u) {
        g_mock.spec_rejects++; return;
    }
    mock_put32(msg_hdr + 32u, (cr + 1u) % 63u);

    uint8_t rep[4096];
    memcpy(rep, req, 4096u);
    mock_put32(rep + 64u, 0u); /* rpcResult = NV_OK */
    mock_put32(rep + 68u, 0u); /* rpcResultPrivate = 0 */
    const uint32_t pbytes = rpc_len - 32u;
    const uint8_t *p = req + 80u;

    if (fn == 103u) { /* NV_VGPU_MSG_FUNCTION_GSP_RM_ALLOC */
        if (pbytes < 32u) { g_mock.spec_rejects++; return; }
        const uint32_t hc = mock_get32(p + 0u), hp = mock_get32(p + 4u);
        const uint32_t ho = mock_get32(p + 8u), hcls = mock_get32(p + 12u);
        const uint32_t psz = mock_get32(p + 20u);
        if (pbytes != 32u + psz || mock_get32(p + 24u) != 0u || mock_get32(p + 28u) != 0u) {
            g_mock.spec_rejects++; return;
        }
        /* Strictly validate per-class R570.144 parameter sizes & object hierarchy! */
        bool abi_ok = false;
        if (hcls == 0x0000u) {
            abi_ok = (psz == 120u && hc == hp && hc == ho && mock_get32(p + 32u) == hc && mock_get32(p + 36u) == 0xFFFFFFFFu);
        } else if (hcls == 0x0080u) {
            abi_ok = (psz == 56u && mock_gsp_has_handle(hp, NULL) && mock_get32(p + 32u) < 32u && mock_get32(p + 36u) == hc);
        } else if (hcls == 0x2080u) {
            abi_ok = (psz == 4u && mock_gsp_has_handle(hp, NULL) && mock_get32(p + 32u) < 8u);
        } else if (hcls == 0x90F1u) {
            /* Exact 48-byte NV_VASPACE_ALLOCATION_PARAMETERS (R570.144 nvos.h: vaSize +8, bigPageSize +32, vaBase +40) */
            abi_ok = (psz == 48u && mock_gsp_has_handle(hp, NULL) &&
                      mock_get64(p + 32u + 8u) >= 0x10000000ull &&
                      mock_get32(p + 32u + 32u) == 0x10000u &&
                      mock_get64(p + 32u + 40u) == 0ull);
        } else if (hcls == 0xC46Fu || hcls == 0xC56Fu || hcls == 0xC86Fu || hcls == 0xC96Fu) {
            uint32_t vas_cls = 0u;
            const uint32_t hvas = mock_get32(p + 32u + 28u);
            bool mem_ok = true;
            /* Verify all 4 NV_MEMORY_DESC_PARAMS (+144, +168, +192, +216): host DMA addresses MUST use ADDR_SYSMEM (1), NEVER ADDR_FBMEM (2)! */
            for (unsigned mo = 144u; mo <= 216u; mo += 24u) {
                const uint64_t mb = mock_get64(p + 32u + mo + 0u);
                const uint64_t ms = mock_get64(p + 32u + mo + 8u);
                const uint32_t as = mock_get32(p + 32u + mo + 16u);
                const uint32_t ca = mock_get32(p + 32u + mo + 20u);
                if (mb == 0ull || ms == 0ull || as != 1u || ca != 0u || bus_phys_to_host(mb) == NULL)
                    mem_ok = false;
            }
            abi_ok = (psz == 368u && mock_gsp_has_handle(hp, NULL) &&
                      mock_gsp_has_handle(hvas, &vas_cls) && vas_cls == 0x90F1u &&
                      mock_get32(p + 32u + 16u) == 512u && mock_get32(p + 32u + 128u) == 1u && mem_ok);
        } else if (hcls == 0xC5B5u || hcls == 0xC6B5u || hcls == 0xC8B5u || hcls == 0xC9B5u ||
                   hcls == 0xC597u || hcls == 0xC697u || hcls == 0xC797u || hcls == 0xC997u) {
            abi_ok = (psz == 0u && mock_gsp_has_handle(hp, NULL));
        }
        if (!abi_ok) { g_mock.spec_rejects++; return; }
        g_mock.nv_gsp_rpc_allocs++;
        if (g_mock.nv_gsp_fail_on_seq != 0u && rpc_seq == g_mock.nv_gsp_fail_on_seq) {
            mock_put32(rep + 64u, 0x00000059u); /* NV_ERR_INSUFFICIENT_RESOURCES */
            mock_put32(rep + 80u + 16u, 0x00000059u);
        } else if (g_mock.nv_gsp_corrupt_mode == 6u && rpc_seq == 2u) {
            mock_put32(rep + 80u + 16u, 0x00000057u); /* rpcResult=0 but alloc.status != 0 */
        } else {
            mock_gsp_handle_add(ho, hcls);
        }
    } else if (fn == 10u) { /* NV_VGPU_MSG_FUNCTION_FREE */
        if (pbytes != 16u) { g_mock.spec_rejects++; return; }
        const uint32_t ho = mock_get32(p + 8u);
        g_mock.nv_gsp_rpc_frees++;
        if (g_mock.nv_gsp_fail_free) {
            mock_put32(rep + 64u, 0x0000001Eu);
            mock_put32(rep + 80u + 12u, 0x0000001Eu);
        } else {
            (void)mock_gsp_handle_del(ho);
        }
    } else {
        g_mock.spec_rejects++;
        return;
    }

    if (g_mock.nv_gsp_corrupt_mode == 2u) mock_put32(rep + 60u, fn ^ 1u);          /* wrong function */
    else if (g_mock.nv_gsp_corrupt_mode == 3u) mock_put32(rep + 72u, rpc_seq + 9u); /* wrong rpc_sequence */
    else if (g_mock.nv_gsp_corrupt_mode == 4u) mock_put32(rep + 80u + 8u, 0xBAD0BAD0u); /* wrong handle tuple */
    mock_put32(rep + 32u, 0u);
    uint32_t csum = mock_gsp_csum(rep, 48u + rpc_len);
    if (g_mock.nv_gsp_corrupt_mode == 1u) csum ^= 0x12345678u; /* corrupt XOR checksum */
    mock_put32(rep + 32u, csum);

    if (g_mock.nv_gsp_delay_polls > 0u) {
        memcpy(g_mock.nv_gsp_delayed_buf, rep, 4096u);
        g_mock.nv_gsp_delay_left = g_mock.nv_gsp_delay_polls;
        g_mock.nv_gsp_has_delayed_reply = true;
    } else {
        mock_gsp_push_msgq_now(rep);
    }
}

static uint32_t mock_amd_cp_halt_mask(void)
{
    BareGpuProfile p;
    if (g_mock.vendor != 0x1002u || !bare_gpu_classify(g_mock.vendor, g_mock.device, &p))
        return 0x15000000u;
    if (p.submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY)
        return 0x14000000u;
    return (1u << 28) | (1u << 26) | (1u << 24);
}

static bool mock_amd_memsize_is_bytes(void)
{
    BareGpuProfile ap;
    if (g_mock.vendor != 0x1002u || !bare_gpu_classify(g_mock.vendor, g_mock.device, &ap))
        return false;
    if (ap.arch == BARE_GPU_AMD_TERASCALE1)
        return true; /* R600..RS880, RV7xx */
    return (ap.fw_chip == BARE_GPU_FW_CHIP_AMD_PALM ||
            ap.fw_chip == BARE_GPU_FW_CHIP_AMD_SUMO ||
            ap.fw_chip == BARE_GPU_FW_CHIP_AMD_SUMO2);
}

static uint64_t mock_amd_usable_vram(unsigned cls)
{
    (void)cls;
    const uint64_t fb_base = (uint64_t)(g_mock.amd_fb_location & 0xFFFFu) << 24;
    const uint64_t fb_top  = (((uint64_t)((g_mock.amd_fb_location >> 16) & 0xFFFFu)) << 24) | 0xFFFFFFull;
    if (fb_top <= fb_base) return 0ull;
    const uint64_t span = fb_top - fb_base + 1ull;
    const uint64_t mem  = mock_amd_memsize_is_bytes()
                        ? (uint64_t)g_mock.amd_config_memsize
                        : ((uint64_t)g_mock.amd_config_memsize << 20);
    return (mem < span) ? mem : span;
}

static bool mock_amd_vm_r32(uint32_t off, uint32_t *out)
{
    const unsigned cls = mock_amd_vm_class();
    if (!cls) return false;
    if (off == 0x0004u && (g_mock.amd_mm_index & 0x80000000u) != 0u) {
        if (g_mock.amd_vram_read_fault) { *out = 0xFFFFFFFFu; return true; }
        const uint64_t voff = ((uint64_t)(g_mock.amd_mm_index & 0x7FFFFFFCu)) |
                              ((cls >= 3u) ? ((uint64_t)g_mock.amd_mm_index_hi << 31) : 0ull);
        g_mock.amd_vram_reads++;
        if (g_mock.amd_vm_hdp_flushed)
            g_mock.amd_vram_hdp_readback_seen = true;
        if (g_mock.amd_vram_win_set && voff >= g_mock.amd_vram_win_base &&
            voff + 4ull <= g_mock.amd_vram_win_base + sizeof(g_amd_vram_win)) {
            *out = mock_get32(g_amd_vram_win + (size_t)(voff - g_mock.amd_vram_win_base));
            return true;
        }
        *out = 0u;
        return true;
    }
    if (off == 0x5428u) { *out = g_mock.amd_config_memsize; return true; }
    if (cls <= 5u) {
        if (cls == 1u && off == 0x2180u) { *out = g_mock.amd_fb_location; return true; }
        if (cls >= 2u && off == 0x2024u) { *out = g_mock.amd_fb_location; return true; }
        if (off == 0x5480u) { *out = 0u; return true; }
        if (off == 0x2F34u) { *out = 0u; return true; }
        if (off == 0x1400u) { *out = g_mock.amd_vm_l2_cntl; return true; }
        if (off == 0x1410u) { *out = g_mock.amd_vm_ctx0_cntl; return true; }
        if (off == 0x1414u) { *out = g_mock.amd_vm_ctx1_cntl; return true; }
        if (cls == 1u) {
            if (off == 0x1574u) { *out = g_mock.amd_vm0_base; return true; }
            if (off == 0x1594u) { *out = g_mock.amd_vm0_start; return true; }
            if (off == 0x15B4u) { *out = g_mock.amd_vm0_end; return true; }
            if (off == 0x1554u) { *out = g_mock.amd_vm_fault_def_lo; return true; }
        } else {
            if (off == 0x153Cu) { *out = g_mock.amd_vm0_base; return true; }
            if (off == 0x155Cu) { *out = g_mock.amd_vm0_start; return true; }
            if (off == 0x157Cu) { *out = g_mock.amd_vm0_end; return true; }
            if (off == 0x1518u) { *out = g_mock.amd_vm_fault_def_lo; return true; }
        }
        if (cls <= 3u && off == 0x1470u) {
            *out = g_mock.amd_vm_inv_resp;
            return true;
        }
        if (cls >= 4u && off == 0x147Cu) {
            *out = g_mock.amd_vm_inv_resp;
            return true;
        }
        return false;
    }
    /* GFXHUB9/10 (cls=6), GFXHUB11 (cls=7), GFXHUB12 (cls=8) */
    const uint32_t r_l2    = (cls == 6u) ? 0x0A100u : (cls == 7u) ? 0x0A070u : 0x0A090u;
    const uint32_t r_ctx0  = (cls == 6u) ? 0x0A200u : (cls == 7u) ? 0x0A3A0u : 0x0A210u;
    const uint32_t r_blo   = (cls == 6u) ? 0x0A3ACu : (cls == 7u) ? 0x0A54Cu : 0x0A3BCu;
    const uint32_t r_bhi   = (cls == 6u) ? 0x0A3B0u : (cls == 7u) ? 0x0A550u : 0x0A3C0u;
    const uint32_t r_ack   = (cls == 6u) ? 0x0A2D4u : (cls == 7u) ? 0x0A474u : 0x0A2E4u;
    if (off == r_l2)   { *out = g_mock.amd_vm_l2_cntl; return true; }
    if (off == r_ctx0) { *out = g_mock.amd_vm_ctx0_cntl; return true; }
    if (off == r_blo)  { *out = g_mock.amd_gcvm0_base_lo; return true; }
    if (off == r_bhi)  { *out = g_mock.amd_gcvm0_base_hi; return true; }
    if (off == r_ack)  { *out = g_mock.amd_vm_inv_resp; return true; }
    return false;
}

static bool mock_amd_vm_w32(uint32_t off, uint32_t val)
{
    const unsigned cls = mock_amd_vm_class();
    if (!cls) return false;
    if (off == 0x0000u) { g_mock.amd_mm_index = val; return true; }
    if (off == 0x0018u) { g_mock.amd_mm_index_hi = val; return true; }
    if (off == 0x0004u && (g_mock.amd_mm_index & 0x80000000u) != 0u) {
        const uint64_t voff = ((uint64_t)(g_mock.amd_mm_index & 0x7FFFFFFCu)) |
                              ((cls >= 3u) ? ((uint64_t)g_mock.amd_mm_index_hi << 31) : 0ull);
        const uint64_t usable = mock_amd_usable_vram(cls);
        g_mock.amd_vram_writes++;
        /* Protect existing VBIOS/GOP bottom [0..16MiB) and VBIOS stolen top [usable-4MiB..usable)! */
        if (usable < 24ull * 1024ull * 1024ull || voff < 16ull * 1024ull * 1024ull ||
            voff + 4ull > usable - 4ull * 1024ull * 1024ull) {
            g_mock.amd_vram_protected_faults++;
            return true;
        }
        if (!g_mock.amd_vram_win_set) {
            const uint64_t win_end = usable - 4ull * 1024ull * 1024ull;
            g_mock.amd_vram_win_base = (win_end >= sizeof(g_amd_vram_win)) ? (win_end - sizeof(g_amd_vram_win)) : 0ull;
            g_mock.amd_vram_win_set = true;
            zero_mem(g_amd_vram_win, sizeof(g_amd_vram_win));
        }
        if (voff >= g_mock.amd_vram_win_base && voff + 4ull <= g_mock.amd_vram_win_base + sizeof(g_amd_vram_win)) {
            uint8_t *dst = g_amd_vram_win + (size_t)(voff - g_mock.amd_vram_win_base);
            dst[0] = (uint8_t)val; dst[1] = (uint8_t)(val >> 8);
            dst[2] = (uint8_t)(val >> 16); dst[3] = (uint8_t)(val >> 24);
        }
        return true;
    }
    if (cls <= 5u) {
        if (cls == 1u && off == 0x2190u) { g_mock.amd_sys_aper_lo = val; return true; }
        if (cls == 1u && off == 0x2194u) { g_mock.amd_sys_aper_hi = val; return true; }
        if (cls == 1u && off == 0x2198u) { g_mock.amd_sys_aper_def = val; return true; }
        if (cls >= 2u && off == 0x2034u) { g_mock.amd_sys_aper_lo = val; return true; }
        if (cls >= 2u && off == 0x2038u) { g_mock.amd_sys_aper_hi = val; return true; }
        if (cls >= 2u && off == 0x203Cu) { g_mock.amd_sys_aper_def = val; return true; }
        if (off == 0x1400u) { g_mock.amd_vm_l2_cntl = val; return true; }
        if (off == 0x1404u) { g_mock.amd_vm_l2_cntl2 = val; return true; }
        if (off == 0x1408u) { g_mock.amd_vm_l2_cntl3 = val; return true; }
        if (off == 0x1410u) { g_mock.amd_vm_ctx0_cntl = val; if (!(val & 1u)) g_mock.tlb_flushed = false; return true; }
        if (off == 0x1414u) { g_mock.amd_vm_ctx1_cntl = val; return true; }
        if (cls == 1u) {
            if (off == 0x21FCu || off == 0x2210u || off == 0x2200u) { g_mock.amd_vm_l1_cntl = val; return true; }
            if (off == 0x1574u) { g_mock.amd_vm0_base = val; g_mock.tlb_flushed = false; return true; }
            if (off == 0x1594u) { g_mock.amd_vm0_start = val; return true; }
            if (off == 0x15B4u) { g_mock.amd_vm0_end = val; return true; }
            if (off == 0x1554u) { g_mock.amd_vm_fault_def_lo = val; return true; }
        } else {
            if (cls <= 3u && (off == 0x2654u || off == 0x265Cu || off == 0x2234u)) { g_mock.amd_vm_l1_cntl = val; return true; }
            if (cls >= 4u && off == 0x2064u) { g_mock.amd_vm_l1_cntl = val; return true; }
            if (off == 0x153Cu) { g_mock.amd_vm0_base = val; g_mock.tlb_flushed = false; return true; }
            if (off == 0x155Cu) { g_mock.amd_vm0_start = val; return true; }
            if (off == 0x157Cu) { g_mock.amd_vm0_end = val; return true; }
            if (off == 0x1518u) { g_mock.amd_vm_fault_def_lo = val; return true; }
        }
        if ((cls == 1u || cls >= 3u) && off == 0x5480u && (val & 1u)) {
            g_mock.amd_vm_hdp_flushed = true;
            g_mock.amd_vram_hdp_readback_seen = false;
            return true;
        }
        if (cls == 2u && off == 0x2F34u) {
            g_mock.amd_vm_hdp_flushed = true;
            g_mock.amd_vram_hdp_readback_seen = false;
            return true;
        }
        if ((cls == 1u || cls == 2u) && off == 0x1490u) { g_mock.amd_vm_inv_lo = val; return true; }
        if ((cls == 1u || cls == 2u) && off == 0x14B0u) { g_mock.amd_vm_inv_hi = val; return true; }
        if (cls <= 3u && off == 0x1470u) {
            g_mock.amd_vm_inv_req = val;
            g_mock.amd_vm_inv_resp = 0u;
            if ((val & 0xFu) == 1u && (cls == 3u || g_mock.amd_vm_inv_hi >= g_mock.amd_vm_inv_lo) &&
                g_mock.amd_vm_hdp_flushed && g_mock.amd_vram_hdp_readback_seen &&
                (g_mock.amd_vm_ctx0_cntl & 1u) != 0u) {
                if (g_mock.amd_tlb_flush_err2) {
                    g_mock.amd_vm_inv_resp = (2u << 4);
                } else if (!g_mock.amd_tlb_flush_hang) {
                    g_mock.amd_vm_inv_resp = (1u << 4);
                    g_mock.amd_vm_inv_count++;
                    if (!g_mock.ignore_tlb_flush) g_mock.tlb_flushed = true;
                }
            }
            return true;
        }
        if (cls >= 4u && off == 0x1478u) {
            g_mock.amd_vm_inv_req = val;
            g_mock.amd_vm_inv_resp = 0u;
            if ((val & 1u) != 0u && g_mock.amd_vm_hdp_flushed && g_mock.amd_vram_hdp_readback_seen &&
                (g_mock.amd_vm_ctx0_cntl & 1u) != 0u && !g_mock.amd_tlb_flush_hang) {
                g_mock.amd_vm_inv_resp = 1u;
                g_mock.amd_vm_inv_count++;
                if (!g_mock.ignore_tlb_flush) g_mock.tlb_flushed = true;
            }
            return true;
        }
        return false;
    }
    /* GFXHUB9/10 (cls=6), GFXHUB11 (cls=7), GFXHUB12 (cls=8) */
    const uint32_t r_l1    = (cls == 6u) ? 0x0A61Cu : (cls == 7u) ? 0x0A37Cu : 0x0A1ECu;
    const uint32_t r_l2    = (cls == 6u) ? 0x0A100u : (cls == 7u) ? 0x0A070u : 0x0A090u;
    const uint32_t r_l2_2  = r_l2 + 4u;
    const uint32_t r_l2_3  = r_l2 + 8u;
    const uint32_t r_ctx0  = (cls == 6u) ? 0x0A200u : (cls == 7u) ? 0x0A3A0u : 0x0A210u;
    const uint32_t r_ctx1  = r_ctx0 + 4u;
    const uint32_t r_blo   = (cls == 6u) ? 0x0A3ACu : (cls == 7u) ? 0x0A54Cu : 0x0A3BCu;
    const uint32_t r_bhi   = r_blo + 4u;
    const uint32_t r_slo   = (cls == 6u) ? 0x0A42Cu : (cls == 7u) ? 0x0A5CCu : 0x0A43Cu;
    const uint32_t r_elo   = (cls == 6u) ? 0x0A4ACu : (cls == 7u) ? 0x0A64Cu : 0x0A4BCu;
    const uint32_t r_rlo   = (cls == 6u) ? 0x0A31Cu : (cls == 7u) ? 0x0A4BCu : 0x0A32Cu;
    const uint32_t r_rhi   = r_rlo + 4u;
    const uint32_t r_req   = (cls == 6u) ? 0x0A28Cu : (cls == 7u) ? 0x0A42Cu : 0x0A29Cu;
    if (off == r_l1)   { g_mock.amd_vm_l1_cntl = val; return true; }
    if (off == r_l2)   { g_mock.amd_vm_l2_cntl = val; return true; }
    if (off == r_l2_2) { g_mock.amd_vm_l2_cntl2 = val; return true; }
    if (off == r_l2_3) { g_mock.amd_vm_l2_cntl3 = val; return true; }
    if (off == r_ctx0) { g_mock.amd_vm_ctx0_cntl = val; if (!(val & 1u)) g_mock.tlb_flushed = false; return true; }
    if (off == r_ctx1) { g_mock.amd_vm_ctx1_cntl = val; return true; }
    if (off == r_blo)  { g_mock.amd_gcvm0_base_lo = val; g_mock.amd_gcvm_lo_seq = ++g_mock.mmio_seq; g_mock.tlb_flushed = false; return true; }
    if (off == r_bhi)  { g_mock.amd_gcvm0_base_hi = val; g_mock.amd_gcvm_hi_seq = ++g_mock.mmio_seq; g_mock.tlb_flushed = false; return true; }
    if (off == r_slo)  { g_mock.amd_gcvm0_start_lo = val; return true; }
    if (off == r_elo)  { g_mock.amd_gcvm0_end_lo = val; return true; }
    if (off == r_rlo)  { g_mock.amd_vm_inv_range_lo = val; return true; }
    if (off == r_rhi)  { g_mock.amd_vm_inv_range_hi = val; return true; }
    if (off == r_req)  {
        BareGpuProfile ap;
        const bool is_gc9 = (bare_gpu_classify(g_mock.vendor, g_mock.device, &ap) && ap.arch == BARE_GPU_AMD_VEGA);
        const uint32_t exp_req = is_gc9 ? 0x007C0001u : 0x00F80001u;
        g_mock.amd_vm_inv_req = val;
        g_mock.amd_vm_inv_resp = 0u;
        if (val == exp_req && (g_mock.amd_vm_ctx0_cntl & 1u) != 0u && !g_mock.amd_tlb_flush_hang) {
            g_mock.amd_vm_inv_resp = 1u;
            g_mock.amd_vm_inv_count++;
            if (!g_mock.ignore_tlb_flush) g_mock.tlb_flushed = true;
        }
        return true;
    }
    return false;
}

static uint32_t mock_mmio_r32(void *ctx, uintptr_t base, uint32_t off) {
    (void)ctx; (void)base;
    g_mock.mmio_reads++;
    if (g_mock.vendor == 0x10de && g_mock.device == 0x1c82 && !g_mock.mmio_dead) {
        if (off == 0x409604) return 2;
        if (off == 0x12006c) return 4;
        if (off == 0x502608 || off == 0x50a608) return 3;
        if (off == 0x500c30 || off == 0x508c30) return 7;
        if (off == 0x500c50 || off == 0x508c50) return 1;
        if (off == 0x2254) return g_mock.gp107_fifo;
        if (off == 0x10a480) return g_mock.nv_pmu_bind_inst;
        if (off == 0x40014) return (g_mock.gp107_pmc & 0xc0) == 0xc0;
        if (off == 0x800004) return g_mock.gp107_control;
        /* Idle WPR before authentication and after PMU unload have distinct encodings. */
        if (off == 0x100cd4 && !g_mock.nv_wpr1_start)
            return g_mock.nv_wpr_info_sel == 2 ? (g_mock.nv_acr_unload_count ? 0x00fffe02u : 0x1ffffe02u) : g_mock.nv_wpr_info_sel;
        if (off >= 0x22700 && off < 0x22800) {
            static const uint32_t engines[64] = {
                0x80400001, 0x80001806, 3,
                0x80087001, 0x80001c06, (13u << 2) | 3,
                0x80000c16, 0x4f, 0x80000e16, 0x4f
            };
            return engines[(off - 0x22700) / 4];
        }
        if (off == 0x200) return g_mock.gp107_pmc;
        if (off == 0x87100 && !g_mock.gp107_pmc) return 0x10;
        if (off == 0x873c0) return g_mock.gp107_sec_reset;
        if (off >= 0x87000 && off < 0x88000) off -= 0x3000;
    }
    if (g_mock.mmio_dead) return 0xFFFFFFFFu;
    {
        uint32_t amd_v = 0u;
        if (mock_amd_vm_r32(off, &amd_v))
            return amd_v;
    }
    if (off == 0x190240u && g_mock.intel_guc_mmio_busy_left > 0u) {
        g_mock.intel_guc_mmio_busy_left--;
        return 0xB0000000u; /* GUC_HXG_ORIGIN_GUC | GUC_HXG_TYPE_NO_RESPONSE_BUSY */
    }
    if (off >= 0x190240u && off < 0x190250u && (off & 3u) == 0u)
        return g_mock.intel_guc_vf_sw_flag[(off - 0x190240u) / 4u];
    if (off >= 0x200000u && off < 0x200000u + sizeof(g_intel_ggtt32))
        return g_intel_ggtt32[(off - 0x200000u) / 4u];
    if (off >= 0x800000u && off < 0x800000u + sizeof(g_intel_ggtt64)) {
        if (g_mock.vendor == 0x10deu && off == 0x800000u) return g_mock.nv_pccsr_chan0;
        return (uint32_t)g_intel_ggtt64[(off - 0x800000u) / 8u];
    }
    switch (off) {
    case 0x000000u: return 0x166000A1u;
    case 0x001700u: return g_mock.nv_bar0_window;
    case 0x001714u: return g_mock.nv_bar2_block;
    case 0x002034u: return g_mock.intel_rcs_head;
    case 0x002038u: return g_mock.intel_rcs_start;
    case 0x00203Cu: return g_mock.intel_rcs_ctl;
    case 0x022034u: return g_mock.intel_bcs_head;
    case 0x022038u: return g_mock.intel_bcs_start;
    case 0x02203Cu: return g_mock.intel_bcs_ctl;
    case 0x008010u: return 0x00000000u;
    case 0x008020u: return g_mock.amd_grbm_soft_reset;
    case 0x0086D8u:
    case 0x02A00Cu: /* GC 11/12 CP_ME_CNTL */
        if (g_mock.amd_legacy_partial_halt == 1u) return 0x04000000u;
        if (g_mock.amd_legacy_partial_halt == 2u) return 0x10000000u;
        return g_mock.amd_cp_halted ? mock_amd_cp_halt_mask() : 0x00000000u;
    case 0x008700u:
        if (g_mock.amd_legacy_rptr_stall && !g_mock.amd_cp_halted && g_mock.amd_rb_wptr == 16u)
            return 0u;
        return g_mock.amd_rb_rptr;
    case 0x02A400u: return g_mock.amd_grbm_gfx_cntl;
    case 0x032000u: return g_mock.amd_mes_prgrm_lo;
    case 0x03201Cu: return g_mock.amd_mes_cntl;
    case 0x008680u: return g_mock.amd_cp_stat_busy ? 1u : 0u; /* regCP_STAT */
    case 0x03B000u: return g_mock.amd_rlc_cntl_read_fault ? 0xFFFFFFFFu : g_mock.amd_rlc_cntl; /* regRLC_CNTL */
    case 0x03B200u: return g_mock.amd_rlc_srm_fault ? 0xFFFFFFFFu : g_mock.amd_rlc_srm_cntl; /* regRLC_SRM_CNTL */
    case 0x03BA08u: { /* GC11 discrete regRLC_RLCS_BOOTLOAD_STATUS */
        BareGpuProfile ap;
        if (g_mock.vendor == 0x1002u && bare_gpu_classify(g_mock.vendor, g_mock.device, &ap) &&
            ap.arch == BARE_GPU_AMD_RDNA3 &&
            (ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_0_0 ||
             ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_0_2 ||
             ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_0_3))
            return g_mock.amd_rlc_boot_stat;
        return 0u;
    }
    case 0x03B9F8u: { /* GC11 APU regRLC_RLCS_BOOTLOAD_STATUS_gc_11_0_1 */
        BareGpuProfile ap;
        if (g_mock.vendor == 0x1002u && bare_gpu_classify(g_mock.vendor, g_mock.device, &ap) &&
            ap.arch == BARE_GPU_AMD_RDNA3 &&
            (ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_0_1 ||
             ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_0_4 ||
             ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_0 ||
             ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_1 ||
             ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_2))
            return g_mock.amd_rlc_boot_stat;
        return 0u;
    }
    case 0x03B9F0u: { /* GC12 regRLC_RLCS_BOOTLOAD_STATUS */
        BareGpuProfile ap;
        if (g_mock.vendor == 0x1002u && bare_gpu_classify(g_mock.vendor, g_mock.device, &ap) &&
            ap.arch == BARE_GPU_AMD_RDNA4)
            return g_mock.amd_rlc_boot_stat;
        return 0u;
    }
    case 0x032274u: return g_mock.amd_mes_prgrm_hi;
    case 0x05818Cu: return g_mock.amd_psp_bl_fault ? 0x80000001u : g_mock.amd_psp_c2pmsg35;
    case 0x058190u: return g_mock.amd_psp_c2pmsg36;
    case 0x058200u:
        if (g_mock.amd_psp_c2p64_fault != 0u)
            return g_mock.amd_psp_c2p64_fault;
        if ((g_mock.amd_psp_c2pmsg64 & 0x80000000u) != 0u && g_mock.fw_ready_delay > 0u) {
            g_mock.fw_ready_delay--;
            return 0u;
        }
        return g_mock.amd_psp_c2pmsg64;
    case 0x05820Cu: return g_mock.amd_psp_c2pmsg67;
    case 0x058210u: return g_mock.amd_psp_c2pmsg68;
    case 0x058214u: return g_mock.amd_psp_c2pmsg69;
    case 0x058218u: return g_mock.amd_psp_c2pmsg70;
    case 0x05821Cu: return g_mock.amd_psp_c2pmsg71;
    case 0x058244u: return g_mock.amd_psp_c2pmsg81;
    case 0x00C000u:
        if (g_mock.intel_guc_status_override != 0u)
            return g_mock.intel_guc_status_override;
        if (g_mock.intel_guc_ready && g_mock.fw_ready_delay > 0u) {
            g_mock.fw_ready_delay--;
            return 0u;
        }
        return g_mock.intel_guc_ready ? 0x8000F0ECu : 0u; /* GS_AUTH_STATUS_GOOD | READY | JUMP_PASSED */
    case 0x00C314u: return g_mock.intel_guc_dma_hang ? 0x00000011u : 0x00000000u;
    case 0x00C180u: return g_mock.intel_guc_scratch0;
    case 0x008708u: return g_mock.amd_rb_wptr_poll_cntl;
    case 0x00C100u: return g_mock.amd_rb_base;
    case 0x00C104u: return g_mock.amd_rb_cntl;
    case 0x00C10Cu: return g_mock.amd_rptr_addr_fault ? 0u : g_mock.amd_rb_rptr_addr_lo;
    case 0x00C110u: return g_mock.amd_rptr_addr_fault ? 0xFFFFu : g_mock.amd_rb_rptr_addr_hi;
    case 0x00C114u: return g_mock.amd_rb_wptr;
    case 0x00C118u: return g_mock.amd_rb_wptr_poll_lo;
    case 0x00C11Cu: return g_mock.amd_rb_wptr_poll_hi;
    case 0x00C150u: return (mock_amd_vm_class() >= 6u) ? g_mock.amd_rb_wptr : g_mock.amd_pfp_ucode_addr;
    case 0x00C154u: return (mock_amd_vm_class() >= 6u) ? g_mock.amd_rb_wptr_hi : 0u;
    case 0x00C164u: return g_mock.amd_rb_doorbell_cntl;
    case 0x00C168u: return g_mock.amd_rb_doorbell_lo;
    case 0x00C16Cu: return g_mock.amd_rb_doorbell_hi;
    case 0x00C2C4u: return g_mock.amd_rb_base_hi;
    case 0x00C3ACu: return g_mock.amd_rb_wptr_poll_lo;
    case 0x00C3B0u: return g_mock.amd_rb_wptr_poll_hi;
    case 0x00C3B4u: return g_mock.amd_rb_doorbell_cntl;
    case 0x002080u: return g_mock.nv_gp_base;
    case 0x002084u: return g_mock.nv_gp_base_hi;
    case 0x002088u: return g_mock.nv_gp_put;
    case 0x00208Cu: return g_mock.nv_gp_get;
    case 0x002270u: return g_mock.nv_runlist_base;
    case 0x002274u: return g_mock.nv_rl_submit;
    case 0x002600u: return g_mock.nv_nv50_chan0;
    case 0x003000u: return g_mock.nv_gf100_chan0;
    case 0x0032ECu: return g_mock.nv_nv50_rl_submit;
    case 0x0032F4u: return g_mock.nv_nv50_rl_base;
    case 0x100CD4u: /* NV_PFB_PRI_MMU_WPR_INFO: sel 2 -> start>>8, sel 3 -> (limit-0x20000)>>8 */
        if (g_mock.nv_wpr1_start == 0ull || g_mock.nv_wpr1_limit <= g_mock.nv_wpr1_start)
            return 0u;
        if (g_mock.nv_wpr_info_sel == 2u)
            return (uint32_t)((g_mock.nv_wpr1_start >> 8) & 0xFFFFFF00ull);
        if (g_mock.nv_wpr_info_sel == 3u) {
            if (g_mock.nv_acr_wpr_fault == 1u) return (uint32_t)((g_mock.nv_wpr1_start >> 8) & 0xFFFFFF00ull);
            if (g_mock.nv_acr_wpr_fault == 2u) return (uint32_t)((g_mock.nv_wpr1_limit >> 8) & 0xFFFFFF00ull);
            return (uint32_t)(((g_mock.nv_wpr1_limit - 0x20000ull) >> 8) & 0xFFFFFF00ull);
        }
        return 0u;
    case 0x10A008u: return (g_mock.nv_pmu_bind_phase == 1u) ? 8u : 0u;
    case 0x10A040u: return g_mock.nv_pmu_mbox0;
    case 0x10A048u: return g_mock.nv_pmu_reg48;
    case 0x10A054u: return g_mock.nv_pmu_bind_inst;
    case 0x10A090u: return g_mock.nv_pmu_reg90;
    case 0x10A0DCu: return (g_mock.nv_pmu_bind_phase == 1u) ? 0x5000u : 0u;
    case 0x10A100u: return g_mock.nv_pmu_cpuctl;
    case 0x10A108u: return (0x40u) | (0x40u << 9); /* HWCFG: 16 KiB IMEM (0x40<<8) & 16 KiB DMEM */
    case 0x10A10Cu: return 0u; /* DMACTL scrubbing clear */
    case 0x10A604u: return g_mock.nv_pmu_reg604;
    case 0x084008u: return (g_mock.nv_sec_bind_phase == 1u) ? 8u : 0u;
    case 0x084040u: return g_mock.nv_sec_mbox0;
    case 0x084048u: return g_mock.nv_sec_reg48;
    case 0x084054u: return g_mock.nv_sec_bind_inst;
    case 0x084090u: return g_mock.nv_sec_reg90;
    case 0x0840DCu: return (g_mock.nv_sec_bind_phase == 1u) ? 0x5000u : 0u;
    case 0x41A100u:
    case 0x409100u:
        return g_mock.device == 0x1b80u ? 0x50u : 0x10u;
    case 0x084100u: return g_mock.nv_sec_cpuctl;
    case 0x084108u: return (0x40u) | (0x40u << 9); /* HWCFG: 16 KiB IMEM (0x40<<8) & 16 KiB DMEM */
    case 0x08410Cu: return 0u; /* DMACTL scrubbing clear */
    case 0x084604u: return g_mock.nv_sec_reg604;
    case 0x084A00u: return g_mock.nv_sec2_cmdq_head;
    case 0x084A04u: return g_mock.nv_sec2_cmdq_tail;
    case 0x084A30u: return g_mock.nv_sec2_msgq_head;
    case 0x084A34u: return g_mock.nv_sec2_msgq_tail;
    case 0x084AC4u: {
        const uint32_t oe = g_mock.nv_sec2_ememc & 0xFFFCu;
        const uint32_t v  = (oe + 4u <= sizeof(g_mock.nv_sec2_emem)) ? mock_get32(g_mock.nv_sec2_emem + oe) : 0u;
        if (g_mock.nv_sec2_ememc & (1u << 25)) g_mock.nv_sec2_ememc += 4u;
        return v;
    }
    case 0x100CE0u: return g_mock.nv_local_mem_range;
    case 0x1FA824u: return g_mock.nv_wpr2_lo;
    case 0x1FA828u: return g_mock.nv_wpr2_hi;
    case 0x625F04u: return g_mock.nv_vga_ws_base;
    case 0x110040u:
        if (g_mock.nv_gsp_ready && g_mock.fw_ready_delay > 0u) {
            g_mock.fw_ready_delay--;
            return 0u;
        }
        return g_mock.nv_gsp_ready ? 0x12345000u : 0u;
    case 0x110044u: return 0u;
    case 0x11010Cu: return 0u; /* DMACTL scrubbing clear */
    case 0x1103C0u: return g_mock.nv_gsp_engine_reset;
    case 0x111240u:
        if (g_mock.nv_gsp_riscv_active && g_mock.fw_ready_delay > 0u) {
            g_mock.fw_ready_delay--;
            return 0u;
        }
        return g_mock.nv_gsp_riscv_active ? 1u : 0u;
    case 0x409118u:
    case 0x41A118u: return g_mock.nv_fecs_dma_hang ? 0x00000000u : 0x00000002u; /* DMATRFCMD: IDLE bit 1 */
    case 0x409800u:
        if (g_mock.nv_fecs_ext_mb0_reply != 0u) return g_mock.nv_fecs_ext_mb0_reply;
        if (g_mock.nv_fecs_bit0_only) return 1u;
        if (g_mock.nv_fecs_internal_ready) return 0x80000000u; /* Internal fuc ready bit 31 (gf100.c:1871) */
        return g_mock.nv_fecs_ready ? 1u : 0u;
    case 0x409804u:
        g_mock.nv_fecs_ctx_size_reads++;
        return g_mock.nv_fecs_zero_ctx_size ? 0u : 0x00040000u;
    default: return 0u;
    }
}

static void mock_mmio_w32(void *ctx, uintptr_t base, uint32_t off, uint32_t val) {
    (void)ctx; (void)base;
    g_mock.mmio_writes++;
    if (g_mock.vendor == 0x10de && g_mock.device == 0x1c82 && !g_mock.mmio_dead) {
        if (off == 0x10a3c0 && val) {
            g_mock.nv_pmu_cpuctl = 0x10;
            g_mock.nv_pmu_reg48 = g_mock.nv_pmu_reg90 = g_mock.nv_pmu_bind_inst = g_mock.nv_pmu_bind_phase = 0;
        }
        if (off == 0x2254) { g_mock.gp107_fifo = val; return; }
        if (off == 0x800004) { g_mock.gp107_control = val == 0x400 ? val : 0; return; }
        if (off == 0x10a480) {
            g_mock.nv_pmu_bind_inst = val;
            g_mock.nv_pmu_bind_phase = (val == g_mock.nv_bar2_block && g_mock.nv_bar2_block != 0u &&
                (g_mock.nv_pmu_reg48 & 1u) != 0u && (g_mock.nv_pmu_reg90 & 0x10000u) != 0u) ? 1u : 0u;
            return;
        }
        if (off == 0x2274 && val == 2 && !g_mock.suppress_doorbell) {
            g_mock.nv_rl_submit = val;
            uint32_t *fc = bus_phys_to_host((uint64_t)(g_mock.nv_pccsr_chan0 & 0x0fffffffu) << 12);
            if (!fc || !g_mock.gp107_control || (fc[2]&0xfff)!=2 || (fc[19]>>16)!=9) {
                g_mock.spec_rejects++; return;
            }
            uint32_t *ud = bus_phys_to_host(((uint64_t)fc[3]<<32)|(fc[2]&~0xfffu));
            if (!ud || ud[35]>511 || fc[5]>511) { g_mock.spec_rejects++; return; }
            g_mock.nv_gp_base = fc[18];
            g_mock.nv_gp_base_hi = fc[19]&0xff;
            g_mock.nv_gp_get = fc[5]; g_mock.nv_gp_put = ud[35];
            if (g_mock.nv_gp_get != g_mock.nv_gp_put) execute_nvidia_ring();
            ud[34] = fc[5] = g_mock.nv_gp_get;
            return;
        }
        if (off == 0x409504 && (val == 3 || val == 9)) {
            const uint32_t bind = g_mock.nv_fecs_method_data;
            if (!g_mock.nv_acr_authenticated || g_mock.nv_fecs_method_mask != 7 ||
                bind != (g_mock.nv_bar2_block ^ 0xc0000000u)) {
                g_mock.spec_rejects++; return;
            }
            const uint32_t *fc = bus_phys_to_host((uint64_t)(bind & 0x0fffffffu) << 12);
            if (!fc || (fc[132]&4095)!=4 || fc[133]) { g_mock.spec_rejects++; return; }
            uint32_t addr = fc[132]&~4095u;
            if (val == 3) {
                g_mock.gp107_ctx = addr;
                g_mock.gp107_bundles = g_mock.gp107_methods = 0;
                g_mock.nv_fecs_ext_mb0_reply = 0x10;
            } else {
                if (!addr || g_mock.gp107_ctx != addr || g_mock.gp107_bundles != 960 ||
                    g_mock.gp107_methods != 1536) { g_mock.spec_rejects++; return; }
                uint32_t *ctx = (uint32_t *)hw_mmu_walk(addr);
                if (!ctx || ctx[7]!=1) { g_mock.spec_rejects++; return; }
                for (unsigned j=0;j<32;j++) ctx[32+j] = g_mock.gp107_saved[j];
                g_mock.nv_fecs_ext_mb0_reply = 1;
            }
            return;
        }
        if (off == 0x400200 && g_mock.gp107_ctx) g_mock.gp107_bundles++;
        if (off == 0x404488 && g_mock.gp107_ctx && (val >> 31))
            g_mock.gp107_saved[g_mock.gp107_methods++ % 32] = val;
        if (off == 0x200) { g_mock.gp107_pmc = val; return; }
        if (off == 0x873c0) { g_mock.gp107_sec_reset = val; if (val) g_mock.nv_sec_cpuctl = 0x10; return; }
        if (off >= 0x87000 && off < 0x88000) off -= 0x3000;
    }
    if (g_mock.mmio_dead) return;
    if (mock_amd_vm_w32(off, val)) return;
    if (off >= 0x200000u && off < 0x200000u + sizeof(g_intel_ggtt32)) {
        g_intel_ggtt32[(off - 0x200000u) / 4u] = val;
        g_mock.tlb_flushed = false;
        return;
    }
    if (g_mock.vendor == 0x8086u && off >= 0x00C200u && off < 0x00C300u && (off & 3u) == 0u) {
        g_mock.intel_guc_rsa_scratch[(off - 0x00C200u) / 4u] = val;
        g_mock.intel_guc_rsa_writes++;
        return;
    }
    if (g_mock.vendor == 0x8086u && off >= 0x00C184u && off < 0x00C1C0u && (off & 3u) == 0u) {
        g_mock.intel_guc_scratch[(off - 0x00C180u) / 4u] = val;
        return;
    }
    if (g_mock.vendor == 0x8086u && off >= 0x190240u && off < 0x190250u && (off & 3u) == 0u) {
        g_mock.intel_guc_vf_sw_flag[(off - 0x190240u) / 4u] = val;
        if (off == 0x190240u)
            g_mock.intel_guc_vf_sw_dirty = true;
        return;
    }
    if (g_mock.vendor == 0x10DEu && off >= 0x700000u && off < 0x800000u && (off & 3u) == 0u) {
        const uint64_t vram_addr = ((uint64_t)g_mock.nv_bar0_window << 16) + (uint64_t)(off - 0x700000u);
        if (g_mock.nv_vram_wpr_base == 0ull)
            g_mock.nv_vram_wpr_base = vram_addr & ~0x3FFFFull;
        if (vram_addr >= g_mock.nv_vram_wpr_base &&
            vram_addr + 4ull <= g_mock.nv_vram_wpr_base + sizeof(g_nv_vram_wpr)) {
            mock_put32(g_nv_vram_wpr + (vram_addr - g_mock.nv_vram_wpr_base), val);
        }
        return;
    }
    switch (off) {
    case 0x001700u: g_mock.nv_bar0_window = val; break;
    case 0x002170u:
    case 0x101008u:
        g_mock.intel_flush_reg_written = off;
        if (!g_mock.ignore_tlb_flush) g_mock.tlb_flushed = true;
        break;
    case 0x100CB0u:
        if ((val & 0x80000001u) == 0x80000001u && !g_mock.ignore_tlb_flush) g_mock.tlb_flushed = true;
        break;
    case 0x100CB8u: g_mock.nv_mmu_inv_pdb = val; break;
    case 0x001714u: g_mock.nv_bar2_block = val; g_mock.tlb_flushed = false; break;
    case 0x002030u:
        g_mock.intel_rcs_tail = val;
        if (!g_mock.suppress_doorbell && (g_mock.intel_rcs_ctl & 1u)) {
            execute_intel_ring(true, g_mock.intel_rcs_start, g_mock.intel_rcs_head, g_mock.intel_rcs_tail);
            g_mock.intel_rcs_head = g_mock.intel_rcs_tail;
        } else if (g_mock.suppress_doorbell && g_mock.stale_fence_on_drop) {
            write_fence_gva(24578ull * 4096ull, g_mock.stale_fence_val);
        }
        break;
    case 0x002034u: g_mock.intel_rcs_head = val; break;
    case 0x002038u: g_mock.intel_rcs_start = val; break;
    case 0x00203Cu:
        if (!g_mock.intel_ring_stop_ignore || (val & 1u) != 0u)
            g_mock.intel_rcs_ctl = val;
        break;
    case 0x002230u: /* INTEL_RCS_ELSP: 64-bit Execlist Submit Port (2x 32-bit writes: hi then lo) */
        g_mock.intel_elsp_writes++;
        if ((g_mock.intel_elsp_writes & 1u) == 0u && (val & 0x19u) == 0x19u) {
            const uint64_t lrc_base = (uint64_t)(val & ~0xFFFu);
            const uint32_t *pphwsp = (const uint32_t *)hw_mmu_walk(lrc_base);
            const uint32_t *reg_ctx = (const uint32_t *)hw_mmu_walk(lrc_base + 0x1000ull);
            /* Per Intel PRM Vol. 7: Page 0 = zeroed PPHWSP, Page 1 (+0x1000) = Register State Context */
            if (pphwsp && pphwsp[0] == 0u && reg_ctx &&
                reg_ctx[0] == 0u && reg_ctx[1] == ((0x22u << 23) | 9u) &&
                reg_ctx[2] == 0x2244u && reg_ctx[3] == 0x00090009u &&
                reg_ctx[4] == 0x2034u && reg_ctx[6] == 0x2030u &&
                reg_ctx[8] == 0x2038u && reg_ctx[10] == 0x203Cu &&
                reg_ctx[12] == (0x0Au << 23)) {
                g_mock.intel_elsp_valid_submits++;
            } else {
                g_mock.spec_rejects++;
            }
        }
        break;
    case 0x002510u: g_mock.intel_elsq_lo = val; break; /* INTEL_RCS_ELSQ0_LO (Gen 11 Ice Lake) */
    case 0x002514u: break;                             /* INTEL_RCS_ELSQ0_HI */
    case 0x002550u: /* INTEL_RCS_EL_CTRL: bit 0 = EL_CTRL_LOAD */
        if ((val & 1u) != 0u && (g_mock.intel_elsq_lo & 0x19u) == 0x19u) {
            const uint64_t lrc_base = (uint64_t)(g_mock.intel_elsq_lo & ~0xFFFu);
            const uint32_t *pphwsp = (const uint32_t *)hw_mmu_walk(lrc_base);
            const uint32_t *reg_ctx = (const uint32_t *)hw_mmu_walk(lrc_base + 0x1000ull);
            if (pphwsp && pphwsp[0] == 0u && reg_ctx &&
                reg_ctx[1] == ((0x22u << 23) | 9u) && reg_ctx[2] == 0x2244u &&
                reg_ctx[12] == (0x0Au << 23))
                g_mock.intel_elsq_valid_submits++;
            else
                g_mock.spec_rejects++;
        }
        break;
    case 0x008020u: /* GRBM_SOFT_RESET (r600/rv770: 1; evergreen/ni: 0x4721) */
        if (g_mock.amd_grbm_soft_reset != 0u && val == 0u) {
            g_mock.amd_grbm_last_reset_mask = g_mock.amd_grbm_soft_reset;
            g_mock.amd_grbm_cp_reset_pulses++;
        }
        g_mock.amd_grbm_soft_reset = val;
        break;
    case 0x0086D8u: /* R600..RDNA2 mmCP_ME_CNTL */
    case 0x02A00Cu: /* GC 11/12 regCP_ME_CNTL */
        if ((val & mock_amd_cp_halt_mask()) == mock_amd_cp_halt_mask()) {
            if (!g_mock.amd_legacy_halt_fail) {
                g_mock.amd_cp_halted = true;
                g_mock.amd_legacy_pfp_dwords = 0u;
                g_mock.amd_legacy_me_dwords = 0u;
                g_mock.amd_legacy_first_port = 0u;
                if (off == 0x02A00Cu) {
                    const uint32_t rst_bits = val & 0x003C0000u;
                    if (rst_bits != 0u) {
                        g_mock.amd_gc11_pipe_rst_latched |= rst_bits;
                    } else if (g_mock.amd_gc11_pipe_rst_latched != 0u) {
                        g_mock.amd_gc11_pfp_rst_done |= (g_mock.amd_gc11_pipe_rst_latched & 0x000C0000u);
                        g_mock.amd_gc11_me_rst_done  |= (g_mock.amd_gc11_pipe_rst_latched & 0x00300000u);
                        g_mock.amd_gc11_pipe_rst_latched = 0u;
                    }
                }
            }
        } else if ((val & mock_amd_cp_halt_mask()) == 0u) {
            BareGpuProfile ap;
            if (g_mock.vendor == 0x1002u && bare_gpu_classify(g_mock.vendor, g_mock.device, &ap) &&
                ap.submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY) {
                uint32_t exp_pfp = 0u, exp_me = 0u, exp_unhalt = 0xFFu, exp_max_ctx = 8u, exp_w2 = 0u, exp_first = 0xC154u;
                if (ap.fw_chip >= BARE_GPU_FW_CHIP_AMD_R600 && ap.fw_chip <= BARE_GPU_FW_CHIP_AMD_RS780) {
                    exp_pfp = 576u; exp_me = 5376u; exp_unhalt = 0xFFu; exp_w2 = 3u; exp_first = 0xC160u;
                    if (ap.fw_chip == BARE_GPU_FW_CHIP_AMD_RV610 || ap.fw_chip == BARE_GPU_FW_CHIP_AMD_RV620 ||
                        ap.fw_chip == BARE_GPU_FW_CHIP_AMD_RS780)
                        exp_max_ctx = 4u;
                } else if (ap.fw_chip == BARE_GPU_FW_CHIP_AMD_RV770 || ap.fw_chip == BARE_GPU_FW_CHIP_AMD_RV730 ||
                    ap.fw_chip == BARE_GPU_FW_CHIP_AMD_RV710) {
                    exp_pfp = 848u; exp_me = 1360u; exp_unhalt = 0xFFu;
                    if (ap.fw_chip == BARE_GPU_FW_CHIP_AMD_RV710) exp_max_ctx = 4u;
                } else if (ap.fw_chip == BARE_GPU_FW_CHIP_AMD_CAYMAN || ap.fw_chip == BARE_GPU_FW_CHIP_AMD_ARUBA) {
                    exp_pfp = 2176u; exp_me = 2176u; exp_unhalt = 0u;
                    if (ap.fw_chip == BARE_GPU_FW_CHIP_AMD_ARUBA) {
                        const uint16_t d = g_mock.device;
                        const bool a8 = (d == 0x9900u || d == 0x9901u || d == 0x9903u || d == 0x9904u ||
                                         d == 0x9905u || d == 0x9906u || d == 0x9907u || d == 0x9908u ||
                                         d == 0x9909u || d == 0x990Au || d == 0x990Bu || d == 0x990Cu ||
                                         d == 0x990Du || d == 0x990Eu || d == 0x990Fu || d == 0x9910u ||
                                         d == 0x9913u || d == 0x9917u || d == 0x9918u || d == 0x9999u ||
                                         d == 0x999Cu || d == 0x999Du);
                        if (!a8) exp_max_ctx = 4u;
                    }
                } else if (ap.fw_chip >= BARE_GPU_FW_CHIP_AMD_CYPRESS && ap.fw_chip <= BARE_GPU_FW_CHIP_AMD_CAICOS) {
                    exp_pfp = 1120u; exp_me = 1376u; exp_unhalt = 0xFFu;
                    if (ap.fw_chip == BARE_GPU_FW_CHIP_AMD_CEDAR || ap.fw_chip == BARE_GPU_FW_CHIP_AMD_PALM ||
                        ap.fw_chip == BARE_GPU_FW_CHIP_AMD_SUMO2 || ap.fw_chip == BARE_GPU_FW_CHIP_AMD_CAICOS)
                        exp_max_ctx = 4u;
                }
                const uint8_t *rb = (g_mock.amd_rb_base != 0u) ? hw_mmu_walk((uint64_t)g_mock.amd_rb_base << 8) : NULL;
                bool me_init_ok = (rb != NULL && g_mock.amd_rb_rptr == 0u && g_mock.amd_rb_wptr == 16u &&
                    mock_get32(rb + 0u) == 0xC0054400u && mock_get32(rb + 4u) == 1u &&
                    mock_get32(rb + 8u) == exp_w2 && mock_get32(rb + 12u) == (exp_max_ctx - 1u) &&
                    mock_get32(rb + 16u) == 0x00010000u && mock_get32(rb + 20u) == 0u &&
                    mock_get32(rb + 24u) == 0u);
                for (unsigned pad = 7u; me_init_ok && pad < 16u; ++pad) {
                    if (mock_get32(rb + pad * 4u) != 0x80000000u)
                        me_init_ok = false;
                }
                const uint32_t exp_reset = (ap.arch == BARE_GPU_AMD_TERASCALE1) ? 0x00000001u : 0x00004721u;
                if (!g_mock.amd_legacy_unhalt_fail && exp_pfp > 0u && val == exp_unhalt && me_init_ok &&
                    g_mock.amd_legacy_first_port == exp_first &&
                    g_mock.amd_legacy_pfp_dwords == exp_pfp && g_mock.amd_legacy_me_dwords == exp_me &&
                    g_mock.amd_pfp_ucode_addr == 0u && g_mock.amd_legacy_me_waddr == 0u &&
                    g_mock.amd_legacy_me_raddr == 0u && g_mock.amd_grbm_cp_reset_pulses > 0u &&
                    g_mock.amd_grbm_last_reset_mask == exp_reset) {
                    g_mock.amd_cp_halted = false;
                    g_mock.amd_rb_rptr = g_mock.amd_rb_wptr;
                    g_mock.amd_legacy_unhalt_count++;
                }
            } else if (g_mock.vendor == 0x1002u && bare_gpu_classify(g_mock.vendor, g_mock.device, &ap) &&
                       ap.arch >= BARE_GPU_AMD_RDNA3) {
                const bool is_apu_m =
                    (ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_0_1 || ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_0_4 ||
                     ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_0 || ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_1 ||
                     ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_2);
                const uint32_t exp_cp_mask = is_apu_m ? 0x03u
                    : ((ap.arch == BARE_GPU_AMD_RDNA3) ? 0xFCu : 0x6Cu);
                const uint32_t exp_pfp_rst = is_apu_m ? 0u
                    : ((ap.arch == BARE_GPU_AMD_RDNA3) ? 0x000C0000u : 0x00040000u);
                const uint32_t exp_me_rst = is_apu_m ? 0u
                    : ((ap.arch == BARE_GPU_AMD_RDNA3) ? 0x00300000u : 0x00100000u);
                const bool rs64_pc_ok = is_apu_m ||
                    ((g_mock.amd_pfp_prgrm_lo[0] != 0u || g_mock.amd_pfp_prgrm_hi[0] != 0u) &&
                     (g_mock.amd_me_prgrm_lo[0]  != 0u || g_mock.amd_me_prgrm_hi[0]  != 0u) &&
                     (ap.arch != BARE_GPU_AMD_RDNA3 ||
                      ((g_mock.amd_pfp_prgrm_lo[1] != 0u || g_mock.amd_pfp_prgrm_hi[1] != 0u) &&
                       (g_mock.amd_me_prgrm_lo[1]  != 0u || g_mock.amd_me_prgrm_hi[1]  != 0u))));
                if (off == 0x02A00Cu && val == 0u &&
                    g_mock.amd_psp_ring_created > 0u && g_mock.amd_psp_cmd_submits > 0u &&
                    (g_mock.amd_psp_seen_cp_mask & exp_cp_mask) == exp_cp_mask &&
                    (g_mock.amd_gc11_pfp_rst_done & exp_pfp_rst) == exp_pfp_rst &&
                    (g_mock.amd_gc11_me_rst_done  & exp_me_rst)  == exp_me_rst &&
                    rs64_pc_ok &&
                    g_mock.amd_rb_active == 1u && g_mock.amd_cp_max_context == 7u &&
                    g_mock.amd_cp_device_id == 1u && g_mock.amd_rb_vmid == 0u &&
                    (g_mock.amd_mes_cntl & 0x04000000u) != 0u && (g_mock.amd_mes_cntl & 0x40000000u) == 0u &&
                    (g_mock.amd_vm_ctx0_cntl & 1u) != 0u && (g_mock.amd_vm_l2_cntl & 1u) != 0u &&
                    (g_mock.amd_vm_l1_cntl & 1u) != 0u && g_mock.tlb_flushed) {
                    g_mock.amd_cp_halted = false;
                }
            } else if (off == 0x0086D8u && val == 0u && g_mock.amd_pfp_ucode_dwords > 0u &&
                g_mock.amd_me_ucode_dwords > 0u && g_mock.amd_ce_ucode_dwords > 0u &&
                (g_mock.amd_vm_ctx0_cntl & 1u) != 0u && (g_mock.amd_vm_l2_cntl & 1u) != 0u &&
                (g_mock.amd_vm_l1_cntl & 1u) != 0u && g_mock.tlb_flushed) {
                g_mock.amd_cp_halted = false;
            }
        }
        break;
    case 0x00C150u:
        if (mock_amd_vm_class() >= 6u) {
            /* Vega..RDNA 4 CP_RB0_WPTR (0xC150) */
            g_mock.amd_rb_wptr = val;
            if (g_mock.amd_cp_halted) {
                if (val == 0u) g_mock.amd_rb_wptr64_prev = 0ull;
                break;
            }
            if (!g_mock.suppress_doorbell && g_mock.amd_rb_cntl != 0u) {
                if ((g_mock.amd_rb_cntl & 0x3Fu) != 9u) g_mock.spec_rejects++;
                else execute_amd_ring();
            } else if (g_mock.suppress_doorbell && g_mock.stale_fence_on_drop) {
                write_fence_gva(24578ull * 4096ull, g_mock.stale_fence_val);
            }
        } else {
            g_mock.amd_pfp_ucode_addr = val;
        }
        break;
    case 0x00C154u:
        if (mock_amd_vm_class() >= 6u) {
            /* Vega..RDNA 4 CP_RB0_WPTR_HI (0xC154) */
            g_mock.amd_rb_wptr_hi = val;
        } else {
            g_mock.amd_pfp_ucode_dwords++;
            if (g_mock.amd_legacy_first_port == 0u) g_mock.amd_legacy_first_port = 0xC154u;
            if (g_mock.amd_pfp_ucode_addr < 2176u)
                g_mock.amd_legacy_pfp_buf[g_mock.amd_pfp_ucode_addr] = val;
            g_mock.amd_pfp_ucode_addr++;
            if (g_mock.amd_pfp_ucode_addr > g_mock.amd_legacy_pfp_dwords)
                g_mock.amd_legacy_pfp_dwords = g_mock.amd_pfp_ucode_addr;
        }
        break;
    case 0x00C158u: g_mock.amd_legacy_me_raddr = val; break;
    case 0x00C15Cu: g_mock.amd_legacy_me_waddr = val; break;
    case 0x00C160u: {
        BareGpuProfile ap;
        if (g_mock.vendor == 0x1002u && bare_gpu_classify(g_mock.vendor, g_mock.device, &ap)) {
            if (ap.submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY) {
                if (g_mock.amd_legacy_first_port == 0u) g_mock.amd_legacy_first_port = 0xC160u;
                if (g_mock.amd_legacy_me_waddr < 5376u)
                    g_mock.amd_legacy_me_buf[g_mock.amd_legacy_me_waddr] = val;
                g_mock.amd_legacy_me_waddr++;
                if (g_mock.amd_legacy_me_waddr > g_mock.amd_legacy_me_dwords)
                    g_mock.amd_legacy_me_dwords = g_mock.amd_legacy_me_waddr;
            } else if (ap.arch == BARE_GPU_AMD_GCN1 || ap.arch == BARE_GPU_AMD_GCN2) {
                g_mock.amd_me_ucode_dwords++;
            }
        }
        break;
    }
    case 0x00C164u: g_mock.amd_rb_doorbell_cntl = val; break;
    case 0x00C168u:
        if (mock_amd_vm_class() >= 6u) g_mock.amd_rb_doorbell_lo = val;
        break; /* GCN 1-2 CP_CE_UCODE_ADDR; Vega..RDNA4 DOORBELL_RANGE_LOWER */
    case 0x00C16Cu:
        if (mock_amd_vm_class() >= 6u) g_mock.amd_rb_doorbell_hi = val;
        else g_mock.amd_ce_ucode_dwords++;
        break; /* GCN 1-2 CP_CE_UCODE_DATA; Vega..RDNA4 DOORBELL_RANGE_UPPER */
    case 0x03E050u: g_mock.amd_pfp_ucode_addr = val; break; /* GCN3/Polaris/Vega/RDNA1-2 PFP_ADDR */
    case 0x03E054u: g_mock.amd_pfp_ucode_dwords++; break;   /* GCN3/Polaris/Vega/RDNA1-2 PFP_DATA */
    case 0x03E058u: break;                                  /* GCN3/Polaris/Vega/RDNA1-2 ME_WADDR */
    case 0x03E05Cu: g_mock.amd_me_ucode_dwords++; break;    /* GCN3/Polaris/Vega/RDNA1-2 ME_DATA */
    case 0x03E060u: break;                                  /* GCN3/Polaris/Vega/RDNA1-2 CE_ADDR */
    case 0x03E064u: g_mock.amd_ce_ucode_dwords++; break;    /* GCN3/Polaris/Vega/RDNA1-2 CE_DATA */
    case 0x058190u: g_mock.amd_psp_c2pmsg36 = val; break;
    case 0x05818Cu: { /* MP0/MPASP C2PMSG_35: PSP bootloader load components (KDB..SYSDRV..SOSDRV) */
        g_mock.amd_psp_c2pmsg35 = val;
        if (g_mock.amd_psp_bl_fault || g_mock.amd_psp_bl_timeout || g_mock.amd_psp_c2pmsg36 == 0u)
            break;
        const uint64_t comp_gva = (uint64_t)g_mock.amd_psp_c2pmsg36 << 20;
        const uint8_t *cp = hw_mmu_walk(comp_gva);
        if (!cp)
            break;
        if (val == 0x00020000u) { /* PSP_BL__LOAD_SOSDRV: requires SYS_DRV (bit 2) already loaded! */
            if (g_mock.amd_psp_bl_sos_timeout)
                break;
            if ((g_mock.amd_psp_bl_loaded_mask & (1u << 2)) != 0u) {
                g_mock.amd_psp_bl_loaded_mask |= (1u << 1);
                g_mock.amd_psp_bl_sos_first_dw = mock_get32(cp);
                g_mock.amd_psp_c2pmsg35 = 0x80000000u;
                g_mock.amd_psp_c2pmsg81 = 0x00000001u; /* SOS alive! */
                g_mock.amd_psp_c2pmsg64 = 0x80000000u;
            }
        } else {
            uint32_t bit = 0u;
            if (val == 0x00010000u)      { bit = 2u; g_mock.amd_psp_bl_sys_first_dw = mock_get32(cp); }
            else if (val == 0x00080000u) bit = 3u;
            else if (val == 0x10000000u) bit = 5u;
            else if (val == 0x000B0000u) bit = 7u;
            else if (val == 0x000D0000u) bit = 8u;
            else if (val == 0x000C0000u) bit = 9u;
            else if (val == 0x000E0000u) bit = 10u;
            else if (val == 0x000F0000u) bit = 11u;
            else if (val == 0x20000000u) bit = 12u;
            if (bit != 0u) {
                g_mock.amd_psp_bl_loaded_mask |= (1u << bit);
                g_mock.amd_psp_c2pmsg35 = 0x80000000u;
            }
        }
        break;
    }
    case 0x058214u: g_mock.amd_psp_c2pmsg69 = val; g_mock.amd_psp_dma_lo = val; break;
    case 0x058218u: g_mock.amd_psp_c2pmsg70 = val; break;
    case 0x05821Cu: g_mock.amd_psp_c2pmsg71 = val; break;
    case 0x058200u: /* MP0/MPASP C2PMSG_64: psp_gfx_ctrl.cmd_resp (INIT_GPCOM_RING / DESTROY_RINGS) */
        if (g_mock.amd_psp_c2p64_fault != 0u) {
            g_mock.amd_psp_c2pmsg64 = g_mock.amd_psp_c2p64_fault;
        } else if (val == 0x00020000u && g_mock.amd_psp_init_timeout) {
            g_mock.amd_psp_c2pmsg64 = val; /* Bit 31 cleared => INIT_GPCOM_RING timeout */
        } else if (val == 0x00020000u && g_mock.amd_psp_c2pmsg81 != 0u &&
                   g_mock.amd_psp_c2pmsg71 == 4096u &&
                   hw_mmu_walk((uint64_t)g_mock.amd_psp_c2pmsg69 | ((uint64_t)g_mock.amd_psp_c2pmsg70 << 32)) != NULL) {
            g_mock.amd_psp_c2pmsg67 = 0u;
            g_mock.amd_psp_c2pmsg68 = 0u;
            g_mock.amd_psp_fw_count = 0u;
            g_mock.amd_psp_ring_live = true;
            g_mock.amd_psp_ring_created++;
            g_mock.amd_psp_c2pmsg64 = 0x80000000u;
        } else if (val == 0x00030000u) {
            if (g_mock.amd_psp_last_fw_page && hw_mmu_walk(g_mock.amd_psp_last_fw_gva) == g_mock.amd_psp_last_fw_page)
                g_mock.amd_psp_destroy_fw_alive++;
            if (g_mock.amd_psp_destroy_fault != 0u) {
                g_mock.amd_psp_c2pmsg64 = g_mock.amd_psp_destroy_fault;
            } else {
                g_mock.amd_psp_ring_live = false;
                g_mock.amd_psp_ring_destroyed++;
                g_mock.amd_psp_c2pmsg64 = 0x80000000u;
            }
        } else {
            g_mock.amd_psp_c2pmsg64 = 0x80000001u; /* Error status in [15:0] */
        }
        break;
    case 0x05820Cu: { /* MP0/MPASP C2PMSG_67: PSP KM GPCOM ring WPTR doorbell (DWORDs) */
        const uint32_t old_wptr = g_mock.amd_psp_c2pmsg67;
        g_mock.amd_psp_c2pmsg67 = val;
        if (g_mock.amd_psp_ring_live &&
            old_wptr < 1024u && (old_wptr & 15u) == 0u && val == ((old_wptr + 16u) % 1024u)) {
            const uint64_t ring_gva = (uint64_t)g_mock.amd_psp_c2pmsg69 | ((uint64_t)g_mock.amd_psp_c2pmsg70 << 32);
            const uint8_t *ring_p = hw_mmu_walk(ring_gva);
            if (ring_p) {
                const uint8_t *fr = ring_p + (size_t)(old_wptr / 16u) * 64u;
                const uint64_t cmd_gva   = (uint64_t)mock_get32(fr + 0u)  | ((uint64_t)mock_get32(fr + 4u) << 32);
                const uint32_t cmd_sz    = mock_get32(fr + 8u);
                const uint64_t fence_gva = (uint64_t)mock_get32(fr + 12u) | ((uint64_t)mock_get32(fr + 16u) << 32);
                const uint32_t fence_val = mock_get32(fr + 20u);
                uint8_t *cmd_p   = hw_mmu_walk(cmd_gva);
                uint8_t *fence_p = hw_mmu_walk(fence_gva);
                if (cmd_p && fence_p && cmd_sz == 1024u &&
                    mock_get32(cmd_p + 0u) == 1024u && mock_get32(cmd_p + 4u) == 1u &&
                    mock_get32(cmd_p + 8u) == 0x21u /* GFX_CMD_ID_AUTOLOAD_RLC */) {
                    g_mock.amd_psp_cmd_submits++;
                    g_mock.amd_psp_autoload_count++;
                    g_mock.amd_psp_c2pmsg68 = val;
                    g_mock.amd_psp_pending_fence_ptr = (uint32_t *)fence_p;
                    g_mock.amd_psp_pending_fence_val = fence_val;
                    uint32_t rstat = g_mock.amd_psp_cmd_status_fault;
                    if (rstat == 0u && g_mock.amd_psp_fail_cmd_idx != 0u &&
                        g_mock.amd_psp_cmd_submits == g_mock.amd_psp_fail_cmd_idx)
                        rstat = 0xFFFF0002u;
                    /* Require IMU_I(68), IMU_D(69), and RLC_G(8) loaded before AUTOLOAD_RLC! */
                    bool saw_imu_i = false, saw_imu_d = false, saw_rlc_g = false;
                    for (uint32_t f = 0u; f < g_mock.amd_psp_fw_count; ++f) {
                        if (g_mock.amd_psp_fw_types[f] == 68u) saw_imu_i = true;
                        if (g_mock.amd_psp_fw_types[f] == 69u) saw_imu_d = true;
                        if (g_mock.amd_psp_fw_types[f] == 8u)  saw_rlc_g = true;
                    }
                    if (!saw_imu_i || !saw_imu_d || !saw_rlc_g)
                        rstat = 0xFFFF0006u;
                    cmd_p[864] = (uint8_t)rstat;
                    cmd_p[865] = (uint8_t)(rstat >> 8);
                    cmd_p[866] = (uint8_t)(rstat >> 16);
                    cmd_p[867] = (uint8_t)(rstat >> 24);
                    const bool do_timeout = g_mock.amd_psp_fence_timeout ||
                        (g_mock.amd_psp_timeout_cmd_idx != 0u &&
                         g_mock.amd_psp_cmd_submits == g_mock.amd_psp_timeout_cmd_idx);
                    if (!do_timeout) {
                        if (rstat == 0u && !g_mock.amd_rlc_boot_hang) {
                            g_mock.amd_rlc_cntl = 1u;
                            g_mock.amd_rlc_boot_stat = 0x80000000u; /* BOOTLOAD_COMPLETE */
                        }
                        __atomic_store_n((uint32_t *)fence_p, fence_val, __ATOMIC_RELEASE);
                    }
                } else if (cmd_p && fence_p && cmd_sz == 1024u &&
                    mock_get32(cmd_p + 0u) == 1024u && mock_get32(cmd_p + 4u) == 1u &&
                    mock_get32(cmd_p + 8u) == 6u /* GFX_CMD_ID_LOAD_IP_FW */) {
                    const uint64_t fw_gva  = (uint64_t)mock_get32(cmd_p + 28u) | ((uint64_t)mock_get32(cmd_p + 32u) << 32);
                    const uint32_t fw_sz   = mock_get32(cmd_p + 36u);
                    const uint32_t fw_type = mock_get32(cmd_p + 40u);
                    const bool valid_type = (fw_type == 1u || fw_type == 2u ||
                                             fw_type == 7u || fw_type == 8u ||
                                             fw_type == 20u || fw_type == 21u || fw_type == 22u ||
                                             fw_type == 25u || fw_type == 26u || fw_type == 48u ||
                                             fw_type == 33u || fw_type == 34u ||
                                             fw_type == 68u || fw_type == 69u ||
                                             fw_type == 87u || fw_type == 88u ||
                                             fw_type == 90u || fw_type == 91u ||
                                             fw_type == 92u || fw_type == 93u);
                    if (fw_sz > 0u && (fw_gva & 0xFFFull) == 0ull && hw_mmu_walk(fw_gva) != NULL && valid_type) {
                        uint32_t fnv = 2166136261u;
                        bool all_mapped = true;
                        for (uint32_t off_b = 0u; off_b < fw_sz; ) {
                            const uint8_t *pg = hw_mmu_walk(fw_gva + (uint64_t)(off_b & ~4095u));
                            if (!pg) { all_mapped = false; break; }
                            uint32_t chunk = 4096u - (off_b & 4095u);
                            if (chunk > fw_sz - off_b) chunk = fw_sz - off_b;
                            for (uint32_t j = 0u; j < chunk; ++j)
                                fnv = (fnv ^ pg[(off_b & 4095u) + j]) * 16777619u;
                            off_b += chunk;
                        }
                        if (!all_mapped) break;
                        g_mock.amd_psp_last_fw_type = fw_type;
                        g_mock.amd_psp_last_fw_size = fw_sz;
                        g_mock.amd_psp_last_fw_gva = fw_gva;
                        g_mock.amd_psp_last_fw_page = hw_mmu_walk(fw_gva);
                        g_mock.amd_psp_pending_fence_ptr = (uint32_t *)fence_p;
                        g_mock.amd_psp_pending_fence_val = fence_val;
                        if (g_mock.amd_psp_fw_count < 32u) {
                            g_mock.amd_psp_fw_types[g_mock.amd_psp_fw_count] = fw_type;
                            g_mock.amd_psp_fw_sizes[g_mock.amd_psp_fw_count] = fw_sz;
                            g_mock.amd_psp_fw_fnvs[g_mock.amd_psp_fw_count]  = fnv;
                            g_mock.amd_psp_fw_count++;
                        }
                        if (fw_type == 33u) g_mock.amd_psp_seen_mes_code++;
                        if (fw_type == 34u) g_mock.amd_psp_seen_mes_data++;
                        if (fw_type == 2u)  g_mock.amd_psp_seen_cp_mask |= 0x01u;
                        if (fw_type == 1u)  g_mock.amd_psp_seen_cp_mask |= 0x02u;
                        if (fw_type == 87u) g_mock.amd_psp_seen_cp_mask |= 0x04u;
                        if (fw_type == 90u) g_mock.amd_psp_seen_cp_mask |= 0x08u;
                        if (fw_type == 91u) g_mock.amd_psp_seen_cp_mask |= 0x10u;
                        if (fw_type == 88u) g_mock.amd_psp_seen_cp_mask |= 0x20u;
                        if (fw_type == 92u) g_mock.amd_psp_seen_cp_mask |= 0x40u;
                        if (fw_type == 93u) g_mock.amd_psp_seen_cp_mask |= 0x80u;
                        g_mock.amd_psp_cmd_submits++;
                        g_mock.amd_psp_c2pmsg68 = val;
                        uint32_t rstat = g_mock.amd_psp_cmd_status_fault;
                        if (rstat == 0u && g_mock.amd_psp_fail_cmd_idx != 0u &&
                            g_mock.amd_psp_cmd_submits == g_mock.amd_psp_fail_cmd_idx)
                            rstat = 0xFFFF0002u;
                        cmd_p[864] = (uint8_t)rstat;
                        cmd_p[865] = (uint8_t)(rstat >> 8);
                        cmd_p[866] = (uint8_t)(rstat >> 16);
                        cmd_p[867] = (uint8_t)(rstat >> 24);
                        const bool do_timeout = g_mock.amd_psp_fence_timeout ||
                            (g_mock.amd_psp_timeout_cmd_idx != 0u &&
                             g_mock.amd_psp_cmd_submits == g_mock.amd_psp_timeout_cmd_idx);
                        if (!do_timeout)
                            __atomic_store_n((uint32_t *)fence_p, fence_val, __ATOMIC_RELEASE);
                        if (g_mock.amd_psp_tlb_hang_on_cmd)
                            g_mock.amd_tlb_flush_hang = true;
                    }
                }
            }
        }
        break;
    }
    case 0x03B000u:
        if (g_mock.amd_rlc_stop_ignore && (val & 1u) == 0u) break;
        g_mock.amd_rlc_cntl = val;
        if ((val & 1u) == 0u) g_mock.amd_rlc_boot_stat = 0u;
        break;
    case 0x03B200u: g_mock.amd_rlc_srm_cntl = val; break;
    case 0x008704u: g_mock.amd_rb_wptr_delay = val; break;
    case 0x00C12Cu: g_mock.amd_cp_device_id = val; break;
    case 0x00C144u: g_mock.amd_rb_vmid = val; break;
    case 0x00C290u:
        if ((g_mock.amd_grbm_gfx_cntl & 0x0Cu) == 0u && (g_mock.amd_grbm_gfx_cntl & 3u) < 2u)
            g_mock.amd_pfp_prgrm_lo[g_mock.amd_grbm_gfx_cntl & 3u] = val;
        break;
    case 0x00C2E4u:
        if ((g_mock.amd_grbm_gfx_cntl & 0x0Cu) == 0u && (g_mock.amd_grbm_gfx_cntl & 3u) < 2u)
            g_mock.amd_pfp_prgrm_hi[g_mock.amd_grbm_gfx_cntl & 3u] = val;
        break;
    case 0x00C294u:
        if ((g_mock.amd_grbm_gfx_cntl & 0x0Cu) == 0u && (g_mock.amd_grbm_gfx_cntl & 3u) < 2u)
            g_mock.amd_me_prgrm_lo[g_mock.amd_grbm_gfx_cntl & 3u] = val;
        break;
    case 0x00C364u:
        if ((g_mock.amd_grbm_gfx_cntl & 0x0Cu) == 0u && (g_mock.amd_grbm_gfx_cntl & 3u) < 2u)
            g_mock.amd_me_prgrm_hi[g_mock.amd_grbm_gfx_cntl & 3u] = val;
        break;
    case 0x00C2B8u: g_mock.amd_cp_max_context = val; break;
    case 0x00C680u: g_mock.amd_rb_active = val; break;
    case 0x02A400u: g_mock.amd_grbm_gfx_cntl = val; break;
    case 0x032000u: g_mock.amd_mes_prgrm_lo = val; g_mock.amd_mes_pc_grbm_lo = g_mock.amd_grbm_gfx_cntl; break;
    case 0x032274u: g_mock.amd_mes_prgrm_hi = val; g_mock.amd_mes_pc_grbm_hi = g_mock.amd_grbm_gfx_cntl; break;
    case 0x03201Cu: /* GC 11/12 regCP_MES_CNTL */
        g_mock.amd_mes_cntl_writes++;
        if ((val & 0x40000000u) != 0u) {
            if (!g_mock.amd_mes_halt_fault)
                g_mock.amd_mes_cntl = val;
        } else if ((val & 0x04000000u) != 0u) {
            if (!g_mock.amd_mes_enable_fault && g_mock.amd_psp_seen_mes_code > 0u &&
                g_mock.amd_psp_seen_mes_data > 0u && g_mock.amd_psp_cmd_status_fault == 0u &&
                g_mock.amd_mes_pc_grbm_lo == 0x0Cu && g_mock.amd_mes_pc_grbm_hi == 0x0Cu &&
                g_mock.amd_grbm_gfx_cntl == 0u)
                g_mock.amd_mes_cntl = val;
        } else {
            g_mock.amd_mes_cntl = val;
        }
        break;
    case 0x00C050u: g_mock.intel_guc_wopcm_size = val; break;
    case 0x00C300u: g_mock.intel_guc_dma_src_lo = val; break;
    case 0x00C304u: g_mock.intel_guc_dma_src_hi = val; break;
    case 0x00C308u: g_mock.intel_guc_dma_dst_lo = val; break;
    case 0x00C30Cu: g_mock.intel_guc_dma_dst_hi = val; break;
    case 0x00C310u: g_mock.intel_guc_dma_size   = val; break;
    case 0x00C314u:
        if (val == 0x00100000u) {
            g_mock.intel_guc_dma_disable_seen = true;
            break;
        }
        g_mock.intel_guc_dma_ctrl = val;
        if ((val & 0x00110011u) == 0x00110011u && !g_mock.intel_guc_dma_hang) {
            /* Strictly verify Linux v6.14 xe_uc_fw.c & xe_guc.c GuC DMA protocol over REAL GGTT! */
            const uint32_t src_space = (g_mock.intel_guc_dma_src_hi >> 16) & 31u;
            const uint32_t dst_space = (g_mock.intel_guc_dma_dst_hi >> 16) & 31u;
            const uint64_t src_ggtt  = (uint64_t)g_mock.intel_guc_dma_src_lo |
                                       ((uint64_t)(g_mock.intel_guc_dma_src_hi & 0xFFFFu) << 32);
            const uint32_t sz = g_mock.intel_guc_dma_size;
            if ((g_mock.intel_guc_wopcm_size & 1u) != 0u &&
                src_space == 8u && dst_space == 7u &&
                g_mock.intel_guc_dma_dst_lo == 0x2000u &&
                sz >= 128u && sz <= 1048576u &&
                g_mock.intel_guc_rsa_writes > 0u &&
                g_mock.tlb_flushed) {
                /* Walk Intel 64-bit GGTT across every byte of [src_ggtt .. src_ggtt + sz) */
                uint32_t h = 2166136261u;
                bool walk_ok = true;
                uint32_t css_hdr[10];
                zero_mem(css_hdr, sizeof(css_hdr));
                uint32_t pos = 0u;
                while (pos < sz) {
                    const uint64_t gva = src_ggtt + pos;
                    const uint32_t pg  = (uint32_t)(gva >> 12);
                    const uint32_t poff = (uint32_t)(gva & 0xFFFu);
                    uint32_t chunk = 4096u - poff;
                    if (chunk > sz - pos) chunk = sz - pos;
                    if (pg >= 39424u || (g_intel_ggtt64[pg] & 1ull) == 0ull) { walk_ok = false; break; }
                    const uint8_t *host = (const uint8_t *)bus_phys_to_host(g_intel_ggtt64[pg] & ~0xFFFull);
                    if (!host) { walk_ok = false; break; }
                    for (uint32_t k = 0u; k < chunk; ++k) {
                        const uint8_t b = host[poff + k];
                        h ^= b; h *= 16777619u;
                        if (pos + k < 40u) {
                            const uint32_t w = (pos + k) >> 2;
                            css_hdr[w] |= (uint32_t)b << (((pos + k) & 3u) * 8u);
                        }
                    }
                    pos += chunk;
                }
                /* Verify CSS header inside transferred bytes AND verify RSA key (MMIO scratch or GGTT pointer) */
                const uint32_t key_dw = css_hdr[7];
                const uint32_t hdr_dw = css_hdr[1];
                const uint32_t size_dw = css_hdr[6];
                const uint32_t exp_xfer = (size_dw >= hdr_dw) ? (128u + (size_dw - hdr_dw) * 4u) : 0u;
                if (walk_ok && css_hdr[0] == 6u && css_hdr[4] == 0x8086u && sz == exp_xfer &&
                    (key_dw == 64u || key_dw == 96u)) {
                    uint32_t rh = 2166136261u;
                    bool rsa_ok = true;
                    if (key_dw == 64u) {
                        if (g_mock.intel_guc_rsa_writes < 64u) rsa_ok = false;
                        for (uint32_t i = 0u; i < 64u && rsa_ok; ++i) {
                            const uint32_t dw = g_mock.intel_guc_rsa_scratch[i];
                            for (unsigned s = 0u; s < 4u; ++s) { rh ^= (uint8_t)(dw >> (s * 8u)); rh *= 16777619u; }
                        }
                    } else {
                        const uint64_t rsa_gva = (uint64_t)g_mock.intel_guc_rsa_scratch[0];
                        for (uint32_t rp = 0u; rp < 384u; ) {
                            const uint64_t ga = rsa_gva + rp;
                            const uint32_t pg = (uint32_t)(ga >> 12);
                            const uint32_t poff = (uint32_t)(ga & 0xFFFu);
                            uint32_t ch = 4096u - poff;
                            if (ch > 384u - rp) ch = 384u - rp;
                            if (pg >= 39424u || (g_intel_ggtt64[pg] & 1ull) == 0ull) { rsa_ok = false; break; }
                            const uint8_t *host = (const uint8_t *)bus_phys_to_host(g_intel_ggtt64[pg] & ~0xFFFull);
                            if (!host) { rsa_ok = false; break; }
                            for (uint32_t k = 0u; k < ch; ++k) { rh ^= host[poff + k]; rh *= 16777619u; }
                            rp += ch;
                        }
                    }
                    if (rsa_ok) {
                        /* Verify exact Linux v6.14 GUC_CTL_ADS in SOFT_SCRATCH(5) = (ads_ggtt>>12)<<1 (NO |1!)
                         * and walk all 4 GGTT pages of struct guc_ads + policies + sysinfo + golden LRC! */
                        const uint32_t ctl_ads = g_mock.intel_guc_scratch[5];
                        bool ads_ok = ((ctl_ads & 1u) == 0u) && ((ctl_ads >> 1) != 0u);
                        if (ads_ok) {
                            const uint32_t ads_gva = (ctl_ads >> 1) << 12;
                            const uint32_t *ads_p0 = (const uint32_t *)hw_mmu_walk((uint64_t)ads_gva);
                            const uint32_t *ads_p1 = (const uint32_t *)hw_mmu_walk((uint64_t)ads_gva + 0x1000ull);
                            if (!ads_p0 || !ads_p1) {
                                ads_ok = false;
                            } else {
                                /* struct guc_ads offsets after 4096B reg_state_list[16][32]:
                                 * +0x1004 policies, +0x1008 sysinfo, +0x1014 golden_lrca[0], +0x1054 eng_sz[0], +0x1094 priv */
                                const uint32_t pol_gva  = ads_p1[0x004u / 4u];
                                const uint32_t sys_gva  = ads_p1[0x008u / 4u];
                                const uint32_t lrc_gva  = ads_p1[0x014u / 4u];
                                const uint32_t eng_sz   = ads_p1[0x054u / 4u];
                                const uint32_t priv_gva = ads_p1[0x094u / 4u];
                                const uint32_t *pol = (const uint32_t *)hw_mmu_walk(pol_gva);
                                const uint32_t *sys = (const uint32_t *)hw_mmu_walk(sys_gva);
                                const uint32_t *lrc0 = (const uint32_t *)hw_mmu_walk(lrc_gva);
                                const uint32_t *lrc1 = (const uint32_t *)hw_mmu_walk((uint64_t)lrc_gva + 0x1000ull);
                                const uint32_t *priv = (const uint32_t *)hw_mmu_walk(priv_gva);
                                if (!pol || !sys || !lrc0 || !lrc1 || !priv ||
                                    pol[16] != 500000u || pol[17] != 1u || pol[18] != 15u ||
                                    sys[512u / 4u] != 1u || eng_sz != 8192u ||
                                    lrc0[0] != 0u || lrc1[1] != ((0x22u << 23) | 9u) || lrc1[2] != 0x2244u) {
                                    ads_ok = false;
                                } else {
                                    g_mock.intel_guc_ads_gva = ads_gva;
                                    g_mock.intel_guc_ads_verified = true;
                                }
                            }
                        }
                        if (ads_ok) {
                            g_mock.intel_guc_xfer_fnv   = h;
                            g_mock.intel_guc_xfer_bytes = sz;
                            g_mock.intel_guc_rsa_fnv    = rh;
                            g_mock.intel_guc_ready      = true;
                        } else {
                            g_mock.spec_rejects++;
                        }
                    } else {
                        g_mock.spec_rejects++;
                    }
                } else {
                    g_mock.spec_rejects++;
                }
            } else {
                g_mock.spec_rejects++;
            }
        }
        break;
    case 0x00C180u:
        g_mock.intel_guc_scratch0 = val;
        g_mock.intel_guc_scratch[0] = val;
        break; /* SOFT_SCRATCH(0) boot param ONLY */
    case 0x1901F0u: { /* GUC_HOST_INTERRUPT (xe_guc.c:1267-1310 primary GT MMIO HXG & CTB doorbell) */
        if ((val & 1u) == 0u) break;
        g_mock.intel_guc_h2g_ints++;
        /* Case A: MMIO HXG request pending in VF_SW_FLAG(0..3) (0x190240..0x19024C) */
        if (g_mock.intel_guc_vf_sw_dirty) {
            g_mock.intel_guc_vf_sw_dirty = false;
            const uint32_t req0 = g_mock.intel_guc_vf_sw_flag[0];
            if ((req0 & 0xF0000000u) != 0u || (req0 & 0xFFFFu) == 0u) {
                g_mock.spec_rejects++;
                g_mock.intel_guc_vf_sw_flag[0] = 0xE0000030u;
                break;
            }
            const uint32_t act = req0 & 0xFFFFu;
            if (g_mock.intel_guc_mmio_force_reply != 0u) {
                g_mock.intel_guc_vf_sw_flag[0] = g_mock.intel_guc_mmio_force_reply;
                break;
            }
            if (g_mock.intel_guc_reject_ctb) {
                g_mock.intel_guc_vf_sw_flag[0] = 0xE0000001u; /* GUC_HXG_TYPE_RESPONSE_FAILURE */
                break;
            }
            g_mock.intel_guc_mmio_busy_left = g_mock.intel_guc_mmio_busy_polls;
            if (act == 0x0508u) { /* HOST2GUC_SELF_CFG */
                const uint16_t key = (uint16_t)(g_mock.intel_guc_vf_sw_flag[1] >> 16);
                const uint16_t klen = (uint16_t)(g_mock.intel_guc_vf_sw_flag[1] & 0xFFFFu);
                const uint64_t kval = (uint64_t)g_mock.intel_guc_vf_sw_flag[2] |
                                      ((uint64_t)g_mock.intel_guc_vf_sw_flag[3] << 32);
                bool ok = false;
                if (key == 0x0902u && klen == 2u && kval != 0ull) { g_mock.intel_guc_h2g_buf_gva = kval;  g_mock.intel_guc_self_cfg_mask |= 1u << 0; ok = true; }
                else if (key == 0x0903u && klen == 2u && kval != 0ull) { g_mock.intel_guc_h2g_desc_gva = kval; g_mock.intel_guc_self_cfg_mask |= 1u << 1; ok = true; }
                else if (key == 0x0904u && klen == 1u && kval >= 4096ull && (kval & 4095ull) == 0ull) { g_mock.intel_guc_h2g_size = (uint32_t)kval; g_mock.intel_guc_self_cfg_mask |= 1u << 2; ok = true; }
                else if (key == 0x0905u && klen == 2u && kval != 0ull) { g_mock.intel_guc_g2h_buf_gva = kval;  g_mock.intel_guc_self_cfg_mask |= 1u << 3; ok = true; }
                else if (key == 0x0906u && klen == 2u && kval != 0ull) { g_mock.intel_guc_g2h_desc_gva = kval; g_mock.intel_guc_self_cfg_mask |= 1u << 4; ok = true; }
                else if (key == 0x0907u && klen == 1u && kval >= 4096ull && (kval & 4095ull) == 0ull) { g_mock.intel_guc_g2h_size = (uint32_t)kval; g_mock.intel_guc_self_cfg_mask |= 1u << 5; ok = true; }
                g_mock.intel_guc_vf_sw_flag[0] = ok ? 0xF0000001u : 0xE0000050u;
            } else if (act == 0x4509u) { /* HOST2GUC_CONTROL_CTB */
                const uint32_t ctl_en = g_mock.intel_guc_vf_sw_flag[1];
                if (ctl_en == 1u && g_mock.intel_guc_self_cfg_mask == 0x3Fu &&
                    g_mock.intel_guc_h2g_desc_gva != g_mock.intel_guc_g2h_desc_gva &&
                    g_mock.intel_guc_h2g_buf_gva != g_mock.intel_guc_g2h_buf_gva) {
                    g_mock.intel_guc_ctb_enabled = true;
                    g_mock.intel_guc_vf_sw_flag[0] = 0xF0000000u;
                } else if (ctl_en == 0u) {
                    g_mock.intel_guc_ctb_enabled = false;
                    g_mock.intel_guc_vf_sw_flag[0] = 0xF0000000u;
                } else {
                    g_mock.spec_rejects++;
                    g_mock.intel_guc_vf_sw_flag[0] = 0xE000000Au;
                }
            } else {
                g_mock.spec_rejects++;
                g_mock.intel_guc_vf_sw_flag[0] = 0xE0000030u;
            }
            break;
        }
        /* Case B: Process H2G CTB circular ring over REAL Intel 64-bit GGTT! */
        if (g_mock.intel_guc_ctb_enabled && !g_mock.intel_guc_ctb_stall) {
            uint32_t *h2g_desc = (uint32_t *)hw_mmu_walk(g_mock.intel_guc_h2g_desc_gva);
            uint32_t *h2g_buf  = (uint32_t *)hw_mmu_walk(g_mock.intel_guc_h2g_buf_gva);
            uint32_t *g2h_desc = (uint32_t *)hw_mmu_walk(g_mock.intel_guc_g2h_desc_gva);
            uint32_t *g2h_buf  = (uint32_t *)hw_mmu_walk(g_mock.intel_guc_g2h_buf_gva);
            const uint32_t h2g_dws = g_mock.intel_guc_h2g_size / 4u;
            const uint32_t g2h_dws = g_mock.intel_guc_g2h_size / 4u;
            if (!h2g_desc || !h2g_buf || !g2h_desc || !g2h_buf || h2g_dws < 64u || g2h_dws < 64u) {
                g_mock.spec_rejects++;
                break;
            }
            while (h2g_desc[0] != h2g_desc[1]) {
                uint32_t head = h2g_desc[0];
                if (head >= h2g_dws) { g_mock.spec_rejects++; break; }
                const uint32_t ct0 = h2g_buf[head];
                if (ct0 == 0u) { h2g_desc[0] = (head + 1u) % h2g_dws; continue; }
                const uint32_t fmt = (ct0 >> 12) & 0xFu;
                const uint32_t ndw = ct0 & 0xFFu;
                const uint16_t fence = (uint16_t)(ct0 >> 16);
                const uint32_t avail = (h2g_desc[1] >= head)
                    ? (h2g_desc[1] - head)
                    : (h2g_dws - head + h2g_desc[1]);
                if (fmt != 0u || ndw == 0u || 1u + ndw > avail || 1u + ndw > h2g_dws) {
                    h2g_desc[2] = 2u; /* UNDERFLOW */
                    g_mock.spec_rejects++;
                    break;
                }
                const uint32_t hxg0 = h2g_buf[(head + 1u) % h2g_dws];
                const uint32_t origin = (hxg0 >> 31) & 1u;
                const uint32_t htype  = (hxg0 >> 28) & 7u;
                const uint32_t act    = hxg0 & 0xFFFFu;
                if (origin != 0u || htype != 2u) {
                    /* Linux v6.14 xe_guc_submit.c:490,680 & xe_guc_ct.c:694 use HOST FAST_REQUEST (htype=2)! */
                    g_mock.spec_rejects++;
                    h2g_desc[0] = (head + 1u + ndw) % h2g_dws;
                    break;
                }
                bool ok = false;
                if (act == 0x4502u && ndw == 12u) { /* XE_GUC_ACTION_REGISTER_CONTEXT (FAST_REQUEST) */
                    const uint32_t flags = h2g_buf[(head + 2u) % h2g_dws];
                    const uint32_t cid   = h2g_buf[(head + 3u) % h2g_dws];
                    const uint32_t lrca  = h2g_buf[(head + 11u) % h2g_dws];
                    const uint32_t *lrc_p0 = (const uint32_t *)hw_mmu_walk((uint64_t)(lrca & ~0xFFFu));
                    const uint32_t *lrc_p1 = (const uint32_t *)hw_mmu_walk((uint64_t)(lrca & ~0xFFFu) + 0x1000ull);
                    if (flags == 1u && cid != 0u && (lrca & 0x19u) == 0x19u &&
                        lrc_p0 && lrc_p0[0] == 0u && lrc_p1 &&
                        lrc_p1[0] == 0u && lrc_p1[1] == ((0x22u << 23) | 9u) &&
                        lrc_p1[2] == 0x2244u && lrc_p1[3] == 0x00090009u &&
                        lrc_p1[4] == 0x2034u && lrc_p1[6] == 0x2030u &&
                        lrc_p1[8] == 0x2038u && lrc_p1[10] == 0x203Cu &&
                        lrc_p1[12] == (0x0Au << 23)) {
                        g_mock.intel_guc_ctx_registered = true;
                        g_mock.intel_guc_ctx_id = cid;
                        g_mock.intel_guc_ctx_lrca = lrca & ~0xFFFu;
                        ok = true;
                    }
                } else if (act == 0x1001u && ndw == 3u) { /* SCHED_CONTEXT_MODE_SET (FAST_REQUEST -> G2H MODE_DONE EVENT!) */
                    const uint32_t cid  = h2g_buf[(head + 2u) % h2g_dws];
                    const uint32_t mode = h2g_buf[(head + 3u) % h2g_dws];
                    if (g_mock.intel_guc_ctx_registered && cid == g_mock.intel_guc_ctx_id && mode <= 1u) {
                        g_mock.intel_guc_ctx_enabled = (mode == 1u);
                        ok = true;
                        if (g_mock.intel_guc_mode_done_mode != 1u) {
                            uint32_t gt = g2h_desc[1];
                            if (g_mock.intel_guc_mode_done_mode == 8u) {
                                /* Wrap test: place 4-dword MODE_DONE across end of 1024-dword G2H ring! */
                                gt = g2h_dws - 2u;
                                g2h_desc[0] = gt;
                                g2h_desc[1] = gt;
                            } else if (gt + 4u > g2h_dws) {
                                g2h_buf[gt] = 0u;
                                gt = 0u;
                            }
                            if (g_mock.intel_guc_mode_done_mode == 4u) {
                                /* Negative: fake RESPONSE_SUCCESS instead of genuine MODE_DONE EVENT */
                                g2h_buf[(gt + 0u) % g2h_dws] = ((uint32_t)fence << 16) | 3u;
                                g2h_buf[(gt + 1u) % g2h_dws] = 0xF0000000u;
                                g2h_buf[(gt + 2u) % g2h_dws] = cid;
                                g2h_buf[(gt + 3u) % g2h_dws] = 1u;
                                g2h_desc[1] = (gt + 4u) % g2h_dws;
                            } else if (g_mock.intel_guc_mode_done_mode == 7u) {
                                /* Negative: missing runnable_state (ndw=2 instead of 3) */
                                g2h_buf[(gt + 0u) % g2h_dws] = ((uint32_t)fence << 16) | 2u;
                                g2h_buf[(gt + 1u) % g2h_dws] = 0x90001002u;
                                g2h_buf[(gt + 2u) % g2h_dws] = cid;
                                g2h_desc[1] = (gt + 3u) % g2h_dws;
                            } else {
                                const uint32_t rstate = (g_mock.intel_guc_mode_done_mode == 5u) ? 0u :
                                                        (g_mock.intel_guc_mode_done_mode == 6u) ? 2u : mode;
                                g2h_buf[(gt + 0u) % g2h_dws] = ((uint32_t)fence << 16) | 3u;
                                g2h_buf[(gt + 1u) % g2h_dws] = 0x90001002u; /* ORIGIN=GUC | TYPE=EVENT | SCHED_CONTEXT_MODE_DONE */
                                g2h_buf[(gt + 2u) % g2h_dws] = (g_mock.intel_guc_mode_done_mode == 2u) ? (cid + 99u) : cid;
                                g2h_buf[(gt + 3u) % g2h_dws] = rstate;
                                /* mode==3: truncated G2H! Header claims ndw=3 (4 dwords total) but gtail advances only 3! */
                                g2h_desc[1] = (gt + ((g_mock.intel_guc_mode_done_mode == 3u) ? 3u : 4u)) % g2h_dws;
                            }
                        }
                    }
                } else if (act == 0x1000u && ndw == 2u) { /* XE_GUC_ACTION_SCHED_CONTEXT (FAST_REQUEST) */
                    const uint32_t cid = h2g_buf[(head + 2u) % h2g_dws];
                    const uint32_t *lrc_p1 = (const uint32_t *)hw_mmu_walk((uint64_t)g_mock.intel_guc_ctx_lrca + 0x1000ull);
                    if (g_mock.intel_guc_ctx_enabled && cid == g_mock.intel_guc_ctx_id &&
                        lrc_p1 && lrc_p1[7] == g_mock.intel_rcs_tail) {
                        g_mock.intel_guc_sched_submits++;
                        ok = true;
                    }
                } else if (act == 0x4503u && ndw == 2u) { /* DEREGISTER_CONTEXT (FAST_REQUEST) */
                    const uint32_t cid = h2g_buf[(head + 2u) % h2g_dws];
                    if (cid == g_mock.intel_guc_ctx_id) {
                        g_mock.intel_guc_ctx_registered = false;
                        g_mock.intel_guc_ctx_enabled = false;
                        g_mock.intel_guc_dereg_count++;
                        ok = true;
                    }
                }
                if (!ok)
                    g_mock.spec_rejects++;
                h2g_desc[0] = (head + 1u + ndw) % h2g_dws;
            }
        }
        break;
    }
    case 0x409110u: g_mock.nv_fecs_dmatrf = val; break;
    case 0x409128u: g_mock.nv_fecs_dmatrf1 = val; break;
    case 0x409114u: g_mock.nv_fecs_dmatrfmoffs = val; break;
    case 0x40911Cu: g_mock.nv_fecs_dmatrffboffs = val; break;
    case 0x409118u:
        if ((val & 0x00000700u) != 0x00000600u) {
            g_mock.spec_rejects++;
            break;
        }
        if (!g_mock.nv_fecs_dma_hang) {
            const uint64_t base_dma = ((uint64_t)g_mock.nv_fecs_dmatrf << 8) |
                                      ((uint64_t)g_mock.nv_fecs_dmatrf1 << 40);
            const uint64_t src_dma  = base_dma + (uint64_t)g_mock.nv_fecs_dmatrffboffs;
            const uint8_t *src = (const uint8_t *)bus_phys_to_host(src_dma);
            const uint32_t moffs = g_mock.nv_fecs_dmatrfmoffs;
            if (!src || (moffs & 0xFFu) != 0u || moffs + 256u > sizeof(g_mock.nv_fecs_imem)) {
                g_mock.spec_rejects++;
            } else if ((val & 0x10u) != 0u) {
                memcpy(g_mock.nv_fecs_imem + moffs, src, 256u);
                g_mock.nv_fecs_imem_blocks++;
                if (moffs + 256u > g_mock.nv_fecs_imem_max_end)
                    g_mock.nv_fecs_imem_max_end = moffs + 256u;
            } else {
                memcpy(g_mock.nv_fecs_dmem + moffs, src, 256u);
                g_mock.nv_fecs_dmem_blocks++;
                if (moffs == 0x7000u)
                    g_mock.nv_fecs_sig_transferred = true;
                else if (moffs + 256u > g_mock.nv_fecs_dmem_max_end)
                    g_mock.nv_fecs_dmem_max_end = moffs + 256u;
            }
        }
        break;
    case 0x4091C0u: g_mock.nv_fecs_dmemc = val; break;
    case 0x4091C4u: {
        const uint32_t off_d = g_mock.nv_fecs_dmemc & 0xFFFCu;
        if (off_d + 4u <= sizeof(g_mock.nv_fecs_dmem))
            mock_put32(g_mock.nv_fecs_dmem + off_d, val);
        else
            g_mock.spec_rejects++;
        if (g_mock.nv_fecs_dmemc & 0x01000000u) g_mock.nv_fecs_dmemc += 4u;
        break;
    }
    case 0x41A110u: g_mock.nv_gpccs_dmatrf = val; break;
    case 0x41A128u: g_mock.nv_gpccs_dmatrf1 = val; break;
    case 0x41A114u: g_mock.nv_gpccs_dmatrfmoffs = val; break;
    case 0x41A11Cu: g_mock.nv_gpccs_dmatrffboffs = val; break;
    case 0x41A118u:
        if ((val & 0x00000700u) != 0x00000600u) {
            g_mock.spec_rejects++;
            break;
        }
        if (!g_mock.nv_fecs_dma_hang) {
            const uint64_t base_dma = ((uint64_t)g_mock.nv_gpccs_dmatrf << 8) |
                                      ((uint64_t)g_mock.nv_gpccs_dmatrf1 << 40);
            const uint64_t src_dma  = base_dma + (uint64_t)g_mock.nv_gpccs_dmatrffboffs;
            const uint8_t *src = (const uint8_t *)bus_phys_to_host(src_dma);
            const uint32_t moffs = g_mock.nv_gpccs_dmatrfmoffs;
            if (!src || (moffs & 0xFFu) != 0u || moffs + 256u > sizeof(g_mock.nv_gpccs_imem)) {
                g_mock.spec_rejects++;
            } else if ((val & 0x10u) != 0u) {
                memcpy(g_mock.nv_gpccs_imem + moffs, src, 256u);
                g_mock.nv_gpccs_imem_blocks++;
            } else {
                memcpy(g_mock.nv_gpccs_dmem + moffs, src, 256u);
                g_mock.nv_gpccs_dmem_blocks++;
            }
        }
        break;
    case 0x41A1C0u: g_mock.nv_gpccs_dmemc = val; break;
    case 0x41A1C4u: {
        const uint32_t off_d = g_mock.nv_gpccs_dmemc & 0xFFFCu;
        if (off_d + 4u <= sizeof(g_mock.nv_gpccs_dmem))
            mock_put32(g_mock.nv_gpccs_dmem + off_d, val);
        else
            g_mock.spec_rejects++;
        if (g_mock.nv_gpccs_dmemc & 0x01000000u) g_mock.nv_gpccs_dmemc += 4u;
        break;
    }
    case 0x100CD4u: g_mock.nv_wpr_info_sel = val; break;
    case 0x10A004u: g_mock.nv_pmu_irqsclr = val; break;
    case 0x10A040u: g_mock.nv_pmu_mbox0 = val; break;
    case 0x10A048u: g_mock.nv_pmu_reg48 = val; break;
    case 0x10A054u: g_mock.nv_pmu_bind_inst = val; g_mock.nv_pmu_bind_phase = 0u; break;
    case 0x10A058u:
        if ((val & 2u) != 0u && g_mock.nv_pmu_bind_phase == 1u && (g_mock.nv_pmu_irqsclr & 8u) != 0u)
            g_mock.nv_pmu_bind_phase = 2u;
        break;
    case 0x10A090u: g_mock.nv_pmu_reg90 = val; break;
    case 0x10A0A4u:
        if ((val & 8u) != 0u && (g_mock.nv_pmu_reg48 & 1u) != 0u && (g_mock.nv_pmu_reg90 & 0x10000u) != 0u &&
            g_mock.nv_pmu_bind_inst == g_mock.nv_bar2_block && g_mock.nv_bar2_block != 0u &&
            (g_mock.nv_pmu_reg604 & 7u) == 0u)
            g_mock.nv_pmu_bind_phase = 1u;
        break;
    case 0x10A604u: g_mock.nv_pmu_reg604 = val; break;
    case 0x10A104u: g_mock.nv_pmu_bootvec = val; break;
    case 0x10A180u: g_mock.nv_pmu_imemc = val; g_mock.nv_pmu_imem_start = val & 0xFFFCu; g_mock.nv_pmu_imem_dw = 0u; g_mock.nv_pmu_imem_tags = 0u; break;
    case 0x10A184u: g_mock.nv_pmu_imem_dw++; break;
    case 0x10A188u: g_mock.nv_pmu_imem_tags++; break;
    case 0x10A1C0u: g_mock.nv_pmu_dmemc = val; break;
    case 0x10A1C4u: {
        const uint32_t od = g_mock.nv_pmu_dmemc & 0xFFFCu;
        if (od + 4u <= sizeof(g_mock.nv_pmu_dmem)) mock_put32(g_mock.nv_pmu_dmem + od, val);
        if (g_mock.nv_pmu_dmemc & 0x01000000u) g_mock.nv_pmu_dmemc += 4u;
        break;
    }
    case 0x10A100u:
        g_mock.nv_pmu_cpuctl = val;
        if ((val & 2u) != 0u) mock_nv_acr_exec(false);
        break;
    case 0x409500u: g_mock.nv_fecs_method_data = val; break;
    case 0x409504u:
        if (val == 0x21u) {
            if (g_mock.nv_fecs_method_data == 0x7FFFFFFFu) g_mock.nv_fecs_watchdog_set = true;
            g_mock.nv_fecs_mb0_cleared = false;
        } else if (val == 0x10u || val == 0x16u || val == 0x25u) {
            const unsigned idx = (val == 0x10u) ? 1u : (val == 0x16u) ? 2u : 3u;
            if (!g_mock.nv_acr_authenticated || !g_mock.nv_fecs_mb0_cleared || g_mock.nv_fecs_method_data != 0u) {
                g_mock.spec_rejects++;
                g_mock.nv_fecs_ext_mb0_reply = 0u;
            } else {
                g_mock.nv_fecs_method_mask |= (1u << (idx - 1u));
                if (g_mock.nv_fecs_ext_fault == idx) g_mock.nv_fecs_ext_mb0_reply = 0u;
                else if (g_mock.nv_fecs_ext_fault == 4u && idx == 1u) g_mock.nv_fecs_ext_mb0_reply = 0xFFFFFFFFu;
                else g_mock.nv_fecs_ext_mb0_reply = (idx == 1u) ? 0x40000u : (idx == 2u) ? 0x4000u : 0x2000u;
            }
            g_mock.nv_fecs_mb0_cleared = false;
        }
        break;
    case 0x409800u:
        if (val == 0u) {
            g_mock.nv_fecs_ready = false;
            g_mock.nv_fecs_internal_ready = false;
            g_mock.nv_fecs_ext_mb0_reply = 0u;
            g_mock.nv_fecs_mb0_cleared = true;
        }
        break;
    case 0x41A130u:
    case 0x41A100u:
        if ((off == 0x41A130u) != !!(g_mock.device == 0x1b80u)) break;
        if (val == 2u) g_mock.nv_gpccs_started = true;
        break;
    case 0x409130u:
    case 0x409100u:
        if ((off == 0x409130u) != !!(g_mock.device == 0x1b80u)) break;
        if (val == 0x2u) {
            g_mock.nv_fecs_startcpu_count++;
            if (g_mock.nv_acr_authenticated && g_mock.nv_gpccs_started &&
                (!g_mock.nv_sec2_rtos_running || (g_mock.nv_sec2_bootstrapped_mask & 0xCu) == 0xCu) &&
                !g_mock.nv_fecs_fail_boot && g_mock.spec_rejects == 0u) {
                g_mock.nv_fecs_ready = true;
            } else if (g_mock.nv_fecs_dmatrf != 0u &&
                g_mock.nv_fecs_imem_blocks > 0u && g_mock.nv_fecs_dmem_blocks > 0u &&
                g_mock.nv_gpccs_imem_blocks > 0u && g_mock.nv_gpccs_dmem_blocks > 0u &&
                mock_get32(g_mock.nv_fecs_dmem + 4u) > mock_get32(g_mock.nv_fecs_dmem + 0u) &&
                mock_get32(g_mock.nv_gpccs_dmem + 4u) > mock_get32(g_mock.nv_gpccs_dmem + 0u) &&
                mock_get32(g_mock.nv_gpccs_dmem + 8u) > mock_get32(g_mock.nv_gpccs_dmem + 4u) &&
                mock_get32(g_mock.nv_gpccs_dmem + 12u) > mock_get32(g_mock.nv_gpccs_dmem + 8u) &&
                !g_mock.nv_fecs_fail_boot && g_mock.spec_rejects == 0u) {
                g_mock.nv_fecs_internal_ready = true;
                g_mock.nv_fecs_ready = true;
            }
        }
        break;
    case 0x084004u: g_mock.nv_sec_irqsclr = val; break;
    case 0x084040u: g_mock.nv_sec_wpr_lo = val; g_mock.nv_sec_mbox0 = val; break;
    case 0x084044u: g_mock.nv_sec_wpr_hi = val; break;
    case 0x084048u: g_mock.nv_sec_reg48 = val; break;
    case 0x084054u: g_mock.nv_sec_bind_inst = val; g_mock.nv_sec_bind_phase = 0u; break;
    case 0x084058u:
        if ((val & 2u) != 0u && g_mock.nv_sec_bind_phase == 1u && (g_mock.nv_sec_irqsclr & 8u) != 0u)
            g_mock.nv_sec_bind_phase = 2u;
        break;
    case 0x084090u: g_mock.nv_sec_reg90 = val; break;
    case 0x0840A4u:
        if ((val & 8u) != 0u && (g_mock.nv_sec_reg48 & 1u) != 0u && (g_mock.nv_sec_reg90 & 0x10000u) != 0u &&
            g_mock.nv_sec_bind_inst == g_mock.nv_bar2_block && g_mock.nv_bar2_block != 0u &&
            (g_mock.nv_sec_reg604 & 7u) == 0u)
            g_mock.nv_sec_bind_phase = 1u;
        break;
    case 0x084604u: g_mock.nv_sec_reg604 = val; break;
    case 0x084A00u: mock_sec2_process_cmdq(val); break;
    case 0x084A34u: g_mock.nv_sec2_msgq_tail = val; break;
    case 0x084AC0u: g_mock.nv_sec2_ememc = val; break;
    case 0x084AC4u: {
        const uint32_t oe = g_mock.nv_sec2_ememc & 0xFFFCu;
        if (oe + 4u <= sizeof(g_mock.nv_sec2_emem)) mock_put32(g_mock.nv_sec2_emem + oe, val);
        if (g_mock.nv_sec2_ememc & (1u << 24)) g_mock.nv_sec2_ememc += 4u;
        break;
    }
    case 0x084104u: g_mock.nv_sec_bootvec_set = true; g_mock.nv_sec_bootvec = val; break;
    case 0x084110u: g_mock.nv_sec_dmatrf = val; g_mock.nv_falcon_dmatrfbase = val; break;
    case 0x084128u: g_mock.nv_sec_dmatrf1 = val; break;
    case 0x084180u:
        g_mock.nv_sec_imemc = val;
        if ((val & (1u << 28)) == 0u) {
            g_mock.nv_sec_imem_start = val & 0xFFFCu;
            g_mock.nv_sec_imem_nonsec_dw = 0u;
        }
        break;
    case 0x084184u:
        if (g_mock.nv_sec_imemc & (1u << 28)) g_mock.nv_sec_imem_sec_dw++;
        else g_mock.nv_sec_imem_nonsec_dw++;
        break;
    case 0x084188u: g_mock.nv_sec_imem_tags++; break;
    case 0x0841C0u: g_mock.nv_sec_dmemc = val; break;
    case 0x0841C4u: {
        const uint32_t od = g_mock.nv_sec_dmemc & 0xFFFCu;
        if (od + 4u <= sizeof(g_mock.nv_sec_dmem)) mock_put32(g_mock.nv_sec_dmem + od, val);
        if (g_mock.nv_sec_dmemc & 0x01000000u) g_mock.nv_sec_dmemc += 4u;
        g_mock.nv_sec_dmem_dw++;
        break;
    }
    case 0x084130u:
    case 0x084100u:
        if ((off == 0x084130u) != !!((g_mock.nv_sec_cpuctl & 0x40u))) break;
        g_mock.nv_falcon_cpuctl = val;
        g_mock.nv_sec_cpuctl = val;
        if ((val & 2u) != 0u) {
            BareGpuProfile sp;
            if (bare_gpu_classify(g_mock.vendor, g_mock.device, &sp) &&
                (sp.caps & BARE_GPU_CAP_REQUIRES_GSP)) {
                if (g_mock.nv_sec_dmatrf != 0u) mock_gsp_boot_sec2();
            } else if (g_mock.nv_acr_authenticated && !g_mock.nv_sec2_rtos_running) {
                mock_sec2_rtos_start();
            } else {
                mock_nv_acr_exec(true);
            }
        }
        break;
    case 0x110040u: g_mock.nv_gsp_libos_lo = val; break;
    case 0x110044u: g_mock.nv_gsp_libos_hi = val; break;
    case 0x110080u: g_mock.nv_gsp_os_reg = val; break;
    case 0x1103C0u:
        g_mock.nv_gsp_engine_reset = val;
        if (val & 1u) {
            if (g_mock.nv_gsp_riscv_active) g_mock.nv_gsp_halted_on_teardown = true;
            g_mock.nv_gsp_riscv_active = false;
            g_mock.nv_gsp_ready = false;
        }
        break;
    case 0x110C00u: mock_gsp_process_doorbell(); break; /* NV_PGSP_QUEUE_HEAD(0) */
    case 0x800000u: g_mock.nv_pccsr_chan0 = val; break;
    case 0x810090u: g_mock.nv_usermode_notifies++; break; /* NV_USERMODE_NOTIFY_CHANNEL_PENDING */
    case 0x022030u:
        g_mock.intel_bcs_tail = val;
        if (!g_mock.suppress_doorbell && (g_mock.intel_bcs_ctl & 1u)) {
            execute_intel_ring(false, g_mock.intel_bcs_start, g_mock.intel_bcs_head, g_mock.intel_bcs_tail);
            g_mock.intel_bcs_head = g_mock.intel_bcs_tail;
        } else if (g_mock.suppress_doorbell && g_mock.stale_fence_on_drop) {
            write_fence_gva(24578ull * 4096ull, g_mock.stale_fence_val);
        }
        break;
    case 0x022034u: g_mock.intel_bcs_head = val; break;
    case 0x022038u: g_mock.intel_bcs_start = val; break;
    case 0x02203Cu:
        if (!g_mock.intel_ring_stop_ignore || (val & 1u) != 0u)
            g_mock.intel_bcs_ctl = val;
        break;
    case 0x00C100u: g_mock.amd_rb_base = val; break;
    case 0x00C104u: g_mock.amd_rb_cntl = val; break;
    case 0x00C10Cu: g_mock.amd_rb_rptr_addr_lo = val; break;
    case 0x00C110u: g_mock.amd_rb_rptr_addr_hi = val; break;
    case 0x00C118u: g_mock.amd_rb_wptr_poll_lo = val; break;
    case 0x00C11Cu: g_mock.amd_rb_wptr_poll_hi = val; break;
    case 0x00C3ACu: g_mock.amd_rb_wptr_poll_lo = val; break;
    case 0x00C3B0u: g_mock.amd_rb_wptr_poll_hi = val; break;
    case 0x00C3B4u: g_mock.amd_rb_doorbell_cntl = val; break;
    case 0x00C108u: {
        BareGpuProfile ap;
        if (g_mock.vendor == 0x1002u && bare_gpu_classify(g_mock.vendor, g_mock.device, &ap) &&
            ap.submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY) {
            if ((g_mock.amd_rb_cntl & 0x80000000u) != 0u)
                g_mock.amd_rb_rptr = val;
        }
        break;
    }
    case 0x00C2C4u: g_mock.amd_rb_base_hi = val; break;
    case 0x008700u: g_mock.amd_rb_rptr = val; break;
    case 0x008708u: g_mock.amd_rb_wptr_poll_cntl = val; break;
    case 0x00C114u:
        if (mock_amd_vm_class() >= 6u) break; /* Vega..RDNA 4 use 0xC150 for CP_RB0_WPTR */
        g_mock.amd_rb_wptr = val;
        /* While CP is halted during cold boot (queuing PACKET3_ME_INITIALIZE before unhalt),
         * do NOT execute the ring until CP is unhalted via 0x86D8! */
        if (g_mock.amd_cp_halted) break;
        /* Enforce RB_BUFSZ == 9 (2^(9+1) = 1024 dwords = 4096 bytes); reject 0xA (8 KiB overread)! */
        if (!g_mock.suppress_doorbell && g_mock.amd_rb_cntl != 0u) {
            if ((g_mock.amd_rb_cntl & 0x3Fu) != 9u) g_mock.spec_rejects++;
            else execute_amd_ring();
        } else if (g_mock.suppress_doorbell && g_mock.stale_fence_on_drop) {
            write_fence_gva(24578ull * 4096ull, g_mock.stale_fence_val);
        }
        break;
    case 0x002270u: g_mock.nv_runlist_base = val; break;
    case 0x002274u: g_mock.nv_rl_submit = val; break;
    case 0x002600u: g_mock.nv_nv50_chan0 = val; break;
    case 0x003000u: g_mock.nv_gf100_chan0 = val; break;
    case 0x0032ECu: g_mock.nv_nv50_rl_submit = val; break;
    case 0x0032F4u: g_mock.nv_nv50_rl_base = val; break;
    case 0x002080u: g_mock.nv_gp_base = val; break;
    case 0x002084u: g_mock.nv_gp_base_hi = val; break;
    case 0x00208Cu: g_mock.nv_gp_get = val; break;
    case 0x002088u:
        g_mock.nv_gp_put = val;
        if (!g_mock.suppress_doorbell && val != 0u) execute_nvidia_ring();
        else if (g_mock.suppress_doorbell && g_mock.stale_fence_on_drop && val != 0u)
            write_fence_gva(24578ull * 4096ull, g_mock.stale_fence_val);
        break;
    default: break;
    }
}

static void mock_mmio_w64(void *ctx, uintptr_t base, uint32_t off, uint64_t val) {
    (void)ctx; (void)base;
    if (g_mock.mmio_dead) return;
    if (off >= 0x800000u && off < 0x800000u + sizeof(g_intel_ggtt64)) {
        g_intel_ggtt64[(off - 0x800000u) / 8u] = val;
        g_mock.tlb_flushed = false;
    }
}

static void mock_on_dma_flush(void *ctx, const void *ptr, size_t bytes) {
    (void)ctx;
    if (g_mock.nv_gsp_has_delayed_reply && bytes == 64u) {
        if (g_mock.nv_gsp_delay_left > 0u) {
            g_mock.nv_gsp_delay_left--;
        } else {
            g_mock.nv_gsp_has_delayed_reply = false;
            mock_gsp_push_msgq_now(g_mock.nv_gsp_delayed_buf);
        }
    }
    if (g_mock.flush_count < 64u) {
        g_mock.flush_ptrs[g_mock.flush_count] = ptr;
        g_mock.flush_lens[g_mock.flush_count] = bytes;
    }
    g_mock.flush_count++;
}

static const BareGpuMmioHooks g_hooks = { mock_mmio_r32, mock_mmio_w32, mock_mmio_w64, NULL, mock_on_dma_flush };
static const BareGpuDmaOps g_dma_ops = { mock_translate_dma, mock_iommu_active, &g_mock, NULL, NULL, 0ull, false };

static _Alignas(4096) uint8_t g_default_nv_bl[136u + 1536u]; /* nvfw_hs_header_v2 + nonsec(256)+sec(256)+dmem(1024) */
static _Alignas(4096) uint8_t g_default_nv_bt[108u + 4096u]; /* RM_RISCV_UCODE_DESC v4/v5 + 4096B payload at +108 */
static _Alignas(4096) uint8_t g_default_nv_gsp[16384u];      /* ELF64 LE: .fwimage(@64, 8192B) + .fwversion + .fwsignature_* */

static void mock_put64(uint8_t *p, uint64_t v) {
    mock_put32(p, (uint32_t)v);
    mock_put32(p + 4u, (uint32_t)(v >> 32));
}

static size_t build_nv_hs_booter(uint8_t *buf, size_t cap) {
    const size_t total = 136u + 1536u;
    if (cap < total) return 0u;
    zero_mem(buf, total);
    /* nvfw_bin_hdr */
    mock_put32(buf + 0u,  0x10DEu); mock_put32(buf + 4u, 1u); mock_put32(buf + 8u, (uint32_t)total);
    mock_put32(buf + 12u, 24u);     mock_put32(buf + 16u, 136u); mock_put32(buf + 20u, 1536u);
    /* nvfw_hs_header_v2 at +24 */
    mock_put32(buf + 24u, 60u);  /* sig_prod_offset */
    mock_put32(buf + 28u, 16u);  /* sig_prod_size */
    mock_put32(buf + 32u, 76u);  /* patch_loc */
    mock_put32(buf + 36u, 80u);  /* patch_sig */
    mock_put32(buf + 40u, 84u);  /* meta_off */
    mock_put32(buf + 44u, 12u);  /* meta_sz */
    mock_put32(buf + 48u, 96u);  /* num_sig_off */
    mock_put32(buf + 52u, 100u); /* lhdr_off */
    mock_put32(buf + 56u, 36u);  /* lhdr_sz */
    for (unsigned i = 0u; i < 16u; ++i) buf[60u + i] = (uint8_t)(0xB0u + i); /* production sig */
    mock_put32(buf + 76u, 512u + 512u); /* patch_loc = dmem_off(512) + slot(512) */
    mock_put32(buf + 96u, 1u);          /* num_sig = 1 */
    /* nvfw_hs_load_header_v2 at +100 */
    mock_put32(buf + 100u, 0u);    /* non_sec_code_off */
    mock_put32(buf + 104u, 256u);  /* non_sec_code_size */
    mock_put32(buf + 108u, 512u);  /* data_dma_base (dmem_off) */
    mock_put32(buf + 112u, 1024u); /* data_size (dmem_bytes) */
    mock_put32(buf + 116u, 1u);    /* num_apps */
    mock_put32(buf + 120u, 256u);  /* sec_code_off */
    mock_put32(buf + 124u, 256u);  /* sec_code_size */
    for (unsigned i = 0u; i < 1536u; ++i) buf[136u + i] = (uint8_t)((i * 7u + 3u) & 0xFFu);
    return total;
}

static size_t build_nv_bootloader(uint8_t *buf, size_t cap, uint32_t desc_ver) {
    const size_t data_off = (desc_ver == 4u) ? 100u : 108u;
    const size_t total = data_off + 4096u;
    if (cap < total) return 0u;
    zero_mem(buf, total);
    mock_put32(buf + 0u,  0x10DEu); mock_put32(buf + 4u, 1u); mock_put32(buf + 8u, (uint32_t)total);
    mock_put32(buf + 12u, 24u);     mock_put32(buf + 16u, (uint32_t)data_off); mock_put32(buf + 20u, 4096u);
    /* RM_RISCV_UCODE_DESC at +24 */
    mock_put32(buf + 24u + 0u, desc_ver);
    mock_put32(buf + 24u + 28u, 0u); /* appVersion */
    if (desc_ver == 5u) {
        mock_put32(buf + 24u + 32u, 0u);    mock_put32(buf + 24u + 36u, 256u); /* manifest */
        mock_put32(buf + 24u + 40u, 256u);  mock_put32(buf + 24u + 44u, 256u); /* monitorData */
        mock_put32(buf + 24u + 48u, 512u);  mock_put32(buf + 24u + 52u, 512u); /* monitorCode */
        mock_put32(buf + 24u + 56u, 1u);    /* bIsMonitorEnabled */
    }
    for (unsigned i = 0u; i < 4096u; ++i) buf[data_off + i] = (uint8_t)((i * 13u + 0x5Au) & 0xFFu);
    return total;
}

static size_t build_nv_gsp_elf64(uint8_t *buf, size_t cap, const char *sig_sec) {
    /* Valid ELF64 LE EM_RISCV container with unaligned .fwimage (@64, 8192B), .fwversion (@8256, 8B),
     * sig_sec (@8264, 4096B), .shstrtab (@12360), and 5 section headers at +12544. */
    const size_t shoff = 12544u;
    const size_t total = shoff + 5u * 64u;
    if (cap < total || !sig_sec) return 0u;
    zero_mem(buf, total);
    buf[0] = 0x7Fu; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
    buf[4] = 2u; buf[5] = 1u; buf[6] = 1u;
    buf[18] = 0xF3u; buf[19] = 0u; /* EM_RISCV */
    mock_put64(buf + 40u, shoff);
    buf[52] = 64u; buf[58] = 64u; buf[60] = 5u; buf[62] = 4u; /* e_ehsize=64, e_shentsize=64, e_shnum=5, e_shstrndx=4 */
    /* Populate recognizable .fwimage (@64, 8192B), .fwversion (@8256, 8B), signature (@8264, 4096B) */
    for (unsigned i = 0u; i < 8192u; ++i) buf[64u + i] = (uint8_t)((i * 3u + 0x11u) & 0xFFu);
    memcpy(buf + 8256u, "570.144", 8u);
    for (unsigned i = 0u; i < 4096u; ++i) buf[8264u + i] = (uint8_t)((i * 5u + 0xA3u) & 0xFFu);
    /* Build .shstrtab at +12360 */
    uint8_t *st = buf + 12360u;
    size_t sp = 1u;
    const uint32_t nm_img = (uint32_t)sp; memcpy(st + sp, ".fwimage", 9u); sp += 9u;
    const uint32_t nm_ver = (uint32_t)sp; memcpy(st + sp, ".fwversion", 11u); sp += 11u;
    const uint32_t nm_sig = (uint32_t)sp;
    size_t slen = 0u; while (sig_sec[slen]) { st[sp + slen] = (uint8_t)sig_sec[slen]; slen++; }
    st[sp + slen] = 0u; sp += slen + 1u;
    const uint32_t nm_str = (uint32_t)sp; memcpy(st + sp, ".shstrtab", 10u); sp += 10u;
    /* Section headers: [0]=NULL, [1]=.fwimage, [2]=.fwversion, [3]=sig_sec, [4]=.shstrtab */
    uint8_t *s1 = buf + shoff + 1u * 64u;
    mock_put32(s1 + 0u, nm_img); mock_put32(s1 + 4u, 1u); mock_put64(s1 + 24u, 64ull);   mock_put64(s1 + 32u, 8192ull);
    uint8_t *s2 = buf + shoff + 2u * 64u;
    mock_put32(s2 + 0u, nm_ver); mock_put32(s2 + 4u, 1u); mock_put64(s2 + 24u, 8256ull); mock_put64(s2 + 32u, 8ull);
    uint8_t *s3 = buf + shoff + 3u * 64u;
    mock_put32(s3 + 0u, nm_sig); mock_put32(s3 + 4u, 1u); mock_put64(s3 + 24u, 8264ull); mock_put64(s3 + 32u, 4096ull);
    uint8_t *s4 = buf + shoff + 4u * 64u;
    mock_put32(s4 + 0u, nm_str); mock_put32(s4 + 4u, 3u); mock_put64(s4 + 24u, 12360ull); mock_put64(s4 + 32u, (uint64_t)sp);
    return total;
}

static void register_default_nv_gsp_fw(void) {
    const uint16_t did = g_mock.device;
    const char *sig_sec = bare_gpu_fw_nv_gsp_sig_section(did);
    if (!sig_sec) sig_sec = ".fwsignature_tu10x";
    BareGpuProfile p;
    const bool is_libos2 = bare_gpu_classify(0x10DEu, did, &p) &&
                           (p.arch == BARE_GPU_NV_TURING || p.fw_chip == BARE_GPU_FW_CHIP_NV_GA100);
    const uint32_t bl_ver = is_libos2 ? 4u : 5u;
    const size_t bl_sz  = build_nv_hs_booter(g_default_nv_bl, sizeof(g_default_nv_bl));
    const size_t bt_sz  = build_nv_bootloader(g_default_nv_bt, sizeof(g_default_nv_bt), bl_ver);
    const size_t gsp_sz = build_nv_gsp_elf64(g_default_nv_gsp, sizeof(g_default_nv_gsp), sig_sec);
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_BOOTER_LOAD, g_default_nv_bl, bl_sz);
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_BOOTLOADER,  g_default_nv_bt, bt_sz);
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GSP,         g_default_nv_gsp, gsp_sz);
}

static uint8_t g_def_acr_bl[1280], g_def_acr_load[4096];
static uint8_t g_def_fecs_bl[576], g_def_fecs_inst[2048], g_def_fecs_data[772], g_def_fecs_sig[192];
static uint8_t g_def_gpccs_bl[576], g_def_gpccs_inst[1792], g_def_gpccs_data[256], g_def_gpccs_sig[192];
static uint8_t g_def_grctx_cs[28u + 10u * 4u];

static uint8_t g_def_amd_legacy_pfp[8704], g_def_amd_legacy_me[21504];

static void register_default_amd_legacy_fw(const BareGpuProfile *p) {
    size_t pfp_sz = 4480u, me_sz = 5504u;
    if (p->fw_chip >= BARE_GPU_FW_CHIP_AMD_R600 && p->fw_chip <= BARE_GPU_FW_CHIP_AMD_RS780) {
        pfp_sz = 2304u; me_sz = 21504u;
    } else if (p->fw_chip == BARE_GPU_FW_CHIP_AMD_RV770 || p->fw_chip == BARE_GPU_FW_CHIP_AMD_RV730 ||
        p->fw_chip == BARE_GPU_FW_CHIP_AMD_RV710) {
        pfp_sz = 3392u; me_sz = 5440u;
    } else if (p->fw_chip == BARE_GPU_FW_CHIP_AMD_CAYMAN || p->fw_chip == BARE_GPU_FW_CHIP_AMD_ARUBA) {
        pfp_sz = 8704u; me_sz = 8704u;
    }
    for (size_t i = 0u; i < pfp_sz; i += 4u) {
        const uint32_t w = 0xA1000000u | (uint32_t)(i >> 2);
        g_def_amd_legacy_pfp[i + 0u] = (uint8_t)(w >> 24);
        g_def_amd_legacy_pfp[i + 1u] = (uint8_t)(w >> 16);
        g_def_amd_legacy_pfp[i + 2u] = (uint8_t)(w >> 8);
        g_def_amd_legacy_pfp[i + 3u] = (uint8_t)(w);
    }
    for (size_t i = 0u; i < me_sz; i += 4u) {
        const uint32_t w = 0xB2000000u | (uint32_t)(i >> 2);
        g_def_amd_legacy_me[i + 0u] = (uint8_t)(w >> 24);
        g_def_amd_legacy_me[i + 1u] = (uint8_t)(w >> 16);
        g_def_amd_legacy_me[i + 2u] = (uint8_t)(w >> 8);
        g_def_amd_legacy_me[i + 3u] = (uint8_t)(w);
    }
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PFP, g_def_amd_legacy_pfp, pfp_sz);
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_ME,  g_def_amd_legacy_me,  me_sz);
}

static void register_default_nv_gr_fw(const BareGpuProfile *p) {
    const bool is_unsigned = (p->arch == BARE_GPU_NV_FERMI || p->arch == BARE_GPU_NV_KEPLER ||
                              p->fw_chip == BARE_GPU_FW_CHIP_NV_GM107);
    zero_mem(g_def_fecs_inst, sizeof(g_def_fecs_inst));
    zero_mem(g_def_fecs_data, sizeof(g_def_fecs_data));
    zero_mem(g_def_gpccs_inst, sizeof(g_def_gpccs_inst));
    zero_mem(g_def_gpccs_data, sizeof(g_def_gpccs_data));
    g_def_fecs_inst[0] = 0xD0u; g_def_gpccs_inst[0] = 0xE0u;
    if (is_unsigned) {
        mock_put32(g_def_fecs_data + 0u, (uint32_t)sizeof(g_def_fecs_data));
        mock_put32(g_def_gpccs_data + 0u, 108u);
        mock_put32(g_def_grctx_cs + 0u, 0x54445343u); mock_put32(g_def_grctx_cs + 4u, 1u);
        for (unsigned i = 0u; i < 5u; ++i) mock_put32(g_def_grctx_cs + 8u + i * 4u, 2u);
        for (unsigned w = 0u; w < 10u; ++w) mock_put32(g_def_grctx_cs + 28u + w * 4u, 0x04000000u + w * 0x10u);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_INST,    g_def_fecs_inst, sizeof(g_def_fecs_inst));
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_DATA,    g_def_fecs_data, sizeof(g_def_fecs_data));
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_INST,   g_def_gpccs_inst, sizeof(g_def_gpccs_inst));
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_DATA,   g_def_gpccs_data, 108u);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GRCTX_CSDATA, g_def_grctx_cs, sizeof(g_def_grctx_cs));
        return;
    }
    const bool is_v1 = (p->fw_chip == BARE_GPU_FW_CHIP_NV_GP102 || p->fw_chip == BARE_GPU_FW_CHIP_NV_GP104 ||
                        p->fw_chip == BARE_GPU_FW_CHIP_NV_GP106 || p->fw_chip == BARE_GPU_FW_CHIP_NV_GP107 ||
                        p->fw_chip == BARE_GPU_FW_CHIP_NV_GP108 || p->fw_chip == BARE_GPU_FW_CHIP_NV_GV100);
    const size_t sig_sz = is_v1 ? 192u : 76u;
    /* Build valid nvfw_bl_desc containers for acr/bl, fecs_bl, gpccs_bl */
    zero_mem(g_def_acr_bl, sizeof(g_def_acr_bl));
    const size_t abl_sz = is_v1 ? 1280u : 832u;
    mock_put32(g_def_acr_bl + 0u,  is_v1 ? 0x10DEu : 0x3B1D14F0u);
    mock_put32(g_def_acr_bl + 4u,  1u);
    mock_put32(g_def_acr_bl + 8u,  is_v1 ? (uint32_t)abl_sz : 0u);
    mock_put32(g_def_acr_bl + 12u, is_v1 ? 0x100u : 0x20u);
    mock_put32(g_def_acr_bl + 16u, is_v1 ? 0x200u : 0x40u);
    mock_put32(g_def_acr_bl + 20u, 0x300u);
    const uint32_t ah = is_v1 ? 0x100u : 0x20u;
    mock_put32(g_def_acr_bl + ah + 0u,  is_v1 ? 0xFDu : 0x100u); /* start_tag */
    mock_put32(g_def_acr_bl + ah + 12u, 0x200u); /* code_size */
    mock_put32(g_def_acr_bl + ah + 16u, 0x200u); /* data_off */
    mock_put32(g_def_acr_bl + ah + 20u, 0x100u); /* data_size */
    g_def_acr_bl[is_v1 ? 0x200u : 0x40u] = 0xA5u;

    /* Build valid nvfw_hs_header v1 acr/ucode_load */
    zero_mem(g_def_acr_load, sizeof(g_def_acr_load));
    const uint32_t hdo = is_v1 ? 0x100u : 0x20u;
    const uint32_t ddo = is_v1 ? 0x200u : 0xA0u;
    const uint32_t dsz = 0xE00u; /* nonsec=0x100, sec=0x500, dmem=0x800 */
    const size_t al_sz = (size_t)ddo + dsz;
    mock_put32(g_def_acr_load + 0u,  is_v1 ? 0x10DEu : 0x3B1D14F0u);
    mock_put32(g_def_acr_load + 4u,  1u);
    mock_put32(g_def_acr_load + 8u,  is_v1 ? (uint32_t)al_sz : 0u);
    mock_put32(g_def_acr_load + 12u, hdo);
    mock_put32(g_def_acr_load + 16u, ddo);
    mock_put32(g_def_acr_load + 20u, dsz);
    mock_put32(g_def_acr_load + hdo + 0u,  hdo + 0x20u);
    mock_put32(g_def_acr_load + hdo + 4u,  16u);
    mock_put32(g_def_acr_load + hdo + 8u,  hdo + 0x30u); /* sig_prod */
    mock_put32(g_def_acr_load + hdo + 12u, 16u);
    if (is_v1) {
        mock_put32(g_def_acr_load + hdo + 16u, hdo + 0x40u);
        mock_put32(g_def_acr_load + hdo + 0x40u, 0x600u + 0x100u); /* patch_loc */
    } else {
        mock_put32(g_def_acr_load + hdo + 16u, 0x600u + 0x100u);
    }
    const uint32_t lho = hdo + 0x48u;
    mock_put32(g_def_acr_load + hdo + 24u, lho);
    mock_put32(g_def_acr_load + hdo + 28u, 36u);
    mock_put32(g_def_acr_load + lho + 0u,  0u);
    mock_put32(g_def_acr_load + lho + 4u,  0x100u);
    mock_put32(g_def_acr_load + lho + 8u,  0x600u); /* dmem_off */
    mock_put32(g_def_acr_load + lho + 12u, 0x800u); /* dmem_sz */
    mock_put32(g_def_acr_load + lho + 16u, 1u);
    mock_put32(g_def_acr_load + lho + 20u, 0x100u);
    mock_put32(g_def_acr_load + lho + 24u, 0x500u);
    g_def_acr_load[hdo + 0x30u] = 0x5Au;

    /* FECS BL (tag 0x5C) & GPCCS BL (tag 0x34) + signatures (FECS fid=2, GPCCS fid=3) */
    uint8_t *bls[2] = { g_def_fecs_bl, g_def_gpccs_bl };
    const uint32_t tags[2] = { 0x5Cu, 0x34u };
    for (unsigned k = 0u; k < 2u; ++k) {
        zero_mem(bls[k], 576u);
        mock_put32(bls[k] + 0u, 0x3B1D14F0u); mock_put32(bls[k] + 4u, 1u);
        mock_put32(bls[k] + 12u, 0x20u); mock_put32(bls[k] + 16u, 0x40u); mock_put32(bls[k] + 20u, 0x200u);
        mock_put32(bls[k] + 0x20u, tags[k]); mock_put32(bls[k] + 0x2Cu, 0x100u);
        mock_put32(bls[k] + 0x30u, 0x100u); mock_put32(bls[k] + 0x34u, 0x100u);
        bls[k][0x40u] = (uint8_t)(0xB0u + k);
    }
    zero_mem(g_def_fecs_sig, sizeof(g_def_fecs_sig));
    zero_mem(g_def_gpccs_sig, sizeof(g_def_gpccs_sig));
    g_def_fecs_sig[0] = 0x61u;  mock_put32(g_def_fecs_sig + 64u, 1u);  mock_put32(g_def_fecs_sig + 72u, 2u);
    g_def_gpccs_sig[0] = 0x62u; mock_put32(g_def_gpccs_sig + 64u, 1u); mock_put32(g_def_gpccs_sig + 72u, 3u);

    static uint8_t g_def_sec2_desc[656];
    static uint8_t g_def_sec2_img[4096];
    static uint8_t g_def_sec2_sig[192];
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_ACR_BL,        g_def_acr_bl,     abl_sz);
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_ACR_LOAD,      g_def_acr_load,   al_sz);
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_ACR_UNLOAD,    g_def_acr_load,   al_sz);
    if (is_v1) {
        zero_mem(g_def_sec2_desc, sizeof(g_def_sec2_desc));
        zero_mem(g_def_sec2_img, sizeof(g_def_sec2_img));
        zero_mem(g_def_sec2_sig, sizeof(g_def_sec2_sig));
        mock_put32(g_def_sec2_desc + 0x00u, sizeof(g_def_sec2_desc));
        mock_put32(g_def_sec2_desc + 0x04u, sizeof(g_def_sec2_img));
        mock_put32(g_def_sec2_desc + 0x54u, 0x192u);  /* bootloader_size */
        mock_put32(g_def_sec2_desc + 0x58u, 0xFD00u); /* bootloader_imem_offset */
        mock_put32(g_def_sec2_desc + 0x60u, 0x200u);  /* app_start_offset */
        mock_put32(g_def_sec2_desc + 0x64u, 0xE00u);  /* app_size */
        mock_put32(g_def_sec2_desc + 0x6Cu, 0x500u);  /* app_imem_entry */
        mock_put32(g_def_sec2_desc + 0x74u, 0x500u);  /* app_resident_code_offset */
        mock_put32(g_def_sec2_desc + 0x78u, 0x400u);  /* app_resident_code_size */
        mock_put32(g_def_sec2_desc + 0x7Cu, 0x900u);  /* app_resident_data_offset */
        mock_put32(g_def_sec2_desc + 0x80u, 0x400u);  /* app_resident_data_size */
        g_def_sec2_img[0] = 0x77u;
        g_def_sec2_sig[0] = 0x67u; mock_put32(g_def_sec2_sig + 64u, 1u); mock_put32(g_def_sec2_sig + 72u, 7u);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_ACR_UNLOAD_BL, g_def_acr_bl,     abl_sz);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_SEC2_DESC,     g_def_sec2_desc,  sizeof(g_def_sec2_desc));
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_SEC2_IMAGE,    g_def_sec2_img,   sizeof(g_def_sec2_img));
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_SEC2_SIG,      g_def_sec2_sig,   sizeof(g_def_sec2_sig));
    }
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_BL,    g_def_fecs_bl,    576u);
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_INST,  g_def_fecs_inst,  sizeof(g_def_fecs_inst));
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_DATA,  g_def_fecs_data,  sizeof(g_def_fecs_data));
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_SIG,   g_def_fecs_sig,   sig_sz);
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_BL,   g_def_gpccs_bl,   576u);
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_INST, g_def_gpccs_inst, sizeof(g_def_gpccs_inst));
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_DATA, g_def_gpccs_data, sizeof(g_def_gpccs_data));
    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_SIG,  g_def_gpccs_sig,  sig_sz);
}

static uint8_t g_def_amd_gcn_pfp[512], g_def_amd_gcn_me[512], g_def_amd_gcn_ce[512];
static uint8_t g_def_amd_psp_sos[512], g_def_amd_mes[512];
static uint8_t g_def_amd_imu[512], g_def_amd_rlc[768];

static void build_amd_common_ucode(uint8_t *buf, uint32_t size_bytes, uint32_t seed)
{
    zero_mem(buf, size_bytes);
    mock_put32(buf + 0x00u, size_bytes);
    mock_put32(buf + 0x04u, 256u);              /* header_size_bytes */
    mock_put32(buf + 0x08u, 1u);                /* header_version major=1, minor=0 */
    mock_put32(buf + 0x0Cu, 1u);                /* ip_version major=1, minor=0 */
    mock_put32(buf + 0x10u, 1u);                /* ucode_version */
    mock_put32(buf + 0x14u, size_bytes - 256u); /* ucode_size_bytes */
    mock_put32(buf + 0x18u, 256u);              /* ucode_array_offset_bytes */
    for (uint32_t i = 256u; i < size_bytes; i += 4u)
        mock_put32(buf + i, seed + i);
    mock_put32(buf + 0x1Cu, bare_gpu_fw_crc32(buf + 32u, size_bytes - 32u));
}

static void build_amd_mes_ucode(uint8_t *buf, uint32_t size_bytes, uint16_t ip_major,
                                uint64_t uc_start, uint32_t seed)
{
    zero_mem(buf, size_bytes);
    const uint32_t payload = size_bytes - 256u;
    const uint32_t code_sz = payload / 2u;
    const uint32_t data_sz = payload - code_sz;
    mock_put32(buf + 0x00u, size_bytes);
    mock_put32(buf + 0x04u, 72u);               /* sizeof(struct mes_firmware_header_v1_0) */
    mock_put32(buf + 0x08u, 1u);                /* header_version major=1, minor=0 */
    mock_put32(buf + 0x0Cu, (uint32_t)ip_major);/* ip_version_major: 11 (GC11) or 12 (GC12) */
    mock_put32(buf + 0x10u, 1u);                /* ucode_version */
    mock_put32(buf + 0x14u, payload);           /* ucode_size_bytes */
    mock_put32(buf + 0x18u, 256u);              /* ucode_array_offset_bytes */
    mock_put32(buf + 0x24u, code_sz);           /* mes_ucode_size_bytes */
    mock_put32(buf + 0x28u, 256u);              /* mes_ucode_offset_bytes */
    mock_put32(buf + 0x30u, data_sz);           /* mes_ucode_data_size_bytes */
    mock_put32(buf + 0x34u, 256u + code_sz);    /* mes_ucode_data_offset_bytes */
    mock_put32(buf + 0x38u, (uint32_t)uc_start);
    mock_put32(buf + 0x3Cu, (uint32_t)(uc_start >> 32));
    for (uint32_t i = 256u; i < size_bytes; i += 4u)
        mock_put32(buf + i, seed + i);
    mock_put32(buf + 0x1Cu, bare_gpu_fw_crc32(buf + 32u, size_bytes - 32u));
}

static void build_amd_psp_sos_ucode(uint8_t *buf, uint32_t size_bytes, uint16_t ip_major)
{
    /* Genuine psp_firmware_header_v2_0 (Linux v6.14 amdgpu_ucode.h:134-138):
     *   3 components inside [256 .. size_bytes): KDB(3) [0..64), SYS_DRV(2) [64..160), SOS(1) [160..payload). */
    zero_mem(buf, size_bytes);
    const uint32_t payload = size_bytes - 256u;
    const uint32_t kdb_sz  = 64u;
    const uint32_t sys_sz  = (payload > 160u) ? 96u : (payload / 2u);
    const uint32_t sos_off = (payload > 160u) ? (kdb_sz + sys_sz) : sys_sz;
    const uint32_t sos_sz  = payload - sos_off;
    mock_put32(buf + 0x00u, size_bytes);
    mock_put32(buf + 0x04u, 36u);                /* sizeof(struct psp_firmware_header_v2_0) */
    mock_put32(buf + 0x08u, 2u);                 /* header_version major=2, minor=0 */
    mock_put32(buf + 0x0Cu, (uint32_t)ip_major); /* ip_version_major: 13 (RDNA3) or 14 (RDNA4) */
    mock_put32(buf + 0x10u, 1u);                 /* ucode_version */
    mock_put32(buf + 0x14u, payload);            /* ucode_size_bytes */
    mock_put32(buf + 0x18u, 256u);               /* ucode_array_offset_bytes */
    if (payload > 160u) {
        mock_put32(buf + 0x20u, 3u); /* psp_fw_bin_count */
        /* [0] KDB (3) */
        mock_put32(buf + 36u + 0u,  3u); mock_put32(buf + 36u + 4u, 1u);
        mock_put32(buf + 36u + 8u,  0u); mock_put32(buf + 36u + 12u, kdb_sz);
        /* [1] SYS_DRV (2) */
        mock_put32(buf + 52u + 0u,  2u); mock_put32(buf + 52u + 4u, 1u);
        mock_put32(buf + 52u + 8u,  kdb_sz); mock_put32(buf + 52u + 12u, sys_sz);
        /* [2] SOS (1) */
        mock_put32(buf + 68u + 0u,  1u); mock_put32(buf + 68u + 4u, 1u);
        mock_put32(buf + 68u + 8u,  sos_off); mock_put32(buf + 68u + 12u, sos_sz);
        mock_put32(buf + 256u + 0u,      0x4B444203u); /* KDB magic */
        mock_put32(buf + 256u + kdb_sz,  0x53595302u); /* SYS_DRV magic */
        mock_put32(buf + 256u + sos_off, 0x534F5301u); /* SOS magic */
    } else {
        mock_put32(buf + 0x20u, 2u); /* psp_fw_bin_count */
        mock_put32(buf + 36u + 0u,  2u); mock_put32(buf + 36u + 4u, 1u);
        mock_put32(buf + 36u + 8u,  0u); mock_put32(buf + 36u + 12u, sys_sz);
        mock_put32(buf + 52u + 0u,  1u); mock_put32(buf + 52u + 4u, 1u);
        mock_put32(buf + 52u + 8u,  sos_off); mock_put32(buf + 52u + 12u, sos_sz);
        mock_put32(buf + 256u + 0u,      0x53595302u);
        mock_put32(buf + 256u + sos_off, 0x534F5301u);
    }
    mock_put32(buf + 0x1Cu, bare_gpu_fw_crc32(buf + 32u, size_bytes - 32u));
}

static void build_amd_cp_v1_ucode(uint8_t *buf, uint32_t size_bytes, uint16_t ip_major, uint32_t seed)
{
    zero_mem(buf, size_bytes);
    mock_put32(buf + 0x00u, size_bytes);
    mock_put32(buf + 0x04u, 44u);               /* sizeof(struct gfx_firmware_header_v1_0) */
    mock_put32(buf + 0x08u, 1u);                /* header_version major=1, minor=0 */
    mock_put32(buf + 0x0Cu, (uint32_t)ip_major);
    mock_put32(buf + 0x10u, 1u);
    mock_put32(buf + 0x14u, size_bytes - 256u);
    mock_put32(buf + 0x18u, 256u);
    for (uint32_t i = 256u; i < size_bytes; i += 4u)
        mock_put32(buf + i, seed + i);
    mock_put32(buf + 0x1Cu, bare_gpu_fw_crc32(buf + 32u, size_bytes - 32u));
}

static void build_amd_cp_v2_ucode(uint8_t *buf, uint32_t size_bytes, uint16_t ip_major,
                                  uint64_t uc_start, uint32_t seed)
{
    zero_mem(buf, size_bytes);
    const uint32_t payload = size_bytes - 256u;
    const uint32_t code_sz = payload / 2u;
    const uint32_t data_sz = payload - code_sz;
    mock_put32(buf + 0x00u, size_bytes);
    mock_put32(buf + 0x04u, 60u);               /* sizeof(struct gfx_firmware_header_v2_0) */
    mock_put32(buf + 0x08u, 2u);                /* header_version major=2, minor=0 */
    mock_put32(buf + 0x0Cu, (uint32_t)ip_major);/* ip_version_major: 11 (GC11) or 12 (GC12) */
    mock_put32(buf + 0x10u, 1u);                /* ucode_version */
    mock_put32(buf + 0x14u, payload);           /* ucode_size_bytes */
    mock_put32(buf + 0x18u, 256u);              /* ucode_array_offset_bytes */
    mock_put32(buf + 0x24u, code_sz);           /* ucode_size_bytes (code) */
    mock_put32(buf + 0x28u, 256u);              /* ucode_offset_bytes (code) */
    mock_put32(buf + 0x2Cu, data_sz);           /* data_size_bytes (stack/data) */
    mock_put32(buf + 0x30u, 256u + code_sz);    /* data_offset_bytes */
    mock_put32(buf + 0x34u, (uint32_t)uc_start);
    mock_put32(buf + 0x38u, (uint32_t)(uc_start >> 32));
    for (uint32_t i = 256u; i < size_bytes; i += 4u)
        mock_put32(buf + i, seed + i);
    mock_put32(buf + 0x1Cu, bare_gpu_fw_crc32(buf + 32u, size_bytes - 32u));
}

static void build_amd_imu_ucode(uint8_t *buf, uint32_t size_bytes, uint16_t ip_major, uint32_t seed)
{
    zero_mem(buf, size_bytes);
    const uint32_t payload = size_bytes - 256u;
    const uint32_t iram_sz = payload / 2u;
    const uint32_t dram_sz = payload - iram_sz;
    mock_put32(buf + 0x00u, size_bytes);
    mock_put32(buf + 0x04u, 48u);                /* sizeof(struct imu_firmware_header_v1_0) */
    mock_put32(buf + 0x08u, 1u);                 /* header_version major=1, minor=0 */
    mock_put32(buf + 0x0Cu, (uint32_t)ip_major); /* 11 (GC11) or 12 (GC12) */
    mock_put32(buf + 0x10u, 1u);
    mock_put32(buf + 0x14u, payload);
    mock_put32(buf + 0x18u, 256u);
    mock_put32(buf + 0x20u, iram_sz);
    mock_put32(buf + 0x24u, 0u);
    mock_put32(buf + 0x28u, dram_sz);
    mock_put32(buf + 0x2Cu, iram_sz);
    for (uint32_t i = 256u; i < size_bytes; i += 4u)
        mock_put32(buf + i, seed + i);
    mock_put32(buf + 0x1Cu, bare_gpu_fw_crc32(buf + 32u, size_bytes - 32u));
}

static void build_amd_rlc_ucode(uint8_t *buf, uint32_t size_bytes, uint16_t ip_major,
                                bool is_apu, uint32_t seed)
{
    /* Genuine rlc_firmware_header_v2_3 (GC11) / v2_2 (GC12) with contiguous non-overlapping slices! */
    zero_mem(buf, size_bytes);
    const uint16_t hmin = (ip_major == 11u) ? 3u : 2u;
    const uint32_t hsz  = (hmin == 3u) ? 204u : 172u;
    const uint32_t rlc_g_sz = 64u, gpm_sz = 64u, srm_sz = 64u, iram_sz = 128u;
    const uint32_t rlcp_sz  = (hmin == 3u) ? 64u : 0u;
    const uint32_t rlcv_sz  = (hmin == 3u && !is_apu) ? 64u : 0u;
    const uint32_t dram_sz  = size_bytes - 256u - rlc_g_sz - gpm_sz - srm_sz - iram_sz - rlcp_sz - rlcv_sz;
    uint32_t pos = 256u;
    mock_put32(buf + 0x00u, size_bytes);
    mock_put32(buf + 0x04u, hsz);
    mock_put32(buf + 0x08u, ((uint32_t)hmin << 16) | 2u);
    mock_put32(buf + 0x0Cu, (uint32_t)ip_major);
    mock_put32(buf + 0x10u, 1u);
    mock_put32(buf + 0x14u, rlc_g_sz);
    mock_put32(buf + 0x18u, pos); pos += rlc_g_sz;
    mock_put32(buf + 0x84u, gpm_sz);  mock_put32(buf + 0x88u, pos); pos += gpm_sz;
    mock_put32(buf + 0x94u, srm_sz);  mock_put32(buf + 0x98u, pos); pos += srm_sz;
    mock_put32(buf + 0x9Cu, iram_sz); mock_put32(buf + 0xA0u, pos); pos += iram_sz;
    mock_put32(buf + 0xA4u, dram_sz); mock_put32(buf + 0xA8u, pos); pos += dram_sz;
    if (rlcp_sz) { mock_put32(buf + 0xB4u, rlcp_sz); mock_put32(buf + 0xB8u, pos); pos += rlcp_sz; }
    if (rlcv_sz) { mock_put32(buf + 0xC4u, rlcv_sz); mock_put32(buf + 0xC8u, pos); pos += rlcv_sz; }
    for (uint32_t i = 256u; i < size_bytes; i += 4u)
        mock_put32(buf + i, seed + i);
}

static void register_default_amd_gcn_rdna_fw(const BareGpuProfile *p)
{
    if (p->arch >= BARE_GPU_AMD_RDNA3) {
        const uint16_t ip_maj = (p->arch == BARE_GPU_AMD_RDNA3) ? 11u : 12u;
        const uint16_t psp_ip = (p->arch == BARE_GPU_AMD_RDNA3) ? 13u : 14u;
        const bool is_apu =
            (p->fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_0_1 || p->fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_0_4 ||
             p->fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_0 || p->fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_1 ||
             p->fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_2);
        if (is_apu) {
            build_amd_cp_v1_ucode(g_def_amd_gcn_pfp, sizeof(g_def_amd_gcn_pfp), ip_maj, 0x11110000u);
            build_amd_cp_v1_ucode(g_def_amd_gcn_me,  sizeof(g_def_amd_gcn_me),  ip_maj, 0x22220000u);
        } else {
            build_amd_cp_v2_ucode(g_def_amd_gcn_pfp, sizeof(g_def_amd_gcn_pfp), ip_maj, 0x0007000000003000ull, 0x11110000u);
            build_amd_cp_v2_ucode(g_def_amd_gcn_me,  sizeof(g_def_amd_gcn_me),  ip_maj, 0x0007000000003000ull, 0x22220000u);
        }
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PFP, g_def_amd_gcn_pfp, sizeof(g_def_amd_gcn_pfp));
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_ME,  g_def_amd_gcn_me,  sizeof(g_def_amd_gcn_me));
        build_amd_psp_sos_ucode(g_def_amd_psp_sos, sizeof(g_def_amd_psp_sos), psp_ip);
        build_amd_mes_ucode(g_def_amd_mes, sizeof(g_def_amd_mes), ip_maj, 0x0000000100001000ull, 0x55550000u);
        build_amd_imu_ucode(g_def_amd_imu, sizeof(g_def_amd_imu), ip_maj, 0x66660000u);
        build_amd_rlc_ucode(g_def_amd_rlc, sizeof(g_def_amd_rlc), ip_maj, is_apu, 0x77770000u);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PSP_SOS, g_def_amd_psp_sos, sizeof(g_def_amd_psp_sos));
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_MES,     g_def_amd_mes,     sizeof(g_def_amd_mes));
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_IMU,     g_def_amd_imu,     sizeof(g_def_amd_imu));
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_RLC,     g_def_amd_rlc,     sizeof(g_def_amd_rlc));
    } else {
        build_amd_common_ucode(g_def_amd_gcn_pfp, sizeof(g_def_amd_gcn_pfp), 0x11110000u);
        build_amd_common_ucode(g_def_amd_gcn_me,  sizeof(g_def_amd_gcn_me),  0x22220000u);
        build_amd_common_ucode(g_def_amd_gcn_ce,  sizeof(g_def_amd_gcn_ce),  0x33330000u);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PFP, g_def_amd_gcn_pfp, sizeof(g_def_amd_gcn_pfp));
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_ME,  g_def_amd_gcn_me,  sizeof(g_def_amd_gcn_me));
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_CE,  g_def_amd_gcn_ce,  sizeof(g_def_amd_gcn_ce));
    }
}

static void reset_mock_base(uint16_t cc, uint16_t v, uint16_t d, bool auto_gsp_fw) {
    zero_mem(&g_mock, sizeof(g_mock));
    zero_mem(g_nv_vram_wpr, sizeof(g_nv_vram_wpr));
    zero_mem(g_intel_ggtt32, sizeof(g_intel_ggtt32));
    zero_mem(g_intel_ggtt64, sizeof(g_intel_ggtt64));
    zero_mem(g_lfb, sizeof(g_lfb));
    zero_mem(g_scratch_page, sizeof(g_scratch_page));
    g_mock.pci_class = cc; g_mock.vendor = v; g_mock.device = d;
    g_mock.pci_bar0 = 0xF0000000ull;
    g_mock.pci_bar1 = 0x0000002000000000ull; /* 64-bit BAR1 above 4 GiB */
    g_mock.pci_bar2 = 0x0000002020000000ull; /* 64-bit BAR3 above 4 GiB */
    g_mock.pci_subsys = 0x123410DEu;
    g_mock.pci_rev = 0xA1u;
    g_mock.mmio_ok = true; g_mock.amd_cp_halted = false;
    g_mock.amd_fb_location = 0x001F0010u; /* MC 0x10000000..0x1FFFFFFF (256 MiB VRAM, disjoint from GART [0..154 MiB)) */
    g_mock.amd_config_memsize = 256u;     /* Default MiB for GCN1-4; overridden to byte count for R600..NI below */
    g_mock.amd_psp_c2pmsg35 = 0x80000000u;/* PSP bootloader ready */
    g_mock.amd_psp_c2pmsg64 = 0x80000000u;/* PSP sOS ready once SOS is alive */
    g_mock.amd_psp_c2pmsg81 = 0u;         /* Discrete cold boot loads SOS via bootloader; APUs boot SOS from SPI ROM */
    g_mock.amd_mes_cntl     = 0x40000000u;/* MES initially halted */
    if (v == 0x1002u) {
        BareGpuProfile ap;
        if (bare_gpu_classify(v, d, &ap)) {
            if (ap.arch == BARE_GPU_AMD_TERASCALE1 ||
                ap.fw_chip == BARE_GPU_FW_CHIP_AMD_PALM ||
                ap.fw_chip == BARE_GPU_FW_CHIP_AMD_SUMO ||
                ap.fw_chip == BARE_GPU_FW_CHIP_AMD_SUMO2)
                g_mock.amd_config_memsize = 0x10000000u; /* 256 MiB in bytes (r600/rv770/palm/sumo/sumo2) */
            if (ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_0_1 || ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_0_4 ||
                ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_0 || ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_1 ||
                ap.fw_chip == BARE_GPU_FW_CHIP_AMD_GC_11_5_2)
                g_mock.amd_psp_c2pmsg81 = 0x00000001u; /* APU PSP SOS booted from SoC SPI ROM */
        }
    }
    g_mock.nv_local_mem_range = (6u << 4) | 10u; /* 6 GiB VRAM */
    g_mock.nv_pmu_reg604 = 7u; /* Non-zero initial DMAIDX so driver MUST clear [2:0] to 0 before bind! */
    g_mock.nv_sec_reg604 = 7u;
    g_mock.nv_gsp_ready = false; /* Clean cold boot state; foreign warm state (true) MUST be rejected! */
    g_mock.nv_fecs_ready = false; g_mock.intel_guc_ready = true;
    bare_gpu_driver_reset();
    bare_gpu_driver_set_mmio_hooks(&g_hooks);
    bare_gpu_driver_set_dma_ops(&g_dma_ops);
    if (auto_gsp_fw && v == 0x10deu) {
        BareGpuProfile p;
        if (bare_gpu_classify(v, d, &p)) {
            if (p.caps & BARE_GPU_CAP_REQUIRES_GSP)
                register_default_nv_gsp_fw();
            else if (p.arch >= BARE_GPU_NV_FERMI && p.arch <= BARE_GPU_NV_VOLTA)
                register_default_nv_gr_fw(&p);
        }
    } else if (auto_gsp_fw && v == 0x1002u) {
        BareGpuProfile p;
        if (bare_gpu_classify(v, d, &p)) {
            if (p.submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY)
                register_default_amd_legacy_fw(&p);
            else
                register_default_amd_gcn_rdna_fw(&p);
        }
    }
}

static void reset_mock(uint16_t cc, uint16_t v, uint16_t d) {
    reset_mock_base(cc, v, d, true);
}

static BareSpan g_uefi_mapped_span;
static bool g_uefi_map_should_fail;
static bool test_uefi_map_mmio(BareSpan s)
{
    g_uefi_mapped_span = s;
    return !g_uefi_map_should_fail;
}

typedef struct {
    uint32_t regs[8];
    uint32_t addrs[8];
    uint32_t count;
    bool fail_writes;
    uint32_t hda_enable_calls;
    uint32_t hda_disable_calls;
} MockModesetHw;

static bool mock_ms_write(void *ctx, uint32_t reg, uint32_t val) {
    MockModesetHw *m = (MockModesetHw *)ctx;
    if (m->fail_writes) return false;
    for (uint32_t i = 0u; i < m->count; ++i) {
        if (m->addrs[i] == reg) { m->regs[i] = val; return true; }
    }
    if (m->count < 8u) {
        m->addrs[m->count] = reg;
        m->regs[m->count] = val;
        m->count++;
    }
    return true;
}

static bool mock_ms_read(void *ctx, uint32_t reg, uint32_t *out) {
    MockModesetHw *m = (MockModesetHw *)ctx;
    for (uint32_t i = 0u; i < m->count; ++i) {
        if (m->addrs[i] == reg) { *out = m->regs[i]; return true; }
    }
    *out = 0u;
    return true;
}

static void mock_ms_hda(void *ctx, bool active, uint32_t epoch, uint32_t pipe) {
    MockModesetHw *m = (MockModesetHw *)ctx;
    (void)epoch; (void)pipe;
    if (active) m->hda_enable_calls++; else m->hda_disable_calls++;
}

static bool esp83_read(void *ctx, uint32_t lba, unsigned sectors, uint8_t *buf)
{
    const uint8_t *img = (const uint8_t *)ctx;
    if ((uint64_t)lba + (uint64_t)sectors > 128ull) return false;
    memcpy(buf, img + (size_t)lba * 512u, (size_t)sectors * 512u);
    return true;
}
static uint8_t g_esp83_alloc_buf[2048];
static void *esp83_alloc(size_t n) { return (n <= sizeof(g_esp83_alloc_buf)) ? g_esp83_alloc_buf : NULL; }
static void esp83_free(void *p) { (void)p; }

/* Host mocks have no mapped firmware scanout. */
bool bare_display_ddi_ggtt_capture(const BareBoot *boot, const BareFramebuffer *fb)
{ (void)boot; (void)fb; return false; }
bool bare_display_ddi_ggtt_retained(const BareBoot *boot)
{ (void)boot; return false; }

static int run_all_tests(void) {
    static const struct { uint16_t v, d; const char *label; } archs[35] = {
        {0x10de,0x05e2,"NV Tesla"}, {0x10de,0x06c0,"NV Fermi"}, {0x10de,0x1004,"NV Kepler"},
        {0x10de,0x13c2,"NV Maxwell"}, {0x10de,0x1b80,"NV Pascal"}, {0x10de,0x1d81,"NV Volta"},
        {0x10de,0x1f08,"NV Turing"}, {0x10de,0x2204,"NV Ampere"}, {0x10de,0x2684,"NV Ada"},
        {0x10de,0x2b85,"NV Blackwell"},
        {0x1002,0x9440,"AMD TeraScale1"}, {0x1002,0x6898,"AMD TeraScale2"}, {0x1002,0x6718,"AMD TeraScale3"},
        {0x1002,0x6798,"AMD GCN1"}, {0x1002,0x67b0,"AMD GCN2"}, {0x1002,0x7300,"AMD GCN3"},
        {0x1002,0x67df,"AMD Polaris"}, {0x1002,0x687f,"AMD Vega"}, {0x1002,0x731f,"AMD RDNA1"},
        {0x1002,0x73bf,"AMD RDNA2"}, {0x1002,0x744c,"AMD RDNA3"}, {0x1002,0x7550,"AMD RDNA4"},
        {0x8086,0x2a42,"Intel Gen4.5"}, {0x8086,0x0046,"Intel Gen5"}, {0x8086,0x0116,"Intel Gen6"},
        {0x8086,0x0166,"Intel Gen7"}, {0x8086,0x0412,"Intel Gen7.5"}, {0x8086,0x22b0,"Intel Gen8"},
        {0x8086,0x1912,"Intel Gen9"}, {0x8086,0x3e92,"Intel Gen9.5"}, {0x8086,0x8a52,"Intel Gen11"},
        {0x8086,0x9a49,"Intel Xe-LP"}, {0x8086,0x56a0,"Intel Xe-HPG"}, {0x8086,0x64a0,"Intel Xe2"},
        {0x8086,0xb080,"Intel Xe3"},
    };

    /* A live Cherryview firmware scanout must survive WGPU initialization.
     * Even a failed ring probe must not replace or clear its first PTE. */
    for (unsigned id = 0x22b0; id <= 0x22b3; ++id) {
        static BareBoot display_boot;
        reset_mock(0x0300u, 0x8086u, id);
        display_boot.framebuffer.span.base = 0xc0000000;
        display_boot.framebuffer.span.size = 1920 * 1080 * 4;
        bare_gpu_driver_set_boot_info(&display_boot);
        g_intel_ggtt64[0] = 0x12000001u;
        uint32_t writes = g_mock.mmio_writes;
        const BareGpuDriverCaps *caps = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!caps->is_probed || caps->hw_ring_armed || caps->hw_mmu_programmed ||
            g_intel_ggtt64[0] != 0x12000001u || g_mock.mmio_writes != writes)
            return 881;
        bare_gpu_driver_set_boot_info(NULL);
    }

    /* 1. ALL 35 ARCHITECTURES THROUGH REAL PRODUCTION WGPU ENTRY PATH (wgpu_platform_backend -> render.c):
     *    ZERO manual bind calls! Tests 4 MiB FB (>1 MiB offsets), automatic depth & texture hardware aperture
     *    mapping (0x04000000 & 0x05000000) with sub-page offsets, writeback to guest VGA RAM, multi-command
     *    texture_batch (cache hit + remap), S3 suspend/resume, and teardown unmap! */
    for (unsigned i = 0; i < 35u; ++i) {
        reset_mock(0x0300u, archs[i].v, archs[i].d);
        WgpuBackend be;
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be))
            return 900 + (int)i;
        const BareGpuDriverCaps *c = bare_gpu_driver_caps();
        if (!c->has_35arch_bridge || !c->hw_mmu_programmed || !c->hw_ring_armed ||
            c->fb_mapped_bytes != sizeof(g_lfb))
            return 1000 + (int)i;

        /* Spec check: Intel Gen4.5-5 MUST flush 0x2170; Gen6+ MUST flush 0x101008 */
        if (archs[i].v == 0x8086u) {
            const uint32_t exp_flsh = (c->profile.arch >= BARE_GPU_INTEL_GEN6) ? 0x101008u : 0x002170u;
            if (g_mock.intel_flush_reg_written != exp_flsh) return 1100 + (int)i;
        }

        /* Production 2D Copy beyond 1 MiB (2.5 MiB -> 3.5 MiB) via backend.rectangle() */
        const uint32_t src_off = 0x280000u;
        const uint32_t dst_off = 0x380000u;
        *(uint32_t *)(g_lfb + src_off) = 0xCAFE1234u + i;
        WgpuRectCommand cp; zero_mem(&cp, sizeof(cp));
        cp.op = WGPU_RECT_COPY; cp.pixel_bytes = 4u; cp.width = 4u; cp.height = 4u;
        cp.src.offset = src_off; cp.src.pitch = 64u;
        cp.dst.offset = dst_off; cp.dst.pitch = 64u;
        if (be.rectangle(be.opaque, &cp) != WGPU_SUBMIT_OK) return 1200 + (int)i;
        if (*(uint32_t *)(g_lfb + dst_off) != 0xCAFE1234u + i || g_mock.exec_2d_count < 1u) return 1300 + (int)i;

        /* Production 2D Fill beyond 1 MiB (3.75 MiB) via backend.rectangle() */
        if (c->can_2d_fill) {
            const uint32_t fill_off = 0x3C0000u;
            WgpuRectCommand fl; zero_mem(&fl, sizeof(fl));
            fl.op = WGPU_RECT_FILL; fl.pixel_bytes = 4u; fl.width = 4u; fl.height = 4u;
            fl.dst.offset = fill_off; fl.dst.pitch = 64u; fl.color = 0x0055AA77u;
            if (be.rectangle(be.opaque, &fl) != WGPU_SUBMIT_OK) return 1400 + (int)i;
            if (*(uint32_t *)(g_lfb + fill_off) != 0x0055AA77u || g_mock.exec_2d_count < 2u) return 1500 + (int)i;
        }

        /* Production 3D Textured + Depth Triangle Batch (3 commands, NO manual bind calls!):
         *   - Intel Gen 9 / Gen 9.5 / Gen 11: executes REAL PRM/genxml 3D state objects on HW RCS!
         *   - All other unverified 3D families: safely refuses HW 3D (exec_3d_count == 0) and renders via CPU fallback! */
        if (c->backend != BARE_GPU_BACKEND_GEN8_HW) {
            for (unsigned ty = 0; ty < 4u; ++ty) {
                for (unsigned tx = 0; tx < 4u; ++tx) {
                    const uint32_t c1 = ((tx * 60u + 20u) << 16) | ((ty * 60u + 20u) << 8) | ((tx + ty) * 30u + 15u);
                    const uint32_t c2 = ((ty * 55u + 30u) << 16) | ((tx * 55u + 10u) << 8) | 0xE0u;
                    *(uint32_t *)(g_lfb + 0x280300u + ty * 32u + tx * 4u) = c1;
                    *(uint32_t *)(g_lfb + 0x340300u + ty * 32u + tx * 4u) = c2;
                }
            }
            for (unsigned p = 0; p < 8u * 16u; ++p) {
                *(uint16_t *)(g_lfb + 0x240200u + p * 2u) = 0xFFFFu;
                *(uint16_t *)(g_lfb + 0x320200u + p * 2u) = 0xFFFFu;
            }
            WgpuTextureTriangleCommand batch[3]; zero_mem(batch, sizeof(batch));
            for (unsigned b = 0; b < 3u; ++b) {
                batch[b].triangle.color_offset = (b < 2u) ? (0x200100u + b * 0x1000u) : 0x300100u;
                batch[b].triangle.color_pitch  = 64u;
                batch[b].triangle.depth_offset = (b < 2u) ? 0x240200u : 0x320200u;
                batch[b].triangle.depth_pitch  = 32u;
                batch[b].triangle.width = 8u; batch[b].triangle.height = 8u; batch[b].triangle.pixel_bytes = 4u;
                batch[b].triangle.flags = WGPU_TRIANGLE_DEPTH_TEST;
                batch[b].triangle.vertices[0].x = 0u;    batch[b].triangle.vertices[0].y = 0u;   batch[b].triangle.vertices[0].z = 0x1000u;
                batch[b].triangle.vertices[1].x = 128u;  batch[b].triangle.vertices[1].y = 0u;   batch[b].triangle.vertices[1].z = 0x2000u;
                batch[b].triangle.vertices[2].x = 0u;    batch[b].triangle.vertices[2].y = 128u; batch[b].triangle.vertices[2].z = 0x3000u;
                batch[b].texture.offset = (b < 2u) ? 0x280300u : 0x340300u;
                batch[b].texture.pitch = 32u; batch[b].texture.width = 4u; batch[b].texture.height = 4u;
                batch[b].texture.pixel_bytes = 4u;
                batch[b].texture.vertices[0].u = 0u;               batch[b].texture.vertices[0].v = 0u;               batch[b].texture.vertices[0].q = 1u;
                batch[b].texture.vertices[1].u = WGPU_TEXTURE_ONE; batch[b].texture.vertices[1].v = 0u;               batch[b].texture.vertices[1].q = 1u;
                batch[b].texture.vertices[2].u = 0u;               batch[b].texture.vertices[2].v = WGPU_TEXTURE_ONE; batch[b].texture.vertices[2].q = 1u;
            }
            be.texture_batch(be.opaque, batch, 3u);
            if (c->can_3d_triangle) {
                if (g_mock.exec_3d_count != 3u || g_mock.spec_rejects != 0u) return 1800 + (int)i;
                if (g_mock.last_depth_gva != 0x04000200ull) return 1850 + (int)i;
                if (g_mock.last_tex_gva   != 0x05000300ull) return 1860 + (int)i;
                if (c->depth_mapped_bytes == 0u || c->tex_mapped_bytes == 0u) return 2020 + (int)i;
                /* P21/P24: Intel Gen 8-9.5 MUST submit LRC to ELSP (0x2230); Gen 11 MUST submit to ELSQ0+EL_CTRL (0x2510/0x2550)! */
                if (archs[i].v == 0x8086u && c->profile.arch >= BARE_GPU_INTEL_GEN8 &&
                    c->profile.arch <= BARE_GPU_INTEL_GEN9_5 && g_mock.intel_elsp_valid_submits < 3u)
                    return 1870 + (int)i;
                if (archs[i].v == 0x8086u && c->profile.arch == BARE_GPU_INTEL_GEN11 &&
                    (g_mock.intel_elsq_valid_submits < 3u || g_mock.intel_elsp_writes != 0u))
                    return 1875 + (int)i;
                /* P24/P28: NVIDIA Volta..Blackwell MUST ring NV_USERMODE_NOTIFY_CHANNEL_PENDING (0x810090)! */
                if (archs[i].v == 0x10deu && c->profile.arch >= BARE_GPU_NV_VOLTA &&
                    g_mock.nv_usermode_notifies < 3u)
                    return 1880 + (int)i;
                /* P28a: AMD Vega..RDNA 4 MUST write GCVM0_PT_BASE_HI BEFORE _LO! */
                if (archs[i].v == 0x1002u && c->profile.arch >= BARE_GPU_AMD_VEGA &&
                    !(g_mock.amd_gcvm_hi_seq > 0u && g_mock.amd_gcvm_hi_seq < g_mock.amd_gcvm_lo_seq))
                    return 1885 + (int)i;
                /* P28b: Intel Xe MUST ring HOST2GUC_INTERRUPT (0xC4C8)! */
                if (archs[i].v == 0x8086u && (c->profile.caps & BARE_GPU_CAP_REQUIRES_GUC) &&
                    g_mock.intel_guc_h2g_ints < 3u)
                    return 1890 + (int)i;
                /* P23: Production render_sync() must execute cleanly via WgpuBackend.sync */
                be.sync(be.opaque, g_lfb + 0x200100u, 4096u);
            } else {
                /* Unverified 3D families MUST NOT emit invented HW 3D packets; CPU fallback renders exact pixels! */
                if (g_mock.exec_3d_count != 0u) return 1810 + (int)i;
            }
            const uint32_t p00 = *(uint32_t *)(g_lfb + 0x200100u);
            const uint32_t p40 = *(uint32_t *)(g_lfb + 0x200100u + 4u * 4u);
            const uint32_t p04 = *(uint32_t *)(g_lfb + 0x200100u + 4u * 64u);
            if (p00 == p40 || p00 == p04 || p40 == p04) return 1900 + (int)i;
            if (*(uint32_t *)(g_lfb + 0x300100u) == p00) return 1920 + (int)i;
            if (*(uint16_t *)(g_lfb + 0x240200u) >= 0xFFFFu) return 2000 + (int)i;
            if (*(uint16_t *)(g_lfb + 0x320200u) >= 0xFFFFu) return 2010 + (int)i;
        }

        /* S3 suspend + resume + teardown (teardown MUST unmap FB, depth, tex, and fence PTEs!) */
        if (!bare_gpu_driver_s3_suspend() || !bare_gpu_driver_s3_resume()) return 2300 + (int)i;
        bare_gpu_driver_teardown();
        if (hw_mmu_walk(0x04000200ull) != NULL) return 2350 + (int)i;
        if (hw_mmu_walk(0x05000300ull) != NULL) return 2360 + (int)i;
        if (hw_mmu_walk(24578ull * 4096ull) != NULL) return 2400 + (int)i;
    }

    /* 2. NEGATIVE TEST: Out-of-bounds FB offset (>4 MiB) MUST be rejected cleanly */
    reset_mock(0x0300u, 0x8086u, 0x56a0u);
    bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
    if (bare_gpu_driver_fill(g_lfb + sizeof(g_lfb) - 16u, 64u, 4u, 4u, 4u, 0x11u)) return 300;
    WgpuRectCommand oob_cp; zero_mem(&oob_cp, sizeof(oob_cp));
    oob_cp.op = WGPU_RECT_COPY; oob_cp.pixel_bytes = 4u; oob_cp.width = 4u; oob_cp.height = 4u;
    oob_cp.src.offset = (uint32_t)(sizeof(g_lfb) - 16u); oob_cp.src.pitch = 64u;
    oob_cp.dst.offset = 0x0u; oob_cp.dst.pitch = 64u;
    if (bare_gpu_driver_copy(g_lfb, &oob_cp)) return 301;

    /* 3. NEGATIVE TEST: Oversized FB (>64 MiB max) MUST refuse to arm HW MMU (NEVER truncate!) */
    reset_mock(0x0300u, 0x8086u, 0x56a0u);
    const BareGpuDriverCaps *oversized = bare_gpu_driver_probe(g_lfb, 128u * 1024u * 1024u);
    if (oversized->hw_ring_armed || !oversized->uses_cpu_fallback) return 302;

    /* 4. NEGATIVE TESTS VIA PRODUCTION PATH: Overlapping color/depth/texture & OOB depth MUST NOT submit to HW */
    reset_mock(0x0300u, 0x10deu, 0x2684u);
    WgpuBackend be_neg;
    if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_neg)) return 303;
    WgpuTriangleCommand bad_z; zero_mem(&bad_z, sizeof(bad_z));
    bad_z.color_offset = 0x10000u; bad_z.color_pitch = 64u;
    bad_z.depth_offset = 0x10000u; bad_z.depth_pitch = 32u; /* Overlaps color! */
    bad_z.width = 8u; bad_z.height = 8u; bad_z.pixel_bytes = 4u;
    bad_z.flags = WGPU_TRIANGLE_DEPTH_TEST;
    if (bare_gpu_driver_triangle(g_lfb, &bad_z, NULL)) return 304;
    bad_z.depth_offset = sizeof(g_lfb) - 16u; /* OOB depth! */
    if (bare_gpu_driver_triangle(g_lfb, &bad_z, NULL)) return 305;
    bad_z.depth_offset = 0x20000u;
    WgpuTriangleTexture bad_tex; zero_mem(&bad_tex, sizeof(bad_tex));
    bad_tex.offset = 0x10000u; /* Overlaps color! */
    bad_tex.pitch = 64u; bad_tex.width = 8u; bad_tex.height = 8u; bad_tex.pixel_bytes = 4u;
    if (bare_gpu_driver_triangle(g_lfb, &bad_z, &bad_tex)) return 306;
    if (g_mock.exec_3d_count != 0u) return 307;

    /* 5. PRODUCTION PATH + NON-IDENTITY PHYSICAL DMA TRANSLATION (+256 MiB bias) */
    static const struct { uint16_t v, d; } dma_cases[3] = {
        {0x8086u, 0x1912u}, /* Intel Gen 9 (2D + 3D PRM/genxml) */
        {0x1002u, 0x744cu}, /* AMD RDNA 3 (2D PM4) */
        {0x10deu, 0x2684u}, /* NVIDIA Ada (2D Copy Engine) */
    };
    for (unsigned k = 0; k < 3u; ++k) {
        reset_mock(0x0300u, dma_cases[k].v, dma_cases[k].d);
        /* Firmware scanout must survive guest VRAM setup and a live fill. */
        if (dma_cases[k].v == 0x8086u) {
            g_intel_ggtt64[0] = 0x12000001u;
            g_intel_ggtt64[512] = 0x12200001u;
        }
        g_mock.dma_bias = 0x10000000ull; /* Physical DMA != CPU VA (+256 MiB!) */
        WgpuBackend be_dma;
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_dma)) return 310 + (int)k;
        if (!bare_gpu_driver_caps()->hw_ring_armed) return 313 + (int)k;
        WgpuRectCommand fl; zero_mem(&fl, sizeof(fl));
        fl.op = WGPU_RECT_FILL; fl.pixel_bytes = 4u; fl.width = 4u; fl.height = 4u;
        fl.dst.offset = 0x200000u; fl.dst.pitch = 64u; fl.color = 0x00BEEF99u;
        if (be_dma.rectangle(be_dma.opaque, &fl) != WGPU_SUBMIT_OK) return 316 + (int)k;
        if (*(uint32_t *)(g_lfb + 0x200000u) != 0x00BEEF99u || g_mock.exec_2d_count < 1u) return 320 + (int)k;
        if (dma_cases[k].v == 0x8086u) {
            const uint64_t expected_phys = (uint64_t)(uintptr_t)(g_lfb + 0x200000u) + 0x10000000ull;
            if (g_intel_ggtt64[0] != 0x12000001u || g_intel_ggtt64[512] != 0x12200001u) return 326;
            if ((g_intel_ggtt64[8192u + 0x200000u / 4096u] & ~0xFFFull) != expected_phys) return 325;
        }
    }

    /* 6. NEGATIVE TEST: Active IOMMU/DMAR via production wgpu_platform_backend() -> safe CPU fallback */
    reset_mock(0x0300u, 0x8086u, 0x56a0u);
    g_mock.iommu_active = true;
    WgpuBackend be_iommu;
    if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_iommu)) return 329;
    const BareGpuDriverCaps *ic = bare_gpu_driver_caps();
    if (ic->hw_ring_armed || !ic->iommu_blocked || !ic->uses_cpu_fallback) return 330;

    /* 7. NEGATIVE TEST: Suppressed doorbell via production backend.triangle() on Intel Gen9 -> HW quarantines AND CPU fallback STILL renders! */
    reset_mock(0x0300u, 0x8086u, 0x1912u);
    g_mock.suppress_doorbell = true;
    WgpuBackend be_fb;
    if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_fb)) return 331;
    WgpuTriangleCommand fb_tri; zero_mem(&fb_tri, sizeof(fb_tri));
    fb_tri.color_offset = 0x10000u; fb_tri.color_pitch = 64u;
    fb_tri.width = 8u; fb_tri.height = 8u; fb_tri.pixel_bytes = 4u;
    fb_tri.color = 0x00FF2244u;
    fb_tri.vertices[0].x = 0u;   fb_tri.vertices[0].y = 0u;
    fb_tri.vertices[1].x = 128u; fb_tri.vertices[1].y = 0u;
    fb_tri.vertices[2].x = 0u;   fb_tri.vertices[2].y = 128u;
    if (be_fb.triangle(be_fb.opaque, &fb_tri) != WGPU_SUBMIT_OK) return 332;
    if (!bare_gpu_driver_caps()->quarantined || !bare_gpu_driver_caps()->uses_cpu_fallback) return 333;
    if (*(uint32_t *)(g_lfb + 0x10000u) != 0x00FF2244u) return 334; /* CPU raster_triangle() rendered the pixel! */

    /* 7. NEGATIVE TESTS: Unmapped PTE, missing TLB flush, redirected PFN, suppressed doorbell, halted AMD CP, missing NV GSP/FECS */
    reset_mock(0x0300u, 0x8086u, 0x56a0u);
    bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
    g_intel_ggtt64[24578u] = 0ull; /* Unmap fence PTE */
    if (bare_gpu_driver_fill(g_lfb + 4096u, 64u, 4u, 4u, 4u, 0x12345678u)) return 340;

    reset_mock(0x0300u, 0x8086u, 0x56a0u);
    g_mock.ignore_tlb_flush = true;
    bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
    if (bare_gpu_driver_fill(g_lfb + 4096u, 64u, 4u, 4u, 4u, 0x12345678u)) return 341;

    reset_mock(0x0300u, 0x8086u, 0x56a0u);
    bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
    g_intel_ggtt64[8192u + 1u] = ((uint64_t)(uintptr_t)g_scratch_page & ~0xFFFull) | 1ull;
    if (!bare_gpu_driver_fill(g_lfb + 4096u, 64u, 4u, 4u, 4u, 0x778899AAu)) return 342;
    if (*(uint32_t *)g_scratch_page != 0x778899AAu || *(uint32_t *)(g_lfb + 4096u) != 0u) return 343;

    reset_mock_base(0x0300u, 0x1002u, 0x744cu, false);
    g_mock.amd_cp_halted = true; /* mmCP_ME_CNTL halt bits set without FW -> fail closed! */
    if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 344;

    reset_mock_base(0x0300u, 0x10deu, 0x2684u, false);
    g_mock.nv_gsp_ready = false; /* Missing GSP firmware blobs -> fail closed! */
    if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 345;

    reset_mock_base(0x0300u, 0x10deu, 0x1b80u, false);
    g_mock.nv_fecs_ready = false; /* Missing ACR/FECS/GPCCS blobs -> fail closed! */
    if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 346;

    reset_mock(0x0300u, 0x1002u, 0x744cu);
    g_mock.suppress_doorbell = true;
    bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
    if (bare_gpu_driver_fill(g_lfb + 4096u, 64u, 4u, 4u, 4u, 0x11111111u)) return 347;

    /* 8. FULL-IMAGE PIXEL-FOR-PIXEL HW vs INDEPENDENT CPU REFERENCE COMPARISON:
     *    - ISA-verified families (Intel Gen 9, Gen 11, AMD GCN 2, Polaris, Vega): MUST execute on HW (exec_3d_count == 1)
     *    - Unverified-ISA families (Intel Gen 7.5, Xe-HPG, AMD RDNA 3, NVIDIA Ada): MUST fail closed to safe CPU fallback (exec_3d_count == 0) */
    static const struct { uint16_t v, d; bool expect_hw_3d; } full_3d_cases[12] = {
        {0x8086u, 0x0116u, true},  /* Intel Gen 6 (gen4disasm + MRF EU sim + gen6.xml) */
        {0x8086u, 0x0412u, true},  /* Intel Gen 7.5 (IVB/HSW EU + gen75.xml full 3D pipeline) */
        {0x8086u, 0x1912u, true},  /* Intel Gen 9 (IGT blit.g7a + gen9.xml full 3D pipeline) */
        {0x8086u, 0x8A52u, true},  /* Intel Gen 11 (iga64 MAD + Xe EU sim + gen11.xml full 3D pipeline) */
        {0x8086u, 0x56a0u, true},  /* Intel Xe-HPG (iga64 SWSB + Xe EU sim + gen125.xml full 3D pipeline) */
        {0x1002u, 0x67B0u, true},  /* AMD GCN 2 (GFX7 wavefront sim + full PM4 3D pipeline) */
        {0x1002u, 0x67DFu, true},  /* AMD Polaris (GFX8 llvm-mc + wavefront sim + full PM4 3D pipeline) */
        {0x1002u, 0x744cu, true},  /* AMD RDNA 3 (GFX11 llvm-mc + Wave32 sim + full PM4 3D pipeline) */
        {0x10deu, 0x06C0u, true},  /* NVIDIA Fermi (envydis gf100 + 80B SPH v3 + fragment sim + cl9097) */
        {0x10deu, 0x13C0u, true},  /* NVIDIA Maxwell (nvdisasm SM50 + 80B SPH v3 + IPA/TEX/KIL sim + clB097) */
        {0x1002u, 0x6898u, true},  /* AMD TeraScale 2 (LLVM 23.1.7 r600 amdgpu_ps EXPORT+CF_END + VLIW sim + PM4) */
        {0x10deu, 0x2684u, true},  /* NVIDIA Ada (nvdisasm SM89 + 80B SPH v5 + 128b IPA/TEX.SCR/KILL + clC997) */
    };
    static uint8_t ref_color[16u * 64u];
    static uint8_t ref_depth[16u * 32u];
    for (unsigned k = 0; k < 12u; ++k) {
        for (unsigned mode = 0; mode < 5u; ++mode) {
            /* Step A: Prepare identical initial color (non-zero bg), Z16 depth, and multi-color texture in g_lfb */
            reset_mock(0x0300u, 0x1234u, 0x1111u); /* Independent CPU-fallback backend for reference image! */
            WgpuBackend be_ref;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_ref)) return 400;
            for (unsigned y = 0; y < 16u; ++y) {
                for (unsigned x = 0; x < 16u; ++x) {
                    *(uint32_t *)(g_lfb + 0x200000u + y * 64u + x * 4u) = 0x00102030u;
                    *(uint16_t *)(g_lfb + 0x240000u + y * 32u + x * 2u) = 0x8000u;
                }
            }
            for (unsigned ty = 0; ty < 4u; ++ty) {
                for (unsigned tx = 0; tx < 4u; ++tx) {
                    if (mode == 3u) {
                        /* ARGB4444 with varying alpha (0..15) so alpha-test discards half & alpha-blend mixes rest */
                        uint16_t a4 = (uint16_t)(((tx + ty) & 1u) ? 0xAu : 0x2u);
                        uint16_t r4 = (uint16_t)(tx * 4u + 3u), g4 = (uint16_t)(ty * 4u + 3u), b4 = 0xCu;
                        *(uint16_t *)(g_lfb + 0x280000u + ty * 8u + tx * 2u) = (uint16_t)((a4 << 12) | (r4 << 8) | (g4 << 4) | b4);
                    } else {
                        uint32_t col = ((tx * 60u + 20u) << 16) | ((ty * 60u + 20u) << 8) | (((tx ^ ty) * 50u + 30u));
                        *(uint32_t *)(g_lfb + 0x280000u + ty * 16u + tx * 4u) = col;
                    }
                }
            }

            WgpuTextureTriangleCommand tc; zero_mem(&tc, sizeof(tc));
            tc.triangle.color_offset = 0x200000u; tc.triangle.color_pitch = 64u;
            tc.triangle.depth_offset = 0x240000u; tc.triangle.depth_pitch = 32u;
            tc.triangle.width = 16u; tc.triangle.height = 16u; tc.triangle.pixel_bytes = 4u;
            tc.triangle.color  = 0xFFC08040u;
            tc.triangle.color1 = 0xFF40C080u;
            tc.triangle.color2 = 0xFF8040C0u;
            tc.triangle.vertices[0].x = 0u;   tc.triangle.vertices[0].y = 0u;   tc.triangle.vertices[0].z = 0x4000u;
            tc.triangle.vertices[1].x = 256u; tc.triangle.vertices[1].y = 0u;   tc.triangle.vertices[1].z = 0x6000u;
            tc.triangle.vertices[2].x = 0u;   tc.triangle.vertices[2].y = 256u; tc.triangle.vertices[2].z = 0xA000u;
            tc.texture.offset = 0x280000u;
            tc.texture.width = 4u; tc.texture.height = 4u;
            tc.texture.pixel_bytes = (mode == 3u) ? 2u : 4u;
            tc.texture.pitch = 4u * tc.texture.pixel_bytes;
            tc.texture.vertices[0].u = 0u; tc.texture.vertices[0].v = 0u; tc.texture.vertices[0].q = 100u;
            tc.texture.vertices[1].u = (mode == 1u || mode == 2u) ? (2u * WGPU_TEXTURE_ONE) : WGPU_TEXTURE_ONE;
            tc.texture.vertices[1].v = 0u; tc.texture.vertices[1].q = 100u;
            tc.texture.vertices[2].u = 0u;
            tc.texture.vertices[2].v = (mode == 1u || mode == 2u) ? (2u * WGPU_TEXTURE_ONE) : WGPU_TEXTURE_ONE;
            tc.texture.vertices[2].q = 100u;

            if (mode == 0u) { /* Nearest clamp + Z16 depth */
                tc.triangle.flags = WGPU_TRIANGLE_DEPTH_TEST;
            } else if (mode == 1u) { /* Bilinear + Repeat */
                tc.triangle.flags = WGPU_TRIANGLE_DEPTH_TEST;
                tc.texture.flags  = WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_REPEAT;
            } else if (mode == 2u) { /* Mirror UV (pure HW sampler state TCX=1/TCY=1, CLAMP_X/Y=1, ADDRESS_U/V=1) */
                tc.triangle.flags = WGPU_TRIANGLE_DEPTH_TEST;
                tc.texture.flags  = WGPU_TEXTURE_MIRROR_U | WGPU_TEXTURE_MIRROR_V;
            } else if (mode == 3u) { /* ARGB4444 + Alpha Blend + Alpha Test (> 0x50) */
                tc.triangle.flags = WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | (0x50u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
                tc.texture.flags  = WGPU_TEXTURE_ARGB4444 | WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA;
            } else { /* Mode 4: Z16 depth occlusion (first write Z, then overlapping read-only depth draw) */
                tc.triangle.flags = WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_DEPTH_READ_ONLY;
            }

            /* Render CPU reference image */
            be_ref.texture_triangle(be_ref.opaque, &tc);
            memcpy(ref_color, g_lfb + 0x200000u, sizeof(ref_color));
            memcpy(ref_depth, g_lfb + 0x240000u, sizeof(ref_depth));

            /* Step B: Render identical command through REAL spec-verified HW backend */
            reset_mock(0x0300u, full_3d_cases[k].v, full_3d_cases[k].d);
            WgpuBackend be_hw;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_hw)) return 410 + (int)k;
            for (unsigned y = 0; y < 16u; ++y) {
                for (unsigned x = 0; x < 16u; ++x) {
                    *(uint32_t *)(g_lfb + 0x200000u + y * 64u + x * 4u) = 0x00102030u;
                    *(uint16_t *)(g_lfb + 0x240000u + y * 32u + x * 2u) = 0x8000u;
                }
            }
            for (unsigned ty = 0; ty < 4u; ++ty) {
                for (unsigned tx = 0; tx < 4u; ++tx) {
                    if (mode == 3u) {
                        uint16_t a4 = (uint16_t)(((tx + ty) & 1u) ? 0xAu : 0x2u);
                        uint16_t r4 = (uint16_t)(tx * 4u + 3u), g4 = (uint16_t)(ty * 4u + 3u), b4 = 0xCu;
                        *(uint16_t *)(g_lfb + 0x280000u + ty * 8u + tx * 2u) = (uint16_t)((a4 << 12) | (r4 << 8) | (g4 << 4) | b4);
                    } else {
                        uint32_t col = ((tx * 60u + 20u) << 16) | ((ty * 60u + 20u) << 8) | (((tx ^ ty) * 50u + 30u));
                        *(uint32_t *)(g_lfb + 0x280000u + ty * 16u + tx * 4u) = col;
                    }
                }
            }
            be_hw.texture_triangle(be_hw.opaque, &tc);
            const uint32_t want_3d = full_3d_cases[k].expect_hw_3d ? 1u : 0u;
            if (g_mock.exec_3d_count != want_3d) return 420 + (int)(k * 10u + mode);

            /* Byte-for-byte comparison of ENTIRE 16x16 color buffer AND 16x16 Z16 depth buffer! */
            for (size_t b = 0; b < sizeof(ref_color); ++b) {
                if (g_lfb[0x200000u + b] != ref_color[b]) return 450 + (int)(k * 10u + mode);
            }
            for (size_t b = 0; b < sizeof(ref_depth); ++b) {
                if (g_lfb[0x240000u + b] != ref_depth[b]) return 480 + (int)(k * 10u + mode);
            }
            /* On mode 0, verify >= 6 distinct non-background colors were sampled (FAILS if UV are constant!) */
            if (mode == 0u) {
                uint32_t uniq[16]; unsigned nu = 0u;
                for (unsigned y = 0; y < 16u; ++y) {
                    for (unsigned x = 0; x < 16u; ++x) {
                        uint32_t px = *(uint32_t *)(g_lfb + 0x200000u + y * 64u + x * 4u);
                        if (px == 0x00102030u) continue;
                        bool seen = false;
                        for (unsigned u = 0; u < nu; ++u) if (uniq[u] == px) { seen = true; break; }
                        if (!seen && nu < 16u) uniq[nu++] = px;
                    }
                }
                if (nu < 6u) return 499;
            }
        }
    }

    /* 9. NEGATIVE TEST: Malformed 6-DW 3DSTATE_BINDING_TABLE_POINTERS_PS (0x782A0004) MUST be rejected by PRM/genxml validator! */
    reset_mock(0x0300u, 0x8086u, 0x1912u);
    bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
    {
        static _Alignas(4096) uint32_t bad_ring[32];
        zero_mem(bad_ring, sizeof(bad_ring));
        bad_ring[0] = (3u << 29) | (3u << 27) | (0u << 24) | (0x2Au << 16) | 4u; /* Bogus 6-DW 0x782A! */
        g_intel_ggtt64[24577u] = ((uint64_t)(uintptr_t)bad_ring & ~0xFFFull) | 1ull;
        g_mock.tlb_flushed = true;
        execute_intel_ring(true, 24577u * 4096u, 0u, 24u);
        if (g_mock.spec_rejects == 0u) return 498;

        /* 9b. NEGATIVE TEST: Zeroed 3DSTATE_PS (0x7820, 12 DW) with missing 16-Pixel Dispatch Enable MUST be rejected! */
        uint32_t prev_rej = g_mock.spec_rejects;
        zero_mem(bad_ring, sizeof(bad_ring));
        bad_ring[0] = (3u << 29) | (3u << 27) | (0u << 24) | (0x20u << 16) | (12u - 2u);
        execute_intel_ring(true, 24577u * 4096u, 0u, 48u);
        if (g_mock.spec_rejects == prev_rej) return 497;

        /* 9c. NEGATIVE TEST: Zeroed 3DSTATE_PS_EXTRA (0x784F, 2 DW) with missing Pixel Shader Valid MUST be rejected! */
        prev_rej = g_mock.spec_rejects;
        zero_mem(bad_ring, sizeof(bad_ring));
        bad_ring[0] = (3u << 29) | (3u << 27) | (0u << 24) | (0x4Fu << 16) | (2u - 2u);
        execute_intel_ring(true, 24577u * 4096u, 0u, 8u);
        if (g_mock.spec_rejects == prev_rej) return 496;
    }

    /* 10. NEGATIVE TEST: Unsupported/mutually exclusive blend/texture combinations cleanly rejected to CPU fallback */
    reset_mock(0x0300u, 0x8086u, 0x1912u);
    bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
    WgpuTriangleCommand unsup; zero_mem(&unsup, sizeof(unsup));
    unsup.color_offset = 0x10000u; unsup.color_pitch = 64u; unsup.width = 8u; unsup.height = 8u; unsup.pixel_bytes = 4u;
    unsup.flags = WGPU_TRIANGLE_BLEND_MULTIPLY | WGPU_TRIANGLE_BLEND_ADDITIVE; /* Mutually exclusive! */
    if (bare_gpu_driver_triangle(g_lfb, &unsup, NULL)) return 500;
    unsup.flags = 0u;
    WgpuTriangleTexture bad_q; zero_mem(&bad_q, sizeof(bad_q));
    bad_q.offset = 0x20000u; bad_q.pitch = 32u; bad_q.width = 8u; bad_q.height = 8u; bad_q.pixel_bytes = 4u;
    bad_q.vertices[0].q = 0u; /* Invalid q==0! */
    if (bare_gpu_driver_triangle(g_lfb, &unsup, &bad_q)) return 501;
    bad_q.vertices[0].q = 1u; bad_q.vertices[1].q = 1u; bad_q.vertices[2].q = 1u;
    bad_q.flags = WGPU_TEXTURE_ARGB1555; /* Packed16 flag on 4-byte texture! */
    if (bare_gpu_driver_triangle(g_lfb, &unsup, &bad_q)) return 502;
    if (g_mock.exec_3d_count != 0u) return 503;

    /* 11. P21 END-TO-END UPLOADED-SHADER PER-PIXEL EXECUTION + NEGATIVE MUTATION IN GPU SHADER RAM!
     *     Proves that mutating the uploaded Intel Gen 9 EU shader binary in hw_shader_page (CMP.GE 0.5f -> 0.99f)
     *     directly changes the rendered framebuffer pixels in g_lfb! */
    {
        uint32_t drawn_normal = 0u, drawn_mutated = 0u;
        for (int pass = 0; pass < 2; ++pass) {
            reset_mock(0x0300u, 0x8086u, 0x1912u);
            g_mock.exec_uploaded_shader_pixels = true;
            g_mock.force_corrupt_uploaded_shader_cmp = (pass == 1);
            WgpuBackend be_sh;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_sh)) return 520 + pass;
            for (unsigned y = 0; y < 16u; ++y)
                for (unsigned x = 0; x < 16u; ++x)
                    *(uint32_t *)(g_lfb + 0x200000u + y * 64u + x * 4u) = 0x00102030u;
            for (unsigned ty = 0; ty < 4u; ++ty)
                for (unsigned tx = 0; tx < 4u; ++tx) {
                    uint16_t a4 = (uint16_t)(((tx + ty) & 1u) ? 0xAu : 0x2u); /* 0.67 vs 0.13 */
                    *(uint16_t *)(g_lfb + 0x280000u + ty * 8u + tx * 2u) = (uint16_t)((a4 << 12) | 0x0F84u);
                }
            WgpuTextureTriangleCommand tc; zero_mem(&tc, sizeof(tc));
            tc.triangle.color_offset = 0x200000u; tc.triangle.color_pitch = 64u;
            tc.triangle.width = 16u; tc.triangle.height = 16u; tc.triangle.pixel_bytes = 4u;
            tc.triangle.color = 0xFFFFFFFFu;
            tc.triangle.flags = WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | (0x80u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
            tc.triangle.vertices[0].x = 0u;   tc.triangle.vertices[0].y = 0u;
            tc.triangle.vertices[1].x = 256u; tc.triangle.vertices[1].y = 0u;
            tc.triangle.vertices[2].x = 0u;   tc.triangle.vertices[2].y = 256u;
            tc.texture.offset = 0x280000u; tc.texture.width = 4u; tc.texture.height = 4u;
            tc.texture.pixel_bytes = 2u; tc.texture.pitch = 8u;
            tc.texture.flags = WGPU_TEXTURE_ARGB4444 | WGPU_TEXTURE_SAMPLE_ALPHA;
            tc.texture.vertices[0].u = 0u; tc.texture.vertices[0].v = 0u; tc.texture.vertices[0].q = 100u;
            tc.texture.vertices[1].u = WGPU_TEXTURE_ONE; tc.texture.vertices[1].v = 0u; tc.texture.vertices[1].q = 100u;
            tc.texture.vertices[2].u = 0u; tc.texture.vertices[2].v = WGPU_TEXTURE_ONE; tc.texture.vertices[2].q = 100u;
            be_sh.texture_triangle(be_sh.opaque, &tc);
            if (g_mock.exec_3d_count != 1u || g_mock.intel_elsp_valid_submits < 1u) return 525 + pass;
            uint32_t drawn = 0u;
            for (unsigned y = 0; y < 16u; ++y)
                for (unsigned x = 0; x < 16u; ++x)
                    if (*(uint32_t *)(g_lfb + 0x200000u + y * 64u + x * 4u) != 0x00102030u) drawn++;
            if (pass == 0) drawn_normal = drawn;
            else           drawn_mutated = drawn;
        }
        if (drawn_normal == 0u) return 530;
        if (drawn_mutated != 0u) return 531;
    }

    /* 12. P24/P25 NEGATIVE & POSITIVE ACTIVE FIRMWARE GATES:
     *   12a. Intel Xe-HPG with GUC_STATUS == 0 MUST fail-closed to CPU fallback!
     *   12b. Cold AMD Polaris (CP halted) without FW MUST fail-closed; WITH valid CRC32-signed PFP/ME/CE FW
     *        MUST stream ucode to CP_PFP/ME/CE_UCODE_DATA, unhalt mmCP_ME_CNTL, and arm HW ring! */
    reset_mock(0x0300u, 0x8086u, 0x56a0u);
    g_mock.intel_guc_ready = false;
    {
        const BareGpuDriverCaps *xc = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (xc->hw_ring_armed || !xc->uses_cpu_fallback) return 540;
    }
    reset_mock_base(0x0300u, 0x1002u, 0x67dfu, false); /* AMD Polaris cold halted CP without FW */
    g_mock.amd_cp_halted = true;
    {
        const BareGpuDriverCaps *pc = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (pc->hw_ring_armed || !pc->uses_cpu_fallback) return 541;
    }
    reset_mock(0x0300u, 0x1002u, 0x67dfu); /* AMD Polaris cold halted CP WITH valid CRC32-signed PFP/ME/CE FW */
    g_mock.amd_cp_halted = true;
    {
        static uint8_t fake_uc[3][288];
        for (int u = 0; u < 3; ++u) {
            zero_mem(fake_uc[u], sizeof(fake_uc[u]));
            uint32_t *h = (uint32_t *)fake_uc[u];
            h[0] = 288u; h[1] = 44u; h[2] = 1u; h[3] = 8u; h[4] = 0xA0u + (uint32_t)u;
            h[5] = 32u;  h[6] = 256u;
            for (unsigned w = 64u; w < 72u; ++w) h[w] = 0x12340000u + (uint32_t)u * 0x100u + w;
            h[7] = bare_gpu_fw_crc32(fake_uc[u] + 32u, 288u - 32u);
        }
        /* Negative: corrupt 1 bit of PFP payload -> register_fw MUST reject! */
        fake_uc[0][260] ^= 1u;
        if (bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PFP, fake_uc[0], 288u)) return 542;
        fake_uc[0][260] ^= 1u;
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PFP, fake_uc[0], 288u) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_ME,  fake_uc[1], 288u) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_CE,  fake_uc[2], 288u)) return 543;
        const BareGpuDriverCaps *pc = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!pc->hw_ring_armed || !pc->fw_verified || g_mock.amd_cp_halted ||
            g_mock.amd_pfp_ucode_dwords != 8u || g_mock.amd_me_ucode_dwords != 8u || g_mock.amd_ce_ucode_dwords != 8u)
            return 544;
    }

    /* 12c. P27+P28b+P28c: Real GPUFW.PAK SHA-256 bundle cold-boot for Intel Xe GuC & NVIDIA Ada Falcon/GSP + negative SHA-256 tamper! */
    {
        static _Alignas(4096) uint8_t pak[4096];
        zero_mem(pak, sizeof(pak));
        BareGpuFwBundleHeader *hdr = (BareGpuFwBundleHeader *)pak;
        BareGpuFwBundleEntry *ent = (BareGpuFwBundleEntry *)(pak + sizeof(BareGpuFwBundleHeader));
        /* Build 3 valid entries: Intel GuC CSS (1024B), NV booter_load (256B), NV bootloader (256B) */
        const uint32_t off0 = 256u, sz0 = 1024u;
        const uint32_t off1 = 1280u, sz1 = 256u;
        const uint32_t off2 = 1536u, sz2 = 256u;
        uint32_t *guc = (uint32_t *)(pak + off0);
        guc[0] = 6u; guc[1] = 0xE1u; guc[2] = 0x00010000u; guc[3] = 0u; guc[4] = 0x8086u;
        guc[6] = (sz0 / 4u) + 96u + 1u; guc[7] = 96u; guc[8] = 96u; guc[9] = 1u;
        uint32_t *bl = (uint32_t *)(pak + off1);
        bl[0] = 0x10DEu; bl[1] = 1u; bl[2] = 256u; bl[3] = 24u; bl[4] = 64u; bl[5] = 192u;
        uint32_t *bt = (uint32_t *)(pak + off2);
        bt[0] = 0x10DEu; bt[1] = 1u; bt[2] = 256u; bt[3] = 24u; bt[4] = 64u; bt[5] = 192u;

        hdr->magic = BARE_GPU_FW_BUNDLE_MAGIC;
        hdr->version = BARE_GPU_FW_BUNDLE_VERSION;
        hdr->total_bytes = off2 + sz2;
        hdr->entry_count = 3u;
        ent[0].kind = BARE_GPU_FW_INTEL_GUC;     ent[0].offset = off0; ent[0].size = sz0;
        bare_gpu_fw_sha256(pak + off0, sz0, ent[0].sha256);
        ent[1].kind = BARE_GPU_FW_NV_BOOTER_LOAD; ent[1].offset = off1; ent[1].size = sz1;
        bare_gpu_fw_sha256(pak + off1, sz1, ent[1].sha256);
        ent[2].kind = BARE_GPU_FW_NV_BOOTLOADER; ent[2].offset = off2; ent[2].size = sz2;
        bare_gpu_fw_sha256(pak + off2, sz2, ent[2].sha256);

        /* Negative: tamper 1 bit in GuC payload -> SHA-256 MUST fail-closed (return 0)! */
        pak[off0 + 920u] ^= 1u;
        if (bare_gpu_driver_load_fw_bundle(pak, hdr->total_bytes) != 0u) return 545;
        pak[off0 + 920u] ^= 1u;

        /* P44b + P237a Multi-arch target_arch + manifest gating:
         * 1. Tag synthetic GuC as Xe-HPG only -> Xe-LP MUST reject it!
         * 2. P237a: Even when arch matches Xe-HPG (0x56a0 DG2), an unpinned synthetic GuC blob
         *    inside GPUFW.PAK MUST fail closed against PINNED_FW_MANIFEST_SHA256 (wildcard bypass blocked!). */
        ent[0].target_arch = BARE_GPU_INTEL_XE_HPG;
        reset_mock(0x0300u, 0x8086u, 0x9a49u); /* Intel Xe-LP (Tiger Lake) */
        g_mock.intel_guc_ready = false;
        bare_gpu_driver_set_fw_bundle((BareSpan){(uint64_t)(uintptr_t)pak, hdr->total_bytes});
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 5451;

        reset_mock_base(0x0300u, 0x8086u, 0x56a0u, false);
        g_mock.intel_guc_ready = false;
        bare_gpu_driver_set_fw_bundle((BareSpan){(uint64_t)(uintptr_t)pak, hdr->total_bytes});
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 5452;

        /* Positive Intel Xe-HPG cold-boot via direct register_fw (real GPUFW.PAK verified in verify_active_gpu_driver.py)! */
        reset_mock_base(0x0300u, 0x8086u, 0x56a0u, false);
        g_mock.intel_guc_ready = false;
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_INTEL_GUC, pak + off0, sz0)) return 5453;
        const BareGpuDriverCaps *xec = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!xec->hw_ring_armed || !xec->fw_verified || (g_mock.intel_guc_dma_ctrl & 1u) == 0u ||
            g_mock.intel_guc_vf_sw_flag[0] != 0xF0000000u || !g_mock.intel_guc_ctb_enabled ||
            !g_mock.intel_guc_ctx_enabled || g_mock.intel_guc_self_cfg_mask != 0x3Fu ||
            !g_mock.intel_guc_ads_verified) return 547;
        ent[0].target_arch = 0u;
        if (bare_gpu_driver_load_fw_bundle(pak, hdr->total_bytes) != 3u) return 546;

        /* P37 Negative: Intel Xe fails closed if GuC does NOT acknowledge REGISTER_CTB (0x4505) */
        reset_mock(0x0300u, 0x8086u, 0x56a0u);
        g_mock.intel_guc_reject_ctb = true;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 5470;

        /* P45/P230: Signed GM200..GV100 cold boot MUST fail-closed without ACR/LS blobs
         * (never bypass LS signature via direct unsigned FECS DMA!); unsigned Kepler/GM107 fuc cold-boots via full ctxctl. */
        bare_gpu_driver_set_fw_bundle((BareSpan){0u, 0u});
        reset_mock_base(0x0300u, 0x10deu, 0x13c0u, false); /* GM204 Maxwell2 signed LS */
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 5471;
        reset_mock_base(0x0300u, 0x10deu, 0x13c0u, false);
        static uint8_t fecs_bl[576], fecs_inst[2048], fecs_data[512], fecs_sig[76];
        fecs_inst[0] = 0xD0u; fecs_sig[0] = 0x60u;
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_BL, fecs_bl, sizeof(fecs_bl)) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_INST, fecs_inst, sizeof(fecs_inst)) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_DATA, fecs_data, sizeof(fecs_data)) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_SIG, fecs_sig, sizeof(fecs_sig)))
            return 5472;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_mock.nv_fecs_startcpu_count != 0u)
            return 5473; /* Signed Maxwell2 cold boot MUST fail-closed without ACR/GPCCS! */
        /* Kepler (1180) full gf100_gr_init_ctxctl_int cold boot */
        reset_mock(0x0300u, 0x10deu, 0x1180u);
        const BareGpuDriverCaps *kepc = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!kepc->hw_ring_armed || !kepc->fw_verified || g_mock.nv_fecs_dmatrf == 0u) return 5474;

        /* P36 Negative 1: NVIDIA Ada (LibOS3) cold-boot missing BARE_GPU_FW_NV_GSP MUST fail closed! */
        reset_mock_base(0x0300u, 0x10deu, 0x2684u, false);
        g_mock.nv_gsp_ready = false;
        if (bare_gpu_driver_load_fw_bundle(pak, hdr->total_bytes) != 3u) return 548;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 5480;

        /* P36 Negative 2: NVIDIA Turing cold-boot missing BARE_GPU_FW_NV_GSP MUST fail closed! */
        reset_mock_base(0x0300u, 0x10deu, 0x1f02u, false);
        g_mock.nv_gsp_ready = false;
        if (bare_gpu_driver_load_fw_bundle(pak, hdr->total_bytes) != 3u) return 5481;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 5482;

        /* P36 + P41 + P226 Positive: Turing (rev 1), Ada (rev 2 LibOS3), Blackwell (rev 2 LibOS3) cold-boot! */
        static const struct { uint16_t did; uint64_t want_rev; } gsp_gens[3] = {
            {0x1f02u, 1ull}, /* Turing TU106 LibOS2 */
            {0x2684u, 2ull}, /* Ada AD102 LibOS3 */
            {0x2b85u, 2ull}, /* Blackwell GB202 LibOS3 */
        };
        for (unsigned gi = 0u; gi < 3u; ++gi) {
            reset_mock_base(0x0300u, 0x10deu, gsp_gens[gi].did, false);
            g_mock.nv_gsp_ready = false;
            register_default_nv_gsp_fw();
            const BareGpuDriverCaps *nvc = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!nvc->hw_ring_armed || !nvc->fw_verified || (g_mock.nv_falcon_cpuctl & 2u) == 0u ||
                g_mock.nv_gsp_last_wpr_rev != gsp_gens[gi].want_rev || g_mock.nv_gsp_rpc_allocs != 7u) return 549;
            bare_gpu_driver_teardown();
            if (g_mock.nv_gsp_rpc_frees != 7u || !g_mock.nv_gsp_halted_on_teardown) return 5490;
        }

        /* P41 Negative & Positive: AMD RDNA 3 cold-boot (CP halted -> fail-closed without PSP/MES; armed with PSP_SOS + MES!) */
        reset_mock_base(0x0300u, 0x1002u, 0x744cu, false);
        g_mock.amd_cp_halted = true;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 5491;

        static uint8_t amd_mes_blob[320], amd_sos_blob[512];
        build_amd_psp_sos_ucode(amd_sos_blob, sizeof(amd_sos_blob), 13u);
        build_amd_mes_ucode(amd_mes_blob, sizeof(amd_mes_blob), 11u, 0x00001000ull, 0x5A000000u);
        reset_mock(0x0300u, 0x1002u, 0x744cu);
        g_mock.amd_cp_halted = true;
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PSP_SOS, amd_sos_blob, sizeof(amd_sos_blob)) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_MES, amd_mes_blob, sizeof(amd_mes_blob))) return 5492;
        const BareGpuDriverCaps *r3c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!r3c->hw_ring_armed || !r3c->fw_verified || (g_mock.amd_psp_c2pmsg64 & 0x80000000u) == 0u ||
            g_mock.amd_mes_cntl_writes == 0u) return 5493;
    }

    /* 14. P31 ASYMMETRIC 16-COLOR TEXTURE & NON-CONSTANT UV END-TO-END + FAIL-CLOSED LEGACY WRAPPER TEST:
     *   - Verifies bare_gpu_driver_encode_tri(..., textured=true) without WgpuTriangleTexture FAILS CLOSED (returns 0)!
     *   - Verifies bare_gpu_driver_encode_tri_textured(..., &tex) preserves real UV coordinates.
     *   - Renders an asymmetric 4x4 16-unique-color texture across Intel Gen9, AMD RDNA3, and NVIDIA Ada with:
     *       Pass A: Normal UV (0,0)-(1,0)-(0,1)
     *       Pass B: Flipped UV (1,1)-(0,1)-(1,0)
     *     Proves: (1) Pass A & Pass B each match CPU reference byte-for-byte; (2) corners (1,1), (10,1), (1,10)
     *     have 3 distinct texel colors (FAILS if UV are constant!); (3) Pass A != Pass B! */
    {
        static const struct { uint16_t v, d; } uv_gpus[3] = {
            {0x8086u, 0x1912u}, /* Intel Gen 9 */
            {0x1002u, 0x744cu}, /* AMD RDNA 3 */
            {0x10deu, 0x2684u}, /* NVIDIA Ada */
        };
        static const uint32_t asym_tex[16] = {
            0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0x00FFFF00u,
            0x00FF00FFu, 0x0000FFFFu, 0x00800000u, 0x00008000u,
            0x00000080u, 0x00808000u, 0x00800080u, 0x00008080u,
            0x00F0A020u, 0x0020F0A0u, 0x00A020F0u, 0x00E0E0E0u,
        };
        static uint8_t fb_passA[16u * 64u], fb_ref[16u * 64u];
        for (unsigned g = 0; g < 3u; ++g) {
            for (int flip = 0; flip < 2; ++flip) {
                WgpuTextureTriangleCommand tc; zero_mem(&tc, sizeof(tc));
                tc.triangle.color_offset = 0x200000u; tc.triangle.color_pitch = 64u;
                tc.triangle.width = 16u; tc.triangle.height = 16u; tc.triangle.pixel_bytes = 4u;
                tc.triangle.color = 0xFFFFFFFFu;
                tc.triangle.vertices[0].x = 0u;   tc.triangle.vertices[0].y = 0u;
                tc.triangle.vertices[1].x = 256u; tc.triangle.vertices[1].y = 0u;
                tc.triangle.vertices[2].x = 0u;   tc.triangle.vertices[2].y = 256u;
                tc.texture.offset = 0x280000u; tc.texture.width = 4u; tc.texture.height = 4u;
                tc.texture.pixel_bytes = 4u; tc.texture.pitch = 16u;
                if (flip == 0) {
                    tc.texture.vertices[0].u = 0u;               tc.texture.vertices[0].v = 0u;               tc.texture.vertices[0].q = 100u;
                    tc.texture.vertices[1].u = WGPU_TEXTURE_ONE; tc.texture.vertices[1].v = 0u;               tc.texture.vertices[1].q = 100u;
                    tc.texture.vertices[2].u = 0u;               tc.texture.vertices[2].v = WGPU_TEXTURE_ONE; tc.texture.vertices[2].q = 100u;
                } else {
                    tc.texture.vertices[0].u = WGPU_TEXTURE_ONE; tc.texture.vertices[0].v = WGPU_TEXTURE_ONE; tc.texture.vertices[0].q = 100u;
                    tc.texture.vertices[1].u = 0u;               tc.texture.vertices[1].v = WGPU_TEXTURE_ONE; tc.texture.vertices[1].q = 100u;
                    tc.texture.vertices[2].u = WGPU_TEXTURE_ONE; tc.texture.vertices[2].v = 0u;               tc.texture.vertices[2].q = 100u;
                }

                /* Independent CPU reference */
                reset_mock(0x0300u, 0x1234u, 0x1111u);
                WgpuBackend be_r;
                if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_r)) return 550;
                zero_mem(g_lfb + 0x200000u, sizeof(fb_ref));
                memcpy(g_lfb + 0x280000u, asym_tex, sizeof(asym_tex));
                be_r.texture_triangle(be_r.opaque, &tc);
                memcpy(fb_ref, g_lfb + 0x200000u, sizeof(fb_ref));

                /* Active production HW path */
                reset_mock(0x0300u, uv_gpus[g].v, uv_gpus[g].d);
                WgpuBackend be_h;
                if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_h)) return 551;
                if (flip == 0 && g == 0u) {
                    /* Negative: legacy textured=true wrapper WITHOUT WgpuTriangleTexture MUST return 0! */
                    uint32_t tmp_pkt[256]; BareGpuShaderKind sk = BARE_SHADER_FLAT_COLOR;
                    if (bare_gpu_driver_encode_tri(&tc.triangle, true, &sk, tmp_pkt, 256u) != 0u) return 552;
                    /* Positive: textured encoder WITH WgpuTriangleTexture MUST succeed! */
                    if (bare_gpu_driver_encode_tri_textured(&tc.triangle, &tc.texture, &sk, tmp_pkt, 256u) == 0u) return 553;
                }
                zero_mem(g_lfb + 0x200000u, sizeof(fb_ref));
                memcpy(g_lfb + 0x280000u, asym_tex, sizeof(asym_tex));
                be_h.texture_triangle(be_h.opaque, &tc);
                if (g_mock.exec_3d_count != 1u || g_mock.spec_rejects != 0u) return 554 + (int)g;
                for (size_t b = 0; b < sizeof(fb_ref); ++b) {
                    if (g_lfb[0x200000u + b] != fb_ref[b]) return 560 + (int)(g * 2u + (unsigned)flip);
                }
                const uint32_t c00 = *(uint32_t *)(g_lfb + 0x200000u + 1u * 64u + 1u * 4u);
                const uint32_t c10 = *(uint32_t *)(g_lfb + 0x200000u + 1u * 64u + 10u * 4u);
                const uint32_t c01 = *(uint32_t *)(g_lfb + 0x200000u + 10u * 64u + 1u * 4u);
                if (c00 == c10 || c00 == c01 || c10 == c01) return 570 + (int)g;
                if (flip == 0) {
                    memcpy(fb_passA, g_lfb + 0x200000u, sizeof(fb_passA));
                } else {
                    bool diff = false;
                    for (size_t b = 0; b < sizeof(fb_passA); ++b) {
                        if (g_lfb[0x200000u + b] != fb_passA[b]) { diff = true; break; }
                    }
                    if (!diff) return 575 + (int)g;
                }
            }
        }
    }

    /* 13. Emulated VirtIO-GPU VirGL & safe CPU fallbacks */
    reset_mock(0x0380u, 0x1af4u, 0x1050u);
    if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->backend != BARE_GPU_BACKEND_VIRGL) return 350;
    reset_mock(0x0300u, 0x1234u, 0x1111u);
    if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->uses_cpu_fallback) return 351;

    /* 15. P51 Hardware-spec ring/LRC/GPFIFO positive wraparound + negative rejection checks */
    {
        /* 15a. NVIDIA Ada GPFIFO pushbuffer wraparound (>1024 dwords across 25 draws -> 2-segment GPFIFO entries) */
        reset_mock(0x0300u, 0x10deu, 0x2684u);
        WgpuBackend be_nv;
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_nv)) return 580;
        WgpuTriangleCommand tri; zero_mem(&tri, sizeof(tri));
        tri.color_offset = 0x200000u; tri.color_pitch = 64u;
        tri.width = 16u; tri.height = 16u; tri.pixel_bytes = 4u; tri.color = 0xFF112233u;
        tri.vertices[0].x = 16u; tri.vertices[0].y = 16u;
        tri.vertices[1].x = 200u; tri.vertices[1].y = 16u;
        tri.vertices[2].x = 16u; tri.vertices[2].y = 200u;
        for (unsigned i = 0u; i < 25u; ++i) {
            be_nv.triangle(be_nv.opaque, &tri);
        }
        if (g_mock.exec_3d_count != 25u || g_mock.spec_rejects != 0u || g_mock.nv_gp_put <= 25u)
            return 581; /* Must emit >=26 GPFIFO entries due to at least one wraparound 2-segment split! */

        /* 15b. Negative: AMD RB_BUFSZ == 10 (8 KiB overread on 4 KiB ring) MUST be rejected! */
        reset_mock(0x0300u, 0x1002u, 0x744cu);
        WgpuBackend be_amd;
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_amd)) return 582;
        g_mock.amd_rb_cntl = 0x0000000Au; /* Deliberately corrupt RB_BUFSZ to 10 (8 KiB) */
        be_amd.triangle(be_amd.opaque, &tri);
        if (g_mock.spec_rejects == 0u || g_mock.exec_3d_count != 0u) return 583;

        /* 15c. Negative: Intel Gen 9 LRC with non-zero PPHWSP Page 0 MUST be rejected! */
        reset_mock(0x0300u, 0x8086u, 0x1912u);
        WgpuBackend be_i9;
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_i9)) return 584;
        uint32_t *pphwsp = (uint32_t *)hw_mmu_walk(24581ull * 4096ull);
        if (!pphwsp) return 585;
        pphwsp[0] = (0x22u << 23) | 7u; /* Deliberately inject old Page-0 LRI bug */
        be_i9.triangle(be_i9.opaque, &tri);
        if (g_mock.spec_rejects == 0u || g_mock.intel_elsp_valid_submits != 0u) return 586;

        /* 15d. Negative: NVIDIA GPFIFO pointing to raw pushbuffer (missing SYNC bit) MUST be rejected! */
        reset_mock(0x0300u, 0x10deu, 0x2684u);
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_nv)) return 587;
        g_mock.nv_gp_base = 24576u * 4096u; /* Deliberately point GP_BASE to raw ring_2d */
        be_nv.triangle(be_nv.opaque, &tri);
        if (g_mock.spec_rejects == 0u || g_mock.exec_3d_count != 0u) return 588;

        /* 16a. Negative (P53): NVIDIA MMU v2 PDE with IS_PTE=1 (bit 0 set) MUST fault! */
        reset_mock(0x0300u, 0x10deu, 0x2684u);
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_nv)) return 589;
        {
            const uint32_t *ramin = (const uint32_t *)bus_phys_to_host((uint64_t)(g_mock.nv_bar2_block & 0x0FFFFFFFu) << 12);
            uint64_t *pd = (uint64_t *)bus_phys_to_host(((uint64_t)ramin[0x204u / 4u] << 32) | (ramin[0x200u / 4u] & ~0xFFFu));
            if (!pd) return 590;
            pd[0] |= 1ull; /* Inject old IS_PTE=1 PDE bug */
            if (hw_mmu_walk(0ull) != NULL || g_mock.mmu_faults == 0u) return 591;
        }

        /* 16b. Negative (P53): NVIDIA MMU v1 (Fermi) PDE with DW0 populated instead of DW1 Small-PT MUST fault! */
        reset_mock(0x0300u, 0x10deu, 0x06c0u);
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_nv)) return 592;
        {
            const uint32_t *ramin = (const uint32_t *)bus_phys_to_host((uint64_t)(g_mock.nv_bar2_block & 0x0FFFFFFFu) << 12);
            uint64_t *pd = (uint64_t *)bus_phys_to_host(((uint64_t)ramin[0x204u / 4u] << 32) | (ramin[0x200u / 4u] & ~0xFFFu));
            if (!pd) return 593;
            pd[0] = (pd[0] >> 32) | 1ull; /* Inject old DW0 bug */
            if (hw_mmu_walk(0ull) != NULL || g_mock.mmu_faults == 0u) return 594;
        }

        /* 16c. Negative (P53/P233): AMD RDNA 3 GCVM0_PT_BASE holds 48-bit physical address | AMDGPU_PTE_VALID(0)
         * per Linux v6.14 amdgpu_gmc.c:133 & gfxhub_v3_0.c:124! Missing VALID or >48-bit addr MUST fault! */
        reset_mock(0x0300u, 0x1002u, 0x744cu);
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_amd)) return 595;
        if ((g_mock.amd_gcvm0_base_lo & 1u) == 0u || (g_mock.amd_gcvm0_base_hi >> 16) != 0u) return 596;
        g_mock.amd_gcvm0_base_lo &= ~1u; /* Clear AMDGPU_PTE_VALID -> MUST fault */
        if (hw_mmu_walk(0ull) != NULL || g_mock.mmu_faults == 0u) return 597;
        g_mock.amd_gcvm0_base_lo |= 1u;
        g_mock.amd_gcvm0_base_hi |= 0x00010000u; /* Out-of-range >48-bit phys -> MUST fault cleanly */
        if (hw_mmu_walk(0ull) != NULL) return 598;
    }

    /* 17. P56 End-to-end Voodoo2/Glide external framebuffer -> bare_gpu_driver_triangle() across Intel/AMD/NVIDIA */
    {
        static const struct { uint16_t v, d; } v2_gpus[3] = {
            {0x8086u, 0x1912u}, /* Intel Gen 9 */
            {0x1002u, 0x744cu}, /* AMD RDNA 3 */
            {0x10deu, 0x2684u}, /* NVIDIA Ada */
        };
        for (unsigned g = 0u; g < 3u; ++g) {
            reset_mock(0x0300u, v2_gpus[g].v, v2_gpus[g].d);
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 600 + (int)g;
            zero_mem(g_ext_voodoo_fb, sizeof(g_ext_voodoo_fb));
            /* Pre-fill external Z16 depth buffer at +0x8000 with 0xFFFF */
            uint16_t *zbuf = (uint16_t *)(g_ext_voodoo_fb + 0x8000u);
            for (unsigned i = 0u; i < 16u * 16u; ++i) zbuf[i] = 0xFFFFu;
            WgpuTriangleCommand v2tri; zero_mem(&v2tri, sizeof(v2tri));
            v2tri.color_offset = 0u; v2tri.color_pitch = 32u;
            v2tri.depth_offset = 0x8000u; v2tri.depth_pitch = 32u;
            v2tri.width = 16u; v2tri.height = 16u; v2tri.pixel_bytes = 2u;
            v2tri.flags = WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_LESS << WGPU_TRIANGLE_COMPARE_SHIFT);
            v2tri.color = 0xFFFF0000u; v2tri.color1 = 0xFF00FF00u; v2tri.color2 = 0xFF0000FFu;
            v2tri.vertices[0].x = 0u;   v2tri.vertices[0].y = 0u;   v2tri.vertices[0].z = 0x1000u;
            v2tri.vertices[1].x = 240u; v2tri.vertices[1].y = 0u;   v2tri.vertices[1].z = 0x4000u;
            v2tri.vertices[2].x = 0u;   v2tri.vertices[2].y = 240u; v2tri.vertices[2].z = 0x8000u;

            const uint32_t before_3d = g_mock.exec_3d_count;
            if (!bare_gpu_driver_triangle(g_ext_voodoo_fb, &v2tri, NULL)) return 610 + (int)g;
            if (g_mock.exec_3d_count != before_3d + 1u) return 615 + (int)g;
            if (g_mock.spec_rejects != 0u) return 618 + (int)g;
            /* Verify pixels & Z16 written to g_ext_voodoo_fb and ephemeral PTEs unmapped after return! */
            const uint16_t p0 = *(uint16_t *)(g_ext_voodoo_fb + 2u * 32u + 2u * 2u);
            const uint16_t p1 = *(uint16_t *)(g_ext_voodoo_fb + 2u * 32u + 8u * 2u);
            if (p0 == 0u || p1 == 0u || p0 == p1) return 620 + (int)g; /* Gouraud gradient must vary! */
            if (zbuf[2u * 16u + 2u] >= 0xFFFFu) return 625 + (int)g;   /* Z16 depth must be updated! */
            if (hw_mmu_walk((20480ull + 3072ull) * 4096ull) != NULL) return 630 + (int)g; /* Ephemeral PTE MUST be unmapped! */
            /* Negative: overlapping color/depth in external Voodoo2 FB MUST fail closed! */
            v2tri.depth_offset = 0u;
            if (bare_gpu_driver_triangle(g_ext_voodoo_fb, &v2tri, NULL)) return 635 + (int)g;
        }
    }

    /* 18. P57 Direct3D/WGPU backend capability accuracy, gpu_id, and fence-timeout reset signaling */
    {
        /* 18a. Native NVIDIA Ada: gpu_id == 0x10de2684, P59 native resident callbacks bound,
         *      direct scanout resident_present/release MUST stay NULL (VirGL-only),
         *      and fence timeout quarantine MUST increment be.resets() so pc/wgpu.c sets WGPU_STATUS_ERROR! */
        reset_mock(0x0300u, 0x10deu, 0x2684u);
        WgpuBackend be;
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 640;
        WgpuInfo info; zero_mem(&info, sizeof(info));
        if (!be.open(be.opaque, &info) || info.gpu_id != 0x10de2684u) return 641;
        if (be.resident_begin == NULL || be.resident_flat == NULL || be.resident_switch == NULL ||
            be.resident_fill == NULL || be.resident_draw == NULL || be.resident_end == NULL) return 642;
        if (be.resident_present != NULL || be.resident_release != NULL) return 642;
        if (!be.resets || be.resets(be.opaque) != 0u) return 643;
        g_mock.suppress_doorbell = true; /* Force fence timeout -> quarantine! */
        WgpuTriangleCommand t; zero_mem(&t, sizeof(t));
        t.color_offset = 0x200000u; t.color_pitch = 64u; t.width = 16u; t.height = 16u; t.pixel_bytes = 4u;
        t.color = 0xFF112233u;
        t.vertices[0].x = 0u; t.vertices[0].y = 0u;
        t.vertices[1].x = 128u; t.vertices[1].y = 0u;
        t.vertices[2].x = 0u; t.vertices[2].y = 128u;
        be.triangle(be.opaque, &t); /* Falls back safely to CPU after quarantine */
        if (be.resets(be.opaque) != 1u || !bare_gpu_driver_caps()->quarantined) return 644;

        /* 18b. Emulated VirtIO-GPU VirGL: gpu_id == 0x1af41050 and resident_begin MUST be non-NULL! */
        reset_mock(0x0380u, 0x1af4u, 0x1050u);
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 645;
        zero_mem(&info, sizeof(info));
        if (!be.open(be.opaque, &info) || info.gpu_id != 0x1af41050u) return 646;
        if (be.resident_begin == NULL || be.resident_draw == NULL || be.resident_end == NULL) return 647;

        /* 18c. CPU fallback (Bochs VGA 1234:1111): MUST NOT advertise resident callbacks! */
        reset_mock(0x0300u, 0x1234u, 0x1111u);
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 648;
        if (be.resident_begin != NULL || be.resident_flat != NULL || be.resident_end != NULL) return 649;
    }

    /* 19. P58 WGPU BLEND_MULTIPLY, dynamic ALPHA_REF (0x30 PASS vs 0xE0 REJECT), and AMD 0-based ZFUNC (ALWAYS vs NEVER) */
    {
        static const struct { uint16_t v, d; } p58_gpus[3] = {
            {0x8086u, 0x1912u}, /* Intel Gen 9 */
            {0x1002u, 0x744cu}, /* AMD RDNA 3 */
            {0x10deu, 0x2684u}, /* NVIDIA Ada */
        };
        static uint8_t ref_mul[16u * 64u];
        /* Independent CPU reference for BLEND_MULTIPLY (src=0x8080FF80 over dst=0x00FF8040) */
        reset_mock(0x0300u, 0x1234u, 0x1111u);
        WgpuBackend be_ref;
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_ref)) return 650;
        for (unsigned i = 0u; i < 16u * 16u; ++i) ((uint32_t *)(g_lfb + 0x200000u))[i] = 0x00FF8040u;
        WgpuTriangleCommand mtri; zero_mem(&mtri, sizeof(mtri));
        mtri.color_offset = 0x200000u; mtri.color_pitch = 64u;
        mtri.width = 16u; mtri.height = 16u; mtri.pixel_bytes = 4u;
        mtri.flags = WGPU_TRIANGLE_BLEND_MULTIPLY;
        mtri.color = 0x8080FF80u;
        mtri.vertices[0].x = 0u; mtri.vertices[0].y = 0u;
        mtri.vertices[1].x = 240u; mtri.vertices[1].y = 0u;
        mtri.vertices[2].x = 0u; mtri.vertices[2].y = 240u;
        be_ref.triangle(be_ref.opaque, &mtri);
        memcpy(ref_mul, g_lfb + 0x200000u, sizeof(ref_mul));

        for (unsigned g = 0u; g < 3u; ++g) {
            /* 19a. BLEND_MULTIPLY must match CPU reference byte-for-byte! */
            reset_mock(0x0300u, p58_gpus[g].v, p58_gpus[g].d);
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 651 + (int)g;
            for (unsigned i = 0u; i < 16u * 16u; ++i) ((uint32_t *)(g_lfb + 0x200000u))[i] = 0x00FF8040u;
            be.triangle(be.opaque, &mtri);
            if (g_mock.spec_rejects != 0u) return 654 + (int)g;
            for (size_t b = 0; b < sizeof(ref_mul); ++b) {
                if (g_lfb[0x200000u + b] != ref_mul[b]) return 657 + (int)g;
            }

            /* 19b. Dynamic ALPHA_REF: alpha=0x80 with GREATER + ref=0x30 MUST draw, ref=0xE0 MUST reject! */
            WgpuTriangleCommand atri = mtri;
            atri.color = 0x80FF2211u; atri.color1 = 0x80FF2211u; atri.color2 = 0x80FF2211u;
            atri.flags = WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_ALPHA_TEST |
                         (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | (0x30u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
            zero_mem(g_lfb + 0x200000u, sizeof(ref_mul));
            be.triangle(be.opaque, &atri);
            if (*(uint32_t *)(g_lfb + 0x200000u + 2u * 64u + 2u * 4u) == 0u) return 660 + (int)g;
            atri.flags = WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_ALPHA_TEST |
                         (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | (0xE0u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
            zero_mem(g_lfb + 0x200000u, sizeof(ref_mul));
            be.triangle(be.opaque, &atri);
            if (*(uint32_t *)(g_lfb + 0x200000u + 2u * 64u + 2u * 4u) != 0u) return 663 + (int)g;
        }

        /* 19c. AMD 0-based ZFUNC: WGPU_DEPTH_ALWAYS(8) MUST draw and WGPU_DEPTH_NEVER(1) MUST reject! */
        reset_mock(0x0300u, 0x1002u, 0x744cu);
        WgpuBackend be_amd;
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_amd)) return 666;
        zero_mem(g_lfb + 0x200000u, sizeof(ref_mul));
        zero_mem(g_lfb + 0x240000u, 16u * 32u); /* Z=0 everywhere */
        WgpuTriangleCommand ztri = mtri;
        ztri.depth_offset = 0x240000u; ztri.depth_pitch = 32u;
        ztri.vertices[0].z = 0x8000u; ztri.vertices[1].z = 0x8000u; ztri.vertices[2].z = 0x8000u;
        ztri.flags = WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_ALWAYS << WGPU_TRIANGLE_COMPARE_SHIFT);
        be_amd.triangle(be_amd.opaque, &ztri);
        if (*(uint32_t *)(g_lfb + 0x200000u + 2u * 64u + 2u * 4u) == 0u) return 667;
        zero_mem(g_lfb + 0x200000u, sizeof(ref_mul));
        ztri.flags = WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_NEVER << WGPU_TRIANGLE_COMPARE_SHIFT);
        be_amd.triangle(be_amd.opaque, &ztri);
        if (*(uint32_t *)(g_lfb + 0x200000u + 2u * 64u + 2u * 4u) != 0u) return 668;
    }

    /* 20. P59 Native Resident RGB565 Color Surfaces across Intel Gen 9, AMD RDNA 3, and NVIDIA Ada */
    {
        static const struct { uint16_t v, d; } p59_gpus[3] = {
            {0x8086u, 0x1912u}, /* Intel Gen 9 */
            {0x1002u, 0x744cu}, /* AMD RDNA 3 */
            {0x10deu, 0x2684u}, /* NVIDIA Ada */
        };
        const WgpuColorWindow win0 = { .color_offset = 0x200000u, .color_pitch = 32u, .x = 0u, .y = 0u, .width = 16u, .height = 16u };
        const WgpuColorWindow win1 = { .color_offset = 0x210000u, .color_pitch = 32u, .x = 0u, .y = 0u, .width = 16u, .height = 16u };
        for (unsigned g = 0u; g < 3u; ++g) {
            /* 20a. Full lifecycle: begin -> fill -> flat -> zero-area skip -> draw (tex) -> switch -> flat -> end */
            reset_mock(0x0300u, p59_gpus[g].v, p59_gpus[g].d);
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 670 + (int)g;
            const int base_allocs = g_live_allocs;
            uint16_t *w0 = (uint16_t *)(g_lfb + win0.color_offset);
            uint16_t *w1 = (uint16_t *)(g_lfb + win1.color_offset);
            for (unsigned i = 0u; i < 16u * 16u; ++i) { w0[i] = 0x1111u; w1[i] = 0x2222u; }
            /* Prepare 4x4 asymmetric RGB565 texture at 0x280000 */
            uint16_t *tex16 = (uint16_t *)(g_lfb + 0x280000u);
            for (unsigned y = 0u; y < 4u; ++y)
                for (unsigned x = 0u; x < 4u; ++x)
                    tex16[y * 4u + x] = (uint16_t)((x < 2u ? 0xF800u : 0x07E0u) | (y < 2u ? 0x001Fu : 0x0000u));

            if (!be.resident_begin(be.opaque, &win0)) return 673 + (int)g;
            /* Resident 2D fill at (0,0) */
            WgpuRectCommand rfill; zero_mem(&rfill, sizeof(rfill));
            rfill.op = WGPU_RECT_FILL; rfill.pixel_bytes = 2u; rfill.color = 0xF800u;
            rfill.width = 4u; rfill.height = 4u;
            rfill.dst.offset = win0.color_offset; rfill.dst.pitch = win0.color_pitch;
            if (!be.resident_fill(be.opaque, &rfill)) return 676 + (int)g;

            /* Degenerate (zero-area) triangle MUST be skipped cleanly without error */
            WgpuTriangleCommand degen; zero_mem(&degen, sizeof(degen));
            degen.color_offset = win0.color_offset; degen.color_pitch = win0.color_pitch;
            degen.width = win0.width; degen.height = win0.height; degen.pixel_bytes = 2u;
            degen.color = 0xFF00FF00u;
            degen.vertices[0].x = 16u; degen.vertices[0].y = 16u;
            degen.vertices[1].x = 16u; degen.vertices[1].y = 16u;
            degen.vertices[2].x = 64u; degen.vertices[2].y = 64u;
            if (!be.resident_flat(be.opaque, &degen)) return 679 + (int)g;

            /* Resident textured triangle into win0 */
            WgpuTextureTriangleCommand rtex; zero_mem(&rtex, sizeof(rtex));
            rtex.triangle.color_offset = win0.color_offset; rtex.triangle.color_pitch = win0.color_pitch;
            rtex.triangle.width = win0.width; rtex.triangle.height = win0.height; rtex.triangle.pixel_bytes = 2u;
            rtex.triangle.color = 0xFFFFFFFFu;
            rtex.triangle.vertices[0].x = 32u;  rtex.triangle.vertices[0].y = 32u;
            rtex.triangle.vertices[1].x = 224u; rtex.triangle.vertices[1].y = 32u;
            rtex.triangle.vertices[2].x = 32u;  rtex.triangle.vertices[2].y = 224u;
            rtex.texture.offset = 0x280000u; rtex.texture.pitch = 8u;
            rtex.texture.width = 4u; rtex.texture.height = 4u; rtex.texture.pixel_bytes = 2u;
            rtex.texture.vertices[0].u = 0;     rtex.texture.vertices[0].v = 0;     rtex.texture.vertices[0].q = 65535;
            rtex.texture.vertices[1].u = 65536; rtex.texture.vertices[1].v = 0;     rtex.texture.vertices[1].q = 65535;
            rtex.texture.vertices[2].u = 0;     rtex.texture.vertices[2].v = 65536; rtex.texture.vertices[2].q = 65535;
            if (!be.resident_draw(be.opaque, &rtex, 1u)) return 682 + (int)g;

            /* Guest LFB MUST remain completely untouched before resident_end()! */
            for (unsigned i = 0u; i < 16u * 16u; ++i) {
                if (w0[i] != 0x1111u) return 685 + (int)g;
            }

            /* Switch to disjoint win1 and draw flat triangle */
            if (!be.resident_switch(be.opaque, &win1)) return 688 + (int)g;
            WgpuTriangleCommand rflat; zero_mem(&rflat, sizeof(rflat));
            rflat.color_offset = win1.color_offset; rflat.color_pitch = win1.color_pitch;
            rflat.width = win1.width; rflat.height = win1.height; rflat.pixel_bytes = 2u;
            rflat.color = 0xFF0000FFu;
            rflat.vertices[0].x = 16u;  rflat.vertices[0].y = 16u;
            rflat.vertices[1].x = 224u; rflat.vertices[1].y = 16u;
            rflat.vertices[2].x = 16u;  rflat.vertices[2].y = 224u;
            if (!be.resident_flat(be.opaque, &rflat)) return 691 + (int)g;
            /* Negative 20c: triangle targeting wrong window MUST fail closed */
            rflat.color_offset = win0.color_offset;
            if (be.resident_flat(be.opaque, &rflat)) return 694 + (int)g;

            /* Guest LFB win1 MUST still be untouched before resident_end()! */
            for (unsigned i = 0u; i < 16u * 16u; ++i) {
                if (w1[i] != 0x2222u) return 697 + (int)g;
            }

            /* End residency -> commits BOTH win0 and win1 to guest LFB and unmaps resident PTEs! */
            if (!be.resident_end(be.opaque)) return 700 + (int)g;
            if (g_mock.spec_rejects != 0u) return 703 + (int)g;
            if (w0[0] != 0xF800u) return 706 + (int)g;
            if (w0[4u * 16u + 4u] == 0x1111u) return 709 + (int)g;
            if (w1[3u * 16u + 3u] == 0x2222u) return 712 + (int)g;
            if (hw_mmu_walk(25088ull * 4096ull) != NULL || hw_mmu_walk(27136ull * 4096ull) != NULL)
                return 715 + (int)g;
            if (g_live_allocs != base_allocs) return 717 + (int)g;

            /* Negative 20b: window > WGPU_TRIANGLE_MAX_DIMENSION (2049px) MUST fail closed */
            const WgpuColorWindow win_big = { .color_offset = 0u, .color_pitch = 4098u, .x = 0u, .y = 0u, .width = 2049u, .height = 16u };
            if (be.resident_begin(be.opaque, &win_big)) return 718 + (int)g;

            /* Negative 20d: fence-timeout quarantine during residency MUST NOT commit partial pixels to g_lfb! */
            for (unsigned i = 0u; i < 16u * 16u; ++i) w0[i] = 0x3333u;
            if (!be.resident_begin(be.opaque, &win0)) return 721 + (int)g;
            rflat.color_offset = win0.color_offset;
            if (!be.resident_flat(be.opaque, &rflat)) return 724 + (int)g;
            g_mock.suppress_doorbell = true;
            if (be.resident_flat(be.opaque, &rflat)) return 727 + (int)g; /* Must fail & quarantine */
            if (be.resets(be.opaque) == 0u || !bare_gpu_driver_caps()->quarantined) return 730 + (int)g;
            if (be.resident_end(be.opaque)) return 733 + (int)g; /* Must return false on failed residency! */
            for (unsigned i = 0u; i < 16u * 16u; ++i) {
                if (w0[i] != 0x3333u) return 736 + (int)g; /* ZERO partial pixels committed! */
            }
            if (hw_mmu_walk(25088ull * 4096ull) != NULL || g_live_allocs != base_allocs) return 739 + (int)g;

            /* Negative 20e: S3 suspend during residency drops/unmaps cleanly without committing! */
            reset_mock(0x0300u, p59_gpus[g].v, p59_gpus[g].d);
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 742 + (int)g;
            for (unsigned i = 0u; i < 16u * 16u; ++i) w0[i] = 0x4444u;
            if (!be.resident_begin(be.opaque, &win0)) return 745 + (int)g;
            if (!be.resident_flat(be.opaque, &rflat)) return 748 + (int)g;
            if (!bare_gpu_driver_s3_suspend()) return 751 + (int)g;
            if (hw_mmu_walk(25088ull * 4096ull) != NULL || g_live_allocs != 0) return 754 + (int)g;
            if (be.resident_end(be.opaque)) return 757 + (int)g; /* Must return false after S3 abort! */
            for (unsigned i = 0u; i < 16u * 16u; ++i) {
                if (w0[i] != 0x4444u) return 760 + (int)g; /* ZERO partial pixels committed! */
            }
        }
    }

    /* 21. P60 Native Resident Sub-Window + Z16 Depth + Boundary Reject + AMD 256B Alignment Fail-Closed */
    {
        static const struct { uint16_t v, d; } p60_gpus[3] = {
            {0x8086u, 0x1912u}, /* Intel Gen 9 */
            {0x1002u, 0x744cu}, /* AMD RDNA 3 */
            {0x10deu, 0x2684u}, /* NVIDIA Ada */
        };
        /* 21a. 256B-aligned sub-window (x=0, y=8, w=8, h=8 inside 16x16 desktop; depth_sub_off=0x240100) */
        const WgpuColorWindow sub = { .color_offset = 0x200000u, .color_pitch = 32u, .x = 0u, .y = 8u, .width = 8u, .height = 8u };
        WgpuTriangleCommand stri; zero_mem(&stri, sizeof(stri));
        stri.color_offset = 0x200000u; stri.color_pitch = 32u;
        stri.depth_offset = 0x240000u; stri.depth_pitch = 32u;
        stri.width = 16u; stri.height = 16u; stri.pixel_bytes = 2u;
        stri.flags = WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_LESS << WGPU_TRIANGLE_COMPARE_SHIFT);
        stri.color = 0xFF00FF00u;
        stri.vertices[0].x = 0u;       stri.vertices[0].y = 8u * 16u;  stri.vertices[0].z = 0x2000u;
        stri.vertices[1].x = 8u * 16u; stri.vertices[1].y = 8u * 16u;  stri.vertices[1].z = 0x2000u;
        stri.vertices[2].x = 0u;       stri.vertices[2].y = 16u * 16u; stri.vertices[2].z = 0x2000u;

        /* Independent CPU reference on full 16x16 desktop */
        static uint16_t ref_sub[16u * 16u];
        reset_mock(0x0300u, 0x1234u, 0x1111u);
        WgpuBackend be_ref;
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_ref)) return 765;
        uint16_t *fb16 = (uint16_t *)(g_lfb + 0x200000u);
        uint16_t *zb16 = (uint16_t *)(g_lfb + 0x240000u);
        for (unsigned i = 0u; i < 256u; ++i) { fb16[i] = 0x5555u; zb16[i] = 0xFFFFu; }
        be_ref.triangle(be_ref.opaque, &stri);
        memcpy(ref_sub, fb16, sizeof(ref_sub));

        for (unsigned g = 0u; g < 3u; ++g) {
            reset_mock(0x0300u, p60_gpus[g].v, p60_gpus[g].d);
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 766 + (int)g;
            for (unsigned i = 0u; i < 256u; ++i) { fb16[i] = 0x5555u; zb16[i] = 0xFFFFu; }
            if (!be.resident_begin(be.opaque, &sub)) return 769 + (int)g;
            if (!be.resident_flat(be.opaque, &stri)) return 772 + (int)g;
            /* Negative: triangle extending outside sub-window (y=1 < 8) MUST fail closed! */
            WgpuTriangleCommand oob = stri;
            oob.vertices[0].y = 16u;
            if (be.resident_flat(be.opaque, &oob)) return 775 + (int)g;
            if (!be.resident_end(be.opaque)) return 778 + (int)g;
            /* Verify byte-exact match against CPU reference (inside sub-window drawn, outside 100% untouched!) */
            for (unsigned i = 0u; i < 256u; ++i) {
                if (fb16[i] != ref_sub[i]) return 781 + (int)g;
            }
            if (zb16[9u * 16u + 1u] != 0x2000u || zb16[0] != 0xFFFFu) return 784 + (int)g;
        }

        /* 21b. P64 AMD 256B-aligned staging for sub-window (x=4, y=4 -> depth_sub_off=0x240088):
         *      Now succeeds on AMD RDNA 3 via 4 KiB-aligned staging with byte-exact Z16 & zero surrounding corruption! */
        const WgpuColorWindow sub_unaligned = { .color_offset = 0x200000u, .color_pitch = 32u, .x = 4u, .y = 4u, .width = 8u, .height = 8u };
        WgpuTriangleCommand utri = stri;
        utri.vertices[0].x = 4u * 16u;  utri.vertices[0].y = 4u * 16u;
        utri.vertices[1].x = 12u * 16u; utri.vertices[1].y = 4u * 16u;
        utri.vertices[2].x = 4u * 16u;  utri.vertices[2].y = 12u * 16u;
        reset_mock(0x0300u, 0x1002u, 0x744cu); /* AMD RDNA 3 */
        WgpuBackend be_amd_u;
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_amd_u)) return 787;
        for (unsigned i = 0u; i < 256u; ++i) { fb16[i] = 0x5555u; zb16[i] = 0xFFFFu; }
        if (!be_amd_u.resident_begin(be_amd_u.opaque, &sub_unaligned)) return 788;
        if (!be_amd_u.resident_flat(be_amd_u.opaque, &utri)) return 789;
        if (!be_amd_u.resident_end(be_amd_u.opaque)) return 790;
        if (g_mock.exec_3d_count != 1u || g_mock.spec_rejects != 0u) return 791;
        if (zb16[5u * 16u + 5u] != 0x2000u || zb16[0] != 0xFFFFu || zb16[4u * 16u + 3u] != 0xFFFFu) return 792;
        if (hw_mmu_walk(33280ull * 4096ull) != NULL || g_live_allocs != 0) return 793;
    }

    /* 22. P62 Large Native Resident Surfaces (>1 MiB: 1024x768 = 1.5 MiB, 3-Window LRU Switch,
     *     Max Boundary 2048x2048 = 8 MiB, OOM Fail-Closed & Zero-Leak Verification) */
    {
        static const struct { uint16_t v, d; } p62_gpus[3] = {
            {0x8086u, 0x1912u}, /* Intel Gen 9 */
            {0x1002u, 0x744cu}, /* AMD RDNA 3 */
            {0x10deu, 0x2684u}, /* NVIDIA Ada */
        };
        const WgpuColorWindow winA = { .color_offset = 0x000000u, .color_pitch = 2048u, .x = 0u, .y = 0u, .width = 1024u, .height = 768u };
        const WgpuColorWindow winB = { .color_offset = 0x200000u, .color_pitch = 2048u, .x = 0u, .y = 0u, .width = 1024u, .height = 768u };
        const WgpuColorWindow winC = { .color_offset = 0x400000u, .color_pitch = 1024u, .x = 0u, .y = 0u, .width = 512u,  .height = 512u };
        const WgpuColorWindow winMax = { .color_offset = 0x000000u, .color_pitch = 4096u, .x = 0u, .y = 0u, .width = 2048u, .height = 2048u };

        for (unsigned g = 0u; g < 3u; ++g) {
            /* 22a. Two 1024x768 (1.5 MiB > 1 MiB) windows + 3rd window LRU eviction! */
            reset_mock(0x0300u, p62_gpus[g].v, p62_gpus[g].d);
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 800 + (int)g;
            const int base_allocs = g_live_allocs;
            uint16_t *pA = (uint16_t *)(g_lfb + winA.color_offset);
            uint16_t *pB = (uint16_t *)(g_lfb + winB.color_offset);
            uint16_t *pC = (uint16_t *)(g_lfb + winC.color_offset);
            pA[700u * 1024u + 900u] = 0x1111u; /* Far beyond 1 MiB (offset ~1.43 MiB)! */
            pB[700u * 1024u + 900u] = 0x2222u;
            pC[100u * 512u + 100u]  = 0x3333u;

            if (!be.resident_begin(be.opaque, &winA)) return 803 + (int)g;
            if (g_live_allocs != base_allocs + 1) return 806 + (int)g;
            WgpuTriangleCommand tA; zero_mem(&tA, sizeof(tA));
            tA.color_offset = winA.color_offset; tA.color_pitch = winA.color_pitch;
            tA.width = winA.width; tA.height = winA.height; tA.pixel_bytes = 2u; tA.color = 0xFFFF0000u;
            tA.vertices[0].x = 890u * 16u; tA.vertices[0].y = 690u * 16u;
            tA.vertices[1].x = 950u * 16u; tA.vertices[1].y = 690u * 16u;
            tA.vertices[2].x = 890u * 16u; tA.vertices[2].y = 750u * 16u;
            if (!be.resident_flat(be.opaque, &tA)) return 809 + (int)g;
            if (pA[700u * 1024u + 900u] != 0x1111u) return 812 + (int)g; /* Untouched before commit! */

            if (!be.resident_switch(be.opaque, &winB)) return 815 + (int)g;
            if (g_live_allocs != base_allocs + 2) return 818 + (int)g;
            WgpuTriangleCommand tB = tA; tB.color_offset = winB.color_offset; tB.color = 0xFF00FF00u;
            if (!be.resident_flat(be.opaque, &tB)) return 821 + (int)g;
            if (pB[700u * 1024u + 900u] != 0x2222u) return 824 + (int)g;

            /* Switch to 3rd window winC -> evicts & commits parked winA, keeps winB live! */
            if (!be.resident_switch(be.opaque, &winC)) return 827 + (int)g;
            if (g_live_allocs != base_allocs + 2) return 830 + (int)g;
            if (pA[700u * 1024u + 900u] == 0x1111u) return 833 + (int)g; /* Evicted winA committed! */
            WgpuTriangleCommand tC; zero_mem(&tC, sizeof(tC));
            tC.color_offset = winC.color_offset; tC.color_pitch = winC.color_pitch;
            tC.width = winC.width; tC.height = winC.height; tC.pixel_bytes = 2u; tC.color = 0xFF0000FFu;
            tC.vertices[0].x = 90u * 16u;  tC.vertices[0].y = 90u * 16u;
            tC.vertices[1].x = 140u * 16u; tC.vertices[1].y = 90u * 16u;
            tC.vertices[2].x = 90u * 16u;  tC.vertices[2].y = 140u * 16u;
            if (!be.resident_flat(be.opaque, &tC)) return 836 + (int)g;

            if (!be.resident_end(be.opaque)) return 839 + (int)g;
            if (pB[700u * 1024u + 900u] == 0x2222u || pC[100u * 512u + 100u] == 0x3333u) return 842 + (int)g;
            if (g_live_allocs != base_allocs || hw_mmu_walk(25088ull * 4096ull) != NULL || hw_mmu_walk(27136ull * 4096ull) != NULL)
                return 845 + (int)g;

            /* 22b. Exact WGPU max boundary: 2048x2048 RGB565 = 8 MiB (2048 pages)! */
            uint16_t *pMax = (uint16_t *)g_lfb;
            pMax[2000u * 2048u + 2000u] = 0x4444u; /* Near end of 8 MiB surface (~7.81 MiB) */
            if (!be.resident_begin(be.opaque, &winMax)) return 848 + (int)g;
            WgpuTriangleCommand tMax; zero_mem(&tMax, sizeof(tMax));
            tMax.color_offset = 0u; tMax.color_pitch = 4096u;
            tMax.width = 2048u; tMax.height = 2048u; tMax.pixel_bytes = 2u; tMax.color = 0xFFFFFFFFu;
            tMax.vertices[0].x = 1990u * 16u; tMax.vertices[0].y = 1990u * 16u;
            tMax.vertices[1].x = 2040u * 16u; tMax.vertices[1].y = 1990u * 16u;
            tMax.vertices[2].x = 1990u * 16u; tMax.vertices[2].y = 2040u * 16u;
            if (!be.resident_flat(be.opaque, &tMax)) return 851 + (int)g;
            if (!be.resident_end(be.opaque)) return 854 + (int)g;
            if (pMax[2000u * 2048u + 2000u] == 0x4444u) return 857 + (int)g;
            if (g_live_allocs != base_allocs || hw_mmu_walk((25088ull + 2047ull) * 4096ull) != NULL) return 860 + (int)g;

            /* 22c. Negative OOM fail-closed: malloc() returns NULL -> resident_begin() fails cleanly with 0 leaks! */
            g_fail_malloc = true;
            if (be.resident_begin(be.opaque, &winA)) { g_fail_malloc = false; return 863 + (int)g; }
            g_fail_malloc = false;
            if (g_live_allocs != base_allocs || hw_mmu_walk(25088ull * 4096ull) != NULL) return 866 + (int)g;
        }
    }

    /* 23. P63 End-to-End Guest PCI MMIO (pc/wgpu.c -> native/render.c -> native/render_universal.c)
     *     Verifies WGPU_REG_FEATURES, WGPU_REG_GPU_ID, WGPU_REG_SUBMIT (1024x768 RESIDENT_BEGIN/FLAT/
     *     DISJOINT_FILL/SWITCH/END), virgl-only PRESENT reject, and quarantine -> WGPU_STATUS_ERROR! */
    {
        static const struct { uint16_t v, d; } p63_gpus[3] = {
            {0x8086u, 0x1912u}, /* Intel Gen 9 */
            {0x1002u, 0x744cu}, /* AMD RDNA 3 */
            {0x10deu, 0x2684u}, /* NVIDIA Ada */
        };
        const WgpuColorWindow winA = { .color_offset = 0x000000u, .color_pitch = 2048u, .x = 0u, .y = 0u, .width = 1024u, .height = 768u };
        const WgpuColorWindow winB = { .color_offset = 0x200000u, .color_pitch = 2048u, .x = 0u, .y = 0u, .width = 1024u, .height = 768u };
        const uint32_t expect_res_feats =
            WGPU_FEATURE_RESIDENT_COLOR | WGPU_FEATURE_RESIDENT_FLAT |
            WGPU_FEATURE_RESIDENT_FILL  | WGPU_FEATURE_RESIDENT_DISJOINT_FILL |
            WGPU_FEATURE_RESIDENT_SWITCH;

        /* 23a. CPU fallback via pc/wgpu.c MUST NOT advertise any resident feature bit */
        reset_mock(0x0300u, 0x1234u, 0x1111u);
        WgpuBackend be_cpu;
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_cpu)) return 870;
        WgpuState *ws_cpu = wgpu_init(NULL, &be_cpu);
        if (!ws_cpu || wgpu_reg_read(ws_cpu, WGPU_REG_MAGIC) != WGPU_MAGIC) return 871;
        if ((wgpu_reg_read(ws_cpu, WGPU_REG_FEATURES) & (expect_res_feats | WGPU_FEATURE_RESIDENT_PRESENT)) != 0u)
            return 872;

        /* CPU-owned aperture plus separate renderer scratch. No device
         * ownership of guest pages, synchronous validation, deferred pixels. */
        WgpuBackend staged = be_cpu;
        uint32_t vram_generation = 0;
        staged.vram_writes = &vram_generation;
        staged.stage_color_copy = bare_gen8_window_begin;
        staged.stage_stable_samplers = bare_gen8_window_stable;
        staged.resident_draw = bare_gen8_window_draw;
        staged.resident_fill = bare_gen8_window_fill;
        staged.resident_disjoint_fill = be_cpu.rectangle;
        staged.resident_flat = bare_gen8_window_flat;
        staged.resident_end = bare_gen8_window_end;
        WgpuState *sw = wgpu_init(NULL, &staged);
        const uint32_t flags = WGPU_FEATURE_SYNC_SUBMIT | WGPU_FEATURE_RESIDENT_COLOR |
                               WGPU_FEATURE_RESIDENT_FLAT_BATCH | WGPU_FEATURE_RESIDENT_FILL |
                               WGPU_FEATURE_RESIDENT_DISJOINT_FILL;
        if (!sw || (wgpu_reg_read(sw, WGPU_REG_FEATURES) & flags) != flags ||
            !(wgpu_reg_read(sw, WGPU_REG_FEATURES) & WGPU_FEATURE_STABLE_SAMPLERS)) return 14301;
        uint32_t size = 0;
        uint8_t *buf = wgpu_aperture(sw, &size);
        if (!buf || size < 1024) return 14302;
        uint32_t sd[4] = {256, sizeof(winA), 10, WGPU_FLAG_RESIDENT_BEGIN};
        memcpy(buf + 256, &winA, sizeof(winA));
        memcpy(buf + 16, sd, sizeof(sd));
        wgpu_reg_write(sw, WGPU_REG_SYNC_SUBMIT, 16);
        if (*(uint32_t*)buf != 10 || *(uint32_t*)(buf+16) != WGPU_SYNC_RESULT_TAG) return 14303;
        WgpuTextureTriangleCommand pair[2];
        zero_mem(pair,sizeof(pair));
        pair[0].triangle.width=1024;
        pair[0].triangle.height=768;
        pair[0].triangle.pixel_bytes=2;
        pair[0].triangle.color_pitch=2048;
        pair[0].triangle.vertices[1].x=16;
        pair[0].triangle.vertices[2].y=16;
        pair[1]=pair[0];
        pair[1].texture.offset=4;
        sd[1]=sizeof(pair); sd[2]=11; sd[3]=WGPU_FLAG_RESIDENT_FLAT_BATCH;
        memcpy(buf+256,pair,sizeof(pair));
        memcpy(buf+16,sd,sizeof(sd));
        wgpu_reg_write(sw,WGPU_REG_SYNC_SUBMIT,16);
        if (*(uint32_t*)buf != 10 || staged_packets ||
            *(uint32_t*)(buf+16) != (WGPU_SYNC_RESULT_TAG | WGPU_SUBMIT_BAD_DESCRIPTOR)) return 14304;
        pair[1].texture.offset=0;
        memcpy(buf+256,pair,sizeof(pair));
        memcpy(buf+16,sd,sizeof(sd));
        wgpu_reg_write(sw,WGPU_REG_SYNC_SUBMIT,16);
        if (*(uint32_t*)buf != 10 || staged_packets != 2 ||
            *(uint32_t*)(buf+16) != WGPU_SYNC_RESULT_TAG) return 14305;
        WgpuRectCommand outside = { .op=WGPU_RECT_FILL, .pixel_bytes=2,
            .width=2, .height=1, .dst={.offset=0x400000, .pitch=4}, .color=0x821f };
        sd[1]=sizeof(outside); sd[2]=12; sd[3]=WGPU_FLAG_RESIDENT_FILL;
        memcpy(buf+256,&outside,sizeof(outside));
        memcpy(buf+16,sd,sizeof(sd));
        wgpu_reg_write(sw,WGPU_REG_SYNC_SUBMIT,16);
        if (*(uint32_t*)buf != 10 || *(uint32_t*)(buf+16) != WGPU_SYNC_RESULT_TAG ||
            *(uint32_t*)(g_lfb+0x400000) != 0x821f821fu) return 14307;
        sd[0]=sd[1]=0; sd[2]=13; sd[3]=WGPU_FLAG_RESIDENT_END;
        memcpy(buf+16,sd,sizeof(sd));
        wgpu_reg_write(sw,WGPU_REG_SYNC_SUBMIT,16);
        if (*(uint32_t*)buf != 13 || *(uint32_t*)(buf+16) != WGPU_SYNC_RESULT_TAG) return 14306;
        if (stable_starts) return 14308;
        sd[0]=256; sd[1]=sizeof(winA); sd[2]=14; sd[3]=WGPU_FLAG_BEGIN_STABLE_SAMPLERS;
        memcpy(buf+256,&winA,sizeof(winA));
        memcpy(buf+16,sd,sizeof(sd));
        wgpu_reg_write(sw,WGPU_REG_SYNC_SUBMIT,16);
        if (stable_starts!=1 || *(uint32_t*)buf!=14) return 14309;
        sd[0]=sd[1]=0; sd[2]=15; sd[3]=WGPU_FLAG_RESIDENT_END;
        memcpy(buf+16,sd,sizeof(sd));
        wgpu_reg_write(sw,WGPU_REG_SYNC_SUBMIT,16);
        if (*(uint32_t*)buf!=15) return 14310;
        /* Disjoint fill and both ENDs publish. A rejected packet and
         * a deferred draw must not advance the VGA generation. */
        if (vram_generation != 3) return 14311;
        sd[0]=256; sd[1]=sizeof(pair); sd[2]=16; sd[3]=WGPU_FLAG_FLAT_BATCH;
        pair[1].texture.offset=4;
        memcpy(buf+256,pair,sizeof(pair));
        memcpy(buf+16,sd,sizeof(sd));
        wgpu_reg_write(sw,WGPU_REG_SYNC_SUBMIT,16);
        if (vram_generation != 3 || *(uint32_t*)buf != 15) return 14312;
        pair[1].texture.offset=0;
        memcpy(buf+256,pair,sizeof(pair));
        memcpy(buf+16,sd,sizeof(sd));
        wgpu_reg_write(sw,WGPU_REG_SYNC_SUBMIT,16);
        if (vram_generation != 4 || *(uint32_t*)buf != 16) return 14313;

        for (unsigned g = 0u; g < 3u; ++g) {
            reset_mock(0x0300u, p63_gpus[g].v, p63_gpus[g].d);
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 873 + (int)g;
            const int base_allocs = g_live_allocs;
            WgpuState *ws = wgpu_init(NULL, &be);
            if (!ws) return 876 + (int)g;
            uint32_t ap_size = 0u;
            uint8_t *ap = wgpu_aperture(ws, &ap_size);
            if (!ap || ap_size < (1u << 20)) return 879 + (int)g;
            if (wgpu_reg_read(ws, WGPU_REG_GPU_ID) != (((uint32_t)p63_gpus[g].v << 16) | p63_gpus[g].d))
                return 882 + (int)g;
            const uint32_t feats = wgpu_reg_read(ws, WGPU_REG_FEATURES);
            if ((feats & expect_res_feats) != expect_res_feats) return 885 + (int)g;
            if ((feats & WGPU_FEATURE_RESIDENT_PRESENT) != 0u) return 888 + (int)g;

            wgpu_reg_write(ws, WGPU_REG_FENCE_OFFSET, 0u);
            uint16_t *pA = (uint16_t *)(g_lfb + winA.color_offset);
            uint16_t *pB = (uint16_t *)(g_lfb + winB.color_offset);
            uint16_t *pD = (uint16_t *)(g_lfb + 0x400000u);
            pA[700u * 1024u + 900u] = 0x1111u;
            pB[700u * 1024u + 900u] = 0x2222u;
            pD[0] = 0x3333u;

            /* Helper layout in aperture: fence at +0, submit desc at +16, payload at +256 */
            uint32_t desc[4];
            /* RESIDENT_BEGIN winA (1024x768 = 1.5 MiB) */
            memcpy(ap + 256u, &winA, sizeof(winA));
            desc[0] = 256u; desc[1] = sizeof(winA); desc[2] = 1u; desc[3] = WGPU_FLAG_RESIDENT_BEGIN;
            memcpy(ap + 16u, desc, sizeof(desc));
            wgpu_reg_write(ws, WGPU_REG_SUBMIT, 16u);
            if (wgpu_reg_read(ws, WGPU_REG_SUBMIT) != WGPU_SUBMIT_OK || wgpu_reg_read(ws, WGPU_REG_COMPLETED) != 1u)
                return 891 + (int)g;

            /* RESIDENT_FLAT into winA (past 1 MiB at y=700, x=900) */
            WgpuTriangleCommand tA; zero_mem(&tA, sizeof(tA));
            tA.color_offset = winA.color_offset; tA.color_pitch = winA.color_pitch;
            tA.width = winA.width; tA.height = winA.height; tA.pixel_bytes = 2u; tA.color = 0xF800u;
            tA.vertices[0].x = 890u * 16u; tA.vertices[0].y = 690u * 16u;
            tA.vertices[1].x = 950u * 16u; tA.vertices[1].y = 690u * 16u;
            tA.vertices[2].x = 890u * 16u; tA.vertices[2].y = 750u * 16u;
            memcpy(ap + 256u, &tA, sizeof(tA));
            desc[0] = 256u; desc[1] = sizeof(tA); desc[2] = 2u; desc[3] = WGPU_FLAG_RESIDENT_FLAT;
            memcpy(ap + 16u, desc, sizeof(desc));
            wgpu_reg_write(ws, WGPU_REG_SUBMIT, 16u);
            if (wgpu_reg_read(ws, WGPU_REG_SUBMIT) != WGPU_SUBMIT_OK || pA[700u * 1024u + 900u] != 0x1111u)
                return 894 + (int)g;

            /* RESIDENT_FILL on disjoint surface (0x400000) -> routed to resident_disjoint_fill without ending residency! */
            WgpuRectCommand df; zero_mem(&df, sizeof(df));
            df.op = WGPU_RECT_FILL; df.pixel_bytes = 2u; df.width = 4u; df.height = 4u; df.color = 0x07E0u;
            df.dst.offset = 0x400000u; df.dst.pitch = 32u;
            memcpy(ap + 256u, &df, sizeof(df));
            desc[0] = 256u; desc[1] = sizeof(df); desc[2] = 3u; desc[3] = WGPU_FLAG_RESIDENT_FILL;
            memcpy(ap + 16u, desc, sizeof(desc));
            wgpu_reg_write(ws, WGPU_REG_SUBMIT, 16u);
            if (wgpu_reg_read(ws, WGPU_REG_SUBMIT) != WGPU_SUBMIT_OK || pD[0] != 0x07E0u)
                return 897 + (int)g;

            /* RESIDENT_SWITCH to winB + RESIDENT_FLAT */
            memcpy(ap + 256u, &winB, sizeof(winB));
            desc[0] = 256u; desc[1] = sizeof(winB); desc[2] = 4u; desc[3] = WGPU_FLAG_RESIDENT_SWITCH;
            memcpy(ap + 16u, desc, sizeof(desc));
            wgpu_reg_write(ws, WGPU_REG_SUBMIT, 16u);
            if (wgpu_reg_read(ws, WGPU_REG_SUBMIT) != WGPU_SUBMIT_OK) return 900 + (int)g;
            WgpuTriangleCommand tB = tA; tB.color_offset = winB.color_offset; tB.color = 0x001Fu;
            memcpy(ap + 256u, &tB, sizeof(tB));
            desc[0] = 256u; desc[1] = sizeof(tB); desc[2] = 5u; desc[3] = WGPU_FLAG_RESIDENT_FLAT;
            memcpy(ap + 16u, desc, sizeof(desc));
            wgpu_reg_write(ws, WGPU_REG_SUBMIT, 16u);
            if (wgpu_reg_read(ws, WGPU_REG_SUBMIT) != WGPU_SUBMIT_OK) return 903 + (int)g;

            /* Negative: RESIDENT_PRESENT on native GPU MUST return WGPU_SUBMIT_NO_ENGINE (VirGL-only) */
            desc[0] = 0u; desc[1] = 0u; desc[2] = 6u; desc[3] = WGPU_FLAG_RESIDENT_PRESENT;
            memcpy(ap + 16u, desc, sizeof(desc));
            wgpu_reg_write(ws, WGPU_REG_SUBMIT, 16u);
            if (wgpu_reg_read(ws, WGPU_REG_SUBMIT) != WGPU_SUBMIT_NO_ENGINE) return 906 + (int)g;

            /* RESIDENT_END -> commits both 1024x768 windows and advances guest fence to 7! */
            desc[0] = 0u; desc[1] = 0u; desc[2] = 7u; desc[3] = WGPU_FLAG_RESIDENT_END;
            memcpy(ap + 16u, desc, sizeof(desc));
            wgpu_reg_write(ws, WGPU_REG_SUBMIT, 16u);
            if (wgpu_reg_read(ws, WGPU_REG_SUBMIT) != WGPU_SUBMIT_OK || wgpu_reg_read(ws, WGPU_REG_COMPLETED) != 7u)
                return 909 + (int)g;
            if (pA[700u * 1024u + 900u] == 0x1111u || pB[700u * 1024u + 900u] == 0x2222u ||
                g_live_allocs != base_allocs)
                return 912 + (int)g;

            /* Negative quarantine via pc/wgpu.c -> WGPU_STATUS_ERROR, fence NOT advanced, ZERO partial commit! */
            pA[700u * 1024u + 900u] = 0x5555u;
            memcpy(ap + 256u, &winA, sizeof(winA));
            desc[0] = 256u; desc[1] = sizeof(winA); desc[2] = 8u; desc[3] = WGPU_FLAG_RESIDENT_BEGIN;
            memcpy(ap + 16u, desc, sizeof(desc));
            wgpu_reg_write(ws, WGPU_REG_SUBMIT, 16u);
            if (wgpu_reg_read(ws, WGPU_REG_SUBMIT) != WGPU_SUBMIT_OK) return 915 + (int)g;
            g_mock.suppress_doorbell = true;
            memcpy(ap + 256u, &tA, sizeof(tA));
            desc[0] = 256u; desc[1] = sizeof(tA); desc[2] = 9u; desc[3] = WGPU_FLAG_RESIDENT_FLAT;
            memcpy(ap + 16u, desc, sizeof(desc));
            wgpu_reg_write(ws, WGPU_REG_SUBMIT, 16u);
            if (wgpu_reg_read(ws, WGPU_REG_SUBMIT) == WGPU_SUBMIT_OK) return 918 + (int)g;
            desc[0] = 0u; desc[1] = 0u; desc[2] = 10u; desc[3] = WGPU_FLAG_RESIDENT_END;
            memcpy(ap + 16u, desc, sizeof(desc));
            wgpu_reg_write(ws, WGPU_REG_SUBMIT, 16u);
            if (wgpu_reg_read(ws, WGPU_REG_SUBMIT) != WGPU_SUBMIT_NO_ENGINE) return 921 + (int)g;
            if (wgpu_reg_read(ws, WGPU_REG_COMPLETED) != 8u) return 924 + (int)g; /* Fence NOT advanced to 10! */
            if ((wgpu_reg_read(ws, WGPU_REG_STATUS) & WGPU_STATUS_ERROR) == 0u) return 927 + (int)g;
            if (pA[700u * 1024u + 900u] != 0x5555u || g_live_allocs != base_allocs) return 930 + (int)g;
        }
    }

    /* 24. P64 AMD Sub-256B Aligned Staging for Color + Depth + Texture (TeraScale 2, Polaris, RDNA 3)
     *     + Canary Protection + Direct Encoder Guard + Quarantine Rollback + OOM Fallback */
    {
        static const uint16_t amd_dids[3] = { 0x6898u, 0x67dfu, 0x744cu }; /* TeraScale 2, Polaris, RDNA 3 */
        const uint32_t c_off = 0x200044u, d_off = 0x240088u, t_off = 0x2800CCu; /* All 3 sub-256B unaligned! */
        WgpuTextureTriangleCommand tc; zero_mem(&tc, sizeof(tc));
        tc.triangle.color_offset = c_off; tc.triangle.color_pitch = 64u;
        tc.triangle.depth_offset = d_off; tc.triangle.depth_pitch = 32u;
        tc.triangle.width = 16u; tc.triangle.height = 16u; tc.triangle.pixel_bytes = 4u;
        tc.triangle.flags = WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_LESS << WGPU_TRIANGLE_COMPARE_SHIFT);
        tc.triangle.color = 0xFFFFFFFFu;
        tc.triangle.vertices[0].x = 16u;  tc.triangle.vertices[0].y = 16u;  tc.triangle.vertices[0].z = 0x3000u;
        tc.triangle.vertices[1].x = 224u; tc.triangle.vertices[1].y = 16u;  tc.triangle.vertices[1].z = 0x3000u;
        tc.triangle.vertices[2].x = 16u;  tc.triangle.vertices[2].y = 224u; tc.triangle.vertices[2].z = 0x3000u;
        tc.texture.offset = t_off; tc.texture.pitch = 16u;
        tc.texture.width = 4u; tc.texture.height = 4u; tc.texture.pixel_bytes = 4u;
        tc.texture.vertices[0].u = 0;     tc.texture.vertices[0].v = 0;     tc.texture.vertices[0].q = 65535;
        tc.texture.vertices[1].u = 65536; tc.texture.vertices[1].v = 0;     tc.texture.vertices[1].q = 65535;
        tc.texture.vertices[2].u = 0;     tc.texture.vertices[2].v = 65536; tc.texture.vertices[2].q = 65535;

        static uint8_t ref_c[16u * 64u], ref_d[16u * 32u];
        static const uint32_t tex4[16] = {
            0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0x00FFFF00u,
            0x00FF00FFu, 0x0000FFFFu, 0x00802010u, 0x00108020u,
            0x00201080u, 0x00C0C000u, 0x00C000C0u, 0x0000C0C0u,
            0x00F0A020u, 0x0020F0A0u, 0x00A020F0u, 0x00E0E0E0u,
        };
        /* Independent CPU reference */
        reset_mock(0x0300u, 0x1234u, 0x1111u);
        WgpuBackend be_ref;
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_ref)) return 940;
        zero_mem(g_lfb + c_off, sizeof(ref_c));
        for (unsigned i = 0u; i < 256u; ++i) ((uint16_t *)(g_lfb + d_off))[i] = 0xFFFFu;
        memcpy(g_lfb + t_off, tex4, sizeof(tex4));
        be_ref.texture_triangle(be_ref.opaque, &tc);
        memcpy(ref_c, g_lfb + c_off, sizeof(ref_c));
        memcpy(ref_d, g_lfb + d_off, sizeof(ref_d));

        for (unsigned g = 0u; g < 3u; ++g) {
            /* 24a. Hardware-accelerated sub-256B color + depth + tex on AMD with surrounding canary check! */
            reset_mock(0x0300u, 0x1002u, amd_dids[g]);
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 941 + (int)g;
            /* Plant 0xA5 canaries immediately before & after color and depth ranges */
            for (unsigned k = 0u; k < 64u; ++k) {
                g_lfb[c_off - 64u + k] = 0xA5u; g_lfb[c_off + sizeof(ref_c) + k] = 0xA5u;
                g_lfb[d_off - 64u + k] = 0xA5u; g_lfb[d_off + sizeof(ref_d) + k] = 0xA5u;
            }
            zero_mem(g_lfb + c_off, sizeof(ref_c));
            for (unsigned i = 0u; i < 256u; ++i) ((uint16_t *)(g_lfb + d_off))[i] = 0xFFFFu;
            memcpy(g_lfb + t_off, tex4, sizeof(tex4));
            be.texture_triangle(be.opaque, &tc);
            if (g_mock.exec_3d_count != 1u || g_mock.spec_rejects != 0u) return 944 + (int)g;
            for (size_t b = 0; b < sizeof(ref_c); ++b) {
                if (g_lfb[c_off + b] != ref_c[b]) return 947 + (int)g;
            }
            for (size_t b = 0; b < sizeof(ref_d); ++b) {
                if (g_lfb[d_off + b] != ref_d[b]) return 950 + (int)g;
            }
            for (unsigned k = 0u; k < 64u; ++k) {
                if (g_lfb[c_off - 64u + k] != 0xA5u || g_lfb[c_off + sizeof(ref_c) + k] != 0xA5u ||
                    g_lfb[d_off - 64u + k] != 0xA5u || g_lfb[d_off + sizeof(ref_d) + k] != 0xA5u)
                    return 953 + (int)g;
            }
            if (g_live_allocs != 0 ||
                hw_mmu_walk(29184ull * 4096ull) != NULL ||
                hw_mmu_walk(33280ull * 4096ull) != NULL ||
                hw_mmu_walk(35328ull * 4096ull) != NULL)
                return 956 + (int)g;

            /* 24b. Negative: direct low-level encoder MUST STILL reject raw unaligned AMD GPU VA! */
            {
                uint32_t tmp_pkt[256]; BareGpuShaderKind sk = BARE_SHADER_FLAT_COLOR;
                if (bare_gpu_driver_encode_tri_textured(&tc.triangle, &tc.texture, &sk, tmp_pkt, 256u) != 0u)
                    return 959 + (int)g;
            }

            /* 24c. Negative: fence-timeout quarantine during AMD staging MUST rollback cleanly with 0 leaks! */
            for (size_t b = 0; b < sizeof(ref_c); ++b) g_lfb[c_off + b] = 0x5Au;
            for (unsigned i = 0u; i < 256u; ++i) ((uint16_t *)(g_lfb + d_off))[i] = 0xEEEEu;
            g_mock.suppress_doorbell = true;
            if (bare_gpu_driver_triangle(g_lfb, &tc.triangle, &tc.texture)) return 962 + (int)g;
            if (!bare_gpu_driver_caps()->quarantined || g_live_allocs != 0) return 965 + (int)g;
            if (g_lfb[c_off] != 0x5Au || ((uint16_t *)(g_lfb + d_off))[0] != 0xEEEEu) return 968 + (int)g;
            if (hw_mmu_walk(29184ull * 4096ull) != NULL ||
                hw_mmu_walk(33280ull * 4096ull) != NULL ||
                hw_mmu_walk(35328ull * 4096ull) != NULL)
                return 971 + (int)g;

            /* 24d. Negative: OOM during AMD staging fails closed to CPU fallback with 0 leaks! */
            reset_mock(0x0300u, 0x1002u, amd_dids[g]);
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 974 + (int)g;
            g_fail_malloc = true;
            if (bare_gpu_driver_triangle(g_lfb, &tc.triangle, &tc.texture)) { g_fail_malloc = false; return 977 + (int)g; }
            g_fail_malloc = false;
            if (g_live_allocs != 0 || hw_mmu_walk(29184ull * 4096ull) != NULL) return 980 + (int)g;
        }
    }

    /* 25. P65 Full WGPU ABI Maximum (2048x2048) Simultaneous AMD Sub-256B Staging:
     *     16 MiB Color + 8 MiB Z16 Depth + 16 MiB Texture (40 MiB total!) + Partial OOM + Quarantine Rollback */
    {
        static const uint16_t amd_dids[3] = { 0x6898u, 0x67dfu, 0x744cu }; /* TeraScale 2, Polaris, RDNA 3 */
        const uint32_t big_size = 48u * 1024u * 1024u;
        uint8_t *big_lfb = (uint8_t *)VirtualAlloc(NULL, big_size, 0x3000u, 0x04u);
        if (!big_lfb) return 985;
        const uint32_t c_off = 0x00001044u; /* 16 MiB color (2048x2048x4), sub-256B = 0x44 */
        const uint32_t d_off = 0x01100088u; /*  8 MiB depth (2048x2048x2), sub-256B = 0x88 */
        const uint32_t t_off = 0x01A000CCu; /* 16 MiB tex   (2048x2048x4), sub-256B = 0xCC */
        const uint32_t c_bytes = 2048u * 8192u;
        const uint32_t d_bytes = 2048u * 4096u;

        WgpuTextureTriangleCommand btc; zero_mem(&btc, sizeof(btc));
        btc.triangle.color_offset = c_off; btc.triangle.color_pitch = 8192u;
        btc.triangle.depth_offset = d_off; btc.triangle.depth_pitch = 4096u;
        btc.triangle.width = 2048u; btc.triangle.height = 2048u; btc.triangle.pixel_bytes = 4u;
        btc.triangle.flags = WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_LESS << WGPU_TRIANGLE_COMPARE_SHIFT);
        btc.triangle.color = 0xFFFFFFFFu;
        btc.triangle.vertices[0].x = 2000u * 16u; btc.triangle.vertices[0].y = 2000u * 16u; btc.triangle.vertices[0].z = 0x2500u;
        btc.triangle.vertices[1].x = 2020u * 16u; btc.triangle.vertices[1].y = 2000u * 16u; btc.triangle.vertices[1].z = 0x2500u;
        btc.triangle.vertices[2].x = 2000u * 16u; btc.triangle.vertices[2].y = 2020u * 16u; btc.triangle.vertices[2].z = 0x2500u;
        btc.texture.offset = t_off; btc.texture.pitch = 8192u;
        btc.texture.width = 2048u; btc.texture.height = 2048u; btc.texture.pixel_bytes = 4u;
        /* Sample near the very end of the 16 MiB texture (around texel 2040, 2040)! */
        btc.texture.vertices[0].u = 65000; btc.texture.vertices[0].v = 65000; btc.texture.vertices[0].q = 65535;
        btc.texture.vertices[1].u = 65536; btc.texture.vertices[1].v = 65000; btc.texture.vertices[1].q = 65535;
        btc.texture.vertices[2].u = 65000; btc.texture.vertices[2].v = 65536; btc.texture.vertices[2].q = 65535;

        /* Populate target texels near end of 16 MiB texture + Z16 around (2000..2020, 2000..2020) */
        for (unsigned y = 2020u; y < 2048u; ++y)
            for (unsigned x = 2020u; x < 2048u; ++x)
                *(uint32_t *)(big_lfb + t_off + y * 8192u + x * 4u) = 0x0012ABCDu;

        /* Independent CPU reference on big_lfb */
        reset_mock(0x0300u, 0x1234u, 0x1111u);
        WgpuBackend be_ref;
        if (!wgpu_platform_backend(1u, big_lfb, big_size, &be_ref)) { VirtualFree(big_lfb, 0u, 0x8000u); return 986; }
        for (unsigned y = 2000u; y < 2024u; ++y) {
            for (unsigned x = 2000u; x < 2024u; ++x) {
                *(uint32_t *)(big_lfb + c_off + y * 8192u + x * 4u) = 0x00111111u;
                *(uint16_t *)(big_lfb + d_off + y * 4096u + x * 2u) = 0xFFFFu;
            }
        }
        be_ref.texture_triangle(be_ref.opaque, &btc);
        const uint32_t ref_px = *(uint32_t *)(big_lfb + c_off + 2004u * 8192u + 2004u * 4u);
        const uint16_t ref_z  = *(uint16_t *)(big_lfb + d_off + 2004u * 4096u + 2004u * 2u);
        if (ref_px != 0x0012ABCDu || ref_z != 0x2500u) { VirtualFree(big_lfb, 0u, 0x8000u); return 987; }

        for (unsigned g = 0u; g < 3u; ++g) {
            /* 25a. Full 16 MiB color + 8 MiB depth + 16 MiB texture on AMD HW! */
            reset_mock(0x0300u, 0x1002u, amd_dids[g]);
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, big_lfb, big_size, &be)) { VirtualFree(big_lfb, 0u, 0x8000u); return 988 + (int)g; }
            for (unsigned k = 0u; k < 64u; ++k) {
                big_lfb[c_off - 64u + k] = 0xA5u; big_lfb[c_off + c_bytes + k] = 0xA5u;
                big_lfb[d_off - 64u + k] = 0xA5u; big_lfb[d_off + d_bytes + k] = 0xA5u;
            }
            for (unsigned y = 2000u; y < 2024u; ++y) {
                for (unsigned x = 2000u; x < 2024u; ++x) {
                    *(uint32_t *)(big_lfb + c_off + y * 8192u + x * 4u) = 0x00222222u;
                    *(uint16_t *)(big_lfb + d_off + y * 4096u + x * 2u) = 0xFFFFu;
                }
            }
            be.texture_triangle(be.opaque, &btc);
            if (g_mock.exec_3d_count != 1u || g_mock.spec_rejects != 0u) { VirtualFree(big_lfb, 0u, 0x8000u); return 991 + (int)g; }
            if (*(uint32_t *)(big_lfb + c_off + 2004u * 8192u + 2004u * 4u) != ref_px ||
                *(uint16_t *)(big_lfb + d_off + 2004u * 4096u + 2004u * 2u) != ref_z) {
                VirtualFree(big_lfb, 0u, 0x8000u); return 994 + (int)g;
            }
            for (unsigned k = 0u; k < 64u; ++k) {
                if (big_lfb[c_off - 64u + k] != 0xA5u || big_lfb[c_off + c_bytes + k] != 0xA5u ||
                    big_lfb[d_off - 64u + k] != 0xA5u || big_lfb[d_off + d_bytes + k] != 0xA5u) {
                    VirtualFree(big_lfb, 0u, 0x8000u); return 997 + (int)g;
                }
            }
            if (g_live_allocs != 0 ||
                hw_mmu_walk((29184ull + 4095ull) * 4096ull) != NULL ||
                hw_mmu_walk((33280ull + 2047ull) * 4096ull) != NULL ||
                hw_mmu_walk((35328ull + 4095ull) * 4096ull) != NULL) {
                VirtualFree(big_lfb, 0u, 0x8000u); return 1000 + (int)g;
            }

            /* 25b. Negative partial OOM on 3rd staging alloc (after 16 MiB color + 8 MiB depth succeed!) */
            *(uint32_t *)(big_lfb + c_off + 2004u * 8192u + 2004u * 4u) = 0x00333333u;
            *(uint16_t *)(big_lfb + d_off + 2004u * 4096u + 2004u * 2u) = 0xDDDDu;
            g_fail_malloc_after = 2;
            const bool oom_ok = bare_gpu_driver_triangle(big_lfb, &btc.triangle, &btc.texture);
            g_fail_malloc_after = -1;
            if (oom_ok || g_live_allocs != 0 ||
                hw_mmu_walk(29184ull * 4096ull) != NULL || hw_mmu_walk(33280ull * 4096ull) != NULL ||
                *(uint32_t *)(big_lfb + c_off + 2004u * 8192u + 2004u * 4u) != 0x00333333u ||
                *(uint16_t *)(big_lfb + d_off + 2004u * 4096u + 2004u * 2u) != 0xDDDDu) {
                VirtualFree(big_lfb, 0u, 0x8000u); return 1003 + (int)g;
            }

            /* 25c. Negative quarantine rollback on full 40 MiB staging! */
            g_mock.suppress_doorbell = true;
            if (bare_gpu_driver_triangle(big_lfb, &btc.triangle, &btc.texture) ||
                !bare_gpu_driver_caps()->quarantined || g_live_allocs != 0 ||
                *(uint32_t *)(big_lfb + c_off + 2004u * 8192u + 2004u * 4u) != 0x00333333u ||
                *(uint16_t *)(big_lfb + d_off + 2004u * 4096u + 2004u * 2u) != 0xDDDDu) {
                VirtualFree(big_lfb, 0u, 0x8000u); return 1006 + (int)g;
            }
        }
        VirtualFree(big_lfb, 0u, 0x8000u);
    }

    /* 26. P66 + P67 Intel EU Vertex Shader (+0x800) verification across Gen 4.5, Gen 5, Gen 6 (MRF),
     *     Gen 7.5, Gen 9, and Xe-HPG (GRF): verifies uploaded VS at hw_shader_page[512..] has valid URB SEND+EOT! */
    {
        static const uint16_t intel_dids[6] = { 0x2e12u, 0x0042u, 0x0102u, 0x0412u, 0x1912u, 0x56a0u };
        for (unsigned g = 0u; g < 6u; ++g) {
            reset_mock(0x0300u, 0x8086u, intel_dids[g]);
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 1010 + (int)g;
            WgpuTriangleCommand itri; zero_mem(&itri, sizeof(itri));
            itri.color_offset = 0x200000u; itri.color_pitch = 64u;
            itri.width = 16u; itri.height = 16u; itri.pixel_bytes = 4u; itri.color = 0xFF11AA22u;
            itri.vertices[0].x = 16u;  itri.vertices[0].y = 16u;
            itri.vertices[1].x = 200u; itri.vertices[1].y = 16u;
            itri.vertices[2].x = 16u;  itri.vertices[2].y = 200u;
            be.triangle(be.opaque, &itri);
            if (g_mock.exec_3d_count != 1u || g_mock.spec_rejects != 0u) return 1020 + (int)g;
            /* Verify uploaded Intel EU VS at GPU VA 24580*4096 + 0x800 has 5 instructions ending in URB SEND+EOT */
            const uint32_t *vs = (const uint32_t *)hw_mmu_walk(24580ull * 4096ull + 0x800ull);
            if (!vs || (vs[16] & 0x7Fu) != 0x31u) return 1030 + (int)g;
            /* Verify Gen 4.5-6 use MRF destination (dst_file==2 in dw1[1:0]) while Gen 7+ use GRF (dst_file==1)! */
            if (g < 3u && (vs[1] & 3u) != 2u) return 1040 + (int)g;
        }
    }

    /* 27. P72 PCI Bus Master verification, Intel Gen 8 honest fail-closed, and ring-init GPU MMU rollback! */
    {
        /* 27a. Blocked PCI Bus Master / Memory Space (PCI_COMMAND stays 0) MUST fail-closed on Intel, AMD, NVIDIA */
        static const struct { uint16_t vid, did; } bme_gpus[3] = {
            { 0x8086u, 0x1912u }, { 0x1002u, 0x67DFu }, { 0x10DEu, 0x2684u }
        };
        for (unsigned i = 0u; i < 3u; ++i) {
            reset_mock(0x0300u, bme_gpus[i].vid, bme_gpus[i].did);
            g_mock.pci_bme_blocked = true;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->hw_mmu_programmed || !c->uses_cpu_fallback)
                return 1050 + (int)i;
        }

        /* 27b. Intel Gen 8 (8086:1616) MUST report uses_cpu_fallback=true when IOMMU blocks or BME fails! */
        reset_mock(0x0300u, 0x8086u, 0x1616u);
        g_mock.iommu_active = true;
        const BareGpuDriverCaps *g8 = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (g8->hw_ring_armed || !g8->iommu_blocked || !g8->uses_cpu_fallback)
            return 1055;

        /* 27c. Ring/GuC setup failure AFTER page tables MUST unmap GPU page tables & clear hw_mmu_programmed! */
        reset_mock(0x0300u, 0x8086u, 0x56A0u); /* Intel Xe-HPG */
        g_mock.intel_guc_reject_ctb = true;
        const BareGpuDriverCaps *xe = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (xe->hw_ring_armed || xe->hw_mmu_programmed || xe->fb_mapped_bytes != 0u ||
            !xe->uses_cpu_fallback || g_intel_ggtt64[0] != 0ull || g_intel_ggtt64[24578] != 0ull)
            return 1056;
    }

    /* 28. P73 Safe IOMMU IOVA mapping (map_dma/unmap_dma + max_dma_addr + full rollback, NO IOMMU bypass!) */
    {
        static const struct { uint16_t vid, did; } iommu_gpus[3] = {
            { 0x8086u, 0x1912u }, /* Intel Gen 9 */
            { 0x1002u, 0x67DFu }, /* AMD Polaris */
            { 0x10DEu, 0x2684u }, /* NVIDIA Ada */
        };
        /* 28a. Active IOMMU + iommu_managed IOVA mapper -> HW armed, 2D+3D execute strictly via IOVA, teardown=0 leaks! */
        for (unsigned i = 0u; i < 3u; ++i) {
            reset_mock(0x0300u, iommu_gpus[i].vid, iommu_gpus[i].did);
            g_mock.iommu_active = true;
            iova_reset(0x80000000ull, -1);
            BareGpuDmaOps iommu_ops = {
                mock_translate_dma, mock_iommu_active, &g_mock,
                mock_iova_map_dma, mock_iova_unmap_dma, 0xFFFFFFFFull, true
            };
            bare_gpu_driver_set_dma_ops(&iommu_ops);
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, 2u * 1024u * 1024u);
            if (!c->hw_ring_armed || c->iommu_blocked || !c->iommu_mapped || c->uses_cpu_fallback ||
                c->dma_active_mappings == 0u || c->dma_active_mappings != g_iova_live) {
                g_iova_active = false; return 1060 + (int)i;
            }
            /* Execute real 3D triangle strictly through IOMMU IOVA addresses! */
            WgpuTriangleCommand tri; zero_mem(&tri, sizeof(tri));
            tri.color_offset = 0x10000u; tri.color_pitch = 64u;
            tri.width = 16u; tri.height = 16u; tri.pixel_bytes = 4u; tri.color = 0xFF33CC55u;
            tri.vertices[0].x = 16u;  tri.vertices[0].y = 16u;
            tri.vertices[1].x = 200u; tri.vertices[1].y = 16u;
            tri.vertices[2].x = 16u;  tri.vertices[2].y = 200u;
            zero_mem(g_lfb + 0x10000u, 64u * 16u);
            if (!bare_gpu_driver_triangle(g_lfb, &tri, NULL) || g_mock.exec_3d_count != 1u ||
                g_mock.mmu_faults != 0u || *(uint32_t *)(g_lfb + 0x10000u + 4u * 64u + 4u * 4u) != 0xFF33CC55u) {
                g_iova_active = false; return 1070 + (int)i;
            }
            bare_gpu_driver_teardown();
            if (bare_gpu_driver_caps()->dma_active_mappings != 0u || g_iova_live != 0u) {
                g_iova_active = false; return 1080 + (int)i;
            }
            g_iova_active = false;
        }

        /* 28b. Active IOMMU WITHOUT iommu_managed MUST fail-closed (no bypass!) */
        reset_mock(0x0300u, 0x8086u, 0x1912u);
        g_mock.iommu_active = true;
        iova_reset(0x80000000ull, -1);
        BareGpuDmaOps unm_ops = {
            mock_translate_dma, mock_iommu_active, &g_mock,
            mock_iova_map_dma, mock_iova_unmap_dma, 0xFFFFFFFFull, false
        };
        bare_gpu_driver_set_dma_ops(&unm_ops);
        const BareGpuDriverCaps *cu = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        if (cu->hw_ring_armed || !cu->iommu_blocked || cu->iommu_mapped || !cu->uses_cpu_fallback || g_iova_live != 0u) {
            g_iova_active = false; return 1085;
        }
        g_iova_active = false;

        /* 28c. IOVA exceeding max_dma_addr (0x1_0000_0000 > 0xFFFF_FFFF) MUST fail-closed with 0 leaked handles! */
        reset_mock(0x0300u, 0x1002u, 0x67DFu);
        g_mock.iommu_active = true;
        iova_reset(0x100000000ull, -1);
        BareGpuDmaOps lim_ops = {
            mock_translate_dma, mock_iommu_active, &g_mock,
            mock_iova_map_dma, mock_iova_unmap_dma, 0xFFFFFFFFull, true
        };
        bare_gpu_driver_set_dma_ops(&lim_ops);
        const BareGpuDriverCaps *cl = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        if (cl->hw_ring_armed || cl->hw_mmu_programmed || !cl->uses_cpu_fallback ||
            cl->dma_active_mappings != 0u || g_iova_live != 0u) {
            g_iova_active = false; return 1086;
        }
        g_iova_active = false;

        /* 28d. Mid-mapping IOMMU failure (fail after 10 pages) MUST roll back all 10 prior handles (0 leaks)! */
        reset_mock(0x0300u, 0x10DEu, 0x2684u);
        g_mock.iommu_active = true;
        iova_reset(0x80000000ull, 10);
        BareGpuDmaOps fail_ops = {
            mock_translate_dma, mock_iommu_active, &g_mock,
            mock_iova_map_dma, mock_iova_unmap_dma, 0xFFFFFFFFull, true
        };
        bare_gpu_driver_set_dma_ops(&fail_ops);
        const BareGpuDriverCaps *cf = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        if (cf->hw_ring_armed || cf->hw_mmu_programmed || !cf->uses_cpu_fallback ||
            cf->dma_active_mappings != 0u || g_iova_live != 0u) {
            g_iova_active = false; return 1087;
        }
        g_iova_active = false;
    }

    /* 29. P74+P75 Security-Hardened Production Intel VT-d (native/iommu_vtd.c, NO test mapper: dma_ops = NULL!) */
    {
        static uint8_t dmar_buf[160];
        static BareBoot fake_boot; zero_mem(&fake_boot, sizeof(fake_boot));
        fake_boot.rsdp = 0x000E0000u;
        const uint64_t drhd_base = 0xFED90000ull;

        /* Helper layout: dedicated single-endpoint GPU DRHD (INCLUDE_PCI_ALL=0, 1 direct PCI Endpoint 00:02.0) */
        zero_mem(dmar_buf, sizeof(dmar_buf));
        dmar_buf[0] = 'D'; dmar_buf[1] = 'M'; dmar_buf[2] = 'A'; dmar_buf[3] = 'R';
        dmar_buf[48] = 0u; dmar_buf[50] = 24u; dmar_buf[52] = 0u; /* INCLUDE_PCI_ALL=0 (dedicated!) */
        for (unsigned b = 0u; b < 8u; ++b) dmar_buf[56u + b] = (uint8_t)(drhd_base >> (b * 8u));
        dmar_buf[64] = 1u; dmar_buf[65] = 8u; dmar_buf[69] = 0u; dmar_buf[70] = 2u; dmar_buf[71] = 0u; /* 00:02.0 */
        dmar_buf[4] = 72u;

        /* 29a. Dedicated GPU DRHD (GSTS.TES 0->1, preserves GSTS.IRE, honors CAP.RWBF, 4-level PT walk + BDF isolation) */
        reset_mock(0x0300u, 0x8086u, 0x1912u);
        bare_gpu_driver_set_dma_ops(NULL);
        bare_gpu_driver_set_boot_info(&fake_boot);
        zero_mem(&g_vtd_hw, sizeof(g_vtd_hw));
        g_vtd_hw.cap  = (4ull << 8) | (1ull << 4); /* SAGAW=48-bit 4-level + RWBF=1 */
        g_vtd_hw.ecap = (0x10ull << 8);
        g_vtd_hw.gsts = (1u << 25); /* Pre-existing IRE=1 MUST be preserved in GCMD! */
        g_vtd_hw.target_bus = 0u;
        g_vtd_hw.target_devfn = (2u << 3) | 0u;
        g_vtd_hw.walk_enabled = true;
        g_mock_dmar_tbl = dmar_buf;
        g_mock_ivrs_tbl = NULL;
        bare_iommu_vtd_set_mmio_hooks(&g_vtd_mmio_hooks);

        const BareGpuDriverCaps *cv = bare_gpu_driver_probe(g_lfb, 2u * 1024u * 1024u);
        if (!cv->hw_ring_armed || cv->iommu_blocked || !cv->iommu_mapped || cv->uses_cpu_fallback ||
            bare_iommu_vtd_mode() != BARE_VTD_MODE_OWNED ||
            (g_vtd_hw.gsts & ((1u << 31) | (1u << 25))) != ((1u << 31) | (1u << 25)) ||
            g_vtd_hw.wbf_flushes == 0u || g_vtd_hw.ccmd_invs == 0u || g_vtd_hw.iotlb_invs == 0u) {
            g_vtd_hw.walk_enabled = false; g_mock_dmar_tbl = NULL; bare_iommu_vtd_set_mmio_hooks(NULL); return 1090;
        }
        if (vtd_hw_walk_iova(0u, (3u << 3) | 0u, 0x80000000ull) != NULL ||
            vtd_hw_walk_iova(0u, (2u << 3) | 0u, 0x80000000ull) == NULL) {
            g_vtd_hw.walk_enabled = false; g_mock_dmar_tbl = NULL; bare_iommu_vtd_set_mmio_hooks(NULL); return 1091;
        }
        WgpuTriangleCommand vtri; zero_mem(&vtri, sizeof(vtri));
        vtri.color_offset = 0x10000u; vtri.color_pitch = 64u;
        vtri.width = 16u; vtri.height = 16u; vtri.pixel_bytes = 4u; vtri.color = 0xFF44BB66u;
        vtri.vertices[0].x = 16u;  vtri.vertices[0].y = 16u;
        vtri.vertices[1].x = 200u; vtri.vertices[1].y = 16u;
        vtri.vertices[2].x = 16u;  vtri.vertices[2].y = 200u;
        zero_mem(g_lfb + 0x10000u, 64u * 16u);
        if (!bare_gpu_driver_triangle(g_lfb, &vtri, NULL) || g_mock.exec_3d_count != 1u ||
            g_mock.mmu_faults != 0u || *(uint32_t *)(g_lfb + 0x10000u + 4u * 64u + 4u * 4u) != 0xFF44BB66u) {
            g_vtd_hw.walk_enabled = false; g_mock_dmar_tbl = NULL; bare_iommu_vtd_set_mmio_hooks(NULL); return 1092;
        }

        /* 29f. S3 suspend/resume with dedicated VT-d:
         *   - Resume after S3 hardware reset (GSTS.TES=0) re-arms VT-d cleanly;
         *   - Resume when foreign firmware re-enabled GSTS.TES=1 fails closed + quarantines! */
        if (!bare_gpu_driver_s3_suspend() || bare_gpu_driver_caps()->dma_active_mappings != 0u) {
            g_vtd_hw.walk_enabled = false; g_mock_dmar_tbl = NULL; bare_iommu_vtd_set_mmio_hooks(NULL); return 1093;
        }
        g_vtd_hw.gsts = 0u; g_vtd_hw.rtaddr = 0ull; /* Simulate S3 hardware power-loss reset of VT-d */
        if (!bare_gpu_driver_s3_resume() || bare_iommu_vtd_mode() != BARE_VTD_MODE_OWNED ||
            (g_vtd_hw.gsts & (1u << 31)) == 0u) {
            g_vtd_hw.walk_enabled = false; g_mock_dmar_tbl = NULL; bare_iommu_vtd_set_mmio_hooks(NULL); return 1094;
        }
        if (!bare_gpu_driver_s3_suspend()) return 1095;
        g_vtd_hw.gsts = (1u << 31) | (1u << 30); g_vtd_hw.rtaddr = 0xDEAD0000ull; /* Foreign VT-d active post-S3! */
        if (bare_gpu_driver_s3_resume() || !bare_gpu_driver_caps()->quarantined ||
            g_vtd_hw.rtaddr != 0xDEAD0000ull || (g_vtd_hw.gsts & (1u << 31)) == 0u) {
            g_vtd_hw.walk_enabled = false; g_mock_dmar_tbl = NULL; bare_iommu_vtd_set_mmio_hooks(NULL); return 1096;
        }
        bare_gpu_driver_teardown();
        g_vtd_hw.walk_enabled = false;

        /* 29b. Foreign active VT-d (GSTS.TES=1) EVEN WITH ACPI RMRR -> MUST fail-closed (RMRR does NOT prove foreign PTEs)! */
        dmar_buf[72] = 1u; dmar_buf[74] = 32u;
        const uint64_t rlim = 0x00007FFFFFFFFFFFull;
        for (unsigned b = 0u; b < 8u; ++b) { dmar_buf[80u + b] = 0u; dmar_buf[88u + b] = (uint8_t)(rlim >> (b * 8u)); }
        dmar_buf[96] = 1u; dmar_buf[97] = 8u; dmar_buf[101] = 0u; dmar_buf[102] = 2u; dmar_buf[103] = 0u;
        dmar_buf[4] = 104u;
        reset_mock(0x0300u, 0x8086u, 0x1912u);
        bare_gpu_driver_set_dma_ops(NULL);
        bare_gpu_driver_set_boot_info(&fake_boot);
        zero_mem(&g_vtd_hw, sizeof(g_vtd_hw));
        g_vtd_hw.gsts = (1u << 31) | (1u << 30); g_vtd_hw.rtaddr = 0xDEAD0000ull;
        const BareGpuDriverCaps *cf1 = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        if (cf1->hw_ring_armed || !cf1->iommu_blocked || !cf1->uses_cpu_fallback ||
            bare_iommu_vtd_mode() != BARE_VTD_MODE_BLOCKED ||
            g_vtd_hw.rtaddr != 0xDEAD0000ull || (g_vtd_hw.gsts & (1u << 31)) == 0u) {
            g_mock_dmar_tbl = NULL; bare_iommu_vtd_set_mmio_hooks(NULL); return 1097;
        }

        /* 29c. Shared DRHD (INCLUDE_PCI_ALL=1, GSTS.TES=0) -> MUST NOT claim DRHD (preserves AHCI/NVMe/USB/NIC DMA)! */
        dmar_buf[4] = 72u; dmar_buf[52] = 1u; /* INCLUDE_PCI_ALL=1 */
        reset_mock(0x0300u, 0x8086u, 0x1912u);
        bare_gpu_driver_set_dma_ops(NULL);
        bare_gpu_driver_set_boot_info(&fake_boot);
        zero_mem(&g_vtd_hw, sizeof(g_vtd_hw));
        g_vtd_hw.cap = (4ull << 8); g_vtd_hw.ecap = (0x10ull << 8);
        const BareGpuDriverCaps *cs = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        if (!cs->hw_ring_armed || cs->iommu_mapped || bare_iommu_vtd_mode() != BARE_VTD_MODE_NONE ||
            g_vtd_hw.rtaddr != 0ull || (g_vtd_hw.gsts & (1u << 31)) != 0u) {
            g_mock_dmar_tbl = NULL; bare_iommu_vtd_set_mmio_hooks(NULL); return 1098;
        }
        bare_gpu_driver_teardown();

        /* 29d. Multi-device DRHD (2 scopes: GPU 00:02.0 + AHCI 00:1F.2) -> MUST NOT claim DRHD! */
        dmar_buf[52] = 0u; dmar_buf[50] = 32u; dmar_buf[4] = 80u;
        dmar_buf[72] = 1u; dmar_buf[73] = 8u; dmar_buf[77] = 0u; dmar_buf[78] = 0x1Fu; dmar_buf[79] = 2u;
        reset_mock(0x0300u, 0x8086u, 0x1912u);
        bare_gpu_driver_set_dma_ops(NULL);
        bare_gpu_driver_set_boot_info(&fake_boot);
        zero_mem(&g_vtd_hw, sizeof(g_vtd_hw));
        g_vtd_hw.cap = (4ull << 8); g_vtd_hw.ecap = (0x10ull << 8);
        const BareGpuDriverCaps *cm = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        if (!cm->hw_ring_armed || cm->iommu_mapped || bare_iommu_vtd_mode() != BARE_VTD_MODE_NONE ||
            g_vtd_hw.rtaddr != 0ull || (g_vtd_hw.gsts & (1u << 31)) != 0u) {
            g_mock_dmar_tbl = NULL; bare_iommu_vtd_set_mmio_hooks(NULL); return 1099;
        }
        bare_gpu_driver_teardown();

        /* 29e. Hardware timeout on GSTS.RTPS or IOTLB invalidation -> strict fail-closed! */
        dmar_buf[50] = 24u; dmar_buf[4] = 72u; /* Back to dedicated GPU DRHD */
        for (int tc = 0; tc < 2; ++tc) {
            reset_mock(0x0300u, 0x8086u, 0x1912u);
            bare_gpu_driver_set_dma_ops(NULL);
            bare_gpu_driver_set_boot_info(&fake_boot);
            zero_mem(&g_vtd_hw, sizeof(g_vtd_hw));
            g_vtd_hw.cap = (4ull << 8); g_vtd_hw.ecap = (0x10ull << 8);
            if (tc == 0) g_vtd_hw.fail_rtps = true; else g_vtd_hw.fail_iotlb = true;
            const BareGpuDriverCaps *ct = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
            if (ct->hw_ring_armed || !ct->iommu_blocked || !ct->uses_cpu_fallback ||
                bare_iommu_vtd_mode() != BARE_VTD_MODE_BLOCKED) {
                g_mock_dmar_tbl = NULL; bare_iommu_vtd_set_mmio_hooks(NULL); return 1100 + tc;
            }
        }

        g_mock_dmar_tbl = NULL;
        bare_iommu_vtd_set_mmio_hooks(NULL);

        /* Test 30 (P76): Production bare-metal AMD-Vi (ACPI IVRS) security & 3-level page-table suite */
        static uint8_t ivrs_buf[160];
        zero_mem(ivrs_buf, sizeof(ivrs_buf));
        ivrs_buf[0] = 'I'; ivrs_buf[1] = 'V'; ivrs_buf[2] = 'R'; ivrs_buf[3] = 'S';
        /* IVHD type 0x11 (40B header) + 1 SELECT (4B) for GPU 00:02.0 (devid=0x0010) -> total 48+44 = 92B */
        ivrs_buf[4] = 92u;
        ivrs_buf[48] = 0x11u; /* IVHD rev 2 */
        ivrs_buf[50] = 44u;   /* slen = 40 + 4 */
        const uint64_t amdvi_mmio = 0xFED80000ull;
        for (unsigned b = 0u; b < 8u; ++b) ivrs_buf[56u + b] = (uint8_t)(amdvi_mmio >> (b * 8u));
        ivrs_buf[88] = 0x02u; /* SELECT */
        ivrs_buf[89] = 0x10u; /* devid lo = (2<<3)|0 */
        ivrs_buf[90] = 0x00u; /* devid hi = bus 0 */
        g_mock_ivrs_tbl = ivrs_buf;
        bare_iommu_amdvi_set_mmio_hooks(&g_amdvi_mmio_hooks);

        /* 30a. Dedicated single-GPU IVHD (IommuEn=0, preserve unrelated Control bit 0x100) + 3-level walker + isolation */
        reset_mock(0x0300u, 0x1002u, 0x67DFu); /* AMD Polaris */
        bare_gpu_driver_set_dma_ops(NULL);
        bare_gpu_driver_set_boot_info(&fake_boot);
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        g_amdvi_hw.control = 0x00000100ull; /* Pre-existing firmware bit must be preserved */
        g_amdvi_hw.target_bdf = 0x0010u;    /* 00:02.0 */
        g_amdvi_hw.walk_enabled = true;
        const BareGpuDriverCaps *ca0 = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        if (!ca0->hw_ring_armed || !ca0->iommu_mapped || ca0->iommu_blocked ||
            bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_OWNED ||
            (g_amdvi_hw.control & 0x1105ull) != 0x1105ull ||
            g_amdvi_hw.devtab_invs == 0u || g_amdvi_hw.page_invs == 0u || g_amdvi_hw.comp_waits == 0u) {
            g_amdvi_hw.walk_enabled = false; g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1110;
        }
        /* Strict device isolation: foreign PCI 00:03.0 (0x0018) MUST fault in DevTab! */
        if (amdvi_hw_walk_iova(0x0018u, 0x80000000ull) != NULL ||
            amdvi_hw_walk_iova(0x0010u, 0x80000000ull) == NULL) {
            g_amdvi_hw.walk_enabled = false; g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1111;
        }
        WgpuTriangleCommand atri; zero_mem(&atri, sizeof(atri));
        atri.color_offset = 0x10000u; atri.color_pitch = 64u;
        atri.width = 16u; atri.height = 16u; atri.pixel_bytes = 4u; atri.color = 0xFF33CC55u;
        atri.vertices[0].x = 16u;  atri.vertices[0].y = 16u;
        atri.vertices[1].x = 200u; atri.vertices[1].y = 16u;
        atri.vertices[2].x = 16u;  atri.vertices[2].y = 200u;
        zero_mem(g_lfb + 0x10000u, 64u * 16u);
        if (!bare_gpu_driver_triangle(g_lfb, &atri, NULL) || g_mock.exec_3d_count != 1u ||
            g_mock.mmu_faults != 0u || *(uint32_t *)(g_lfb + 0x10000u + 4u * 64u + 4u * 4u) != 0xFF33CC55u) {
            g_amdvi_hw.walk_enabled = false; g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1112;
        }

        /* 30f. S3 suspend/resume: suspend clears DTE (never clears IommuEn); resume on clean IommuEn=0 re-arms;
         * post-S3 foreign IommuEn=1 quarantines without touching foreign DevTabBase! */
        if (!bare_gpu_driver_s3_suspend() || amdvi_hw_walk_iova(0x0010u, 0x80000000ull) != NULL ||
            (g_amdvi_hw.control & 1ull) == 0ull) {
            g_amdvi_hw.walk_enabled = false; g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1113;
        }
        g_amdvi_hw.control = 0x00000100ull; g_amdvi_hw.cmd_head = 0ull; g_amdvi_hw.cmd_tail = 0ull;
        if (!bare_gpu_driver_s3_resume() || bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_OWNED) {
            g_amdvi_hw.walk_enabled = false; g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1114;
        }
        if (!bare_gpu_driver_s3_suspend()) {
            g_amdvi_hw.walk_enabled = false; g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1115;
        }
        g_amdvi_hw.control = 1ull; g_amdvi_hw.devtab_base = 0xBEEF0000ull;
        if (bare_gpu_driver_s3_resume() || !bare_gpu_driver_caps()->quarantined ||
            g_amdvi_hw.devtab_base != 0xBEEF0000ull || (g_amdvi_hw.control & 1ull) == 0ull) {
            g_amdvi_hw.walk_enabled = false; g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1116;
        }
        bare_gpu_driver_teardown();
        g_amdvi_hw.walk_enabled = false;

        /* 30b. Foreign active AMD-Vi (IommuEn=1) EVEN WITH IVMD -> MUST fail-closed without touching DevTabBase! */
        ivrs_buf[92] = 0x21u; /* IVMD single device */
        ivrs_buf[94] = 32u;   /* slen = 32 */
        ivrs_buf[96] = 0x10u; /* devid = 00:02.0 */
        ivrs_buf[4] = 124u;
        reset_mock(0x0300u, 0x1002u, 0x67DFu);
        bare_gpu_driver_set_dma_ops(NULL);
        bare_gpu_driver_set_boot_info(&fake_boot);
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        g_amdvi_hw.control = 1ull; g_amdvi_hw.devtab_base = 0xCAFE0000ull;
        const BareGpuDriverCaps *ca1 = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        if (ca1->hw_ring_armed || !ca1->iommu_blocked || !ca1->uses_cpu_fallback ||
            bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_BLOCKED ||
            g_amdvi_hw.devtab_base != 0xCAFE0000ull || (g_amdvi_hw.control & 1ull) == 0ull) {
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1117;
        }

        /* 30c. Shared IVHD (ALL=0x01, IommuEn=0) -> MUST NOT claim IVHD! */
        ivrs_buf[4] = 92u; ivrs_buf[88] = 0x01u; /* ALL */
        reset_mock(0x0300u, 0x1002u, 0x67DFu);
        bare_gpu_driver_set_dma_ops(NULL);
        bare_gpu_driver_set_boot_info(&fake_boot);
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        const BareGpuDriverCaps *ca2 = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        if (!ca2->hw_ring_armed || ca2->iommu_mapped || bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_NONE ||
            g_amdvi_hw.devtab_base != 0ull || g_amdvi_hw.control != 0ull) {
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1118;
        }
        bare_gpu_driver_teardown();

        /* 30d. Multi-device IVHD (SELECT 00:02.0 + SELECT 00:1F.2) -> MUST NOT claim IVHD! */
        ivrs_buf[88] = 0x02u; ivrs_buf[89] = 0x10u; ivrs_buf[90] = 0x00u;
        ivrs_buf[92] = 0x02u; ivrs_buf[93] = 0xFAu; ivrs_buf[94] = 0x00u;
        ivrs_buf[50] = 48u; ivrs_buf[4] = 96u;
        reset_mock(0x0300u, 0x1002u, 0x67DFu);
        bare_gpu_driver_set_dma_ops(NULL);
        bare_gpu_driver_set_boot_info(&fake_boot);
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        const BareGpuDriverCaps *ca3 = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        if (!ca3->hw_ring_armed || ca3->iommu_mapped || bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_NONE ||
            g_amdvi_hw.devtab_base != 0ull || g_amdvi_hw.control != 0ull) {
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1119;
        }
        bare_gpu_driver_teardown();

        /* 30e. COMPLETION_WAIT timeout -> strict fail-closed + DTE cleared! */
        ivrs_buf[50] = 44u; ivrs_buf[4] = 92u;
        reset_mock(0x0300u, 0x1002u, 0x67DFu);
        bare_gpu_driver_set_dma_ops(NULL);
        bare_gpu_driver_set_boot_info(&fake_boot);
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        g_amdvi_hw.fail_cmd_wait = true;
        const BareGpuDriverCaps *ca4 = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        if (ca4->hw_ring_armed || !ca4->iommu_blocked || !ca4->uses_cpu_fallback ||
            bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_BLOCKED) {
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1120;
        }

        /* 30g. Malformed IVRS (unknown IVHD entry type 0xAA) -> strict fail-closed! */
        ivrs_buf[88] = 0xAAu;
        reset_mock(0x0300u, 0x1002u, 0x67DFu);
        bare_gpu_driver_set_dma_ops(NULL);
        bare_gpu_driver_set_boot_info(&fake_boot);
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        const BareGpuDriverCaps *ca5 = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        if (ca5->hw_ring_armed || !ca5->iommu_blocked || !ca5->uses_cpu_fallback ||
            bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_BLOCKED) {
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1121;
        }

        /* 30h. High-bus discrete PCIe GPU on Bus 0x0A:00.0 (bdf=0x0A00 -> 21-page dynamic DevTab, Size=20)
         *      + strict isolation of 0A:00.1 + OOM fail-closed + 0 heap leaks on teardown! */
        ivrs_buf[88] = 0x02u; ivrs_buf[89] = 0x00u; ivrs_buf[90] = 0x0Au; /* SELECT 0A:00.0 */
        g_mock_pci_addr = 0x800A0000u; /* bus=0x0A, dev=0, fn=0 */
        const int allocs_before_30h = g_live_allocs;
        reset_mock(0x0300u, 0x1002u, 0x67DFu);
        bare_gpu_driver_set_dma_ops(NULL);
        bare_gpu_driver_set_boot_info(&fake_boot);
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        g_amdvi_hw.target_bdf = 0x0A00u;
        g_amdvi_hw.walk_enabled = true;
        const BareGpuDriverCaps *ca6 = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        if (!ca6->hw_ring_armed || !ca6->iommu_mapped || bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_OWNED ||
            (g_amdvi_hw.devtab_base & 0x1FFull) != 20ull || /* 21 pages -> Size=20 */
            amdvi_hw_walk_iova(0x0A01u, 0x80000000ull) != NULL ||
            amdvi_hw_walk_iova(0x0A00u, 0x80000000ull) == NULL) {
            g_amdvi_hw.walk_enabled = false; g_mock_pci_addr = 0x80001000u;
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1122;
        }
        bare_gpu_driver_teardown();
        g_amdvi_hw.walk_enabled = false;
        /* 30j: Dynamic DevTab MUST be repointed back to static Size=3 + INVALIDATE_IOMMU_ALL BEFORE free! */
        if (g_live_allocs != allocs_before_30h || (g_amdvi_hw.devtab_base & 0x1FFull) != 3ull ||
            g_amdvi_hw.inval_all_invs == 0u || g_amdvi_hw.pde_invs == 0u) {
            g_mock_pci_addr = 0x80001000u; g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1123;
        }
        /* OOM during dynamic DevTab allocation -> strict fail-closed */
        g_fail_malloc = true;
        reset_mock(0x0300u, 0x1002u, 0x67DFu);
        bare_gpu_driver_set_dma_ops(NULL);
        bare_gpu_driver_set_boot_info(&fake_boot);
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        const BareGpuDriverCaps *ca7 = bare_gpu_driver_probe(g_lfb, 1024u * 1024u);
        g_fail_malloc = false;
        g_mock_pci_addr = 0x80001000u;
        if (ca7->hw_ring_armed || !ca7->iommu_blocked || bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_BLOCKED) {
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1124;
        }

        /* 30i. Least-privilege PTE IR/IW enforcement: READ-only sets IR=1/IW=0; 0 or invalid flags rejected! */
        ivrs_buf[88] = 0x02u; ivrs_buf[89] = 0x10u; ivrs_buf[90] = 0x00u; ivrs_buf[50] = 44u; ivrs_buf[4] = 92u;
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        const BareGpuDmaOps *ro_ops = NULL;
        if (!bare_iommu_amdvi_attach(&fake_boot, 0x80001000u, &ro_ops) || !ro_ops) {
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1125;
        }
        uint64_t ro_iova = 0ull, ro_h = 0ull;
        if (ro_ops->map_dma(ro_ops->ctx, 0x80001000u, g_lfb, 4096u, 0u, &ro_iova, &ro_h) ||
            ro_ops->map_dma(ro_ops->ctx, 0x80001000u, g_lfb, 4096u, 0x10u, &ro_iova, &ro_h) ||
            !ro_ops->map_dma(ro_ops->ctx, 0x80001000u, g_lfb, 4096u, BARE_GPU_DMA_READ, &ro_iova, &ro_h)) {
            bare_iommu_amdvi_detach(); g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1126;
        }
        /* Inspect raw L1 PTE: IR(bit61)=1, IW(bit62)=0! */
        const uint64_t *rdt = (const uint64_t *)(uintptr_t)(g_amdvi_hw.devtab_base & 0x000FFFFFFFFFF000ull);
        const uint64_t *rl3 = (const uint64_t *)(uintptr_t)(rdt[0x10u * 4u] & 0x000FFFFFFFFFF000ull);
        const uint64_t *rl2 = (const uint64_t *)(uintptr_t)(rl3[(ro_iova >> 30) & 0x1FFu] & 0x000FFFFFFFFFF000ull);
        const uint64_t *rl1 = (const uint64_t *)(uintptr_t)(rl2[(ro_iova >> 21) & 0x1FFu] & 0x000FFFFFFFFFF000ull);
        const uint64_t rpte = rl1[(ro_iova >> 12) & 0x1FFu];
        ro_ops->unmap_dma(ro_ops->ctx, ro_h);
        bare_iommu_amdvi_detach();
        if (((rpte >> 61) & 3ull) != 1ull) { /* Must be IR=1, IW=0 */
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1127;
        }

        /* 30k. Unmapped firmware IVMD covering GPU when IommuEn=0 -> MUST fail-closed (never break IVMD)! */
        ivrs_buf[92] = 0x21u; ivrs_buf[94] = 32u; ivrs_buf[96] = 0x10u; ivrs_buf[97] = 0x00u; ivrs_buf[4] = 124u;
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        if (bare_iommu_amdvi_attach(&fake_boot, 0x80001000u, &ro_ops) ||
            bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_BLOCKED || g_amdvi_hw.control != 0ull) {
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1128;
        }

        /* 30l. Foreign CmdBufEn=1 (without IommuEn) & misaligned 16 KiB MMIO base -> fail-closed! */
        ivrs_buf[4] = 92u;
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        g_amdvi_hw.control = (1ull << 12); /* CmdBufEn already armed by foreign FW */
        if (bare_iommu_amdvi_attach(&fake_boot, 0x80001000u, &ro_ops) ||
            bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_BLOCKED) {
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1129;
        }
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        ivrs_buf[56] = 0x00u; ivrs_buf[57] = 0x10u; /* 0xFED81000: not 16 KiB aligned */
        if (bare_iommu_amdvi_attach(&fake_boot, 0x80001000u, &ro_ops) ||
            bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_BLOCKED) {
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1130;
        }
        ivrs_buf[56] = 0x00u; ivrs_buf[57] = 0x00u; /* restore 0xFED80000 */

        /* 30m. Overlapping IVHD (dedicated + shared ALL) leaves unit untouched; unknown subtype 0x09 fails closed! */
        ivrs_buf[92] = 0x11u; ivrs_buf[94] = 44u;
        for (unsigned b = 0u; b < 8u; ++b) ivrs_buf[100u + b] = (uint8_t)(amdvi_mmio >> (b * 8u));
        ivrs_buf[132] = 0x01u; /* ALL on second IVHD */
        ivrs_buf[4] = 136u;
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        if (!bare_iommu_amdvi_attach(&fake_boot, 0x80001000u, &ro_ops) || ro_ops != NULL ||
            bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_NONE || g_amdvi_hw.control != 0ull) {
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1131;
        }
        ivrs_buf[4] = 92u; ivrs_buf[88] = 0x09u; /* Unknown subtype in 0x05..0x3F */
        if (bare_iommu_amdvi_attach(&fake_boot, 0x80001000u, &ro_ops) ||
            bare_iommu_amdvi_mode() != BARE_AMDVI_MODE_BLOCKED) {
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 1132;
        }

        g_mock_ivrs_tbl = NULL;
        bare_iommu_amdvi_set_mmio_hooks(NULL);
        bare_gpu_driver_set_boot_info(NULL);
    }

    /* Test 31 (P81): Textured Voodoo2/Glide external-LFB triangles (color + Z16 depth + asymmetric 2x2 RGB565 texture
     * with distinct UVs) across Intel Gen 9, AMD RDNA 3 (including sub-256B texture offset), and NVIDIA Ada,
     * plus negative overlap & out-of-bounds rollback checks! */
    {
        static _Alignas(4096) uint8_t v2_ext_lfb[256u * 1024u];
        static const struct { uint16_t vid, did; uint32_t tex_off; } ext_gpus[3] = {
            { 0x8086u, 0x1912u, 0x20000u }, /* Intel Gen 9 */
            { 0x1002u, 0x744Cu, 0x20040u }, /* AMD RDNA 3 with sub-256B texture offset (exercises staging!) */
            { 0x10DEu, 0x2684u, 0x20000u }, /* NVIDIA Ada */
        };
        for (unsigned g = 0u; g < 3u; ++g) {
            reset_mock(0x0300u, ext_gpus[g].vid, ext_gpus[g].did);
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, 2u * 1024u * 1024u);
            if (!c->hw_ring_armed) return 1140 + (int)g;

            zero_mem(v2_ext_lfb, sizeof(v2_ext_lfb));
            /* Fill Z16 depth at 0x10000 with 0xFFFF */
            uint16_t *zbuf = (uint16_t *)(v2_ext_lfb + 0x10000u);
            for (unsigned i = 0u; i < 64u * 64u; ++i) zbuf[i] = 0xFFFFu;

            /* Asymmetric 2x2 RGB565 texture at ext_gpus[g].tex_off:
             *   (0,0)=RED 0xF800, (1,0)=GREEN 0x07E0, (0,1)=BLUE 0x001F, (1,1)=YELLOW 0xFFE0 */
            uint16_t *tex = (uint16_t *)(v2_ext_lfb + ext_gpus[g].tex_off);
            tex[0] = 0xF800u; tex[1] = 0x07E0u;
            tex[2] = 0x001Fu; tex[3] = 0xFFE0u;

            WgpuTriangleCommand tri; zero_mem(&tri, sizeof(tri));
            tri.color_offset = 0x0000u; tri.color_pitch = 64u * 2u;
            tri.depth_offset = 0x10000u; tri.depth_pitch = 64u * 2u;
            tri.width = 64u; tri.height = 64u; tri.pixel_bytes = 2u;
            tri.flags = WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_LESS << WGPU_TRIANGLE_COMPARE_SHIFT);
            tri.color = 0xFFFFFFFFu;
            tri.vertices[0].x = 0u;           tri.vertices[0].y = 0u;           tri.vertices[0].z = 0x4000u;
            tri.vertices[1].x = 63u * 16u;    tri.vertices[1].y = 0u;           tri.vertices[1].z = 0x4000u;
            tri.vertices[2].x = 0u;           tri.vertices[2].y = 63u * 16u;    tri.vertices[2].z = 0x4000u;

            WgpuTriangleTexture tdesc; zero_mem(&tdesc, sizeof(tdesc));
            tdesc.offset = ext_gpus[g].tex_off; tdesc.pitch = 4u;
            tdesc.width = 2u; tdesc.height = 2u; tdesc.pixel_bytes = 2u;
            tdesc.vertices[0].u = 0u;      tdesc.vertices[0].v = 0u;      tdesc.vertices[0].q = 65535u;
            tdesc.vertices[1].u = 65535u;  tdesc.vertices[1].v = 0u;      tdesc.vertices[1].q = 65535u;
            tdesc.vertices[2].u = 0u;      tdesc.vertices[2].v = 65535u;  tdesc.vertices[2].q = 65535u;

            if (!bare_gpu_driver_triangle(v2_ext_lfb, &tri, &tdesc) ||
                g_mock.exec_3d_count != 1u || g_mock.mmu_faults != 0u) {
                return 1143 + (int)g;
            }
            /* Verify distinct texels landed in v2_ext_lfb (fails if UV were constant or fallback didn't write!)
             * and Z16 was updated from 0xFFFF -> 0x4000 */
            const uint16_t px_tl = *(const uint16_t *)(v2_ext_lfb + 2u * 128u + 2u * 2u);
            const uint16_t px_tr = *(const uint16_t *)(v2_ext_lfb + 2u * 128u + 48u * 2u);
            const uint16_t px_bl = *(const uint16_t *)(v2_ext_lfb + 48u * 128u + 2u * 2u);
            if (px_tl != 0xF800u || px_tr != 0x07E0u || px_bl != 0x001Fu || zbuf[2u * 64u + 2u] != 0x4000u)
                return 1146 + (int)g;

            /* Negative #1: Overlapping texture with color buffer MUST fail closed! */
            WgpuTriangleTexture bad_ov = tdesc;
            bad_ov.offset = 0x0080u; /* overlaps color buffer at 0x0000..0x2000 */
            if (bare_gpu_driver_triangle(v2_ext_lfb, &tri, &bad_ov))
                return 1150 + (int)g;

            /* Negative #2: Texture past 4 MiB + 128 KiB external LFB staging bound MUST fail closed! */
            WgpuTriangleTexture bad_oob = tdesc;
            bad_oob.offset = 4u * 1024u * 1024u + 128u * 1024u;
            if (bare_gpu_driver_triangle(v2_ext_lfb, &tri, &bad_oob))
                return 1153 + (int)g;

            bare_gpu_driver_teardown();
        }
    }

    /* Test 32 (P83): Headless Voodoo2-only probe(NULL, 0) + Late-Bind WGPU probe(g_lfb, 2 MiB) + S3 + Negative.
     * Exercises the real production native/guest.c:1003 sequence where Voodoo2 probes before WGPU (or without WGPU). */
    {
        static _Alignas(4096) uint8_t v2_hl_lfb[256u * 1024u];
        static const struct { uint16_t vid, did; } hl_gpus[3] = {
            { 0x8086u, 0x1912u }, /* Intel Gen 9 */
            { 0x1002u, 0x744Cu }, /* AMD RDNA 3 */
            { 0x10DEu, 0x2684u }, /* NVIDIA Ada */
        };
        for (unsigned g = 0u; g < 3u; ++g) {
            /* 32c-1 Negative: probe(NULL, 4096) (NULL with non-zero size) MUST fail closed! */
            reset_mock(0x0300u, hl_gpus[g].vid, hl_gpus[g].did);
            const BareGpuDriverCaps *cbad = bare_gpu_driver_probe(NULL, 4096u);
            if (cbad->hw_ring_armed) return 1160 + (int)g;
            bare_gpu_driver_teardown();

            /* 32a: Headless probe(NULL, 0) arms native GPU with 0 FB pages and accelerates Voodoo2 ext-FB! */
            reset_mock(0x0300u, hl_gpus[g].vid, hl_gpus[g].did);
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(NULL, 0u);
            if (!c->hw_ring_armed || c->fb_mapped_bytes != 0u) return 1163 + (int)g;

            /* 2D copy with no active LFB MUST fail closed safely (no NULL deref!) */
            WgpuRectCommand rc_bad; zero_mem(&rc_bad, sizeof(rc_bad));
            rc_bad.op = WGPU_RECT_COPY; rc_bad.width = 4u; rc_bad.height = 4u; rc_bad.pixel_bytes = 2u;
            rc_bad.src.pitch = 8u; rc_bad.dst.pitch = 8u;
            if (bare_gpu_driver_copy(NULL, &rc_bad)) return 1166 + (int)g;

            /* Textured Voodoo2 ext-FB triangle in headless mode MUST succeed! */
            zero_mem(v2_hl_lfb, sizeof(v2_hl_lfb));
            uint16_t *tex = (uint16_t *)(v2_hl_lfb + 0x20000u);
            tex[0] = 0xF800u; tex[1] = 0x07E0u; tex[2] = 0x001Fu; tex[3] = 0xFFE0u;
            WgpuTriangleCommand tri; zero_mem(&tri, sizeof(tri));
            tri.color_offset = 0x0000u; tri.color_pitch = 64u * 2u;
            tri.width = 64u; tri.height = 64u; tri.pixel_bytes = 2u;
            tri.color = 0xFFFFFFFFu;
            tri.vertices[0].x = 0u;        tri.vertices[0].y = 0u;
            tri.vertices[1].x = 63u * 16u; tri.vertices[1].y = 0u;
            tri.vertices[2].x = 0u;        tri.vertices[2].y = 63u * 16u;
            WgpuTriangleTexture tdesc; zero_mem(&tdesc, sizeof(tdesc));
            tdesc.offset = 0x20000u; tdesc.pitch = 4u; tdesc.width = 2u; tdesc.height = 2u; tdesc.pixel_bytes = 2u;
            tdesc.vertices[0].u = 0u;     tdesc.vertices[0].v = 0u;     tdesc.vertices[0].q = 65535u;
            tdesc.vertices[1].u = 65535u; tdesc.vertices[1].v = 0u;     tdesc.vertices[1].q = 65535u;
            tdesc.vertices[2].u = 0u;     tdesc.vertices[2].v = 65535u; tdesc.vertices[2].q = 65535u;
            if (!bare_gpu_driver_triangle(v2_hl_lfb, &tri, &tdesc) || g_mock.mmu_faults != 0u)
                return 1169 + (int)g;
            if (*(const uint16_t *)(v2_hl_lfb + 2u * 128u + 4u) != 0xF800u ||
                *(const uint16_t *)(v2_hl_lfb + 2u * 128u + 96u) != 0x07E0u ||
                *(const uint16_t *)(v2_hl_lfb + 48u * 128u + 4u) != 0x001Fu)
                return 1172 + (int)g;

            /* 32c-2 Negative: unaligned late-bind MUST be refused without disturbing headless state! */
            c = bare_gpu_driver_probe(g_lfb + 1u, 4096u);
            if (c->fb_mapped_bytes != 0u) return 1175 + (int)g;

            /* 32b: Late-bind real 4 KiB-aligned 2 MiB WGPU LFB + normal 3D draw + S3 suspend/resume! */
            c = bare_gpu_driver_probe(g_lfb, 2u * 1024u * 1024u);
            if (!c->hw_ring_armed || c->fb_mapped_bytes != 2u * 1024u * 1024u)
                return 1178 + (int)g;
            zero_mem(g_lfb, 64u * 128u);
            WgpuTriangleCommand ftri = tri;
            ftri.color = 0x07E0u;
            if (!bare_gpu_driver_triangle(g_lfb, &ftri, NULL) ||
                *(const uint16_t *)(g_lfb + 4u * 128u + 8u) != 0x07E0u)
                return 1181 + (int)g;
            if (!bare_gpu_driver_s3_suspend() || !bare_gpu_driver_s3_resume())
                return 1184 + (int)g;
            if (bare_gpu_driver_caps()->fb_mapped_bytes != 2u * 1024u * 1024u)
                return 1187 + (int)g;

            bare_gpu_driver_teardown();
        }
    }

    /* Test 33 (P85): Pre-ExitBootServices UEFI native GPU MMIO BAR mapping (bare_gpu_driver_prepare_uefi)
     * across Intel Gen 9 (16 MiB), AMD RDNA 3 (512 KiB), and NVIDIA Ada (16 MiB) + negative map_mmio() fail-closed! */
    {
        static const struct { uint16_t vid, did; uint64_t want_bytes; } uefi_gpus[3] = {
            { 0x8086u, 0x1912u, 16ull * 1024ull * 1024ull }, /* Intel Gen 9 (GGTT64) */
            { 0x1002u, 0x744Cu, 512ull * 1024ull },          /* AMD RDNA 3 (SOC15+ BAR5, covers MP0 0x58000) */
            { 0x10DEu, 0x2684u, 16ull * 1024ull * 1024ull }, /* NVIDIA Ada (BAR0) */
        };
        /* Integrated graphics enumerates first. Firmware scans out from
         * a second GPU. Both MMIO preparation and runtime must follow it. */
        reset_mock(0x0300u, 0x10deu, 0x1c82u);
        g_mock_pci_addr = 0x80010000u;
        g_prepend_intel = true;
        g_uefi_map_should_fail = false;
        if (!bare_gpu_driver_prepare_uefi_for(test_uefi_map_mmio, g_mock_pci_addr) ||
            g_uefi_mapped_span.base != 0xF0000000u) return 1921;
        const BareGpuDriverCaps *chosen = bare_gpu_driver_probe(g_lfb, 2u * 1024u * 1024u);
        if (chosen->pci_vendor != 0x10deu || chosen->pci_device != 0x1c82u) return 1922;
        bare_gpu_driver_teardown();
        g_prepend_intel = false;
        g_mock_pci_addr = 0x80001000u;
        reset_mock(0x0300u, 0x8086u, 0x3e92u);
        if (bare_gpu_driver_prepare_uefi_for(test_uefi_map_mmio, 0x80010000u)) return 1923;
        chosen = bare_gpu_driver_probe(g_lfb, 2u * 1024u * 1024u);
        if (chosen->hw_ring_armed || !chosen->uses_cpu_fallback) return 1924;
        bare_gpu_driver_teardown();
        for (unsigned g = 0u; g < 3u; ++g) {
            /* Positive: prepare_uefi maps exact MMIO BAR base & window size, then probe arms cleanly */
            reset_mock(0x0300u, uefi_gpus[g].vid, uefi_gpus[g].did);
            g_uefi_mapped_span.base = 0u; g_uefi_mapped_span.size = 0u; g_uefi_map_should_fail = false;
            if (!bare_gpu_driver_prepare_uefi(test_uefi_map_mmio)) return 1190 + (int)g;
            if (g_uefi_mapped_span.base == 0u || g_uefi_mapped_span.size != uefi_gpus[g].want_bytes)
                return 1193 + (int)g;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, 2u * 1024u * 1024u);
            if (!c->hw_ring_armed) return 1196 + (int)g;
            bare_gpu_driver_teardown();

            /* Negative: if UEFI map_mmio fails (e.g. out of page tables for Above-4G BAR), probe MUST fail closed! */
            reset_mock(0x0300u, uefi_gpus[g].vid, uefi_gpus[g].did);
            g_uefi_map_should_fail = true;
            if (bare_gpu_driver_prepare_uefi(test_uefi_map_mmio)) return 1199 + (int)g;
            c = bare_gpu_driver_probe(g_lfb, 2u * 1024u * 1024u);
            if (c->hw_ring_armed || !c->uses_cpu_fallback) return 1202 + (int)g;
            bare_gpu_driver_teardown();
        }
    }

    /* Test 34 (P89): Native 35-arch texture batching (bare_gpu_driver_texture_prefix) across Intel Gen 9,
     * AMD RDNA 3, and NVIDIA Ada â€” 4-triangle Z16 depth-ordered batch, partial heterogeneous batch boundary,
     * negative OOB fail-closed, and AMD sub-256B handoff to staging! */
    {
        static const struct { uint16_t vid, did; } batch_gpus[3] = {
            { 0x8086u, 0x1912u }, /* Intel Gen 9 */
            { 0x1002u, 0x744Cu }, /* AMD RDNA 3 */
            { 0x10DEu, 0x2684u }, /* NVIDIA Ada */
        };
        for (unsigned g = 0u; g < 3u; ++g) {
            reset_mock(0x0300u, batch_gpus[g].vid, batch_gpus[g].did);
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, 2u * 1024u * 1024u);
            if (!c->hw_ring_armed) return 1210 + (int)g;

            zero_mem(g_lfb, 0x40000u);
            uint16_t *zbuf = (uint16_t *)(g_lfb + 0x10000u);
            for (unsigned i = 0u; i < 64u * 64u; ++i) zbuf[i] = 0xFFFFu;
            /* Shared 2x2 asymmetric RGB565 texture at 0x20000: (0,0)=RED 0xF800, (1,0)=GREEN 0x07E0, (0,1)=BLUE 0x001F */
            uint16_t *tex = (uint16_t *)(g_lfb + 0x20000u);
            tex[0] = 0xF800u; tex[1] = 0x07E0u; tex[2] = 0x001Fu; tex[3] = 0xFFE0u;

            WgpuTextureTriangleCommand batch[4];
            zero_mem(batch, sizeof(batch));
            for (unsigned k = 0u; k < 4u; ++k) {
                batch[k].triangle.color_offset = 0x0000u;
                batch[k].triangle.color_pitch  = 64u * 2u;
                batch[k].triangle.depth_offset = 0x10000u;
                batch[k].triangle.depth_pitch  = 64u * 2u;
                batch[k].triangle.width = 64u; batch[k].triangle.height = 64u;
                batch[k].triangle.pixel_bytes = 2u;
                batch[k].triangle.flags = WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_LESS << WGPU_TRIANGLE_COMPARE_SHIFT);
                batch[k].triangle.color = 0xFFFFFFFFu;
                batch[k].texture.offset = 0x20000u; batch[k].texture.pitch = 4u;
                batch[k].texture.width = 2u; batch[k].texture.height = 2u; batch[k].texture.pixel_bytes = 2u;
                batch[k].texture.vertices[0].q = 65535u;
                batch[k].texture.vertices[1].q = 65535u;
                batch[k].texture.vertices[2].q = 65535u;
            }
            /* Tri 0: RED quadrant at z=0x6000 covering (0,0)-(32,0)-(0,32) */
            batch[0].triangle.vertices[0].x = 0u;      batch[0].triangle.vertices[0].y = 0u;      batch[0].triangle.vertices[0].z = 0x6000u;
            batch[0].triangle.vertices[1].x = 32u*16u; batch[0].triangle.vertices[1].y = 0u;      batch[0].triangle.vertices[1].z = 0x6000u;
            batch[0].triangle.vertices[2].x = 0u;      batch[0].triangle.vertices[2].y = 32u*16u; batch[0].triangle.vertices[2].z = 0x6000u;
            /* Tri 1: GREEN quadrant at closer z=0x3000 overlapping (0,0)-(16,0)-(0,16) -> MUST overwrite RED! */
            batch[1].triangle.vertices[0].x = 0u;      batch[1].triangle.vertices[0].y = 0u;      batch[1].triangle.vertices[0].z = 0x3000u;
            batch[1].triangle.vertices[1].x = 16u*16u; batch[1].triangle.vertices[1].y = 0u;      batch[1].triangle.vertices[1].z = 0x3000u;
            batch[1].triangle.vertices[2].x = 0u;      batch[1].triangle.vertices[2].y = 16u*16u; batch[1].triangle.vertices[2].z = 0x3000u;
            batch[1].texture.vertices[0].u = 65535u; batch[1].texture.vertices[1].u = 65535u; batch[1].texture.vertices[2].u = 65535u;
            /* Tri 2: BLUE quadrant at farther z=0x9000 overlapping (0,0)-(16,0)-(0,16) -> MUST be Z-rejected! */
            batch[2].triangle.vertices[0].x = 0u;      batch[2].triangle.vertices[0].y = 0u;      batch[2].triangle.vertices[0].z = 0x9000u;
            batch[2].triangle.vertices[1].x = 16u*16u; batch[2].triangle.vertices[1].y = 0u;      batch[2].triangle.vertices[1].z = 0x9000u;
            batch[2].triangle.vertices[2].x = 0u;      batch[2].triangle.vertices[2].y = 16u*16u; batch[2].triangle.vertices[2].z = 0x9000u;
            batch[2].texture.vertices[0].v = 65535u; batch[2].texture.vertices[1].v = 65535u; batch[2].texture.vertices[2].v = 65535u;
            /* Tri 3: BLUE quadrant at disjoint (32,0)-(63,0)-(32,32) z=0x4000 */
            batch[3].triangle.vertices[0].x = 32u*16u; batch[3].triangle.vertices[0].y = 0u;      batch[3].triangle.vertices[0].z = 0x4000u;
            batch[3].triangle.vertices[1].x = 63u*16u; batch[3].triangle.vertices[1].y = 0u;      batch[3].triangle.vertices[1].z = 0x4000u;
            batch[3].triangle.vertices[2].x = 32u*16u; batch[3].triangle.vertices[2].y = 32u*16u; batch[3].triangle.vertices[2].z = 0x4000u;
            batch[3].texture.vertices[0].v = 65535u; batch[3].texture.vertices[1].v = 65535u; batch[3].texture.vertices[2].v = 65535u;

            const int done = bare_gpu_driver_texture_prefix(g_lfb, batch, 4u);
            if (done != 4 || g_mock.exec_3d_count != 4u || g_mock.mmu_faults != 0u)
                return 1213 + (int)g;
            /* (4,4) must be GREEN (Tri 1 z=0x3000 beat Tri 0 z=0x6000 & rejected Tri 2 z=0x9000);
             * (20,4) must be RED (Tri 0); (36,4) must be BLUE (Tri 3)! */
            if (*(const uint16_t *)(g_lfb + 4u * 128u + 4u * 2u)  != 0x07E0u ||
                *(const uint16_t *)(g_lfb + 4u * 128u + 20u * 2u) != 0xF800u ||
                *(const uint16_t *)(g_lfb + 4u * 128u + 36u * 2u) != 0x001Fu ||
                zbuf[4u * 64u + 4u] != 0x3000u)
                return 1216 + (int)g;

            /* 34b: Partial-batch stop when command[2] changes texture offset -> MUST return exactly 2! */
            WgpuTextureTriangleCommand het[3] = { batch[0], batch[1], batch[2] };
            het[2].texture.offset = 0x24000u;
            if (bare_gpu_driver_texture_prefix(g_lfb, het, 3u) != 2)
                return 1219 + (int)g;

            /* 34c: Negative OOB texture -> MUST return 0! */
            WgpuTextureTriangleCommand bad_oob[2] = { batch[0], batch[1] };
            bad_oob[0].texture.offset = 2u * 1024u * 1024u;
            if (bare_gpu_driver_texture_prefix(g_lfb, bad_oob, 2u) != 0)
                return 1222 + (int)g;

            /* 34d (upgraded by P109a): AMD sub-256B texture offset is now batch-staged ONCE and returns 2! */
            if (batch_gpus[g].vid == 0x1002u) {
                WgpuTextureTriangleCommand sub256[2] = { batch[0], batch[1] };
                sub256[0].texture.offset = 0x20040u;
                sub256[1].texture.offset = 0x20040u;
                if (bare_gpu_driver_texture_prefix(g_lfb, sub256, 2u) != 2 || g_live_allocs != 0)
                    return 1225;
            }

            bare_gpu_driver_teardown();
        }
    }

    /* 35. P101/P102 (Exact Non-Zero X Copy DMA Flush Bounds + S3 Suspend Ring Gate + NVIDIA GSP-RM S3 Free & Fail-Free Quarantine):
     *   35a (P101a): Verify bare_gpu_driver_copy() flushes exact [src.x*bpp .. last_row_end] pre-DMA and
     *       [dst.x*bpp .. last_row_end] post-DMA, handles exact LFB-end boundary, and rejects OOB with 0 flushes!
     *   35b (P101b): Verify S3 suspend disarms hw_ring_armed and rejects copy/fill while suspended.
     *   35c (P101b NVIDIA GSP-RM): Verify Turing GSP-RM S3 suspend sends R570.144 FREE RPC (frees==1),
     *       re-allocates cleanly on S3 resume, AND quarantines into safe CPU fallback if FREE RPC fails! */
    {
        reset_mock(0x0300u, 0x8086u, 0x1912u); /* Intel Gen 9 */
        const BareGpuDriverCaps *c35 = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!c35 || !c35->hw_ring_armed) return 1230;

        /* 35a: Non-zero src.x=40, dst.x=80, width=16, height=8, bpp=4, pitch=1024 -> exact span = 7*1024 + 64 = 7232! */
        WgpuRectCommand cp35;
        zero_mem(&cp35, sizeof(cp35));
        cp35.op = WGPU_RECT_COPY;
        cp35.width = 16u; cp35.height = 8u; cp35.pixel_bytes = 4u;
        cp35.src.offset = 0x1000u; cp35.src.pitch = 1024u; cp35.src.x = 40u; cp35.src.y = 4u;
        cp35.dst.offset = 0x1000u; cp35.dst.pitch = 1024u; cp35.dst.x = 80u; cp35.dst.y = 12u;
        g_mock.flush_count = 0u;
        if (!bare_gpu_driver_copy(g_lfb, &cp35)) return 12301;
        const uint8_t *want_src = g_lfb + 0x1000u + 4u * 1024u + 40u * 4u;
        const uint8_t *want_dst = g_lfb + 0x1000u + 12u * 1024u + 80u * 4u;
        const size_t   want_len = (8u - 1u) * 1024u + 16u * 4u;
        bool saw_src = false, saw_dst = false;
        for (uint32_t fi = 0u; fi < g_mock.flush_count && fi < 64u; ++fi) {
            if (g_mock.flush_ptrs[fi] == want_src && g_mock.flush_lens[fi] == want_len) saw_src = true;
            if (g_mock.flush_ptrs[fi] == want_dst && g_mock.flush_lens[fi] == want_len) saw_dst = true;
        }
        if (!saw_src || !saw_dst) return 12302;

        /* 35a boundary: exact last-byte touch of sizeof(g_lfb) succeeds; 1-pixel OOB fails with 0 flushes! */
        WgpuRectCommand cp_end = cp35;
        cp_end.width = 4u; cp_end.height = 2u; cp_end.src.pitch = 16u; cp_end.dst.pitch = 16u;
        cp_end.src.x = 0u; cp_end.src.y = 0u; cp_end.dst.x = 0u; cp_end.dst.y = 0u;
        cp_end.src.offset = 0u;
        cp_end.dst.offset = (uint32_t)(sizeof(g_lfb) - 32u);
        g_mock.flush_count = 0u;
        if (!bare_gpu_driver_copy(g_lfb, &cp_end)) return 12303;
        cp_end.dst.offset = (uint32_t)(sizeof(g_lfb) - 28u); /* 4 bytes past end -> OOB! */
        g_mock.flush_count = 0u;
        if (bare_gpu_driver_copy(g_lfb, &cp_end) || g_mock.flush_count != 0u) return 12304;

        /* 35b: S3 suspend disarms hw_ring_armed and rejects copy/fill with 0 submits! */
        if (!bare_gpu_driver_s3_suspend()) return 1231;
        if (bare_gpu_driver_caps()->hw_ring_armed) return 1232;
        const uint32_t prev_2d = g_mock.exec_2d_count;
        if (bare_gpu_driver_copy(g_lfb, &cp35)) return 1233;
        if (bare_gpu_driver_fill(g_lfb, 1024u, 16u, 8u, 4u, 0x11223344u)) return 1234;
        if (g_mock.exec_2d_count != prev_2d) return 12341;
        if (!bare_gpu_driver_s3_resume() || !bare_gpu_driver_caps()->hw_ring_armed) return 1235;
        if (!bare_gpu_driver_copy(g_lfb, &cp35) || g_mock.exec_2d_count != prev_2d + 1u) return 1236;
        bare_gpu_driver_teardown();

        /* 35c: NVIDIA Turing GSP-RM S3 suspend FREE RPC + S3 resume re-alloc + failed FREE quarantine! */
        reset_mock(0x0300u, 0x10deu, 0x1f02u); /* Turing TU106 */
        g_mock.nv_gsp_ready = false;
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_mock.nv_gsp_rpc_allocs != 7u)
            return 1238;
        /* Normal S3 suspend -> ordered 7 FREE RPCs sent (frees==7), ring disarmed */
        if (!bare_gpu_driver_s3_suspend() || g_mock.nv_gsp_rpc_frees != 7u || bare_gpu_driver_caps()->hw_ring_armed)
            return 1239;
        /* Simulate D3cold power loss on S3 wake -> GSP re-boots and re-allocates 7 handles (total 14) */
        g_mock.nv_gsp_ready = false;
        g_mock.nv_gsp_riscv_active = false;
        if (!bare_gpu_driver_s3_resume() || !bare_gpu_driver_caps()->hw_ring_armed || g_mock.nv_gsp_rpc_allocs != 14u)
            return 1240;
        /* Fault-injected FAILED FREE RPC during S3 suspend -> MUST fail closed, retain mappings/handles & quarantine! */
        const uint8_t *f35_orig = hw_mmu_walk(0x06002000ull);
        g_mock.nv_gsp_fail_free = true;
        if (bare_gpu_driver_s3_suspend()) return 1241;
        if (!bare_gpu_driver_caps()->quarantined || !bare_gpu_driver_caps()->uses_cpu_fallback ||
            bare_gpu_driver_caps()->hw_ring_armed || !f35_orig || hw_mmu_walk(0x06002000ull) != f35_orig)
            return 1242;
        /* Subsequent S3 resume MUST stay safely quarantined while shutdown is unverified! */
        if (bare_gpu_driver_s3_resume() || !bare_gpu_driver_caps()->quarantined || bare_gpu_driver_caps()->hw_ring_armed)
            return 1243;
        /* Clearing fault allows teardown to finish freeing all handles, release DMA & unmap fence cleanly! */
        g_mock.nv_gsp_fail_free = false;
        g_mock.nv_gsp_rpc_fail = false;
        bare_gpu_driver_teardown();
        if (g_mock.nv_gsp_handle_cnt != 0u || hw_mmu_walk(0x06002000ull) != NULL || g_live_allocs != 0)
            return 1244;
    }

    /* 36. P109a AMD Sub-256B Misaligned Textured Triangle Batching (single staging pass for
     *     up to 64 triangles in bare_gpu_driver_texture_prefix + OOM zero-commit/zero-leak) */
    {
        reset_mock(0x0300u, 0x1002u, 0x744cu); /* AMD RDNA 3 */
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 1250;
        const uint32_t c_off = 64u;       /* sub-256B misaligned color */
        const uint32_t d_off = 0x10040u;  /* sub-256B misaligned depth */
        const uint32_t t_off = 0x20080u;  /* sub-256B misaligned texture */
        uint16_t *fb16 = (uint16_t *)(g_lfb + c_off);
        uint16_t *zb16 = (uint16_t *)(g_lfb + d_off);
        uint16_t *tx16 = (uint16_t *)(g_lfb + t_off);
        /* Guard sentinels immediately before misaligned color & depth */
        *(uint16_t *)(g_lfb + c_off - 2u) = 0xBEEFu;
        *(uint16_t *)(g_lfb + d_off - 2u) = 0xCAFEu;
        for (unsigned i = 0u; i < 64u * 64u; ++i) { fb16[i] = 0x1234u; zb16[i] = 0xFFFFu; }
        for (unsigned i = 0u; i < 16u * 16u; ++i) { tx16[i] = 0xF800u; } /* pure red RGB565 */

        WgpuTextureTriangleCommand batch[4];
        zero_mem(batch, sizeof(batch));
        for (unsigned k = 0u; k < 4u; ++k) {
            batch[k].triangle.color_offset = c_off;
            batch[k].triangle.color_pitch = 64u * 2u;
            batch[k].triangle.depth_offset = d_off;
            batch[k].triangle.depth_pitch = 64u * 2u;
            batch[k].triangle.width = 64u;
            batch[k].triangle.height = 64u;
            batch[k].triangle.pixel_bytes = 2u;
            batch[k].triangle.flags = WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_LESS << WGPU_TRIANGLE_COMPARE_SHIFT);
            batch[k].triangle.color = 0xFFFFFFFFu;
            const uint32_t ox = (4u + k * 14u) * 16u;
            batch[k].triangle.vertices[0].x = ox;             batch[k].triangle.vertices[0].y = 4u * 16u;  batch[k].triangle.vertices[0].z = 0x3000u;
            batch[k].triangle.vertices[1].x = ox + 12u * 16u; batch[k].triangle.vertices[1].y = 4u * 16u;  batch[k].triangle.vertices[1].z = 0x3000u;
            batch[k].triangle.vertices[2].x = ox;             batch[k].triangle.vertices[2].y = 16u * 16u; batch[k].triangle.vertices[2].z = 0x3000u;
            batch[k].texture.vertices[0].u = 0u;      batch[k].texture.vertices[0].v = 0u;      batch[k].texture.vertices[0].q = 65535u;
            batch[k].texture.vertices[1].u = 65535u;  batch[k].texture.vertices[1].v = 0u;      batch[k].texture.vertices[1].q = 65535u;
            batch[k].texture.vertices[2].u = 0u;      batch[k].texture.vertices[2].v = 65535u;  batch[k].texture.vertices[2].q = 65535u;
            batch[k].texture.offset = t_off;
            batch[k].texture.pitch = 16u * 2u;
            batch[k].texture.width = 16u;
            batch[k].texture.height = 16u;
            batch[k].texture.pixel_bytes = 2u;
        }
        g_mock.exec_3d_count = 0u;
        const int done = bare_gpu_driver_texture_prefix(g_lfb, batch, 4u);
        if (done != 4 || g_mock.exec_3d_count != 4u || g_mock.spec_rejects != 0u) return 1251;
        if (g_live_allocs != 0) return 1252;
        if (*(uint16_t *)(g_lfb + c_off - 2u) != 0xBEEFu || *(uint16_t *)(g_lfb + d_off - 2u) != 0xCAFEu)
            return 1253;
        /* Verify all 4 triangles rendered red pixels & wrote Z=0x3000 into misaligned buffers */
        for (unsigned k = 0u; k < 4u; ++k) {
            const unsigned px = 4u + k * 14u + 2u;
            const unsigned py = 6u;
            if (fb16[py * 64u + px] != 0xF800u || zb16[py * 64u + px] != 0x3000u) return 1254 + (int)k;
        }
        /* Negative OOM during AMD misaligned batch staging -> returns 0 with 0 submits & 0 leaks */
        g_mock.exec_3d_count = 0u;
        g_fail_malloc = true;
        const int oom_done = bare_gpu_driver_texture_prefix(g_lfb, batch, 4u);
        g_fail_malloc = false;
        if (oom_done != 0 || g_mock.exec_3d_count != 0u || g_live_allocs != 0) return 1258;
        bare_gpu_driver_teardown();
    }

    /* 37. P110 AMD Contiguous Fullscreen + Tall Strip 2D BLT & Overlapping Copy Scroll Safety */
    {
        /* 37a: AMD RDNA 3 contiguous 640x480x4 fill (1 single DMA_DATA packet!) + tall non-contiguous 64x150 strip fill */
        reset_mock(0x0300u, 0x1002u, 0x744cu); /* AMD RDNA 3 */
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 1260;
        g_mock.exec_2d_count = 0u;
        if (!bare_gpu_driver_fill(g_lfb, 640u * 4u, 640u, 480u, 4u, 0x11223344u)) return 1261;
        if (g_mock.exec_2d_count != 1u || *(uint32_t *)g_lfb != 0x11223344u) return 1262;
        /* Non-contiguous tall fill (150 rows > 64-row single-packet cap -> 3 strips of 64+64+22) */
        g_mock.exec_2d_count = 0u;
        if (!bare_gpu_driver_fill(g_lfb, 1024u, 64u, 150u, 4u, 0x55667788u)) return 1263;
        if (g_mock.exec_2d_count != 150u) return 1264;
        bare_gpu_driver_teardown();

        /* AMD TeraScale 2 contiguous 640x480x2 fill (614,400 B <= 2 MiB - 1 -> 1 single CP_DMA packet!) */
        reset_mock(0x0300u, 0x1002u, 0x6898u); /* AMD TeraScale 2 */
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 1265;
        g_mock.exec_2d_count = 0u;
        if (!bare_gpu_driver_fill(g_lfb, 640u * 2u, 640u, 480u, 2u, 0xF800u)) return 1266;
        if (g_mock.exec_2d_count != 1u) return 1267;
        bare_gpu_driver_teardown();

        /* 37b: Overlapping downward & rightward WGPU_RECT_COPY via production wgpu_platform_backend */
        static const struct { uint16_t v, d; } ov_gpus[2] = {
            {0x8086u, 0x1912u}, /* Intel Gen 9 */
            {0x1002u, 0x744cu}, /* AMD RDNA 3 */
        };
        for (unsigned g = 0u; g < 2u; ++g) {
            reset_mock(0x0300u, ov_gpus[g].v, ov_gpus[g].d);
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 1270 + (int)g;
            /* Pattern: row y has unique marker (0x1000 + y) in every pixel */
            uint32_t *px = (uint32_t *)g_lfb;
            for (unsigned y = 0u; y < 20u; ++y)
                for (unsigned x = 0u; x < 16u; ++x)
                    px[y * 16u + x] = 0x10000000u + (y << 8) + x;
            /* Downward overlapping scroll: src.y=0 -> dst.y=4, height=12 */
            WgpuRectCommand down;
            zero_mem(&down, sizeof(down));
            down.op = WGPU_RECT_COPY; down.pixel_bytes = 4u;
            down.width = 16u; down.height = 12u;
            down.src.pitch = 64u; down.dst.pitch = 64u;
            down.src.y = 0u; down.dst.y = 4u;
            g_mock.exec_2d_count = 0u;
            if (bare_gpu_driver_copy(g_lfb, &down) || g_mock.exec_2d_count != 0u) return 1272 + (int)g;
            if (be.rectangle(be.opaque, &down) != WGPU_SUBMIT_OK) return 1274 + (int)g;
            for (unsigned y = 0u; y < 12u; ++y) {
                if (px[(y + 4u) * 16u + 3u] != (0x10000000u + (y << 8) + 3u)) return 1276 + (int)g;
            }
            /* Rightward overlapping intra-row copy: src.x=0 -> dst.x=2, width=8, height=4 */
            for (unsigned x = 0u; x < 16u; ++x) px[x] = 0x2000u + x;
            WgpuRectCommand right;
            zero_mem(&right, sizeof(right));
            right.op = WGPU_RECT_COPY; right.pixel_bytes = 4u;
            right.width = 8u; right.height = 4u;
            right.src.pitch = 64u; right.dst.pitch = 64u;
            right.src.x = 0u; right.dst.x = 2u;
            g_mock.exec_2d_count = 0u;
            if (bare_gpu_driver_copy(g_lfb, &right) || g_mock.exec_2d_count != 0u) return 1278 + (int)g;
            if (be.rectangle(be.opaque, &right) != WGPU_SUBMIT_OK) return 1280 + (int)g;
            for (unsigned x = 0u; x < 8u; ++x) {
                if (px[x + 2u] != (0x2000u + x)) return 1282 + (int)g;
            }
            bare_gpu_driver_teardown();
        }
    }

    /* 38. P111 NVIDIA Copy Engine SET_REMAP_COMPONENTS (0x708) + Pixel LINE_LENGTH_IN Spec Proof */
    {
        BareGpuProfile ada_prof;
        if (!bare_gpu_classify(0x10deu, 0x2684u, &ada_prof)) return 1290;
        BareGpuRectOp rop;
        zero_mem(&rop, sizeof(rop));
        rop.width_px = 80u; rop.height_px = 40u; rop.bpp = 4u;
        rop.src_pitch = 320u; rop.dst_pitch = 320u;
        rop.dst_gpu = 0x10000ull; rop.fence_gpu = 0x6002000ull; rop.fence_value = 7u;
        rop.fill_color = 0xAABBCCDDu; rop.is_fill = true;
        uint32_t pkt[32];
        const size_t n4 = bare_gpu_nvidia_encode_rect(&ada_prof, &rop, pkt, 32u);
        /* Layout: 0x25C(2) + 0x240(4) + 0x400(9) + 0x700(2) + 0x708(2) + 0x300(2) = 21 dwords */
        if (n4 != 21u) return 1291;
        /* LINE_LENGTH_IN at pkt[13] must be width_px (80), NOT row_bytes (320)! */
        if (pkt[13] != 80u || pkt[16] != 0xAABBCCDDu || pkt[18] != 0x00036664u) return 1292;
        /* bpp=2 (RGB565) -> COMPONENT_SIZE=1 (TWO) -> 0x00016664 */
        rop.bpp = 2u; rop.dst_pitch = 160u;
        const size_t n2 = bare_gpu_nvidia_encode_rect(&ada_prof, &rop, pkt, 32u);
        if (n2 != 21u || pkt[13] != 80u || pkt[18] != 0x00016664u) return 1293;
        /* COPY (is_fill=false) -> 17 dwords, LINE_LENGTH_IN = row_bytes (160), no 0x700/0x708 */
        rop.is_fill = false; rop.src_pitch = 160u; rop.src_gpu = 0x20000ull;
        const size_t nc = bare_gpu_nvidia_encode_rect(&ada_prof, &rop, pkt, 32u);
        if (nc != 17u || pkt[13] != 160u) return 1294;
        /* Live driver fill on NVIDIA Fermi (90B5) & Ada (C8B5) with strict 0x708 mock check */
        reset_mock(0x0300u, 0x10deu, 0x06c0u); /* Fermi */
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 1295;
        g_mock.exec_2d_count = 0u; g_mock.spec_rejects = 0u;
        if (!bare_gpu_driver_fill(g_lfb, 320u, 80u, 40u, 4u, 0x12345678u)) return 1296;
        if (g_mock.exec_2d_count != 1u || g_mock.spec_rejects != 0u || *(uint32_t *)g_lfb != 0x12345678u) return 1297;
        bare_gpu_driver_teardown();
    }

    /* 39. P112/P164 Intel Xe-LP (7-DW XY_COLOR_BLT) & Xe-HPG/Xe2 (16-DW XY_FAST_COLOR_BLT MOCS+SYS) Spec Proof */
    {
        static const struct { uint16_t did; uint32_t exp_dw; bool is_fast; uint32_t exp_mocs; } xe_cases[3] = {
            {0x9a49u,  7u, false, 0u}, /* Xe-LP (Gen 12.0 < 12.55: 7-DW XY_COLOR_BLT per Linux intel_migrate.c) */
            {0x56a0u, 16u, true,  6u}, /* Xe-HPG (DG2 12.55: 16-DW XY_FAST_COLOR_BLT, MOCS=6, DW6=SYS) */
            {0xe20bu, 16u, true,  2u}, /* Xe2 (Battlemage: 16-DW XY_FAST_COLOR_BLT, MOCS=2, DW6=SYS) */
        };
        for (unsigned c = 0u; c < 3u; ++c) {
            BareGpuProfile xp;
            if (!bare_gpu_classify(0x8086u, xe_cases[c].did, &xp)) return 1300 + (int)c;
            BareGpuRectOp rop;
            zero_mem(&rop, sizeof(rop));
            rop.width_px = 64u; rop.height_px = 32u; rop.bpp = 4u;
            rop.dst_pitch = 256u; rop.dst_gpu = 0x10000ull; rop.fence_gpu = 0x6002000ull;
            rop.fence_value = 9u; rop.fill_color = 0xDEADBEEFu; rop.is_fill = true;
            uint32_t pkt[32];
            const size_t n4 = bare_gpu_intel_encode_rect(&xp, &rop, pkt, 32u);
            if (xe_cases[c].is_fast) {
                if (n4 != xe_cases[c].exp_dw + 6u || ((pkt[0] >> 19) & 7u) != 2u ||
                    pkt[1] != ((xe_cases[c].exp_mocs << 21) | 255u) || pkt[6] != (1u << 31))
                    return 1303 + (int)c;
            } else {
                if (n4 != xe_cases[c].exp_dw + 6u || ((pkt[0] >> 22) & 0x7Fu) != 0x50u)
                    return 1303 + (int)c;
            }
            rop.bpp = 2u; rop.dst_pitch = 128u;
            const size_t n2 = bare_gpu_intel_encode_rect(&xp, &rop, pkt, 32u);
            if (xe_cases[c].is_fast) {
                if (n2 != xe_cases[c].exp_dw + 6u || ((pkt[0] >> 19) & 7u) != 1u ||
                    pkt[1] != ((xe_cases[c].exp_mocs << 21) | 127u) || pkt[6] != (1u << 31))
                    return 1306 + (int)c;
            } else {
                if (n2 != xe_cases[c].exp_dw + 6u || ((pkt[0] >> 22) & 0x7Fu) != 0x50u)
                    return 1306 + (int)c;
            }
            /* Negative: dst_pitch == 0 must return 0 (no underflow to 0x3ffff) */
            rop.dst_pitch = 0u;
            if (bare_gpu_intel_encode_rect(&xp, &rop, pkt, 32u) != 0u) return 1309 + (int)c;
            /* Live driver fill on Xe-LP / Xe-HPG / Xe2 with strict decoder */
            reset_mock(0x0300u, 0x8086u, xe_cases[c].did);
            if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 1312 + (int)c;
            g_mock.exec_2d_count = 0u; g_mock.spec_rejects = 0u;
            if (!bare_gpu_driver_fill(g_lfb, 256u, 64u, 32u, 4u, 0xCAFEBABEu)) return 1315 + (int)c;
            if (g_mock.exec_2d_count != 1u || g_mock.spec_rejects != 0u || *(uint32_t *)g_lfb != 0xCAFEBABEu)
                return 1318 + (int)c;
            bare_gpu_driver_teardown();
        }
    }

    /* 40. P113 Intel RING_TAIL QWORD Alignment (MBZ [2:0]) + arm_native_hw_ring Rollback Proof */
    {
        /* 40a: Odd-dword Intel BLT streams (Gen 7.5=11dw, Gen 9=13dw, Xe-LP=17dw) MUST pad with MI_NOOP
         * so RING_TAIL & 7 == 0 on every submission (verified by strict tail_b & 7 check above!). */
        static const uint16_t intel_odd_dids[3] = { 0x0412u /* Gen 7.5 */, 0x1912u /* Gen 9 */, 0x9a49u /* Xe-LP */ };
        for (unsigned i = 0u; i < 3u; ++i) {
            reset_mock(0x0300u, 0x8086u, intel_odd_dids[i]);
            if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 1320 + (int)i;
            g_mock.exec_2d_count = 0u; g_mock.spec_rejects = 0u;
            if (!bare_gpu_driver_fill(g_lfb, 256u, 64u, 16u, 4u, 0x13572468u)) return 1323 + (int)i;
            if (g_mock.exec_2d_count != 1u || g_mock.spec_rejects != 0u) return 1326 + (int)i;
            if ((g_mock.intel_bcs_tail & 7u) != 0u) return 1329 + (int)i;
            bare_gpu_driver_teardown();
        }
        /* Negative check: directly writing odd-dword tail 44 (44 & 7 == 4) to BCS RING_TAIL MUST be rejected! */
        reset_mock(0x0300u, 0x8086u, 0x1912u);
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 1332;
        g_mock.spec_rejects = 0u;
        mock_mmio_w32(NULL, 0u, 0x00022030u, 44u);
        if (g_mock.spec_rejects != 1u) return 1333;
        bare_gpu_driver_teardown();

        /* 40b: NVIDIA Turing GSP-RM channel allocated, then program_hw_page_tables fails (zero LFB) ->
         * arm_native_hw_ring() MUST send R570.144 FREE RPCs (nv_gsp_rpc_frees == 7) instead of leaking! */
        reset_mock(0x0300u, 0x10deu, 0x1f02u);
        g_mock.nv_gsp_ready = false;
        g_mock.mmio_dead = false;
        /* Pass >64 MiB LFB size so program_hw_page_tables() fails AFTER GSP-RM allocated its 7 handles! */
        if (bare_gpu_driver_probe(g_lfb, 65u * 1024u * 1024u)->hw_ring_armed) return 1335;
        if (g_mock.nv_gsp_rpc_allocs != 7u || g_mock.nv_gsp_rpc_frees != 7u) return 1336;
        bare_gpu_driver_teardown();
    }

    /* 41. P114 Multi-Page HW Table DMA Limit + NVIDIA PT/PD Flush + S3 Depth/Tex Offset-0 Cache Reset */
    {
        /* 41a: Multi-page HW table (AMD GART PT = 308 KiB) starts below max_dma_addr but ends ABOVE ->
         * MUST fail closed (hw_ring_armed == false) and unmap cleanly (dma_active_mappings == 0, g_iova_live == 0)! */
        reset_mock(0x0300u, 0x1002u, 0x744cu); /* AMD RDNA 3 */
        iova_reset(0x20000000ull, -1);
        BareGpuDmaOps tight_ops = g_dma_ops;
        tight_ops.map_dma = mock_iova_map_dma;
        tight_ops.unmap_dma = mock_iova_unmap_dma;
        /* iova_reset(0x20000000) allocates IOVAs starting at 0x20000000; cap max_dma_addr at 0x20020000 (128 KiB)
         * so a 308 KiB GART PT starts within limit (iova + 4095 <= 0x20020000) but ends past it! */
        tight_ops.max_dma_addr = 0x20020000ull;
        g_mock.iommu_active = true;
        bare_gpu_driver_set_dma_ops(&tight_ops);
        const BareGpuDriverCaps *c41 = bare_gpu_driver_probe(g_lfb, 65536u);
        if (c41->hw_ring_armed || c41->dma_active_mappings != 0u || g_iova_live != 0u) return 1340;
        bare_gpu_driver_teardown();
        g_iova_active = false;

        /* 41b: NVIDIA Fermi program_hw_page_tables() MUST flush nv_mmu_pt (315392 B) and nv_mmu_pd (4096 B) */
        reset_mock(0x0300u, 0x10deu, 0x06c0u); /* Fermi */
        g_mock.flush_count = 0u;
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 1341;
        bool saw_nv_pt_flush = false;
        bool saw_nv_pd_flush = false;
        for (unsigned f = 0u; f < g_mock.flush_count && f < 64u; ++f) {
            if (g_mock.flush_lens[f] == 77u * 4096u) saw_nv_pt_flush = true;
            if (g_mock.flush_lens[f] == 4096u) saw_nv_pd_flush = true;
        }
        if (!saw_nv_pt_flush || !saw_nv_pd_flush) return 1342;
        bare_gpu_driver_teardown();

        /* 41c: Depth at offset 0 -> S3 suspend/resume -> re-draw depth at offset 0 MUST remap PTEs cleanly! */
        reset_mock(0x0300u, 0x8086u, 0x1912u); /* Intel Gen 9 */
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 1343;
        WgpuTriangleCommand t41;
        zero_mem(&t41, sizeof(t41));
        t41.color_offset = 0x10000u; t41.color_pitch = 64u * 2u;
        t41.depth_offset = 0u;       t41.depth_pitch = 64u * 2u; /* depth at offset 0! */
        t41.width = 64u; t41.height = 64u; t41.pixel_bytes = 2u;
        t41.flags = WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_LESS << WGPU_TRIANGLE_COMPARE_SHIFT);
        t41.color = 0xFFFF0000u;
        t41.vertices[0].x = 0u;      t41.vertices[0].y = 0u;      t41.vertices[0].z = 0x2000u;
        t41.vertices[1].x = 32u*16u; t41.vertices[1].y = 0u;      t41.vertices[1].z = 0x2000u;
        t41.vertices[2].x = 0u;      t41.vertices[2].y = 32u*16u; t41.vertices[2].z = 0x2000u;
        for (unsigned i = 0u; i < 64u * 64u; ++i) ((uint16_t *)g_lfb)[i] = 0xFFFFu;
        if (!bare_gpu_driver_triangle(g_lfb, &t41, NULL)) return 1344;
        if (!bare_gpu_driver_s3_suspend()) return 1345;
        if (!bare_gpu_driver_s3_resume()) return 1346;
        /* After S3 resume, depth_mapped_bytes must be 0 until remapped; re-drawing at depth_offset=0 MUST succeed! */
        if (bare_gpu_driver_caps()->depth_mapped_bytes != 0u) return 1347;
        g_mock.mmu_faults = 0u; g_mock.exec_3d_count = 0u;
        for (unsigned i = 0u; i < 64u * 64u; ++i) ((uint16_t *)g_lfb)[i] = 0xFFFFu;
        if (!bare_gpu_driver_triangle(g_lfb, &t41, NULL)) return 1348;
        if (g_mock.mmu_faults != 0u || g_mock.exec_3d_count != 1u || bare_gpu_driver_caps()->depth_mapped_bytes == 0u)
            return 1349;
        bare_gpu_driver_teardown();
    }

    /* 42. P115 Partial GSP-RM RPC Free + Early IOMMU Detach + Modeset EDID/64b/Rollback + 3D NULL GPU Addr */
    {
        /* 42a: NVIDIA Turing GSP-RM RPC #1 (NV0000 root) succeeds, RPC #2 (NV0080) fails ->
         * MUST send FREE (fn=10) root RPC in fail_detach (nv_gsp_rpc_allocs == 2, nv_gsp_rpc_frees == 1)! */
        reset_mock(0x0300u, 0x10deu, 0x1f02u);
        g_mock.nv_gsp_ready = false;
        g_mock.nv_gsp_fail_on_seq = 2u; /* Fail on RPC seq 2 (NV0080) after seq 1 (NV0000) succeeds */
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 1351;
        if (g_mock.nv_gsp_rpc_allocs != 2u || g_mock.nv_gsp_rpc_frees != 1u) return 1352;
        bare_gpu_driver_teardown();

        /* 42b: VESA E-EDID 1.4 sync validation + 64-bit fb_gpu_addr rejection + failed modeset rollback */
        uint8_t edid42[128];
        zero_mem(edid42, sizeof(edid42));
        edid42[1] = 0xFFu; edid42[2] = 0xFFu; edid42[3] = 0xFFu;
        edid42[4] = 0xFFu; edid42[5] = 0xFFu; edid42[6] = 0xFFu;
        edid42[18] = 1u; edid42[19] = 4u;
        /* 1024x768 @ 65 MHz: hactive=1024, hblank=320, vactive=768, vblank=38, hsync_off=24, hsync_w=136, vsync_off=3, vsync_w=6 */
        edid42[54] = 0x64u; edid42[55] = 0x19u;
        edid42[56] = 0x00u; edid42[57] = 0x40u; edid42[58] = 0x41u;
        edid42[59] = 0x00u; edid42[60] = 0x26u; edid42[61] = 0x30u;
        edid42[62] = 0x18u; edid42[63] = 0x88u; edid42[64] = 0x36u; edid42[65] = 0x00u;
        uint8_t sum42 = 0u;
        for (unsigned i = 0u; i < 127u; ++i) sum42 = (uint8_t)(sum42 + edid42[i]);
        edid42[127] = (uint8_t)(0u - sum42);
        BareGpuEdidTiming tim42;
        if (!bare_gpu_parse_edid(edid42, &tim42) || !tim42.valid) return 1353;
        /* Negative: zero hsync width -> MUST fail */
        uint8_t bad_edid[128];
        for (unsigned i = 0u; i < 128u; ++i) bad_edid[i] = edid42[i];
        bad_edid[63] = 0u;
        sum42 = 0u;
        for (unsigned i = 0u; i < 127u; ++i) sum42 = (uint8_t)(sum42 + bad_edid[i]);
        bad_edid[127] = (uint8_t)(0u - sum42);
        if (bare_gpu_parse_edid(bad_edid, &tim42)) return 1354;
        /* Negative: hsync_off + hsync_w > hblank -> MUST fail */
        for (unsigned i = 0u; i < 128u; ++i) bad_edid[i] = edid42[i];
        bad_edid[62] = 200u; bad_edid[63] = 200u; /* 400 > 320 */
        sum42 = 0u;
        for (unsigned i = 0u; i < 127u; ++i) sum42 = (uint8_t)(sum42 + bad_edid[i]);
        bad_edid[127] = (uint8_t)(0u - sum42);
        if (bare_gpu_parse_edid(bad_edid, &tim42)) return 1355;

        /* Re-parse valid EDID and test 64-bit fb_gpu_addr fail-closed + failed rollback safety */
        if (!bare_gpu_parse_edid(edid42, &tim42)) return 1356;
        BareGpuProfile prof42;
        if (!bare_gpu_classify(0x8086u, 0x1912u, &prof42)) return 1357;
        BareGpuModesetPlan plan42;
        /* Negative: >4 GiB fb_gpu_addr MUST be rejected (never truncated to 32-bit!) */
        if (bare_gpu_build_modeset_plan(&prof42, BARE_CONN_HDMI, 0u, &tim42, 0x100001000ull, 4u, &plan42))
            return 1358;
        if (!bare_gpu_build_modeset_plan(&prof42, BARE_CONN_HDMI, 0u, &tim42, 0x00100000ull, 4u, &plan42))
            return 1359;
        MockModesetHw ms_hw; zero_mem(&ms_hw, sizeof(ms_hw));
        BareGpuModesetOps ms_ops = { mock_ms_write, mock_ms_read, NULL, mock_ms_hda, &ms_hw };
        BareGpuModesetState ms_st; zero_mem(&ms_st, sizeof(ms_st));
        if (!bare_gpu_modeset_commit(&ms_st, &ms_ops, &plan42)) return 1360;
        if (!ms_st.has_active || !ms_st.hda_audio_active || ms_hw.hda_enable_calls != 1u) return 1361;
        /* Now inject write failure so BOTH new commit AND rollback fail -> MUST clear has_active & NOT re-enable HDA! */
        ms_hw.fail_writes = true;
        if (bare_gpu_modeset_commit(&ms_st, &ms_ops, &plan42)) return 1362;
        if (ms_st.has_active || ms_st.hda_audio_active || ms_hw.hda_enable_calls != 1u) return 1363;

        /* 42c: gpu_3d_pipeline.c MUST allow color_gpu == 0 (GPU_VA_FB_PAGE=0) but reject DEPTH_TEST with depth_gpu == 0 */
        static uint32_t st42[1024], out42[256];
        BareGpuTriOp op42; zero_mem(&op42, sizeof(op42));
        op42.state_cpu = st42; op42.state_gpu = 0x20000000ull; op42.shader_gpu = 0x20010000ull;
        op42.width = 64u; op42.height = 64u; op42.bpp = 4u; op42.color_pitch = 256u;
        op42.color_gpu = 0ull; /* Valid GPU_VA_FB_PAGE=0 */
        if (bare_gpu_encode_triangle(&prof42, &op42, out42, 256u) == 0u) return 1364;
        op42.flags = BARE_GPU_3D_DEPTH_TEST; op42.depth_pitch = 128u; op42.depth_func = 2u;
        op42.depth_gpu = 0ull; /* NULL depth_gpu with DEPTH_TEST MUST fail */
        if (bare_gpu_encode_triangle(&prof42, &op42, out42, 256u) != 0u) return 1365;
        op42.depth_gpu = 0x04000000ull;
        if (bare_gpu_encode_triangle(&prof42, &op42, out42, 256u) == 0u) return 1366;
    }

    /* 43. P116 Bit-Exact Intel BLEND_STATE/COLOR_CALC_STATE (WyseDOS v9x_intel_gen8_blend / Mesa gen80.xml)
     *     & AMD CB_BLEND0_CONTROL (sid.h BLEND_DST_COLOR=8) Verification */
    {
        static uint32_t st43[1024], out43[256];
        BareGpuProfile p_intel, p_amd;
        if (!bare_gpu_classify(0x8086u, 0x1912u, &p_intel)) return 1370; /* Intel Gen 9 */
        if (!bare_gpu_classify(0x1002u, 0x744cu, &p_amd))   return 1371; /* AMD RDNA 3 */

        BareGpuTriOp op43; zero_mem(&op43, sizeof(op43));
        op43.state_cpu = st43; op43.state_gpu = 0x20000000ull; op43.shader_gpu = 0x20010000ull;
        op43.color_gpu = 0x10000000ull; op43.width = 64u; op43.height = 64u; op43.bpp = 4u; op43.color_pitch = 256u;

        /* Kabini must program the single-RB mapping and never hand a
         * linear guest Z16 buffer to the tiled depth backend. */
        BareGpuProfile kabini;
        if (!bare_gpu_classify(0x1002u, 0x9837u, &kabini)) return 2501;
        BareGpuTriOp ko = op43;
        ko.bpp = 2u; ko.color_pitch = 128u;
        size_t kn = bare_gpu_encode_triangle(&kabini, &ko, out43, 256u);
        if (!kn || kn > 256u) return 2502;
        bool raster = false, rgb565 = false, ps_regs = false;
        for (size_t j = 0; j < kn; j += ((out43[j] >> 16) & 0x3fffu) + 2u) {
            if (j + 3 < kn && out43[j] == 0xc0026900u && out43[j+1] == 0xd4u)
                raster = !out43[j+2] && !out43[j+3];
            if (j + 6 < kn && out43[j] == 0xc0066900u && out43[j+1] == 0x318u)
                rgb565 = ((out43[j+6] >> 2) & 31u) == 16u;
            if (j + 4 < kn && out43[j] == 0xc0047600u && out43[j+1] == 8u)
                ps_regs = (out43[j+4] & 0x3ffu) == 0x82u;
        }
        if (!raster || !rgb565 || !ps_regs) return 2503;
        ko.flags = BARE_GPU_3D_DEPTH_TEST; ko.depth_gpu = 0x04000000ull;
        ko.depth_pitch = 128u; ko.depth_func = WGPU_DEPTH_LESS;
        if (bare_gpu_encode_triangle(&kabini, &ko, out43, 256u)) return 2504;

        ko.depth_gpu = GFX7_DEPTH_STAGE_PAGE * 4096ull;
        kn = bare_gpu_encode_triangle(&kabini, &ko, out43, 256u);
        if (!kn || kn > 256u) return 2505;
        bool mode_ok = false, size_ok = false, slice_ok = false;
        for (size_t j = 0; j + 2 < kn; j += ((out43[j] >> 16) & 0x3fffu) + 2u) {
            if (out43[j] == 0xc0016900u && out43[j+1] == 0xfu)
                mode_ok = out43[j+2] == 0x20u;
            if (out43[j] == 0xc0076900u && out43[j+1] == 0x10u && j + 8 < kn)
                size_ok = out43[j+8] == (7u | (7u << 11));
            if (out43[j] == 0xc0016900u && out43[j+1] == 0x17u)
                slice_ok = out43[j+2] == 63u;
        }
        if (!mode_ok || !size_ok || !slice_ok) return 2506;
        ko.depth_pitch = 126u;
        if (bare_gpu_encode_triangle(&kabini, &ko, out43, 256u)) return 2507;
        /* Invert Morton order independently, including rectangular tile grids. */
        for (unsigned tiles = 1; tiles <= 9; ++tiles) {
            for (unsigned i = 0; i < tiles * 5u * 64u; ++i) {
                unsigned x = ((i / 64u) % tiles) * 8u, y = (i / (64u * tiles)) * 8u;
                for (unsigned bit = 0; bit < 3; ++bit) {
                    x |= ((i >> (bit * 2u)) & 1u) << bit;
                    y |= ((i >> (bit * 2u + 1u)) & 1u) << bit;
                }
                if (gfx7_z16_offset(x, y, tiles * 16u) != 2u * i) return 2508;
            }
        }

        /* 43a: Intel BLEND OFF -> bld[0]=0, bld[1]=(ONE<<26)|(ZERO<<21)=0x06200000, bld[2]=2 (Pre-Blend Clamp) */
        if (bare_gpu_encode_triangle(&p_intel, &op43, out43, 256u) == 0u) return 1372;
        if (st43[0x100u/4u + 0u] != 0u ||
            st43[0x100u/4u + 1u] != ((0x01u << 26) | (0x11u << 21)) ||
            st43[0x100u/4u + 2u] != 2u) return 1373;

        /* 43b: Intel ALPHA BLEND (SRC_ALPHA=0x03, INV_SRC_ALPHA=0x13) + ALPHA_TEST (GREATER=5, ref=0x80 UNORM8)
         *      + 3DSTATE_PS_BLEND (0x784D) + 3DSTATE_PS_EXTRA (0x784F: Valid|KillsPixel|AttrEnable)
         *      + 3DSTATE_WM_DEPTH_STENCIL (0x784E) with WGPU_DEPTH_ALWAYS(8) masked to 0 (no StencilEnable bit 8!) */
        op43.flags = BARE_GPU_3D_ALPHA_BLEND | BARE_GPU_3D_DEPTH_TEST;
        op43.depth_gpu = 0x04000000ull; op43.depth_pitch = 128u; op43.depth_func = WGPU_DEPTH_ALWAYS;
        op43.wgpu_flags = WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) |
                          (0x80u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
        const size_t in43 = bare_gpu_encode_triangle(&p_intel, &op43, out43, 256u);
        if (in43 == 0u) return 1374;
        if (st43[0x100u/4u + 0u] != ((1u << 27) | (5u << 24))) return 1375;
        if (st43[0x100u/4u + 1u] != ((1u << 31) | (0x03u << 26) | (0x13u << 21) | (0x03u << 13) | (0x13u << 8)))
            return 1376;
        if (st43[0x180u/4u + 0u] != 0u || st43[0x180u/4u + 1u] != 0x80u) return 1377;
        bool saw_ps_blend = false, saw_ps_extra = false, saw_wmds = false;
        const uint32_t exp_ps_blend = (1u << 30) | (1u << 29) | (0x03u << 24) | (0x13u << 19) |
                                      (0x03u << 14) | (0x13u << 9) | (1u << 8);
        const uint32_t exp_ps_extra = (1u << 31) | (1u << 28) | (1u << 8);
        for (size_t i = 0u; i + 1u < in43; ++i) {
            const uint32_t sub = (out43[i] >> 16) & 0xFFFFu;
            if (sub == 0x784Du) { if (out43[i + 1u] != exp_ps_blend) return 1383; saw_ps_blend = true; }
            if (sub == 0x784Fu) { if (out43[i + 1u] != exp_ps_extra) return 1384; saw_ps_extra = true; }
            if (sub == 0x784Eu) { if (out43[i + 1u] != 2u) return 1385; saw_wmds = true; } /* ALWAYS=0<<5 | DepthTest=2, bit8=0! */
        }
        if (!saw_ps_blend || !saw_ps_extra || !saw_wmds) return 1386;
        op43.flags = BARE_GPU_3D_ALPHA_BLEND; op43.depth_gpu = 0ull;

        /* 43c: Intel MULTIPLY (DST_COLOR=0x05, ZERO=0x11) */
        op43.wgpu_flags = WGPU_TRIANGLE_BLEND_MULTIPLY;
        if (bare_gpu_encode_triangle(&p_intel, &op43, out43, 256u) == 0u) return 1378;
        if (st43[0x100u/4u + 1u] != ((1u << 31) | (0x05u << 26) | (0x11u << 21) | (0x05u << 13) | (0x11u << 8)))
            return 1379;

        /* 43d: AMD CB_BLEND0_CONTROL (0x01E0): MULTIPLY MUST encode BLEND_DST_COLOR=8 (NOT BLEND_DST_ALPHA=6!) */
        const size_t an = bare_gpu_encode_triangle(&p_amd, &op43, out43, 256u);
        if (an == 0u) return 1380;
        bool saw_amd_mul = false;
        for (size_t i = 0u; i + 2u < an; ++i) {
            if (out43[i] == ((3u << 30) | (1u << 16) | (0x69u << 8)) && out43[i + 1u] == 0x01E0u) {
                if (out43[i + 2u] != ((1u << 31) | (1u << 30) | 8u)) return 1381;
                saw_amd_mul = true;
            }
        }
        if (!saw_amd_mul) return 1382;
    }

    /* 44. P117 Intel Gen4.5..Xe3 3DSTATE_DRAWING_RECTANGLE, VERTEX_BUFFERS AddressModifyEnable,
     *     3DSTATE_SBE ForceURBReadLength/ReadOffset[10:5], SAMPLE_MASK=1, MULTISAMPLE & RASTER */
    {
        static uint32_t st44[1024], out44[256];
        BareGpuProfile p_gen9;
        if (!bare_gpu_classify(0x8086u, 0x1912u, &p_gen9)) return 1390;
        BareGpuTriOp op44; zero_mem(&op44, sizeof(op44));
        op44.state_cpu = st44; op44.state_gpu = 0x20000000ull; op44.shader_gpu = 0x20010000ull;
        op44.color_gpu = 0x10000000ull; op44.width = 64u; op44.height = 48u; op44.bpp = 4u; op44.color_pitch = 256u;
        /* Negative: buffer too small (< 216 dwords) MUST fail closed */
        if (bare_gpu_encode_triangle(&p_gen9, &op44, out44, 192u) != 0u) return 1391;
        const size_t n44 = bare_gpu_encode_triangle(&p_gen9, &op44, out44, 256u);
        if (n44 == 0u) return 1392;
        bool saw_rect = false, saw_vb = false, saw_sbe = false, saw_smask = false, saw_raster = false;
        for (size_t i = 0u; i < n44; ++i) {
            const uint32_t sub = (out44[i] >> 16) & 0xFFFFu;
            if (sub == 0x7900u && i + 3u < n44) {
                if (out44[i + 1u] != 0u || out44[i + 2u] != ((47u << 16) | 63u)) return 1393;
                saw_rect = true;
            } else if (sub == 0x7808u && i + 4u < n44) {
                if ((out44[i + 1u] & (1u << 14)) == 0u) return 1394;
                saw_vb = true;
            } else if (sub == 0x781Fu && i + 1u < n44) {
                if ((out44[i + 1u] & ((1u << 29) | (1u << 28))) != ((1u << 29) | (1u << 28)) ||
                    ((out44[i + 1u] >> 5) & 0x3Fu) != 1u) return 1395;
                saw_sbe = true;
            } else if (sub == 0x7818u && i + 1u < n44) {
                if (out44[i + 1u] != 1u) return 1396;
                saw_smask = true;
            } else if (sub == 0x7850u && i + 4u < n44) {
                if (out44[i + 1u] != ((1u << 21) | (1u << 16))) return 1397;
                saw_raster = true;
            }
        }
        if (!saw_rect || !saw_vb || !saw_sbe || !saw_smask || !saw_raster) return 1398;
    }

    /* 45. P118 Official NVIDIA open-gpu-doc cl9097.h 3D Method Audit (Tesla..Blackwell):
     *     SET_BLEND(0) 0x1360, SET_BLEND_COLOR_OP/SRC/DST 0x1340..0x1348, SET_DEPTH_TEST/WRITE/FUNC 0x12CC/0x12E8/0x130C,
     *     SET_ALPHA_TEST/REF/FUNC 0x12EC/0x1310/0x1314, SET_VERTEX_ATTRIBUTE_A 0x1160 (NUM_FLOAT=7),
     *     SET_ZT_SIZE 0x1228, un-swapped TSC=0x155C / TIC=0x1574, and NV9097_END=0x1614! */
    {
        static uint32_t st45[1024], out45[256];
        BareGpuProfile p_ada;
        if (!bare_gpu_classify(0x10deu, 0x2684u, &p_ada)) return 1400;
        BareGpuTriOp op45; zero_mem(&op45, sizeof(op45));
        op45.state_cpu = st45; op45.state_gpu = 0x20000000ull; op45.shader_gpu = 0x20010000ull;
        op45.color_gpu = 0x10000000ull; op45.width = 64u; op45.height = 64u; op45.bpp = 4u; op45.color_pitch = 256u;
        op45.depth_gpu = 0x04000000ull; op45.depth_pitch = 128u; op45.depth_func = WGPU_DEPTH_LEQUAL;
        op45.tex_gpu = 0x05000000ull; op45.tex_width = 16u; op45.tex_height = 16u; op45.tex_pitch = 64u; op45.tex_bpp = 4u;
        op45.v[0].q = op45.v[1].q = op45.v[2].q = 65535u;
        op45.flags = BARE_GPU_3D_DEPTH_TEST | BARE_GPU_3D_DEPTH_WRITE | BARE_GPU_3D_ALPHA_BLEND | BARE_GPU_3D_TEXTURE;
        op45.wgpu_flags = WGPU_TRIANGLE_BLEND_MULTIPLY | WGPU_TRIANGLE_ALPHA_TEST |
                          (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | (0x60u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
        const size_t n45 = bare_gpu_encode_triangle(&p_ada, &op45, out45, 256u);
        if (n45 == 0u) return 1401;
        bool saw_blend_en = false, saw_blend_mul = false, saw_vattr = false, saw_zt_sz = false;
        bool saw_tsc = false, saw_tic = false, saw_end = false;
        for (size_t i = 0u; i < n45; ) {
            const uint32_t cnt = (out45[i] >> 16) & 0x1FFFu;
            const uint32_t mth = (out45[i] & 0x1FFFu) * 4u;
            if (mth == 0x133Cu || mth == 0x1140u || mth == 0x161Cu) return 1402; /* Old wrong offsets forbidden! */
            if (mth == 0x1340u && cnt == 5u && out45[i+1u] == 0x8006u && out45[i+2u] == 0x4306u && out45[i+3u] == 0x4000u)
                saw_blend_mul = true;
            if (mth == 0x1360u && cnt == 1u && out45[i+1u] == 1u) saw_blend_en = true;
            if (mth == 0x1160u && cnt == 3u && ((out45[i+1u] >> 27) & 7u) == 7u) saw_vattr = true;
            if (mth == 0x1228u && cnt == 3u && out45[i+1u] == 64u && out45[i+2u] == 64u) saw_zt_sz = true;
            if (mth == 0x155Cu && cnt == 3u && out45[i+2u] == (uint32_t)(0x20000000ull + 0x40u)) saw_tsc = true;
            if (mth == 0x1574u && cnt == 3u && out45[i+2u] == (uint32_t)(0x20000000ull + 0x00u)) saw_tic = true;
            if (mth == 0x1614u && cnt == 1u) saw_end = true;
            i += 1u + cnt;
        }
        if (!saw_blend_en || !saw_blend_mul || !saw_vattr || !saw_zt_sz || !saw_tsc || !saw_tic || !saw_end)
            return 1403;
    }

    /* 46. P119 AMD GCN/RDNA vs TeraScale Alpha-Test Register Separation (Linux gfx_8_0_d.h):
     *     TeraScale uses SET_CONTEXT_REG(0x0104) SX_ALPHA_TEST_CONTROL; GCN/RDNA MUST NOT write 0x0104/0x0105
     *     (which collides with mmCB_BLEND_RED!) and passes alpha-test ctrl/ref via SPI_SHADER_USER_DATA_PS_6..7! */
    {
        static uint32_t st46[1024], out46[256];
        BareGpuProfile p_ts2, p_rdna3;
        if (!bare_gpu_classify(0x1002u, 0x6898u, &p_ts2))   return 1410; /* TeraScale 2 */
        if (!bare_gpu_classify(0x1002u, 0x744cu, &p_rdna3)) return 1411; /* RDNA 3 */
        BareGpuTriOp op46; zero_mem(&op46, sizeof(op46));
        op46.state_cpu = st46; op46.state_gpu = 0x20000000ull; op46.shader_gpu = 0x20010000ull;
        op46.color_gpu = 0x10000000ull; op46.width = 64u; op46.height = 64u; op46.bpp = 4u; op46.color_pitch = 256u;
        op46.tex_gpu = 0x05000000ull; op46.tex_width = 16u; op46.tex_height = 16u; op46.tex_pitch = 64u; op46.tex_bpp = 4u;
        op46.v[0].q = op46.v[1].q = op46.v[2].q = 65535u;
        op46.flags = BARE_GPU_3D_TEXTURE;
        op46.wgpu_flags = WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) |
                          (0x80u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);

        /* TeraScale 2 MUST emit SET_CONTEXT_REG(0x0104) */
        const size_t n_ts = bare_gpu_encode_triangle(&p_ts2, &op46, out46, 256u);
        if (n_ts == 0u) return 1412;
        bool saw_ts_sx = false;
        for (size_t i = 0u; i < n_ts; ) {
            const uint32_t cnt = (((out46[i] >> 16) & 0x3FFFu) + 2u);
            const uint32_t op  = (out46[i] >> 8) & 0xFFu;
            if (op == 0x69u && cnt == 4u && out46[i + 1u] == 0x0104u && (out46[i + 2u] & 0xFu) == ((1u << 3) | 4u))
                saw_ts_sx = true;
            i += cnt;
        }
        if (!saw_ts_sx) return 1413;

        /* RDNA 3 MUST NOT emit SET_CONTEXT_REG(0x0104) and MUST pass alpha-test via SET_SH_REG(0x000C, 9) PS_6..7 */
        const size_t n_r3 = bare_gpu_encode_triangle(&p_rdna3, &op46, out46, 256u);
        if (n_r3 == 0u) return 1414;
        bool saw_r3_ud = false;
        for (size_t i = 0u; i < n_r3; ) {
            const uint32_t cnt = (((out46[i] >> 16) & 0x3FFFu) + 2u);
            const uint32_t op  = (out46[i] >> 8) & 0xFFu;
            if (op == 0x69u && out46[i + 1u] == 0x0104u) return 1415; /* FORBIDDEN on GCN/RDNA! */
            if (op == 0x76u && cnt == 10u && out46[i + 1u] == 0x000Cu && (out46[i + 8u] & 0xFu) == ((1u << 3) | 4u))
                saw_r3_ud = true;
            i += cnt;
        }
        if (!saw_r3_ud) return 1416;
    }

    /* 47. P120 Intel SAMPLER_STATE (Gen7..Xe3 [19:17]/[16:14] + Rounding [18:13] vs Gen4.5-6 [29:27]/[26:24])
     *     & Gen8..Xe3 RENDER_SURFACE_STATE MOCS [30:24] + RT-only RenderCacheRW bit 8 (WyseDOS gen8_3d.c) */
    {
        static uint32_t st47[1024], out47[256];
        BareGpuProfile p_g5, p_g9;
        if (!bare_gpu_classify(0x8086u, 0x0042u, &p_g5)) return 1420; /* Gen 5 */
        if (!bare_gpu_classify(0x8086u, 0x1912u, &p_g9)) return 1421; /* Gen 9 */
        BareGpuTriOp op47; zero_mem(&op47, sizeof(op47));
        op47.state_cpu = st47; op47.state_gpu = 0x20000000ull; op47.shader_gpu = 0x20010000ull;
        op47.color_gpu = 0x10000000ull; op47.width = 64u; op47.height = 64u; op47.bpp = 4u; op47.color_pitch = 256u;
        op47.tex_gpu = 0x05000000ull; op47.tex_width = 16u; op47.tex_height = 16u; op47.tex_pitch = 64u; op47.tex_bpp = 4u;
        op47.tex_flags = WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_REPEAT;
        op47.v[0].q = op47.v[1].q = op47.v[2].q = 65535u;
        op47.flags = BARE_GPU_3D_TEXTURE;

        /* Gen 9: SAMPLER DW0 = (1<<17)|(1<<14), DW3 has 0x3F<<13; RT MOCS=(2<<1)<<24 (0x04<<24 per Mesa isl.c) + bit8=1; TEX bit8=0 */
        if (bare_gpu_encode_triangle(&p_g9, &op47, out47, 256u) == 0u) return 1422;
        if (st47[0x0C0u/4u + 0u] != ((1u << 17) | (1u << 14))) return 1423;
        if (st47[0x0C0u/4u + 3u] != (0x3Fu << 13)) return 1424;
        if (st47[0x040u/4u + 1u] != (0x04u << 24) || (st47[0x040u/4u + 0u] & (1u << 8)) == 0u) return 1425;
        if (st47[0x080u/4u + 1u] != (0x04u << 24) || (st47[0x080u/4u + 0u] & (1u << 8)) != 0u) return 1426;

        /* Gen 5: SAMPLER DW0 = (1<<27)|(1<<24), DW3 has NO Gen7+ rounding bits */
        if (bare_gpu_encode_triangle(&p_g5, &op47, out47, 256u) == 0u) return 1427;
        if (st47[0x0C0u/4u + 0u] != ((1u << 27) | (1u << 24)) || st47[0x0C0u/4u + 3u] != 0u) return 1428;
    }

    /* 48. P121 Official NVIDIA clb097tex.h TIC v1/v2 Descriptor Verification (A8B8G8R8/A4B4G4R4/A1B5G5R5/B5G6R5,
     *     DW0 [17:6]/[29:18], DW2 TWO_D(1)[17:14]|PITCH(18)|NORMALIZED_COORDS(31), DW4 WIDTH[29:0]|V2(31)) */
    {
        static uint32_t st48[1024], out48[256];
        BareGpuProfile p_fermi, p_ada;
        if (!bare_gpu_classify(0x10deu, 0x06c0u, &p_fermi)) return 1430;
        if (!bare_gpu_classify(0x10deu, 0x2684u, &p_ada))   return 1431;
        BareGpuTriOp op48; zero_mem(&op48, sizeof(op48));
        op48.state_cpu = st48; op48.state_gpu = 0x20000000ull; op48.shader_gpu = 0x20010000ull;
        op48.color_gpu = 0x10000000ull; op48.width = 64u; op48.height = 64u; op48.bpp = 4u; op48.color_pitch = 256u;
        op48.tex_gpu = 0x05000000ull; op48.tex_width = 32u; op48.tex_height = 16u; op48.tex_pitch = 64u; op48.tex_bpp = 2u;
        op48.v[0].q = op48.v[1].q = op48.v[2].q = 65535u;
        op48.flags = BARE_GPU_3D_TEXTURE;

        /* RGB565 -> 0x15 (NOT 0x14!) on Ada (TIC v2 NVB097_TEXHEAD_PITCH per clb097tex.h) */
        if (bare_gpu_encode_triangle(&p_ada, &op48, out48, 256u) == 0u) return 1432;
        const uint32_t exp_unorm_v2 = (2u << 7) | (2u << 10) | (2u << 13) | (2u << 16);
        const uint32_t exp_swiz_v2  = (4u << 19) | (3u << 22) | (2u << 25) | (7u << 28); /* P174: RGB565 W=IN_ONE_FLOAT(7) */
        if (st48[0] != (0x15u | exp_unorm_v2 | exp_swiz_v2)) return 1433;
        if (st48[2] != (2u << 21) || st48[3] != (64u >> 5)) return 1434;
        if (st48[4] != (31u | (1u << 23)) || st48[5] != (15u | (1u << 31))) return 1435;

        /* ARGB1555 -> 0x14 (NOT 0x13 A5B5G5R1!) on Fermi (TIC v1 NV9097_TEXHEAD0..5 per cl9097tex.h) */
        const uint32_t exp_unorm = (2u << 6) | (2u << 9) | (2u << 12) | (2u << 15);
        const uint32_t exp_swiz  = (4u << 18) | (3u << 21) | (2u << 24) | (5u << 27);
        op48.tex_flags = WGPU_TEXTURE_ARGB1555;
        if (bare_gpu_encode_triangle(&p_fermi, &op48, out48, 256u) == 0u) return 1436;
        if (st48[0] != (0x14u | exp_unorm | exp_swiz)) return 1437;
        if (st48[4] != 31u) return 1438;
    }

    /* 49. P122/P131 Official Linux gfx_8_0_sh_mask.h (GCN) & Mesa gfx10-rsrc.json (RDNA) SQ_IMG_RSRC Verification:
     *     - GCN Polaris:  DW2 WIDTH[13:0]=31, DW4 DEPTH[12:0]=0, PITCH[26:13]=31 << 13
     *     - RDNA 1/3/4:   DW1 WIDTH_LO[31:30]=3 (31&3), DW2 WIDTH_HI[11:0]=7 (31>>2) | RESOURCE_LEVEL[31]=1,
     *                     DW4 PITCH[13:0]=31, BASE_ARRAY[28:16]=0! */
    {
        static uint32_t st49[1024], out49[256];
        BareGpuProfile p_pol, p_r1, p_r3, p_r4;
        if (!bare_gpu_classify(0x1002u, 0x67dfu, &p_pol)) return 1440; /* Polaris (GCN4) */
        if (!bare_gpu_classify(0x1002u, 0x731fu, &p_r1))  return 1441; /* RDNA 1 */
        if (!bare_gpu_classify(0x1002u, 0x744cu, &p_r3))  return 1442; /* RDNA 3 */
        if (!bare_gpu_classify(0x1002u, 0x7550u, &p_r4))  return 1443; /* RDNA 4 */
        BareGpuTriOp op49; zero_mem(&op49, sizeof(op49));
        op49.state_cpu = st49; op49.state_gpu = 0x20000000ull; op49.shader_gpu = 0x20010000ull;
        op49.color_gpu = 0x10000000ull; op49.width = 64u; op49.height = 64u; op49.bpp = 4u; op49.color_pitch = 256u;
        op49.tex_gpu = 0x05000000ull; op49.tex_width = 32u; op49.tex_height = 16u; op49.tex_pitch = 128u; op49.tex_bpp = 4u;
        op49.v[0].q = op49.v[1].q = op49.v[2].q = 65535u;
        op49.flags = BARE_GPU_3D_TEXTURE;

        if (bare_gpu_encode_triangle(&p_pol, &op49, out49, 256u) == 0u) return 1444;
        if ((st49[2] & 0x3FFFu) != 31u || (st49[4] & 0x1FFFu) != 0u || ((st49[4] >> 13) & 0x3FFFu) != 31u) return 1445;

        const BareGpuProfile *rdnas[3] = { &p_r1, &p_r3, &p_r4 };
        for (unsigned r = 0u; r < 3u; ++r) {
            if (bare_gpu_encode_triangle(rdnas[r], &op49, out49, 256u) == 0u) return 1446 + (int)r;
            if (((st49[1] >> 30) & 3u) != 3u || (st49[2] & 0xFFFu) != 7u || ((st49[2] >> 31) & 1u) != 1u) return 1449 + (int)r;
            if ((st49[4] & 0x3FFFu) != 31u || ((st49[4] >> 16) & 0x1FFFu) != 0u) return 1449 + (int)r;
        }
    }

    /* 50. P126 Dynamic Alpha-Test Threshold (AMD GCN/RDNA s7) & Fixed-Function PS Routing (Intel/NVIDIA/TeraScale):
     *     - AMD Polaris/RDNA3: GREATER alpha_ref=16 selects BARE_SHADER_ALPHA_TEST_DISCARD + writes exact
     *       (16*2+1)/510 = 33/510 float bits to SPI_SHADER_USER_DATA_PS_7; LESS or untextured ALPHA_TEST fails closed!
     *     - Intel Gen 8, NVIDIA Ada, AMD TeraScale: LESS alpha_ref=64 selects BARE_SHADER_TEX2D_MODULATE (NOT
     *       hardcoded-0.5f ALPHA_TEST_DISCARD!) and succeeds via hardware fixed-function alpha-test registers. */
    {
        static uint32_t st50[1024], out50[512];
        WgpuTriangleCommand c50; zero_mem(&c50, sizeof(c50));
        c50.width = 64u; c50.height = 64u; c50.pixel_bytes = 4u; c50.color_pitch = 256u;
        c50.vertices[0].x = 0u; c50.vertices[0].y = 0u;
        c50.vertices[1].x = 64u * 16u; c50.vertices[1].y = 0u;
        c50.vertices[2].x = 0u; c50.vertices[2].y = 64u * 16u;
        WgpuTriangleTexture t50; zero_mem(&t50, sizeof(t50));
        t50.width = 16u; t50.height = 16u; t50.pitch = 64u; t50.pixel_bytes = 4u;
        t50.vertices[0].q = t50.vertices[1].q = t50.vertices[2].q = 65535u;

        /* 50a: AMD Polaris (GCN4) GREATER alpha_ref=16 -> dynamic s7 = 33/510; LESS & untextured -> fail closed */
        BareVelocityBridge br;
        if (!bare_velocity_bridge_init(&br, 0x1002u, 0x67dfu, 0x10000000ull, 0x12000000ull, 0x05000000ull, 0x20020000ull)) return 1451;
        br.state_cpu_ptr = st50; br.state_gpu_addr = 0x20000000ull; br.shader_gpu_addr = 0x20010000ull;
        c50.flags = WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | (16u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
        BareGpuShaderKind sk50 = BARE_SHADER_KIND_COUNT;
        size_t n50 = bare_velocity_bridge_encode_wgpu_tri_addrs(&br, &c50, &t50, 0x10000000ull, 0ull, 0x05000000ull, &sk50, out50, 512u);
        if (n50 == 0u || sk50 != BARE_SHADER_ALPHA_TEST_DISCARD) return 1452;
        bool saw_s7 = false;
        for (size_t i = 0u; i + 9u < n50; ++i) {
            if (out50[i] == (0xC0000000u | (8u << 16) | (0x76u << 8)) && out50[i + 1u] == 0x000Cu) {
                /* 33.0f / 510.0f = 0.0647058859... -> IEEE-754 0x3D848485 */
                uint32_t s7 = out50[i + 9u];
                if (s7 < 0x3D848480u || s7 > 0x3D84848Au) return 1453;
                saw_s7 = true;
            }
        }
        if (!saw_s7) return 1454;
        /* P191: ALL 8 alpha-test compare funcs (NEVER..ALWAYS) + untextured alpha-test execute natively on AMD GCN/RDNA! */
        for (uint32_t cmp = WGPU_DEPTH_NEVER; cmp <= WGPU_DEPTH_ALWAYS; ++cmp) {
            c50.flags = WGPU_TRIANGLE_ALPHA_TEST | (cmp << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | (128u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
            if (bare_velocity_bridge_encode_wgpu_tri_addrs(&br, &c50, &t50, 0x10000000ull, 0ull, 0x05000000ull, &sk50, out50, 512u) == 0u ||
                sk50 != BARE_SHADER_ALPHA_TEST_DISCARD) return 1455;
        }
        /* Positive: GCN/RDNA untextured EQUAL alpha_test executes natively via 1x1 white texel at state+0x300 */
        c50.flags = WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_EQUAL << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | (16u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
        if (bare_velocity_bridge_encode_wgpu_tri_addrs(&br, &c50, NULL, 0x10000000ull, 0ull, 0ull, &sk50, out50, 512u) == 0u ||
            sk50 != BARE_SHADER_ALPHA_TEST_DISCARD || st50[0x300u / 4u] != 0xFFFFFFFFu) return 1456;
        /* Negative: invalid alpha_cmp == 0 MUST still fail closed (n == 0) */
        c50.flags = WGPU_TRIANGLE_ALPHA_TEST | (0u << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | (16u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
        if (bare_velocity_bridge_encode_wgpu_tri_addrs(&br, &c50, &t50, 0x10000000ull, 0ull, 0x05000000ull, &sk50, out50, 512u) != 0u) return 1457;

        /* 50b: Intel Gen 8, NVIDIA Ada, AMD TeraScale LESS alpha_ref=64 -> BARE_SHADER_TEX2D_MODULATE (fixed-function HW) */
        const uint16_t ff_v[3] = { 0x8086u, 0x10DEu, 0x1002u };
        const uint16_t ff_d[3] = { 0x1616u, 0x2684u, 0x6718u };
        c50.flags = WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_LESS << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) | (64u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
        for (unsigned k = 0u; k < 3u; ++k) {
            if (!bare_velocity_bridge_init(&br, ff_v[k], ff_d[k], 0x10000000ull, 0x12000000ull, 0x05000000ull, 0x20020000ull)) return 1460 + (int)k;
            br.state_cpu_ptr = st50; br.state_gpu_addr = 0x20000000ull; br.shader_gpu_addr = 0x20010000ull;
            sk50 = BARE_SHADER_KIND_COUNT;
            n50 = bare_velocity_bridge_encode_wgpu_tri_addrs(&br, &c50, &t50, 0x10000000ull, 0ull, 0x05000000ull, &sk50, out50, 512u);
            if (n50 == 0u || sk50 != BARE_SHADER_TEX2D_MODULATE) return 1463 + (int)k;
        }
    }

    /* 51. P130 35-Arch Vertex Color Normalization (RGB565 Unpack, Decal RGB=1.0, !diffuse_alpha A=1.0)
     *     & Official NVIDIA clb097tex.h TSC MIP_FILTER_MIP_NONE (1<<6) Verification */
    {
        static uint32_t st51[1024], out51[512];
        const uint16_t v51[3] = { 0x8086u, 0x1002u, 0x10DEu };
        const uint16_t d51[3] = { 0x1616u, 0x67dfu, 0x2684u }; /* Intel Gen8, AMD Polaris, NVIDIA Ada */
        WgpuTriangleCommand c51; zero_mem(&c51, sizeof(c51));
        c51.width = 64u; c51.height = 64u; c51.pixel_bytes = 2u; c51.color_pitch = 128u;
        c51.vertices[0].x = 0u; c51.vertices[0].y = 0u;
        c51.vertices[1].x = 64u * 16u; c51.vertices[1].y = 0u;
        c51.vertices[2].x = 0u; c51.vertices[2].y = 64u * 16u;
        WgpuTriangleTexture t51; zero_mem(&t51, sizeof(t51));
        t51.width = 16u; t51.height = 16u; t51.pitch = 32u; t51.pixel_bytes = 2u;
        t51.vertices[0].q = t51.vertices[1].q = t51.vertices[2].q = 65535u;
        for (unsigned k = 0u; k < 3u; ++k) {
            BareVelocityBridge br;
            if (!bare_velocity_bridge_init(&br, v51[k], d51[k], 0x10000000ull, 0x12000000ull, 0x05000000ull, 0x20020000ull)) return 1470 + (int)k;
            br.state_cpu_ptr = st51; br.state_gpu_addr = 0x20000000ull; br.shader_gpu_addr = 0x20010000ull;
            BareGpuShaderKind sk51 = BARE_SHADER_KIND_COUNT;
            uint32_t *vb = &st51[0x200u / 4u];

            /* 51a: Flat RGB565 RED (0xF800) -> VBO (1.0, 0.0, 0.0, 1.0) */
            c51.flags = 0u; c51.color = 0xF800u; c51.color1 = 0u; c51.color2 = 0u;
            if (bare_velocity_bridge_encode_wgpu_tri_addrs(&br, &c51, NULL, 0x10000000ull, 0ull, 0ull, &sk51, out51, 512u) == 0u) return 1473 + (int)k;
            if (vb[3] != 0x3F800000u || vb[4] != 0x3F800000u || vb[5] != 0u || vb[6] != 0u || vb[7] != 0x3F800000u) return 1476 + (int)k;

            /* 51b: Decal textured with cmd->color=0 -> VBO (1.0, 1.0, 1.0, 1.0), NOT black/transparent! */
            c51.flags = 0u; c51.color = 0u; t51.flags = 0u;
            if (bare_velocity_bridge_encode_wgpu_tri_addrs(&br, &c51, &t51, 0x10000000ull, 0ull, 0x05000000ull, &sk51, out51, 512u) == 0u) return 1479 + (int)k;
            if (vb[3] != 0x3F800000u || vb[4] != 0x3F800000u || vb[5] != 0x3F800000u || vb[6] != 0x3F800000u || vb[7] != 0x3F800000u) return 1482 + (int)k;
            if (k == 2u && ((st51[0x040u / 4u + 1u] >> 6) & 3u) != 1u) return 1485; /* NVIDIA TSC MIP_NONE */

            /* 51c: Modulated textured with !diffuse_alpha & high byte 0x00 -> VBO alpha == 1.0f */
            c51.flags = WGPU_TRIANGLE_GOURAUD; c51.color = c51.color1 = c51.color2 = 0x00FF0000u;
            t51.flags = WGPU_TEXTURE_MODULATE;
            if (bare_velocity_bridge_encode_wgpu_tri_addrs(&br, &c51, &t51, 0x10000000ull, 0ull, 0x05000000ull, &sk51, out51, 512u) == 0u) return 1486 + (int)k;
            if (vb[3] != 0x3F800000u || vb[4] != 0x3F800000u || vb[5] != 0u || vb[6] != 0u || vb[7] != 0x3F800000u) return 1489 + (int)k;

            /* 51d: Decal textured WITH diffuse_alpha=0x80 -> VBO RGB=1.0, A~0.5 */
            c51.flags = WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA;
            c51.color = c51.color1 = c51.color2 = 0x80000000u;
            t51.flags = 0u;
            if (bare_velocity_bridge_encode_wgpu_tri_addrs(&br, &c51, &t51, 0x10000000ull, 0ull, 0x05000000ull, &sk51, out51, 512u) == 0u) return 1492 + (int)k;
            if (vb[3] != 0x3F800000u || vb[4] != 0x3F800000u || vb[5] != 0x3F800000u || vb[6] != 0x3F800000u ||
                vb[7] < 0x3EFE0000u || vb[7] > 0x3F020000u) return 1495 + (int)k;
        }
    }

    /* 52. P132 AMD TeraScale SX_ALPHA_REF Fix (LESS alpha_ref=64) & Vega/RDNA1-4 CB_COLOR0_BASE_EXT/ATTRIB2/3 */
    {
        static uint32_t st52[1024], out52[256];
        BareGpuProfile p_ts2, p_pol, p_vega, p_r3;
        if (!bare_gpu_classify(0x1002u, 0x6898u, &p_ts2))  return 1500;
        if (!bare_gpu_classify(0x1002u, 0x67dfu, &p_pol))  return 1501;
        if (!bare_gpu_classify(0x1002u, 0x687fu, &p_vega)) return 1502;
        if (!bare_gpu_classify(0x1002u, 0x744cu, &p_r3))   return 1503;

        /* 52a: TeraScale 2 LESS alpha_ref=64 -> SX_ALPHA_REF(0x0105) == 64/255 (~0x3E808081), NOT 0.0f! */
        BareGpuTriOp op52; zero_mem(&op52, sizeof(op52));
        op52.state_cpu = st52; op52.state_gpu = 0x20000000ull; op52.shader_gpu = 0x20010000ull;
        op52.color_gpu = 0x0000010010000000ull; /* 44-bit VA to test BASE_EXT(0x0390) == 0x01! */
        op52.width = 64u; op52.height = 32u; op52.bpp = 4u; op52.color_pitch = 256u;
        op52.wgpu_flags = WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_LESS << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) |
                          (64u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
        size_t n52 = bare_gpu_encode_triangle(&p_ts2, &op52, out52, 256u);
        if (n52 == 0u) return 1504;
        bool saw_ts_ref = false;
        for (size_t i = 0u; i + 3u < n52; ) {
            const uint32_t cnt = (((out52[i] >> 16) & 0x3FFFu) + 2u);
            if (((out52[i] >> 8) & 0xFFu) == 0x69u && out52[i + 1u] == 0x0104u) {
                uint32_t ref_bits = out52[i + 3u];
                if (ref_bits < 0x3E800000u || ref_bits > 0x3E810000u) return 1505;
                saw_ts_ref = true;
            }
            i += cnt;
        }
        if (!saw_ts_ref) return 1506;

        /* 52b: Vega & RDNA 3 emit CB_COLOR0_BASE_EXT(0x0390)=0x01, ATTRIB2(0x03B0)=(31|63<<14), ATTRIB3(0x03B8)=0 */
        op52.wgpu_flags = 0u;
        const BareGpuProfile *g9[2] = { &p_vega, &p_r3 };
        for (unsigned k = 0u; k < 2u; ++k) {
            n52 = bare_gpu_encode_triangle(g9[k], &op52, out52, 256u);
            if (n52 == 0u) return 1507 + (int)k;
            bool saw_ext = false, saw_a2 = false, saw_a3 = false, saw_lin = false;
            for (size_t i = 0u; i < n52; ) {
                const uint32_t cnt = (((out52[i] >> 16) & 0x3FFFu) + 2u);
                if (((out52[i] >> 8) & 0xFFu) == 0x69u) {
                    if (out52[i + 1u] == 0x0318u && ((out52[i + 6u] >> 7) & 1u) == 1u) saw_lin = true;
                    if (out52[i + 1u] == 0x0390u && out52[i + 2u] == 1u) saw_ext = true;
                    if (out52[i + 1u] == 0x03B0u && out52[i + 2u] == (31u | (63u << 14))) saw_a2 = true;
                    if (out52[i + 1u] == 0x03B8u && out52[i + 2u] == 0u) saw_a3 = true;
                }
                i += cnt;
            }
            if (!saw_lin || !saw_ext || !saw_a2 || !saw_a3) return 1509 + (int)k;
        }

        /* 52c (NEGATIVE): Polaris (GCN4) MUST NOT emit 0x03B0 (CB_COLOR0_ATTRIB2) */
        n52 = bare_gpu_encode_triangle(&p_pol, &op52, out52, 256u);
        if (n52 == 0u) return 1511;
        for (size_t i = 0u; i < n52; ) {
            const uint32_t cnt = (((out52[i] >> 16) & 0x3FFFu) + 2u);
            if (((out52[i] >> 8) & 0xFFu) == 0x69u && out52[i + 1u] == 0x03B0u) return 1512;
            i += cnt;
        }
    }

    /* 53. P133 AMD Vega & RDNA 1-4 DB_DEPTH_SIZE_XY (0x0007) & DB_Z_READ/WRITE_BASE_HI (0x001A..0x001D) */
    {
        static uint32_t st53[1024], out53[256];
        BareGpuProfile p_pol, p_vega, p_r3;
        if (!bare_gpu_classify(0x1002u, 0x67dfu, &p_pol))  return 1520;
        if (!bare_gpu_classify(0x1002u, 0x687fu, &p_vega)) return 1521;
        if (!bare_gpu_classify(0x1002u, 0x744cu, &p_r3))   return 1522;
        BareGpuTriOp op53; zero_mem(&op53, sizeof(op53));
        op53.state_cpu = st53; op53.state_gpu = 0x20000000ull; op53.shader_gpu = 0x20010000ull;
        op53.color_gpu = 0x10000000ull; op53.width = 64u; op53.height = 32u; op53.bpp = 4u; op53.color_pitch = 256u;
        op53.depth_gpu = 0x0000020012000000ull; /* 44-bit VA -> DB_Z_BASE_HI == 0x02 */
        op53.depth_pitch = 128u; op53.depth_func = WGPU_DEPTH_LESS;
        op53.flags = BARE_GPU_3D_DEPTH_TEST | BARE_GPU_3D_DEPTH_WRITE;
        op53.wgpu_flags = WGPU_TRIANGLE_DEPTH_TEST;

        const BareGpuProfile *g9[2] = { &p_vega, &p_r3 };
        for (unsigned k = 0u; k < 2u; ++k) {
            size_t n53 = bare_gpu_encode_triangle(g9[k], &op53, out53, 256u);
            if (n53 == 0u) return 1523 + (int)k;
            bool saw_xy = false, saw_hi = false;
            for (size_t i = 0u; i < n53; ) {
                const uint32_t cnt = (((out53[i] >> 16) & 0x3FFFu) + 2u);
                if (((out53[i] >> 8) & 0xFFu) == 0x69u) {
                    if (out53[i + 1u] == 0x0007u && out53[i + 2u] == (63u | (31u << 16))) saw_xy = true;
                    if (out53[i + 1u] == 0x001Au && cnt == 6u && out53[i + 2u] == 2u && out53[i + 3u] == 0u &&
                        out53[i + 4u] == 2u && out53[i + 5u] == 0u) saw_hi = true;
                }
                i += cnt;
            }
            if (!saw_xy || !saw_hi) return 1525 + (int)k;
        }
        /* Negative: Polaris (GCN4) MUST NOT emit 0x0007 or 0x001A */
        size_t n53 = bare_gpu_encode_triangle(&p_pol, &op53, out53, 256u);
        if (n53 == 0u) return 1527;
        for (size_t i = 0u; i < n53; ) {
            const uint32_t cnt = (((out53[i] >> 16) & 0x3FFFu) + 2u);
            if (((out53[i] >> 8) & 0xFFu) == 0x69u && (out53[i + 1u] == 0x0007u || out53[i + 1u] == 0x001Au)) return 1528;
            i += cnt;
        }
    }

    /* 54. P134 NVIDIA cl9097.h SET_REPORT_SEMAPHORE_D (0x1000F010 RELEASE, NOT ACQUIRE) & SET_ZT_SELECT (0x1538) */
    {
        static uint32_t st54[1024], out54[256];
        BareGpuProfile p_fermi, p_bw;
        if (!bare_gpu_classify(0x10DEu, 0x06C0u, &p_fermi)) return 1530;
        if (!bare_gpu_classify(0x10DEu, 0x2B85u, &p_bw))    return 1531;
        const BareGpuProfile *nvs[2] = { &p_fermi, &p_bw };
        for (unsigned k = 0u; k < 2u; ++k) {
            for (unsigned dep = 0u; dep < 2u; ++dep) {
                BareGpuTriOp op54; zero_mem(&op54, sizeof(op54));
                op54.state_cpu = st54; op54.state_gpu = 0x20000000ull; op54.shader_gpu = 0x20010000ull;
                op54.color_gpu = 0x10000000ull; op54.width = 64u; op54.height = 32u; op54.bpp = 4u; op54.color_pitch = 256u;
                op54.fence_gpu = 0x20020000ull; op54.fence_value = 0x1234u;
                if (dep) {
                    op54.depth_gpu = 0x12000000ull; op54.depth_pitch = 128u; op54.depth_func = WGPU_DEPTH_LESS;
                    op54.flags = BARE_GPU_3D_DEPTH_TEST | BARE_GPU_3D_DEPTH_WRITE;
                    op54.wgpu_flags = WGPU_TRIANGLE_DEPTH_TEST;
                }
                size_t n54 = bare_gpu_encode_triangle(nvs[k], &op54, out54, 256u);
                if (n54 == 0u) return 1532 + (int)(k * 2u + dep);
                bool saw_zt = false, saw_sem = false;
                for (size_t i = 0u; i < n54; ) {
                    const uint32_t cnt = (out54[i] >> 16) & 0x1FFFu;
                    const uint32_t mth = (out54[i] & 0x1FFFu) * 4u;
                    if (mth == 0x1538u && cnt == 1u && out54[i + 1u] == dep) saw_zt = true;
                    if (mth == 0x1B00u && cnt == 4u && out54[i + 4u] == 0x1000F010u) saw_sem = true;
                    i += 1u + cnt;
                }
                if (!saw_zt || !saw_sem) return 1536 + (int)(k * 2u + dep);
            }
        }
    }

    /* 55. P135 Intel Gen9 / Xe-LP (gen120.xml) / Xe-HPG & Xe3 (gen125.xml) 3DSTATE_DEPTH_BUFFER length, format & W/H bits */
    {
        static uint32_t st55[1024], out55[256];
        BareGpuProfile p_g9, p_xelp, p_xehpg, p_xe3;
        if (!bare_gpu_classify(0x8086u, 0x1912u, &p_g9))    return 1540;
        if (!bare_gpu_classify(0x8086u, 0x9A49u, &p_xelp))  return 1541;
        if (!bare_gpu_classify(0x8086u, 0x56A0u, &p_xehpg)) return 1542;
        if (!bare_gpu_classify(0x8086u, 0xB080u, &p_xe3))   return 1543;
        const BareGpuProfile *profs[4] = { &p_g9, &p_xelp, &p_xehpg, &p_xe3 };
        const uint32_t exp_len[4] = { 8u, 8u, 10u, 10u };
        for (unsigned k = 0u; k < 4u; ++k) {
            BareGpuTriOp op55; zero_mem(&op55, sizeof(op55));
            op55.state_cpu = st55; op55.state_gpu = 0x20000000ull; op55.shader_gpu = 0x20010000ull;
            op55.color_gpu = 0x10000000ull; op55.width = 64u; op55.height = 32u; op55.bpp = 4u; op55.color_pitch = 256u;
            op55.depth_gpu = 0x12000000ull; op55.depth_pitch = 128u; op55.depth_func = WGPU_DEPTH_LESS;
            op55.flags = BARE_GPU_3D_DEPTH_TEST | BARE_GPU_3D_DEPTH_WRITE;
            op55.wgpu_flags = WGPU_TRIANGLE_DEPTH_TEST;
            size_t n55 = bare_gpu_encode_triangle(profs[k], &op55, out55, 256u);
            if (n55 == 0u) return 1544 + (int)k;
            bool saw_db = false;
            unsigned draw_rect_cnt = 0u;
            for (size_t i = 0u; i < n55; ) {
                const uint32_t h = out55[i];
                if (h == (0x0Au << 23)) break;
                const uint32_t subop = (h >> 16) & 0xFFFFu;
                if (subop == 0x6904u) { i += 1u; continue; }
                const uint32_t len = (h & 0xFFu) + 2u;
                if (subop == 0x7805u) {
                    if (len != exp_len[k]) return 1548 + (int)k;
                    if (k == 0u) {
                        if (((out55[i + 1u] >> 18) & 7u) != 5u || out55[i + 4u] != ((31u << 18) | (63u << 4)))
                            return 1552;
                    } else {
                        if (((out55[i + 1u] >> 24) & 7u) != 5u || ((out55[i + 1u] >> 18) & 7u) != 0u ||
                            out55[i + 4u] != ((31u << 17) | (63u << 1)))
                            return 1552 + (int)k;
                    }
                    saw_db = true;
                } else if (subop == 0x7900u) {
                    draw_rect_cnt++;
                }
                i += len;
            }
            if (!saw_db || draw_rect_cnt != 1u) return 1556 + (int)k;
        }
    }

    /* 56. P136 Intel PIPE_CONTROL per Mesa gen45/gen50/gen60/gen70/gen90/gen125.xml (DAT_GGTT + exact lengths + DepthFlush) */
    {
        static uint32_t st56[1024], out56[256];
        BareGpuProfile p45, p6, p75, p9, pxe;
        if (!bare_gpu_classify(0x8086u, 0x2A42u, &p45)) return 1560;
        if (!bare_gpu_classify(0x8086u, 0x0126u, &p6))  return 1561;
        if (!bare_gpu_classify(0x8086u, 0x0412u, &p75)) return 1562;
        if (!bare_gpu_classify(0x8086u, 0x1912u, &p9))  return 1563;
        if (!bare_gpu_classify(0x8086u, 0x56A0u, &pxe)) return 1564;
        const BareGpuProfile *profs[5] = { &p45, &p6, &p75, &p9, &pxe };
        const uint32_t exp_len[5] = { 4u, 5u, 5u, 6u, 6u };
        for (unsigned k = 0u; k < 5u; ++k) {
            BareGpuTriOp op56; zero_mem(&op56, sizeof(op56));
            op56.state_cpu = st56; op56.state_gpu = 0x20000000ull; op56.shader_gpu = 0x20010000ull;
            op56.color_gpu = 0x10000000ull; op56.width = 32u; op56.height = 32u; op56.bpp = 4u; op56.color_pitch = 128u;
            op56.depth_gpu = 0x12000000ull; op56.depth_pitch = 64u; op56.depth_func = WGPU_DEPTH_LESS;
            op56.flags = BARE_GPU_3D_DEPTH_TEST | BARE_GPU_3D_DEPTH_WRITE;
            op56.wgpu_flags = WGPU_TRIANGLE_DEPTH_TEST;
            op56.fence_gpu = 0x20020000ull; op56.fence_value = 0x5678u;
            size_t n56 = bare_gpu_encode_triangle(profs[k], &op56, out56, 256u);
            if (n56 == 0u) return 1565 + (int)k;
            bool saw_pc = false;
            for (size_t i = 0u; i < n56; ) {
                const uint32_t h = out56[i];
                if (h == (0x0Au << 23)) break;
                const uint32_t subop = (h >> 16) & 0xFFFFu;
                if (subop == 0x6904u) { i += 1u; continue; }
                const uint32_t len = (h & 0xFFu) + 2u;
                if (subop == 0x7A00u) {
                    if (len != exp_len[k]) return 1570 + (int)k;
                    if (k == 0u) {
                        if ((out56[i] & ((1u << 14) | (1u << 12))) != ((1u << 14) | (1u << 12)) ||
                            out56[i + 1u] != (0x20020000u | 4u) || out56[i + 2u] != 0x5678u) return 1575;
                    } else if (k == 1u) {
                        if ((out56[i + 1u] & 1u) == 0u || out56[i + 2u] != (0x20020000u | 4u) || out56[i + 3u] != 0x5678u)
                            return 1576;
                    } else {
                        if ((out56[i + 1u] & ((1u << 24) | 1u)) != ((1u << 24) | 1u)) return 1575 + (int)k;
                    }
                    saw_pc = true;
                }
                i += len;
            }
            if (!saw_pc) return 1580 + (int)k;
        }
    }

    /* 57. P137 AMD GFX6 (GCN1) / GFX7-8 (Polaris) / GFX9 (Vega) / GFX11 (RDNA3) exact PM4 DMA/ACQUIRE/RELEASE opcodes & lengths */
    {
        static uint32_t st57[1024], out57[256];
        BareGpuProfile p_gcn1, p_pol, p_vega, p_r3;
        if (!bare_gpu_classify(0x1002u, 0x6798u, &p_gcn1)) return 1585;
        if (!bare_gpu_classify(0x1002u, 0x67dfu, &p_pol))  return 1586;
        if (!bare_gpu_classify(0x1002u, 0x687fu, &p_vega)) return 1587;
        if (!bare_gpu_classify(0x1002u, 0x744cu, &p_r3))   return 1588;

        /* 57a: 2D rect packets: GCN1 uses CP_DMA(0x41)+SURFACE_SYNC(0x43)+EOP(0x47); Polaris 6+6; Vega 6+7; RDNA3 7+7 */
        BareGpuRectOp rop; zero_mem(&rop, sizeof(rop));
        rop.is_fill = true; rop.dst_gpu = 0x10000000ull; rop.dst_pitch = 64u;
        rop.width_px = 16u; rop.height_px = 4u; rop.bpp = 4u; rop.fill_color = 0xAABBCCDDu;
        rop.fence_gpu = 0x20020000ull; rop.fence_value = 9u;
        const BareGpuProfile *profs[4] = { &p_gcn1, &p_pol, &p_vega, &p_r3 };
        for (unsigned k = 0u; k < 4u; ++k) {
            size_t nr = bare_gpu_amd_encode_rect(profs[k], &rop, out57, 256u);
            if (nr == 0u) return 1589 + (int)k;
            uint32_t saw_sync_cnt = 0u, saw_fence_op = 0u, saw_fence_cnt = 0u;
            for (size_t i = 0u; i < nr; ) {
                const uint32_t cnt = ((out57[i] >> 16) & 0x3FFFu) + 2u;
                const uint32_t op  = (out57[i] >> 8) & 0xFFu;
                if (k == 0u && (op == 0x50u || op == 0x58u || op == 0x49u)) return 1593; /* Illegal on GFX6! */
                if (op == 0x43u || op == 0x58u) saw_sync_cnt = cnt;
                if (op == 0x47u || op == 0x49u) { saw_fence_op = op; saw_fence_cnt = cnt; }
                i += cnt;
            }
            const uint32_t exp_sync[4]  = { 5u, 7u, 7u, 8u }; /* 0x43(4+1), 0x58(6+1), 0x58(6+1), 0x58(7+1) */
            const uint32_t exp_fop[4]   = { 0x47u, 0x49u, 0x49u, 0x49u };
            const uint32_t exp_fcnt[4]  = { 6u, 7u, 8u, 8u }; /* 0x47(5+1), 0x49(6+1), 0x49(7+1), 0x49(7+1) */
            if (saw_sync_cnt != exp_sync[k] || saw_fence_op != exp_fop[k] || saw_fence_cnt != exp_fcnt[k])
                return 1594 + (int)k;
        }

        /* 57b: 3D triangle fence packet: GCN1 uses EVENT_WRITE_EOP(0x47, 6 DW), Polaris 0x49 (7 DW), Vega/RDNA3 0x49 (8 DW) */
        BareGpuTriOp op57; zero_mem(&op57, sizeof(op57));
        op57.state_cpu = st57; op57.state_gpu = 0x20000000ull; op57.shader_gpu = 0x20010000ull;
        op57.color_gpu = 0x10000000ull; op57.width = 32u; op57.height = 32u; op57.bpp = 4u; op57.color_pitch = 128u;
        op57.fence_gpu = 0x20020000ull; op57.fence_value = 0x99u;
        for (unsigned k = 0u; k < 4u; ++k) {
            size_t nt = bare_gpu_encode_triangle(profs[k], &op57, out57, 256u);
            if (nt == 0u) return 1598 + (int)k;
            uint32_t fop = 0u, fcnt = 0u;
            for (size_t i = 0u; i < nt; ) {
                const uint32_t cnt = ((out57[i] >> 16) & 0x3FFFu) + 2u;
                const uint32_t op  = (out57[i] >> 8) & 0xFFu;
                if (op == 0x47u || op == 0x49u) { fop = op; fcnt = cnt; }
                i += cnt;
            }
            const uint32_t exp_fop[4]  = { 0x47u, 0x49u, 0x49u, 0x49u };
            const uint32_t exp_fcnt[4] = { 6u, 7u, 8u, 8u };
            if (fop != exp_fop[k] || fcnt != exp_fcnt[k]) return 1602 + (int)k;
        }
    }

    /* 58. P138 Intel Gen8..Xe3 STATE_BASE_ADDRESS length (16/19/22 DW) & per-gen MOCS (SBA, SURFACE_STATE, DEPTH_BUFFER) */
    {
        static uint32_t st58[1024], out58[256];
        static const struct { uint16_t did; uint32_t sba_len; uint32_t mocs; bool l1cc_wb; } cases58[6] = {
            { 0x22B0u, 16u, 0x78u, false }, /* Gen 8 (CHV) */
            { 0x1912u, 19u, 0x04u, false }, /* Gen 9 (SKL) */
            { 0x8A52u, 19u, 0x04u, false }, /* Gen 11 (ICL) */
            { 0x9A49u, 22u, 0x04u, false }, /* Gen 12.0 (Xe-LP) */
            { 0x56A0u, 22u, 0x06u, true  }, /* Gen 12.5 (Xe-HPG / DG2) */
            { 0xB080u, 22u, 0x02u, true  }, /* Xe3 */
        };
        for (unsigned k = 0u; k < 6u; ++k) {
            BareGpuProfile p58;
            if (!bare_gpu_classify(0x8086u, cases58[k].did, &p58)) return 1610 + (int)k;
            BareGpuTriOp op58; zero_mem(&op58, sizeof(op58));
            op58.state_cpu = st58; op58.state_gpu = 0x20000000ull; op58.shader_gpu = 0x20010000ull;
            op58.color_gpu = 0x10000000ull; op58.width = 32u; op58.height = 32u; op58.bpp = 4u; op58.color_pitch = 128u;
            op58.depth_gpu = 0x12000000ull; op58.depth_pitch = 64u; op58.depth_func = WGPU_DEPTH_LESS;
            op58.flags = BARE_GPU_3D_DEPTH_TEST | BARE_GPU_3D_DEPTH_WRITE;
            op58.wgpu_flags = WGPU_TRIANGLE_DEPTH_TEST;
            op58.fence_gpu = 0x20020000ull; op58.fence_value = 1u;
            size_t n58 = bare_gpu_encode_triangle(&p58, &op58, out58, 256u);
            if (n58 == 0u) return 1616 + (int)k;
            bool saw_sba = false, saw_db = false;
            for (size_t i = 0u; i < n58; ) {
                const uint32_t h = out58[i];
                if (h == (0x0Au << 23)) break;
                const uint32_t subop = (h >> 16) & 0xFFFFu;
                if (subop == 0x6904u) { i += 1u; continue; }
                const uint32_t len = (h & 0xFFu) + 2u;
                if (subop == 0x6101u) {
                    if (len != cases58[k].sba_len) return 1622 + (int)k;
                    if (((out58[i + 1u] >> 4) & 0x7Fu) != cases58[k].mocs ||
                        ((out58[i + 3u] >> 16) & 0x7Fu) != cases58[k].mocs ||
                        ((out58[i + 4u] >> 4) & 0x7Fu) != cases58[k].mocs ||
                        ((out58[i + 6u] >> 4) & 0x7Fu) != cases58[k].mocs ||
                        ((out58[i + 10u] >> 4) & 0x7Fu) != cases58[k].mocs)
                        return 1628 + (int)k;
                    if (cases58[k].l1cc_wb && ((out58[i + 3u] >> 23) & 7u) != 2u) return 1634 + (int)k;
                    if (cases58[k].sba_len >= 19u && ((out58[i + 16u] >> 4) & 0x7Fu) != cases58[k].mocs) return 1640 + (int)k;
                    if (cases58[k].sba_len >= 22u && ((out58[i + 19u] >> 4) & 0x7Fu) != cases58[k].mocs) return 1646 + (int)k;
                    saw_sba = true;
                } else if (subop == 0x7805u) {
                    if ((out58[i + 5u] & 0x7Fu) != cases58[k].mocs) return 1652 + (int)k;
                    saw_db = true;
                }
                i += len;
            }
            if (!saw_sba || !saw_db) return 1658 + (int)k;
            /* RENDER_SURFACE_STATE RT DW1 MOCS[30:24] must match per-gen MOCS */
            if (((st58[0x040u / 4u + 1u] >> 24) & 0x7Fu) != cases58[k].mocs) return 1664 + (int)k;
        }
    }

    /* 59. P142 NVIDIA Tesla (0x5097 / NV506F) vs Fermi (0x9097 / NV906F) method headers & NV50_3D offsets */
    {
        static uint32_t st59[1024], out59[256];
        BareGpuProfile p_tesla, p_fermi;
        if (!bare_gpu_classify(0x10DEu, 0x05E2u, &p_tesla)) return 1670;
        if (!bare_gpu_classify(0x10DEu, 0x06C0u, &p_fermi)) return 1671;
        BareGpuTriOp op59; zero_mem(&op59, sizeof(op59));
        op59.state_cpu = st59; op59.state_gpu = 0x20000000ull; op59.shader_gpu = 0x20010000ull;
        op59.color_gpu = 0x10000000ull; op59.width = 64u; op59.height = 32u; op59.bpp = 4u; op59.color_pitch = 256u;
        op59.fence_gpu = 0x20020000ull; op59.fence_value = 7u;

        /* 59a: Tesla MUST emit NV506F headers (top 3 bits == 0) + NV50_3D methods (0x0200, 0x0900, 0x0F7C, 0x140C, 0x15DC, 0x15E0)
         *      and MUST NOT emit Fermi 0x0800/0x2040/0x1C00/0x1614! */
        size_t nt = bare_gpu_encode_triangle(&p_tesla, &op59, out59, 256u);
        if (nt == 0u) return 1672;
        bool saw_rt = false, saw_vb = false, saw_vp = false, saw_vpid = false, saw_beg = false, saw_end = false;
        for (size_t i = 0u; i < nt; ) {
            const uint32_t h = out59[i];
            if ((h >> 29) != 0u) return 1673; /* MUST be NV506F header! */
            const uint32_t cnt = (h >> 18) & 0x7FFu;
            const uint32_t mth = h & 0x1FFCu;
            if (mth == 0x0800u || mth == 0x2040u || mth == 0x1C00u || mth == 0x1614u) return 1674;
            if (mth == 0x0200u) saw_rt = true;
            if (mth == 0x0900u && (out59[i + 1u] & (1u << 29)) != 0u) saw_vb = true;
            if (mth == 0x0F7Cu) saw_vp = true;
            if (mth == 0x140Cu && out59[i + 1u] == 0x800u) saw_vpid = true;
            if (mth == 0x15DCu) saw_beg = true;
            if (mth == 0x15E0u) saw_end = true;
            i += 1u + cnt;
        }
        if (!saw_rt || !saw_vb || !saw_vp || !saw_vpid || !saw_beg || !saw_end) return 1675;

        /* 59b: Fermi MUST emit NV906F headers (top 3 bits == 1) and MUST NOT emit NV50 0x0200/0x0900/0x15E0 */
        size_t nf = bare_gpu_encode_triangle(&p_fermi, &op59, out59, 256u);
        if (nf == 0u) return 1676;
        for (size_t i = 0u; i < nf; ) {
            const uint32_t h = out59[i];
            if ((h >> 29) != 1u) return 1677;
            const uint32_t cnt = (h >> 16) & 0x1FFFu;
            const uint32_t mth = (h & 0x1FFFu) * 4u;
            if (mth == 0x0200u || mth == 0x0900u || mth == 0x15E0u) return 1678;
            i += 1u + cnt;
        }
    }

    /* 60. P143 AMD PA_CL_CLIP_CNTL (0x0204) DX_CLIP_SPACE_DEF (bit 19 = 0x80000) & CB_BLEND0_CONTROL DISABLE_ROP3 (bit 31) */
    {
        static uint32_t st60[1024], out60[256];
        static const uint16_t dids60[3] = { 0x6898u, 0x67dfu, 0x744cu }; /* TeraScale2, Polaris, RDNA3 */
        for (unsigned k = 0u; k < 3u; ++k) {
            BareGpuProfile p60;
            if (!bare_gpu_classify(0x1002u, dids60[k], &p60)) return 1680 + (int)k;
            BareGpuTriOp op60; zero_mem(&op60, sizeof(op60));
            op60.state_cpu = st60; op60.state_gpu = 0x20000000ull; op60.shader_gpu = 0x20010000ull;
            op60.color_gpu = 0x10000000ull; op60.width = 32u; op60.height = 32u; op60.bpp = 4u; op60.color_pitch = 128u;
            op60.flags = BARE_GPU_3D_ALPHA_BLEND;
            op60.fence_gpu = 0x20020000ull; op60.fence_value = 1u;
            size_t n60 = bare_gpu_encode_triangle(&p60, &op60, out60, 256u);
            if (n60 == 0u) return 1683 + (int)k;
            bool saw_clip = false, saw_bld = false;
            for (size_t i = 0u; i < n60; ) {
                const uint32_t cnt = ((out60[i] >> 16) & 0x3FFFu) + 2u;
                if (((out60[i] >> 8) & 0xFFu) == 0x69u) {
                    if (out60[i + 1u] == 0x0202u && cnt == 6u && out60[i + 4u] == 0x00080000u) saw_clip = true;
                    if (out60[i + 1u] == 0x01E0u && (out60[i + 2u] & 0xC0000000u) == 0xC0000000u) saw_bld = true;
                }
                i += cnt;
            }
            if (!saw_clip || !saw_bld) return 1686 + (int)k;
        }
    }

    /* 61. P144 AMD RDNA 3/4 VGT_SHADER_STAGES_EN (0x02D5) NGG PRIMGEN_EN|GS_EN|ES_REAL (0x2030) vs pre-RDNA3 (0) */
    {
        static uint32_t st61[1024], out61[256];
        static const struct { uint16_t did; uint32_t exp_reg; uint32_t exp_vgt; } cases61[4] = {
            { 0x67dfu, 0x02D5u, 0u },          /* Polaris */
            { 0x73bfu, 0x02D5u, 0u },          /* RDNA 2 */
            { 0x744cu, 0x02D5u, 0x00002030u }, /* RDNA 3 (GFX11 NGG: ES_REAL|GS_EN|PRIMGEN_EN) */
            { 0x7550u, 0x02A6u, 0x00000020u }, /* RDNA 4 (GFX12 gc_12_0_0_offset.h: 0x02A6 GS_EN) */
        };
        for (unsigned k = 0u; k < 4u; ++k) {
            BareGpuProfile p61;
            if (!bare_gpu_classify(0x1002u, cases61[k].did, &p61)) return 1690 + (int)k;
            BareGpuTriOp op61; zero_mem(&op61, sizeof(op61));
            op61.state_cpu = st61; op61.state_gpu = 0x20000000ull; op61.shader_gpu = 0x20010000ull;
            op61.color_gpu = 0x10000000ull; op61.width = 32u; op61.height = 32u; op61.bpp = 4u; op61.color_pitch = 128u;
            op61.fence_gpu = 0x20020000ull; op61.fence_value = 1u;
            size_t n61 = bare_gpu_encode_triangle(&p61, &op61, out61, 256u);
            if (n61 == 0u) return 1694 + (int)k;
            bool saw_vgt = false;
            for (size_t i = 0u; i < n61; ) {
                const uint32_t cnt = ((out61[i] >> 16) & 0x3FFFu) + 2u;
                if (((out61[i] >> 8) & 0xFFu) == 0x69u && out61[i + 1u] == cases61[k].exp_reg) {
                    if (out61[i + 2u] != cases61[k].exp_vgt) return 1698 + (int)k;
                    saw_vgt = true;
                }
                i += cnt;
            }
            if (!saw_vgt) return 1702 + (int)k;
        }
    }

    /* 62. P145 Intel SF_CLIP_VIEWPORT (gen80.xml) Guardband [-1,+1] & X/Y Max ViewPort (width-1, height-1) */
    {
        static uint32_t st62[1024], out62[256];
        static const uint16_t dids62[2] = { 0x1912u, 0x56A0u }; /* Gen 9, Xe-HPG */
        for (unsigned k = 0u; k < 2u; ++k) {
            BareGpuProfile p62;
            if (!bare_gpu_classify(0x8086u, dids62[k], &p62)) return 1710 + (int)k;
            BareGpuTriOp op62; zero_mem(&op62, sizeof(op62));
            op62.state_cpu = st62; op62.state_gpu = 0x20000000ull; op62.shader_gpu = 0x20010000ull;
            op62.color_gpu = 0x10000000ull; op62.width = 64u; op62.height = 32u; op62.bpp = 4u; op62.color_pitch = 256u;
            op62.fence_gpu = 0x20020000ull; op62.fence_value = 1u;
            if (bare_gpu_encode_triangle(&p62, &op62, out62, 256u) == 0u) return 1712 + (int)k;
            const uint32_t *vp = &st62[0x140u / 4u];
            if (vp[8] != 0xBF800000u || vp[9] != 0x3F800000u || vp[10] != 0xBF800000u || vp[11] != 0x3F800000u)
                return 1714 + (int)k;
            /* 63.0f = 0x427C0000, 31.0f = 0x41F80000 */
            if (vp[12] != 0u || vp[13] != 0x427C0000u || vp[14] != 0u || vp[15] != 0x41F80000u)
                return 1716 + (int)k;
        }
    }

    /* 63. P146 Intel Gen 6-7.5 BLEND_STATE_ENTRY (gen60.xml, 2 DW, NO header) vs Gen 8+ (3 DW) */
    {
        static uint32_t st63[1024], out63[256];
        BareGpuProfile p6, p75, p9;
        if (!bare_gpu_classify(0x8086u, 0x0126u, &p6))  return 1720;
        if (!bare_gpu_classify(0x8086u, 0x0412u, &p75)) return 1721;
        if (!bare_gpu_classify(0x8086u, 0x1912u, &p9))  return 1722;
        BareGpuTriOp op63; zero_mem(&op63, sizeof(op63));
        op63.state_cpu = st63; op63.state_gpu = 0x20000000ull; op63.shader_gpu = 0x20010000ull;
        op63.color_gpu = 0x10000000ull; op63.width = 32u; op63.height = 32u; op63.bpp = 4u; op63.color_pitch = 128u;
        op63.flags = BARE_GPU_3D_ALPHA_BLEND;
        op63.wgpu_flags = WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) |
                          (128u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
        op63.fence_gpu = 0x20020000ull; op63.fence_value = 1u;

        const BareGpuProfile *g67[2] = { &p6, &p75 };
        for (unsigned k = 0u; k < 2u; ++k) {
            if (bare_gpu_encode_triangle(g67[k], &op63, out63, 256u) == 0u) return 1723 + (int)k;
            const uint32_t *b = &st63[0x100u / 4u];
            if ((b[0] & (1u << 31)) == 0u || ((b[0] >> 5) & 0x1Fu) != 0x03u || (b[0] & 0x1Fu) != 0x13u) return 1725 + (int)k;
            if ((b[1] & ((1u << 16) | (1u << 1))) != ((1u << 16) | (1u << 1)) || ((b[1] >> 13) & 7u) != WGPU_DEPTH_GREATER || b[2] != 0u)
                return 1727 + (int)k;
        }
        if (bare_gpu_encode_triangle(&p9, &op63, out63, 256u) == 0u) return 1729;
        const uint32_t *b9 = &st63[0x100u / 4u];
        if ((b9[0] & (1u << 27)) == 0u || (b9[1] & (1u << 31)) == 0u || b9[2] != (1u << 1)) return 1730;
    }

    /* 64. P147 Intel Gen 6-7.5 DEPTH_STENCIL_STATE (+0x1C0) & 0x780E DW2 / 0x7825 pointer */
    {
        static uint32_t st64[1024], out64[256];
        BareGpuProfile p6, p75;
        if (!bare_gpu_classify(0x8086u, 0x0126u, &p6))  return 1735;
        if (!bare_gpu_classify(0x8086u, 0x0412u, &p75)) return 1736;
        BareGpuTriOp op64; zero_mem(&op64, sizeof(op64));
        op64.state_cpu = st64; op64.state_gpu = 0x20000000ull; op64.shader_gpu = 0x20010000ull;
        op64.color_gpu = 0x10000000ull; op64.width = 32u; op64.height = 32u; op64.bpp = 4u; op64.color_pitch = 128u;
        op64.depth_gpu = 0x12000000ull; op64.depth_pitch = 64u; op64.depth_func = WGPU_DEPTH_LESS;
        op64.flags = BARE_GPU_3D_DEPTH_TEST | BARE_GPU_3D_DEPTH_WRITE;
        op64.wgpu_flags = WGPU_TRIANGLE_DEPTH_TEST;
        op64.fence_gpu = 0x20020000ull; op64.fence_value = 1u;

        const uint32_t want_ds2 = (1u << 31) | ((WGPU_DEPTH_LESS & 7u) << 27) | (1u << 26);
        if (bare_gpu_encode_triangle(&p6, &op64, out64, 256u) == 0u) return 1737;
        if (st64[0x1C0u / 4u + 2u] != want_ds2) return 1738;
        size_t n75 = bare_gpu_encode_triangle(&p75, &op64, out64, 256u);
        if (n75 == 0u || st64[0x1C0u / 4u + 2u] != want_ds2) return 1739;
        bool saw_7825 = false;
        for (size_t i = 0u; i < n75; ) {
            const uint32_t h = out64[i];
            if (h == (0x0Au << 23)) break;
            const uint32_t subop = (h >> 16) & 0xFFFFu;
            if (subop == 0x6904u) { i += 1u; continue; }
            const uint32_t len = (h & 0xFFu) + 2u;
            if (subop == 0x7825u && len == 2u && out64[i + 1u] == (0x1C0u | 1u)) saw_7825 = true;
            i += len;
        }
        if (!saw_7825) return 1740;
    }

    /* 65. P148 Intel Gen 4.5-5 COLOR_CALC_STATE (8 DW) & VS/CLIP/SF/WM General State (Mesa gen45.xml/gen5.xml) */
    {
        static uint32_t st65[1024], out65[256];
        static const uint16_t dids65[2] = { 0x2A42u, 0x0046u }; /* Gen 4.5 GM45, Gen 5 Ironlake */
        for (unsigned k = 0u; k < 2u; ++k) {
            BareGpuProfile p65;
            if (!bare_gpu_classify(0x8086u, dids65[k], &p65)) return 1745 + (int)k;
            BareGpuTriOp op65; zero_mem(&op65, sizeof(op65));
            op65.state_cpu = st65; op65.state_gpu = 0x20000000ull; op65.shader_gpu = 0x20010000ull;
            op65.color_gpu = 0x10000000ull; op65.width = 32u; op65.height = 32u; op65.bpp = 4u; op65.color_pitch = 128u;
            op65.depth_gpu = 0x12000000ull; op65.depth_pitch = 64u; op65.depth_func = WGPU_DEPTH_LESS;
            op65.tex_gpu = 0x13000000ull; op65.tex_width = 16u; op65.tex_height = 16u; op65.tex_bpp = 4u; op65.tex_pitch = 64u;
            op65.v[0].q = 256u; op65.v[1].q = 256u; op65.v[2].q = 256u;
            op65.flags = BARE_GPU_3D_DEPTH_TEST | BARE_GPU_3D_DEPTH_WRITE | BARE_GPU_3D_ALPHA_BLEND | BARE_GPU_3D_TEXTURE;
            op65.wgpu_flags = WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_ALPHA_TEST |
                              (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) |
                              (128u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
            op65.fence_gpu = 0x20020000ull; op65.fence_value = 1u;

            if (bare_gpu_encode_triangle(&p65, &op65, out65, 256u) == 0u) return 1747 + (int)k;
            const uint32_t *cc = &st65[0x100u / 4u];
            /* COLOR_CALC_STATE DW2: DepthTestEn[15], DepthFunc[14:12]=LESS(2), DepthWriteEn[11] */
            if (cc[2] != ((1u << 15) | ((WGPU_DEPTH_LESS & 7u) << 12) | (1u << 11))) return 1749 + (int)k;
            /* COLOR_CALC_STATE DW3: ColorBufferBlendEn[12] | AlphaTestEn[11] | AlphaTestFunc[10:8]=GREATER */
            if (cc[3] != ((1u << 12) | (1u << 11) | ((WGPU_DEPTH_GREATER & 7u) << 8))) return 1751 + (int)k;
            /* COLOR_CALC_STATE DW5: SrcAlpha[11:7]=SRC_ALPHA(3), DstAlpha[6:2]=INV_SRC_ALPHA(0x13) */
            if (cc[5] != ((0x03u << 7) | (0x13u << 2))) return 1753 + (int)k;
            /* COLOR_CALC_STATE DW6: SrcColor[28:24]=3, DstColor[23:19]=0x13, PreBlendClamp[1]=1 */
            if (cc[6] != ((0x03u << 24) | (0x13u << 19) | (1u << 1))) return 1755 + (int)k;
            /* COLOR_CALC_STATE DW7: AlphaRef UNORM8 = 128 */
            if (cc[7] != 128u) return 1757 + (int)k;

            /* VS_STATE (+0x280), CLIP_STATE (+0x2C0), SF_STATE (+0x300), WM_STATE (+0x340) */
            const uint32_t *vs = &st65[0x280u / 4u];
            const uint32_t *cl = &st65[0x2C0u / 4u];
            const uint32_t *sf = &st65[0x300u / 4u];
            const uint32_t *wm = &st65[0x340u / 4u];
            if (vs[0] != (0x800u | (1u << 1)) || vs[1] != 0u || vs[3] != ((2u << 11) | 1u) || vs[6] != 1u)
                return 1759 + (int)k;
            if (cl[5] != ((1u << 30) | (1u << 28) | (1u << 27))) return 1761 + (int)k;
            if (sf[3] != ((2u << 11) | (1u << 4) | 1u) || sf[5] != (0x140u | (1u << 1) | 1u) || sf[6] != 0u)
                return 1763 + (int)k;
            if (wm[1] != (2u << 18) || wm[3] != ((2u << 11) | 6u) || wm[4] != (0x0C0u | (1u << 2)) || wm[6] != 0u)
                return 1765 + (int)k;

            /* Negative: disabling depth, blend, alpha-test, and texture must clear all enable bits cleanly */
            op65.flags = 0u; op65.wgpu_flags = 0u;
            if (bare_gpu_encode_triangle(&p65, &op65, out65, 256u) == 0u) return 1767 + (int)k;
            if (cc[2] != 0u || cc[3] != 0u || cc[7] != 0u || wm[4] != 0x0C0u) return 1769 + (int)k;
        }
    }

    /* 66. P149 AMD TeraScale 1-3 PACKET3_SET_RESOURCE(0x6D) / SET_SAMPLER(0x6E) & evergreend.h CB_COLOR0_INFO */
    {
        static uint32_t st66[1024], out66[256];
        static const uint16_t dids66[3] = { 0x9440u, 0x6898u, 0x6718u }; /* TeraScale 1 (RV770), 2 (Cypress), 3 (Cayman) */
        for (unsigned k = 0u; k < 3u; ++k) {
            BareGpuProfile p66;
            if (!bare_gpu_classify(0x1002u, dids66[k], &p66)) return 1772 + (int)k;
            BareGpuTriOp op66; zero_mem(&op66, sizeof(op66));
            op66.state_cpu = st66; op66.state_gpu = 0x20000000ull; op66.shader_gpu = 0x20010000ull;
            op66.color_gpu = 0x10000000ull; op66.width = 32u; op66.height = 32u; op66.bpp = 4u; op66.color_pitch = 128u;
            op66.tex_gpu = 0x13000000ull; op66.tex_width = 16u; op66.tex_height = 16u; op66.tex_bpp = 4u; op66.tex_pitch = 64u;
            op66.v[0].q = 256u; op66.v[1].q = 256u; op66.v[2].q = 256u;
            op66.flags = BARE_GPU_3D_TEXTURE;
            op66.tex_flags = WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_MIRROR_U;
            op66.fence_gpu = 0x20020000ull; op66.fence_value = 1u;

            size_t n66 = bare_gpu_encode_triangle(&p66, &op66, out66, 256u);
            if (n66 == 0u) return 1775 + (int)k;
            bool saw_tex_rsrc = false, saw_vbo_rsrc = false, saw_smp = false, saw_cb = false;
            for (size_t i = 0u; i < n66; ) {
                const uint32_t h = out66[i];
                const uint32_t cnt = ((h >> 16) & 0x3FFFu) + 2u;
                const uint32_t op = (h >> 8) & 0xFFu;
                if (op == 0x76u) return 1778 + (int)k; /* Illegal SET_SH_REG on TeraScale */
                if (op == 0x69u && out66[i + 1u] == 0x0220u) return 1781 + (int)k; /* Illegal fake 0x0220 */
                if (op == 0x69u && out66[i + 1u] == 0x0318u && cnt == 8u) {
                    const uint32_t info = out66[i + 6u];
                    if (((info >> 2) & 0x3Fu) != 0x1Au || ((info >> 15) & 3u) != 1u) return 1784 + (int)k;
                    saw_cb = true;
                } else if (op == 0x6Du && cnt == 10u) {
                    if (out66[i + 1u] == 0u && (out66[i + 2u] & 7u) == 1u && (out66[i + 9u] >> 30) == 2u && (out66[i + 9u] & 0x3Fu) == 0x1Au)
                        saw_tex_rsrc = true;
                    else if (out66[i + 1u] == 8u && (out66[i + 9u] >> 30) == 3u && ((out66[i + 4u] >> 8) & 0x7FFu) == 40u)
                        saw_vbo_rsrc = true;
                } else if (op == 0x6Eu && cnt == 5u) {
                    if (out66[i + 1u] == 0u && (out66[i + 2u] & 7u) == 1u && ((out66[i + 2u] >> 9) & 3u) == 1u && (out66[i + 4u] >> 31) == 1u)
                        saw_smp = true;
                }
                i += cnt;
            }
            if (!saw_cb || !saw_tex_rsrc || !saw_vbo_rsrc || !saw_smp) return 1787 + (int)k;
            /* Negative: TeraScale SQ_TEX_RESOURCE_WORD0.PITCH is strictly 8-texel-granular -> 4-texel pitch (16B) MUST fail closed! */
            op66.tex_width = 4u; op66.tex_pitch = 16u;
            if (bare_gpu_encode_triangle(&p66, &op66, out66, 256u) != 0u) return 1790 + (int)k;
        }
    }

    /* 67. P150 NVIDIA Volta..Blackwell 64-bit SET_PIPELINE_PROGRAM_ADDRESS_A/B (0x2054/0x2154) vs Fermi..Pascal 0x1608 */
    {
        static uint32_t st67[1024], out67[256];
        static const uint16_t dids67[4] = { 0x1B80u, 0x1D81u, 0x2684u, 0x2B85u }; /* Pascal, Volta, Ada, Blackwell */
        for (unsigned k = 0u; k < 4u; ++k) {
            BareGpuProfile p67;
            if (!bare_gpu_classify(0x10DEu, dids67[k], &p67)) return 1793 + (int)k;
            BareGpuTriOp op67; zero_mem(&op67, sizeof(op67));
            op67.state_cpu = st67; op67.state_gpu = 0x20000000ull; op67.shader_gpu = 0x120010000ull;
            op67.color_gpu = 0x10000000ull; op67.width = 32u; op67.height = 32u; op67.bpp = 4u; op67.color_pitch = 128u;
            op67.fence_gpu = 0x20020000ull; op67.fence_value = 1u;

            size_t n67 = bare_gpu_encode_triangle(&p67, &op67, out67, 256u);
            if (n67 == 0u) return 1797 + (int)k;
            const bool is_volta_plus = (p67.arch >= BARE_GPU_NV_VOLTA);
            bool saw_1608 = false, saw_vs64 = false, saw_ps64 = false;
            for (size_t i = 0u; i < n67; ) {
                const uint32_t h = out67[i];
                const uint32_t cnt = (h >> 16) & 0x1FFFu;
                const uint32_t mth = (h & 0x1FFFu) * 4u;
                if (mth == 0x1608u) saw_1608 = true;
                else if (mth == 0x2054u && cnt == 2u && out67[i + 1u] == 1u && out67[i + 2u] == 0x20010800u) saw_vs64 = true;
                else if (mth == 0x2154u && cnt == 2u && out67[i + 1u] == 1u && out67[i + 2u] == 0x20010000u) saw_ps64 = true;
                i += 1u + cnt;
            }
            if (is_volta_plus && (saw_1608 || !saw_vs64 || !saw_ps64)) return 1890 + (int)k;
            if (!is_volta_plus && (!saw_1608 || saw_vs64 || saw_ps64)) return 1894 + (int)k;
        }
    }

    /* 68. P151 Intel Gen 8..Xe3 3DSTATE_VS DW7[2] SIMD8 / DW8[20:16] URBOutputLen & VB MOCS[22:16] (gen8..gen125.xml) */
    {
        static uint32_t st68[1024], out68[256];
        static const uint16_t dids68[4] = { 0x22B0u, 0x1912u, 0x56A0u, 0x64A0u }; /* Gen8, Gen9, Xe-HPG, Xe2 */
        static const uint32_t want_mocs68[4] = { 0x78u, 0x04u, 0x06u, 0x02u };
        for (unsigned k = 0u; k < 4u; ++k) {
            BareGpuProfile p68;
            if (!bare_gpu_classify(0x8086u, dids68[k], &p68)) return 1900 + (int)k;
            BareGpuTriOp op68; zero_mem(&op68, sizeof(op68));
            op68.state_cpu = st68; op68.state_gpu = 0x20000000ull; op68.shader_gpu = 0x20010000ull;
            op68.color_gpu = 0x10000000ull; op68.width = 32u; op68.height = 32u; op68.bpp = 4u; op68.color_pitch = 128u;
            op68.fence_gpu = 0x20020000ull; op68.fence_value = 1u;
            size_t n68 = bare_gpu_encode_triangle(&p68, &op68, out68, 256u);
            if (n68 == 0u) return 1904 + (int)k;
            bool saw_vs = false, saw_vb = false;
            for (size_t i = 0u; i < n68; ) {
                const uint32_t h = out68[i];
                if (h == (0x0Au << 23)) break;
                const uint32_t subop = (h >> 16) & 0xFFFFu;
                if (subop == 0x6904u) { i += 1u; continue; }
                const uint32_t len = (h & 0xFFu) + 2u;
                if (subop == 0x7810u && len == 9u) {
                    /* DW7: SIMD8DispatchEnable[2]=1, VertexCacheDisable[1]=0, Enable[0]=1; DW8: URBOutLen[20:16]=2, CullMask[7:0]=0 */
                    if ((out68[i + 7u] & 7u) != ((1u << 2) | 1u)) return 1908 + (int)k;
                    if (out68[i + 8u] != (2u << 16)) return 1912 + (int)k;
                    saw_vs = true;
                } else if (subop == 0x7808u && len == 5u) {
                    if (((out68[i + 1u] >> 16) & 0x7Fu) != want_mocs68[k]) return 1916 + (int)k;
                    saw_vb = true;
                }
                i += len;
            }
            if (!saw_vs || !saw_vb) return 1920 + (int)k;
        }
    }

    /* 69. P152 Intel Gen 7-7.5 3DSTATE_CLIP/SF CullMode=NONE & 3DSTATE_SBE ReadOff[9:4]=1; Gen 8+ EarlyCull[18] */
    {
        static uint32_t st69[1024], out69[256];
        BareGpuProfile p75, p9;
        if (!bare_gpu_classify(0x8086u, 0x0412u, &p75)) return 1925;
        if (!bare_gpu_classify(0x8086u, 0x1912u, &p9))  return 1926;
        BareGpuTriOp op69; zero_mem(&op69, sizeof(op69));
        op69.state_cpu = st69; op69.state_gpu = 0x20000000ull; op69.shader_gpu = 0x20010000ull;
        op69.color_gpu = 0x10000000ull; op69.width = 32u; op69.height = 32u; op69.bpp = 4u; op69.color_pitch = 128u;
        op69.fence_gpu = 0x20020000ull; op69.fence_value = 1u;

        size_t n75 = bare_gpu_encode_triangle(&p75, &op69, out69, 256u);
        if (n75 == 0u) return 1927;
        bool ok_clip75 = false, ok_sf75 = false, ok_sbe75 = false;
        for (size_t i = 0u; i < n75; ) {
            const uint32_t h = out69[i];
            if (h == (0x0Au << 23)) break;
            const uint32_t subop = (h >> 16) & 0xFFFFu;
            if (subop == 0x6904u) { i += 1u; continue; }
            const uint32_t len = (h & 0xFFu) + 2u;
            if (subop == 0x7812u && len == 4u && out69[i + 1u] == ((1u << 18) | (1u << 16))) ok_clip75 = true;
            else if (subop == 0x7813u && len == 7u && ((out69[i + 2u] >> 29) & 3u) == 1u) ok_sf75 = true;
            else if (subop == 0x781Fu && len == 14u && out69[i + 1u] == ((2u << 22) | (2u << 11) | (1u << 4))) ok_sbe75 = true;
            i += len;
        }
        if (!ok_clip75 || !ok_sf75 || !ok_sbe75) return 1928;

        size_t n9 = bare_gpu_encode_triangle(&p9, &op69, out69, 256u);
        if (n9 == 0u) return 1929;
        bool ok_clip9 = false;
        for (size_t i = 0u; i < n9; ) {
            const uint32_t h = out69[i];
            if (h == (0x0Au << 23)) break;
            const uint32_t subop = (h >> 16) & 0xFFFFu;
            if (subop == 0x6904u) { i += 1u; continue; }
            const uint32_t len = (h & 0xFFu) + 2u;
            if (subop == 0x7812u && len == 4u && out69[i + 1u] == (1u << 18)) ok_clip9 = true;
            i += len;
        }
        if (!ok_clip9) return 1930;
    }

    /* 70. P153 Intel Gen 6 (Sandy Bridge) 3DSTATE_VIEWPORT_STATE_POINTERS (0x780D, 4 DW) & 3DSTATE_SF (0x7813, 20 DW) */
    {
        static uint32_t st70[1024], out70[256];
        BareGpuProfile p6;
        if (!bare_gpu_classify(0x8086u, 0x0126u, &p6)) return 1935;
        BareGpuTriOp op70; zero_mem(&op70, sizeof(op70));
        op70.state_cpu = st70; op70.state_gpu = 0x20000000ull; op70.shader_gpu = 0x20010000ull;
        op70.color_gpu = 0x10000000ull; op70.width = 32u; op70.height = 32u; op70.bpp = 4u; op70.color_pitch = 128u;
        op70.fence_gpu = 0x20020000ull; op70.fence_value = 1u;
        size_t n70 = bare_gpu_encode_triangle(&p6, &op70, out70, 256u);
        if (n70 == 0u) return 1936;
        bool saw_vp6 = false, saw_sf6 = false;
        for (size_t i = 0u; i < n70; ) {
            const uint32_t h = out70[i];
            if (h == (0x0Au << 23)) break;
            const uint32_t subop = (h >> 16) & 0xFFFFu;
            if (subop == 0x6904u) { i += 1u; continue; }
            const uint32_t len = (h & 0xFFu) + 2u;
            if (subop == 0x780Du && len == 4u && (h & ((1u << 11) | (1u << 10))) == ((1u << 11) | (1u << 10)) &&
                out70[i + 1u] == 0x160u && out70[i + 2u] == 0x140u) saw_vp6 = true;
            else if (subop == 0x7813u && len == 20u && out70[i + 1u] == ((2u << 22) | (2u << 11) | (1u << 4)) &&
                     out70[i + 2u] == 3u && ((out70[i + 3u] >> 29) & 3u) == 1u) saw_sf6 = true;
            i += len;
        }
        if (!saw_vp6 || !saw_sf6) return 1937;
    }

    /* 71. P154 NVIDIA Maxwell..Blackwell TIC v2 (NVB097_TEXHEAD_PITCH, clb097tex.h) vs Fermi/Kepler TIC v1 */
    {
        static uint32_t st71[1024], out71[256];
        BareGpuProfile pf, pa;
        if (!bare_gpu_classify(0x10DEu, 0x06C0u, &pf)) return 1940; /* Fermi */
        if (!bare_gpu_classify(0x10DEu, 0x2684u, &pa)) return 1941; /* Ada */
        BareGpuTriOp op71; zero_mem(&op71, sizeof(op71));
        op71.state_cpu = st71; op71.state_gpu = 0x20000000ull; op71.shader_gpu = 0x20010000ull;
        op71.color_gpu = 0x10000000ull; op71.width = 32u; op71.height = 32u; op71.bpp = 4u; op71.color_pitch = 128u;
        op71.tex_gpu = 0x13000000ull; op71.tex_width = 8u; op71.tex_height = 8u; op71.tex_bpp = 4u; op71.tex_pitch = 32u;
        op71.v[0].q = 256u; op71.v[1].q = 256u; op71.v[2].q = 256u;
        op71.flags = BARE_GPU_3D_TEXTURE;
        op71.fence_gpu = 0x20020000ull; op71.fence_value = 1u;

        /* Fermi TIC v1: DW4 bit 31 == 0, DW2 bit 14 == TWO_D(1) | bit 18 == PITCH | bit 31 == NORM */
        if (bare_gpu_encode_triangle(&pf, &op71, out71, 256u) == 0u) return 1942;
        if ((st71[4] & (1u << 31)) != 0u || st71[3] != 32u || ((st71[2] >> 14) & 0xFu) != 1u) return 1943;

        /* Ada TIC v2: DW2[23:21]==2(SELECT_PITCH), DW3==32>>5==1, DW4==7|(1<<23), DW5==7|(1<<31) */
        if (bare_gpu_encode_triangle(&pa, &op71, out71, 256u) == 0u) return 1944;
        if (((st71[2] >> 21) & 7u) != 2u || st71[3] != 1u || st71[4] != (7u | (1u << 23)) || st71[5] != (7u | (1u << 31)))
            return 1945;

        /* Negative: Ada TIC v2 MUST fail closed on non-32B-aligned pitch (16B) or non-32B-aligned address! */
        op71.tex_width = 4u; op71.tex_pitch = 16u;
        if (bare_gpu_encode_triangle(&pa, &op71, out71, 256u) != 0u) return 1946;
        op71.tex_pitch = 32u; op71.tex_gpu = 0x13000010ull;
        if (bare_gpu_encode_triangle(&pa, &op71, out71, 256u) != 0u) return 1947;
    }

    /* 72. P155 AMD SPI_VS_OUT_CONFIG (0x01B1: VS_EXPORT_COUNT=1 -> 2 params) & PA_SU_SC_MODE_CNTL (0x0205: cull=0) */
    {
        static uint32_t st72[1024], out72[256];
        static const uint16_t dids72[3] = { 0x6898u, 0x67DFu, 0x744Cu }; /* TeraScale 2, Polaris, RDNA 3 */
        for (unsigned k = 0u; k < 3u; ++k) {
            BareGpuProfile p72;
            if (!bare_gpu_classify(0x1002u, dids72[k], &p72)) return 1950 + (int)k;
            BareGpuTriOp op72; zero_mem(&op72, sizeof(op72));
            op72.state_cpu = st72; op72.state_gpu = 0x20000000ull; op72.shader_gpu = 0x20010000ull;
            op72.color_gpu = 0x10000000ull; op72.width = 32u; op72.height = 32u; op72.bpp = 4u; op72.color_pitch = 128u;
            op72.fence_gpu = 0x20020000ull; op72.fence_value = 1u;
            size_t n72 = bare_gpu_encode_triangle(&p72, &op72, out72, 256u);
            if (n72 == 0u) return 1953 + (int)k;
            bool saw_vs_out = false, saw_su_sc = false;
            for (size_t i = 0u; i < n72; ) {
                const uint32_t h = out72[i];
                const uint32_t cnt = ((h >> 16) & 0x3FFFu) + 2u;
                const uint32_t op = (h >> 8) & 0xFFu;
                if (op == 0x69u && out72[i + 1u] == 0x01B1u && cnt == 3u && out72[i + 2u] == (1u << 1)) saw_vs_out = true;
                else if (op == 0x69u && out72[i + 1u] == 0x0202u && cnt == 6u && out72[i + 5u] == 0u) saw_su_sc = true;
                i += cnt;
            }
            if (!saw_vs_out || !saw_su_sc) return 1956 + (int)k;
        }
    }

    /* 73. P156 Intel Gen 4.5-5 VERTEX_ELEMENT_STATE DW1[7:0] DestOffset (0/4/8/12) & NVIDIA Z-clip [0,1] (0x0C08/0x193C) */
    {
        static uint32_t st73[1024], out73[256];
        BareGpuProfile p45, p9, pa;
        if (!bare_gpu_classify(0x8086u, 0x2A42u, &p45)) return 1960;
        if (!bare_gpu_classify(0x8086u, 0x1912u, &p9))  return 1961;
        if (!bare_gpu_classify(0x10DEu, 0x2684u, &pa))  return 1962;
        BareGpuTriOp op73; zero_mem(&op73, sizeof(op73));
        op73.state_cpu = st73; op73.state_gpu = 0x20000000ull; op73.shader_gpu = 0x20010000ull;
        op73.color_gpu = 0x10000000ull; op73.width = 32u; op73.height = 32u; op73.bpp = 4u; op73.color_pitch = 128u;
        op73.fence_gpu = 0x20020000ull; op73.fence_value = 1u;

        size_t n45 = bare_gpu_encode_triangle(&p45, &op73, out73, 256u);
        bool ok_ve45 = false;
        for (size_t i = 0u; i < n45; ) {
            const uint32_t h = out73[i];
            if (h == (0x0Au << 23)) break;
            const uint32_t subop = (h >> 16) & 0xFFFFu;
            if (subop == 0x6904u) { i += 1u; continue; }
            const uint32_t len = (h & 0xFFu) + 2u;
            if (subop == 0x7809u && len == 9u &&
                out73[i + 2u] == 0x22220000u && out73[i + 4u] == 0x11110004u &&
                out73[i + 6u] == 0x11110008u && out73[i + 8u] == 0x1123000Cu) ok_ve45 = true;
            i += len;
        }
        if (!ok_ve45) return 1963;

        size_t n9 = bare_gpu_encode_triangle(&p9, &op73, out73, 256u);
        bool ok_ve9 = false;
        for (size_t i = 0u; i < n9; ) {
            const uint32_t h = out73[i];
            if (h == (0x0Au << 23)) break;
            const uint32_t subop = (h >> 16) & 0xFFFFu;
            if (subop == 0x6904u) { i += 1u; continue; }
            const uint32_t len = (h & 0xFFu) + 2u;
            if (subop == 0x7809u && len == 9u &&
                out73[i + 2u] == 0x22220000u && out73[i + 4u] == 0x11110000u &&
                out73[i + 6u] == 0x11110000u && out73[i + 8u] == 0x11230000u) ok_ve9 = true;
            i += len;
        }
        if (!ok_ve9) return 1964;

        size_t na = bare_gpu_encode_triangle(&pa, &op73, out73, 256u);
        bool saw_zrange = false, saw_zctrl = false;
        for (size_t i = 0u; i < na; ) {
            const uint32_t h = out73[i];
            const uint32_t cnt = (h >> 16) & 0x1FFFu;
            const uint32_t mth = (h & 0x1FFFu) * 4u;
            if (mth == 0x0C08u && cnt == 2u && out73[i + 1u] == 0u && out73[i + 2u] == 0x3F800000u) saw_zrange = true;
            else if (mth == 0x193Cu && cnt == 1u && out73[i + 1u] == 1u) saw_zctrl = true;
            i += 1u + cnt;
        }
        if (!saw_zrange || !saw_zctrl) return 1965;
    }

    /* 74. P157 AMD CB_COLOR0_ATTRIB(0x031D)=0 (linear) & NVIDIA CULL_FACE_ENABLE(0x1918)=0 / RASTER_ENABLE(0x037C)=1 */
    {
        static uint32_t st74[1024], out74[256];
        BareGpuProfile ppol, pa;
        if (!bare_gpu_classify(0x1002u, 0x67DFu, &ppol)) return 1970;
        if (!bare_gpu_classify(0x10DEu, 0x2684u, &pa))   return 1971;
        BareGpuTriOp op74; zero_mem(&op74, sizeof(op74));
        op74.state_cpu = st74; op74.state_gpu = 0x20000000ull; op74.shader_gpu = 0x20010000ull;
        op74.color_gpu = 0x10000000ull; op74.width = 32u; op74.height = 32u; op74.bpp = 4u; op74.color_pitch = 128u;
        op74.fence_gpu = 0x20020000ull; op74.fence_value = 1u;

        size_t np = bare_gpu_encode_triangle(&ppol, &op74, out74, 256u);
        bool saw_cb_attr = false;
        for (size_t i = 0u; i < np; ) {
            const uint32_t cnt = ((out74[i] >> 16) & 0x3FFFu) + 2u;
            if (((out74[i] >> 8) & 0xFFu) == 0x69u && out74[i + 1u] == 0x0318u && cnt == 8u && out74[i + 7u] == 0u)
                saw_cb_attr = true;
            i += cnt;
        }
        if (!saw_cb_attr) return 1972;

        size_t na = bare_gpu_encode_triangle(&pa, &op74, out74, 256u);
        bool saw_cull0 = false, saw_rast1 = false;
        for (size_t i = 0u; i < na; ) {
            const uint32_t h = out74[i];
            const uint32_t cnt = (h >> 16) & 0x1FFFu;
            const uint32_t mth = (h & 0x1FFFu) * 4u;
            if (mth == 0x1918u && cnt == 1u && out74[i + 1u] == 0u) saw_cull0 = true;
            else if (mth == 0x037Cu && cnt == 1u && out74[i + 1u] == 1u) saw_rast1 = true;
            i += 1u + cnt;
        }
        if (!saw_cull0 || !saw_rast1) return 1973;
    }

    /* 75. P158 Intel Gen 7-7.5 3DSTATE_WM ThreadDispatchEnable(29)|KillsPixel(25) & AMD SPI_SHADER_USER_DATA_VS/GS_0..1 */
    {
        static uint32_t st75[1024], out75[256];
        BareGpuProfile p75, p9, ppol, pr3;
        if (!bare_gpu_classify(0x8086u, 0x0412u, &p75))  return 1980;
        if (!bare_gpu_classify(0x8086u, 0x1912u, &p9))   return 1981;
        if (!bare_gpu_classify(0x1002u, 0x67DFu, &ppol)) return 1982;
        if (!bare_gpu_classify(0x1002u, 0x744Cu, &pr3))  return 1983;
        BareGpuTriOp op75; zero_mem(&op75, sizeof(op75));
        op75.state_cpu = st75; op75.state_gpu = 0x20000000ull; op75.shader_gpu = 0x20010000ull;
        op75.color_gpu = 0x10000000ull; op75.width = 32u; op75.height = 32u; op75.bpp = 4u; op75.color_pitch = 128u;
        op75.fence_gpu = 0x20020000ull; op75.fence_value = 1u;
        op75.wgpu_flags = WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT);

        size_t n75 = bare_gpu_encode_triangle(&p75, &op75, out75, 256u);
        bool ok_wm75 = false;
        for (size_t i = 0u; i < n75; ) {
            const uint32_t h = out75[i];
            if (h == (0x0Au << 23)) break;
            const uint32_t subop = (h >> 16) & 0xFFFFu;
            if (subop == 0x6904u) { i += 1u; continue; }
            const uint32_t len = (h & 0xFFu) + 2u;
            if (subop == 0x7814u && len == 3u && out75[i + 1u] == ((1u << 29) | (1u << 25) | (1u << 11)))
                ok_wm75 = true;
            i += len;
        }
        if (!ok_wm75) return 1984;

        size_t n9 = bare_gpu_encode_triangle(&p9, &op75, out75, 256u);
        bool ok_wm9 = false;
        for (size_t i = 0u; i < n9; ) {
            const uint32_t h = out75[i];
            if (h == (0x0Au << 23)) break;
            const uint32_t subop = (h >> 16) & 0xFFFFu;
            if (subop == 0x6904u) { i += 1u; continue; }
            const uint32_t len = (h & 0xFFu) + 2u;
            if (subop == 0x7814u && len == 2u && out75[i + 1u] == (1u << 11))
                ok_wm9 = true;
            i += len;
        }
        if (!ok_wm9) return 1985;

        op75.wgpu_flags = 0u;
        const uint64_t exp_vbr = op75.state_gpu + 0x080ull;
        for (unsigned k = 0u; k < 2u; ++k) {
            const BareGpuProfile *pp = (k == 0u) ? &ppol : &pr3;
            const uint32_t exp_reg = (k == 0u) ? 0x004Cu : 0x008Cu;
            size_t na = bare_gpu_encode_triangle(pp, &op75, out75, 256u);
            bool saw_ud = false;
            for (size_t i = 0u; i < na; ) {
                const uint32_t cnt = ((out75[i] >> 16) & 0x3FFFu) + 2u;
                if (((out75[i] >> 8) & 0xFFu) == 0x76u && out75[i + 1u] == exp_reg && cnt == 4u &&
                    out75[i + 2u] == (uint32_t)exp_vbr && out75[i + 3u] == (uint32_t)(exp_vbr >> 32))
                    saw_ud = true;
                i += cnt;
            }
            if (!saw_ud) return 1986 + (int)k;
        }
    }

    /* 76. P159 AMD RDNA 3-4 CB_COLOR0_INFO FORMAT[4:0] (shift 0 per gc_11_0_0/gc_12_0_0) vs GCN..RDNA 2 FORMAT[6:2] (shift 2) */
    {
        static uint32_t st76[1024], out76[256];
        static const struct { uint16_t did; uint32_t bpp; uint32_t exp_info; } cases76[4] = {
            { 0x67DFu, 4u, (10u << 2) | (1u << 11) },                 /* Polaris: FORMAT[6:2]=10 | COMP_SWAP(1<<11) */
            { 0x73BFu, 4u, (10u << 2) | (1u << 7) | (1u << 11) },     /* RDNA 2:  FORMAT[6:2]=10 | LINEAR_GEN | COMP_SWAP */
            { 0x744Cu, 4u, (10u << 0) | (1u << 7) | (1u << 11) },     /* RDNA 3:  FORMAT[4:0]=10 | LINEAR_GEN | COMP_SWAP */
            { 0x7550u, 2u, (4u  << 0) | (1u << 7) | (2u << 11) },     /* RDNA 4:  FORMAT[4:0]=4  | LINEAR_GEN | SWAP_STD_REV(2) */
        };
        for (unsigned k = 0u; k < 4u; ++k) {
            BareGpuProfile p76;
            if (!bare_gpu_classify(0x1002u, cases76[k].did, &p76)) return 1990 + (int)k;
            BareGpuTriOp op76; zero_mem(&op76, sizeof(op76));
            op76.state_cpu = st76; op76.state_gpu = 0x20000000ull; op76.shader_gpu = 0x20010000ull;
            op76.color_gpu = 0x10000000ull; op76.width = 32u; op76.height = 32u;
            op76.bpp = cases76[k].bpp; op76.color_pitch = 32u * cases76[k].bpp;
            op76.fence_gpu = 0x20020000ull; op76.fence_value = 1u;
            size_t n76 = bare_gpu_encode_triangle(&p76, &op76, out76, 256u);
            bool ok76 = false;
            for (size_t i = 0u; i < n76; ) {
                const uint32_t cnt = ((out76[i] >> 16) & 0x3FFFu) + 2u;
                if (((out76[i] >> 8) & 0xFFu) == 0x69u) {
                    if (k == 3u && out76[i + 1u] == 0x03B0u && cnt == 3u && out76[i + 2u] == cases76[k].exp_info)
                        ok76 = true;
                    else if (k < 3u && out76[i + 1u] == 0x0318u && cnt == 8u && out76[i + 6u] == cases76[k].exp_info)
                        ok76 = true;
                }
                i += cnt;
            }
            if (!ok76) return 1994 + (int)k;
        }
    }

    /* 77. P160 AMD RDNA 4 (GFX12, gc_12_0_0_offset.h) authentic context & SH register map (zero stale GFX11 offsets!) */
    {
        static uint32_t st77[1024], out77[256];
        BareGpuProfile pr4;
        if (!bare_gpu_classify(0x1002u, 0x7550u, &pr4)) return 2000;
        BareGpuTriOp op77; zero_mem(&op77, sizeof(op77));
        op77.state_cpu = st77; op77.state_gpu = 0x20000000ull; op77.shader_gpu = 0x20010000ull;
        op77.color_gpu = 0x10000000ull; op77.width = 32u; op77.height = 32u; op77.bpp = 4u; op77.color_pitch = 128u;
        op77.depth_gpu = 0x10100000ull; op77.depth_pitch = 64u; op77.depth_func = WGPU_DEPTH_LESS;
        op77.flags = BARE_GPU_3D_DEPTH_TEST | BARE_GPU_3D_DEPTH_WRITE;
        op77.fence_gpu = 0x20020000ull; op77.fence_value = 1u;
        size_t n77 = bare_gpu_encode_triangle(&pr4, &op77, out77, 256u);
        if (n77 == 0u) return 2001;
        unsigned seen77 = 0u;
        for (size_t i = 0u; i < n77; ) {
            const uint32_t cnt = ((out77[i] >> 16) & 0x3FFFu) + 2u;
            const uint32_t op  = (out77[i] >> 8) & 0xFFu;
            const uint32_t reg = out77[i + 1u];
            if (op == 0x69u) {
                if (reg == 0x000Cu || reg == 0x008Eu || reg == 0x01B1u || reg == 0x02D5u || reg == 0x0010u)
                    return 2002; /* Stale pre-GFX12 offset MUST NOT be emitted on RDNA 4! */
                if (reg == 0x0060u) seen77 |= (1u << 0);
                if (reg == 0x0214u && cnt == 5u) seen77 |= (1u << 1);
                if (reg == 0x001Bu && cnt == 4u) seen77 |= (1u << 2);
                if (reg == 0x0207u && out77[i + 2u] == 0u) seen77 |= (1u << 3);
                if (reg == 0x0194u && cnt == 4u) seen77 |= (1u << 4);
                if (reg == 0x0197u && cnt == 6u) seen77 |= (1u << 5);
                if (reg == 0x0318u && cnt == 7u) seen77 |= (1u << 6);
                if (reg == 0x03B0u && out77[i + 2u] == (10u | (1u << 7) | (1u << 11))) seen77 |= (1u << 7);
                if (reg == 0x0005u && cnt == 9u) seen77 |= (1u << 8);
                if (reg == 0x02A6u && out77[i + 2u] == (1u << 5)) seen77 |= (1u << 9);
            } else if (op == 0x76u) {
                if (reg == 0x0088u || reg == 0x0048u) return 2003; /* Stale GFX6-11 VS/GS PGM offset! */
                if (reg == 0x0031u && out77[i + 2u] == (1u | (2u << 11))) seen77 |= (1u << 10);
                if (reg == 0x0084u && cnt == 4u) seen77 |= (1u << 11);
                if (reg == 0x008Au && cnt == 6u) seen77 |= (1u << 12);
            }
            i += cnt;
        }
        if (seen77 != ((1u << 13) - 1u)) return 2004;
    }

    /* 78. P161 NVIDIA SET_CT_WRITE(0)=0x1111 (0x1A00), VIEWPORT_CLIP_H/V (0x0C00..0x0C04), WINDOW_OFFSET=0 (0x0DF8) */
    {
        static uint32_t st78[1024], out78[256];
        static const uint16_t dids78[3] = { 0x05E2u, 0x06C0u, 0x2684u }; /* Tesla, Fermi, Ada */
        for (unsigned k = 0u; k < 3u; ++k) {
            BareGpuProfile p78;
            if (!bare_gpu_classify(0x10DEu, dids78[k], &p78)) return 2010 + (int)k;
            BareGpuTriOp op78; zero_mem(&op78, sizeof(op78));
            op78.state_cpu = st78; op78.state_gpu = 0x20000000ull; op78.shader_gpu = 0x20010000ull;
            op78.color_gpu = 0x10000000ull; op78.width = 48u; op78.height = 32u; op78.bpp = 4u; op78.color_pitch = 192u;
            op78.fence_gpu = 0x20020000ull; op78.fence_value = 1u;
            size_t n78 = bare_gpu_encode_triangle(&p78, &op78, out78, 256u);
            if (n78 == 0u) return 2013 + (int)k;
            const bool is_t = (k == 0u);
            bool saw_ctw = false, saw_vp = false, saw_wo = false;
            for (size_t i = 0u; i < n78; ) {
                const uint32_t h = out78[i];
                const uint32_t cnt = is_t ? ((h >> 18) & 0x7FFu) : ((h >> 16) & 0x1FFFu);
                const uint32_t mth = is_t ? (h & 0x1FFCu) : ((h & 0x1FFFu) * 4u);
                if (mth == 0x1A00u && cnt == 1u && out78[i + 1u] == 0x1111u) saw_ctw = true;
                if (mth == 0x0C00u && cnt == 2u && out78[i + 1u] == (48u << 16) && out78[i + 2u] == (32u << 16)) saw_vp = true;
                if (mth == 0x0DF8u && cnt == 2u && out78[i + 1u] == 0u && out78[i + 2u] == 0u) saw_wo = true;
                i += 1u + cnt;
            }
            if (!saw_ctw || !saw_vp || !saw_wo) return 2016 + (int)k;
        }
    }

    /* 79. P162 Intel Gen 7 IVB RENDER_SURFACE_STATE DW7=0 (vs Gen 7.5 HSW SCS) & Gen 8-Xe3 VF_SGVS/VF_INSTANCING */
    {
        static uint32_t st79[1024], out79[256];
        BareGpuProfile p7, p75, p9, pxe;
        if (!bare_gpu_classify(0x8086u, 0x0162u, &p7))  return 2020; /* Ivy Bridge (Gen 7) */
        if (!bare_gpu_classify(0x8086u, 0x0412u, &p75)) return 2021; /* Haswell (Gen 7.5) */
        if (!bare_gpu_classify(0x8086u, 0x1912u, &p9))  return 2022; /* Skylake (Gen 9) */
        if (!bare_gpu_classify(0x8086u, 0x56A0u, &pxe)) return 2023; /* Arc Alchemist (Xe-HPG) */
        BareGpuTriOp op79; zero_mem(&op79, sizeof(op79));
        op79.state_cpu = st79; op79.state_gpu = 0x20000000ull; op79.shader_gpu = 0x20010000ull;
        op79.color_gpu = 0x10000000ull; op79.width = 32u; op79.height = 32u; op79.bpp = 4u; op79.color_pitch = 128u;
        op79.fence_gpu = 0x20020000ull; op79.fence_value = 1u;

        if (!bare_gpu_encode_triangle(&p7, &op79, out79, 256u)) return 2024;
        if (st79[0x040u / 4u + 7u] != 0u) return 2025; /* Gen 7 IVB DW7 must be 0! */
        if (!bare_gpu_encode_triangle(&p75, &op79, out79, 256u)) return 2026;
        if (st79[0x040u / 4u + 7u] != ((4u << 25) | (5u << 22) | (6u << 19) | (7u << 16))) return 2027;

        for (unsigned k = 0u; k < 2u; ++k) {
            size_t n79 = bare_gpu_encode_triangle((k == 0u) ? &p9 : &pxe, &op79, out79, 256u);
            if (n79 == 0u) return 2028 + (int)k;
            bool saw_sgvs = false;
            unsigned inst_mask = 0u;
            for (size_t i = 0u; i < n79; ) {
                const uint32_t h = out79[i];
                if (h == (0x0Au << 23)) break;
                const uint32_t subop = (h >> 16) & 0xFFFFu;
                if (subop == 0x6904u) { i += 1u; continue; }
                const uint32_t len = (h & 0xFFu) + 2u;
                if (subop == 0x784Au && len == 2u && out79[i + 1u] == 0u) saw_sgvs = true;
                if (subop == 0x7849u && len == 3u && out79[i + 1u] < 4u && out79[i + 2u] == 0u)
                    inst_mask |= (1u << out79[i + 1u]);
                i += len;
            }
            if (!saw_sgvs || inst_mask != 0x0Fu) return 2030 + (int)k;
        }
    }

    /* 80. P163 Intel Gen 4.5-5 2D BLT uses 4-DW PIPE_CONTROL (never invalid MI_FLUSH_DW); Gen 6+ uses MI_FLUSH_DW */
    {
        static const struct { uint16_t did; bool expect_pc; } cases80[4] = {
            { 0x2A42u, true  }, /* Gen 4.5 Cantiga */
            { 0x0046u, true  }, /* Gen 5 Ironlake */
            { 0x0116u, false }, /* Gen 6 Sandy Bridge */
            { 0x1912u, false }, /* Gen 9 Skylake */
        };
        uint32_t blt80[32];
        for (unsigned k = 0u; k < 4u; ++k) {
            BareGpuProfile p80;
            if (!bare_gpu_classify(0x8086u, cases80[k].did, &p80)) return 2040 + (int)k;
            BareGpuRectOp rop; zero_mem(&rop, sizeof(rop));
            rop.is_fill = true; rop.bpp = 4u; rop.width_px = 16u; rop.height_px = 16u;
            rop.dst_gpu = 0x10000000ull; rop.dst_pitch = 64u; rop.fill_color = 0xFF112233u;
            rop.fence_gpu = 0x20020000ull; rop.fence_value = 7u;
            size_t n80 = bare_gpu_intel_encode_rect(&p80, &rop, blt80, 32u);
            if (n80 < 11u) return 2044 + (int)k;
            bool saw_pc = false, saw_fdw = false;
            for (size_t i = 0u; i < n80; ++i) {
                if (blt80[i] == ((3u << 29) | (3u << 27) | (2u << 24) | (1u << 14) | (1u << 12) | 2u)) saw_pc = true;
                if (((blt80[i] >> 23) & 0x3Fu) == 0x26u && ((blt80[i] >> 29) & 7u) == 0u) saw_fdw = true;
            }
            if (cases80[k].expect_pc && (!saw_pc || saw_fdw)) return 2048 + (int)k;
            if (!cases80[k].expect_pc && (saw_pc || !saw_fdw)) return 2052 + (int)k;
        }
    }

    /* 81. P165 Bounded FW boot polling across Intel GuC, AMD RDNA3 PSP/MES, and NVIDIA Ada GSP Falcon */
    {
        static uint8_t fw81_guc[1024], fw81_amd[320], fw81_nv[256];
        zero_mem(fw81_guc, sizeof(fw81_guc));
        zero_mem(fw81_amd, sizeof(fw81_amd));
        zero_mem(fw81_nv, sizeof(fw81_nv));
        /* Valid Intel CSS header (same strict layout verified in Test 12c) */
        uint32_t *g81 = (uint32_t *)fw81_guc;
        g81[0] = 6u; g81[1] = 0xE1u; g81[2] = 0x00010000u; g81[3] = 0u; g81[4] = 0x8086u;
        g81[6] = (sizeof(fw81_guc) / 4u) + 96u + 1u; g81[7] = 96u; g81[8] = 96u; g81[9] = 1u;
        /* Valid AMD MES v1.0 & PSP SOS v2.0 FW headers + CRC32 (GC 11 / PSP 13) */
        static uint8_t fw81_sos[512];
        build_amd_psp_sos_ucode(fw81_sos, sizeof(fw81_sos), 13u);
        build_amd_mes_ucode(fw81_amd, sizeof(fw81_amd), 11u, 0x00001000ull, 0x5A000000u);
        /* Valid NVIDIA NVFW_BIN_HDR */
        uint32_t *n81 = (uint32_t *)fw81_nv;
        n81[0] = 0x10DEu; n81[1] = 1u; n81[2] = 256u; n81[3] = 24u; n81[4] = 64u; n81[5] = 192u;

        /* 81a. Intel Xe-HPG GuC delayed readiness (8 polls before 0xF0) */
        reset_mock(0x0300u, 0x8086u, 0x56A0u);
        g_mock.intel_guc_ready = false;
        g_mock.fw_ready_delay = 8u;
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_INTEL_GUC, fw81_guc, sizeof(fw81_guc))) return 2060;
        const BareGpuDriverCaps *c81a = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!c81a || !c81a->hw_ring_armed || !c81a->fw_verified || g_mock.fw_ready_delay != 0u) return 2061;
        bare_gpu_driver_teardown();

        /* 81b. AMD RDNA 3 PSP/MES delayed readiness (8 polls before bit 31) */
        reset_mock(0x0300u, 0x1002u, 0x744Cu);
        g_mock.amd_cp_halted = true;
        g_mock.fw_ready_delay = 8u;
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PSP_SOS, fw81_sos, sizeof(fw81_sos)) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_MES, fw81_amd, sizeof(fw81_amd))) return 2062;
        const BareGpuDriverCaps *c81b = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!c81b || !c81b->hw_ring_armed || !c81b->fw_verified || g_mock.fw_ready_delay != 0u) return 2063;
        bare_gpu_driver_teardown();

        /* 81c. NVIDIA Ada GSP Falcon delayed readiness (8 polls before RISCV_ACTIVE/MAILBOX0 != 0) */
        (void)fw81_nv;
        reset_mock(0x0300u, 0x10DEu, 0x2684u);
        g_mock.nv_gsp_ready = false;
        g_mock.fw_ready_delay = 8u;
        const BareGpuDriverCaps *c81c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!c81c || !c81c->hw_ring_armed || !c81c->fw_verified || g_mock.fw_ready_delay != 0u) return 2065;
        bare_gpu_driver_teardown();

        /* 81d. Negative: NVIDIA Ada GSP Falcon stuck beyond bounded poll limit -> fail-closed! */
        reset_mock(0x0300u, 0x10DEu, 0x2684u);
        g_mock.nv_gsp_ready = false;
        g_mock.fw_ready_delay = 200000u;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 2067;
    }

    /* 82. P166 Guaranteed AMD/NVIDIA PTE DMA flush inside flush_hw_tlb() + fail-closed TLB flush on aperture remap failure */
    {
        static const struct { uint16_t v, d; } p166_devs[2] = {
            { 0x1002u, 0x744Cu }, /* AMD RDNA 3 (GCVM0) */
            { 0x10DEu, 0x2684u }, /* NVIDIA Ada (V2 PD/PT) */
        };
        for (unsigned k = 0u; k < 2u; ++k) {
            reset_mock(0x0300u, p166_devs[k].v, p166_devs[k].d);
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 2070 + (int)k;
            /* First draw maps depth aperture -> tlb_flushed must be true! */
            WgpuTriangleCommand t; zero_mem(&t, sizeof(t));
            t.color_offset = 0x200000u; t.color_pitch = 64u; t.width = 16u; t.height = 16u; t.pixel_bytes = 4u;
            t.depth_offset = 0x240000u; t.depth_pitch = 32u;
            t.flags = WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_LESS << WGPU_TRIANGLE_COMPARE_SHIFT);
            t.color = 0xFF112233u;
            t.vertices[0].x = 0u; t.vertices[0].y = 0u; t.vertices[0].z = 0x4000u;
            t.vertices[1].x = 240u; t.vertices[1].y = 0u; t.vertices[1].z = 0x4000u;
            t.vertices[2].x = 0u; t.vertices[2].y = 240u; t.vertices[2].z = 0x4000u;
            g_mock.tlb_flushed = false;
            be.triangle(be.opaque, &t);
            if (!g_mock.tlb_flushed || g_mock.spec_rejects != 0u) return 2072 + (int)k;

            /* Second draw moves depth aperture to 0x260000 while DMA mapper rejects -> must clear old PTEs AND flush TLB! */
            t.depth_offset = 0x260000u;
            g_mock.tlb_flushed = false;
            g_iova_fail_after = 0; /* Reject immediately on remap */
            be.triangle(be.opaque, &t);
            g_iova_fail_after = -1;
            if (!g_mock.tlb_flushed) return 2074 + (int)k;
            bare_gpu_driver_teardown();
        }
    }

    /* 83. P167 GPT Protective MBR (0xEE) ESP discovery + 64-bit BPB overflow hardening in gpu_esp_loader.c */
    {
        static uint8_t gpt_img[128 * 512];
        zero_mem(gpt_img, sizeof(gpt_img));
        /* LBA 0: GPT Protective MBR (type 0xEE) */
        gpt_img[446 + 4] = 0xEEu;
        *(uint32_t *)(gpt_img + 446 + 8)  = 1u;
        *(uint32_t *)(gpt_img + 446 + 12) = 127u;
        gpt_img[510] = 0x55u; gpt_img[511] = 0xAAu;
        /* LBA 1: GPT Header ("EFI PART", entries at LBA 2, 4 entries x 128B) */
        uint8_t *gh = gpt_img + 512u;
        memcpy(gh, "EFI PART", 8);
        *(uint32_t *)(gh + 12) = 92u;
        *(uint64_t *)(gh + 72) = 2ull;
        *(uint32_t *)(gh + 80) = 4u;
        *(uint32_t *)(gh + 84) = 128u;
        /* LBA 2: Entry 0 = EFI System Partition GUID (C12A7328-F81F-11D2-BA4B-00A0C93EC93B) at LBA 34..120 */
        static const uint8_t esp_guid[16] = {
            0x28u, 0x73u, 0x2Au, 0xC1u, 0x1Fu, 0xF8u, 0xD2u, 0x11u,
            0xBAu, 0x4Bu, 0x00u, 0xA0u, 0xC9u, 0x3Eu, 0xC9u, 0x3Bu,
        };
        uint8_t *ge = gpt_img + 2u * 512u;
        memcpy(ge, esp_guid, 16);
        *(uint64_t *)(ge + 32) = 34ull;
        *(uint64_t *)(ge + 40) = 120ull;
        /* LBA 34: Minimal FAT16 BPB (resv=1, nfats=1, fatsz16=1, root_ents=16 -> 1 root sec, data @ LBA 37, tot32=5000) */
        uint8_t *bpb = gpt_img + 34u * 512u;
        *(uint16_t *)(bpb + 11) = 512u; bpb[13] = 1u; *(uint16_t *)(bpb + 14) = 1u;
        bpb[16] = 1u; *(uint16_t *)(bpb + 17) = 16u; *(uint16_t *)(bpb + 22) = 1u;
        *(uint32_t *)(bpb + 32) = 5000u;
        bpb[510] = 0x55u; bpb[511] = 0xAAu;
        /* FAT16 @ LBA 35: cluster 2 = EOC (0xFFFF) */
        *(uint16_t *)(gpt_img + 35u * 512u + 4u) = 0xFFFFu;
        /* Root dir @ LBA 36: "GPUFW   PAK", cluster 2, size 256 */
        uint8_t *rd = gpt_img + 36u * 512u;
        memcpy(rd, "GPUFW   PAK", 11);
        *(uint16_t *)(rd + 26) = 2u;
        *(uint32_t *)(rd + 28) = 256u;
        /* Cluster 2 @ LBA 37: valid BareGpuFwBundleHeader (total_bytes=256, entry_count=1) */
        uint8_t *pak = gpt_img + 37u * 512u;
        *(uint32_t *)(pak + 0)  = BARE_GPU_FW_BUNDLE_MAGIC;
        *(uint32_t *)(pak + 4)  = BARE_GPU_FW_BUNDLE_VERSION;
        *(uint32_t *)(pak + 8)  = 256u;
        *(uint32_t *)(pak + 12) = 1u;
        pak[200] = 0xA5u;

        /* 83a. Positive: GPT Protective MBR -> ESP GUID -> GPUFW.PAK loads cleanly! */
        uint8_t *out83 = NULL; size_t out83_sz = 0u;
        if (bare_gpu_esp_load_pak(esp83_read, gpt_img, esp83_alloc, esp83_free,
                                  false, "           ", "GPUFW   PAK", 4096u, &out83, &out83_sz) != BARE_ESP_FW_OK ||
            out83_sz != 256u || out83[200] != 0xA5u)
            return 2080;

        /* 83b. Negative: Malicious BPB 32-bit overflow (nfats=2, fatsz32=0x80000000 -> 2*0x80000000 overflows u32!) */
        bpb[16] = 2u; *(uint16_t *)(bpb + 22) = 0u; *(uint32_t *)(bpb + 36) = 0x80000000u;
        if (bare_gpu_esp_load_pak(esp83_read, gpt_img, esp83_alloc, esp83_free,
                                  false, "           ", "GPUFW   PAK", 4096u, &out83, &out83_sz) != BARE_ESP_FW_BAD_FS)
            return 2081;

        /* 83c. Negative: Corrupt GPT signature -> fail-closed BARE_ESP_FW_BAD_FS */
        bpb[16] = 1u; *(uint16_t *)(bpb + 22) = 1u; *(uint32_t *)(bpb + 36) = 0u;
        gh[0] = 'X';
        if (bare_gpu_esp_load_pak(esp83_read, gpt_img, esp83_alloc, esp83_free,
                                  false, "           ", "GPUFW   PAK", 4096u, &out83, &out83_sz) != BARE_ESP_FW_BAD_FS)
            return 2082;
    }

    /* 84. P168 VT-d & AMD-Vi map_dma len-overflow, least-privilege dma_flags, and unmap_dma raw_lo==0 OOB hardening */
    {
        /* 84a. Intel VT-d owned dedicated DRHD */
        static uint8_t dmar84[256];
        zero_mem(dmar84, sizeof(dmar84));
        memcpy(dmar84, "DMAR", 4);
        *(uint32_t *)(dmar84 + 4) = 72u;
        dmar84[36] = 38u; /* host_addr_width = 39-bit */
        /* DRHD at +48 (len=24): dedicated to PCI 00:02.0 (0x80001000) */
        *(uint16_t *)(dmar84 + 48) = 0u; *(uint16_t *)(dmar84 + 50) = 24u;
        *(uint64_t *)(dmar84 + 56) = 0xFED90000ull;
        dmar84[64] = 1u; dmar84[65] = 8u; dmar84[69] = 0u; dmar84[70] = 2u; dmar84[71] = 0u;
        zero_mem(&g_vtd_hw, sizeof(g_vtd_hw));
        g_vtd_hw.cap  = (4ull << 8) | (1ull << 4); /* SAGAW=48-bit 4-level + RWBF=1 */
        g_vtd_hw.ecap = (0x10ull << 8);
        g_mock_dmar_tbl = dmar84;
        g_mock_ivrs_tbl = NULL;
        bare_iommu_vtd_set_mmio_hooks(&g_vtd_mmio_hooks);
        static BareBoot boot84; zero_mem(&boot84, sizeof(boot84));
        boot84.rsdp = 0x000E0000u;
        const BareGpuDmaOps *vops = NULL;
        /* A guest-only domain cannot preserve a live firmware scanout. */
        boot84.framebuffer.span.size = 8u << 20;
        boot84.display_pci = 0x80001000u;
        if (bare_iommu_vtd_attach(&boot84, boot84.display_pci, &vops) || vops ||
            bare_iommu_vtd_mode() != BARE_VTD_MODE_BLOCKED) return 2089;
        boot84.framebuffer.span.size = 0;
        boot84.display_pci = 0;
        if (!bare_iommu_vtd_attach(&boot84, 0x80001000u, &vops) || !vops) {
            g_mock_dmar_tbl = NULL; bare_iommu_vtd_set_mmio_hooks(NULL); return 2090;
        }
        uint64_t iova = 0ull, h = 0ull;
        /* Reject len wrap-around (size_t)-2048, dma_flags=0, and unknown dma_flags=0x80 */
        if (vops->map_dma(vops->ctx, 0x80001000u, g_lfb, (size_t)-2048, BARE_GPU_DMA_RW, &iova, &h)) return 2091;
        if (vops->map_dma(vops->ctx, 0x80001000u, g_lfb, 4096u, 0u, &iova, &h)) return 2092;
        if (vops->map_dma(vops->ctx, 0x80001000u, g_lfb, 4096u, 0x80u, &iova, &h)) return 2093;
        /* Positive map + safe rejection of forged unmap handle (raw_lo == 0, pages == 1 -> old underflow OOB!) */
        if (!vops->map_dma(vops->ctx, 0x80001000u, g_lfb, 4096u, BARE_GPU_DMA_READ, &iova, &h) || h == 0ull) return 2094;
        vops->unmap_dma(vops->ctx, (1ull << 32)); /* Forged raw_lo==0 handle must NOT crash/OOB! */
        vops->unmap_dma(vops->ctx, h);
        bare_iommu_vtd_detach();
        g_mock_dmar_tbl = NULL;
        bare_iommu_vtd_set_mmio_hooks(NULL);

        /* 84b. AMD-Vi owned IVHD: reject len wrap-around & forged raw_lo==0 unmap handle */
        static uint8_t ivrs84[128];
        zero_mem(ivrs84, sizeof(ivrs84));
        memcpy(ivrs84, "IVRS", 4);
        ivrs84[4] = 92u;
        ivrs84[48] = 0x11u; ivrs84[50] = 44u;
        *(uint64_t *)(ivrs84 + 56) = 0xFED80000ull;
        ivrs84[88] = 0x02u; ivrs84[89] = 0x10u; ivrs84[90] = 0x00u; /* Select BDF 00:02.0 */
        zero_mem(&g_amdvi_hw, sizeof(g_amdvi_hw));
        g_mock_ivrs_tbl = ivrs84;
        bare_iommu_amdvi_set_mmio_hooks(&g_amdvi_mmio_hooks);
        const BareGpuDmaOps *aops = NULL;
        if (!bare_iommu_amdvi_attach(&boot84, 0x80001000u, &aops) || !aops) {
            g_mock_ivrs_tbl = NULL; bare_iommu_amdvi_set_mmio_hooks(NULL); return 2095;
        }
        if (aops->map_dma(aops->ctx, 0x80001000u, g_lfb, (size_t)-2048, BARE_GPU_DMA_RW, &iova, &h)) return 2096;
        if (!aops->map_dma(aops->ctx, 0x80001000u, g_lfb, 4096u, BARE_GPU_DMA_READ, &iova, &h) || h == 0ull) return 2097;
        aops->unmap_dma(aops->ctx, (1ull << 32)); /* Forged raw_lo==0 handle must NOT crash/OOB! */
        aops->unmap_dma(aops->ctx, h);
        bare_iommu_amdvi_detach();
        g_mock_ivrs_tbl = NULL;
        bare_iommu_amdvi_set_mmio_hooks(NULL);
    }

    /* 85. P172 NVIDIA Vertex Stream Limit (Tesla NV50_3D_VERTEX_ARRAY_LIMIT 0x1080 & Fermi..Blackwell
     *     NV9097_SET_VERTEX_STREAM_LIMIT_A_A/B 0x1F00): verifies vb_limit == vb_gpu + 119 across all 10 gens! */
    {
        static const uint16_t nv_dids[10] = {
            0x05E2u, /* Tesla GT200 */
            0x06C0u, /* Fermi */
            0x1180u, /* Kepler */
            0x13C2u, /* Maxwell */
            0x1B80u, /* Pascal */
            0x1D81u, /* Volta */
            0x1E04u, /* Turing */
            0x2204u, /* Ampere */
            0x2684u, /* Ada */
            0x2B85u, /* Blackwell */
        };
        static uint32_t st85[256], out85[256];
        for (unsigned g = 0u; g < 10u; ++g) {
            BareGpuProfile prof85;
            if (!bare_gpu_classify(0x10DEu, nv_dids[g], &prof85)) return 2100 + (int)g;
            BareGpuTriOp op85;
            zero_mem(&op85, sizeof(op85));
            op85.state_cpu = st85;
            op85.state_gpu = 0x0000000120000000ull; /* 64-bit address to verify HI+LO split! */
            op85.shader_gpu = 0x20010000ull;
            op85.color_gpu = 0x10000000ull;
            op85.width = 64u; op85.height = 64u; op85.bpp = 4u; op85.color_pitch = 256u;
            const size_t n85 = bare_gpu_encode_triangle(&prof85, &op85, out85, 256u);
            if (n85 == 0u) return 2110 + (int)g;
            const uint32_t expect_mth = (g == 0u) ? 0x1080u : 0x1F00u;
            const uint64_t expect_lim = op85.state_gpu + 0x200ull + 119ull;
            bool saw_lim = false;
            for (size_t i = 0u; i + 2u < n85; ++i) {
                const uint32_t hdr = out85[i];
                const bool is_hdr = (g == 0u) ? ((hdr >> 29) == 0u && ((hdr >> 18) & 0x7FFu) == 2u)
                                              : ((hdr >> 29) == 1u && ((hdr >> 16) & 0x1FFFu) == 2u);
                const uint32_t mth = (g == 0u) ? (hdr & 0x1FFCu) : ((hdr & 0xFFFu) << 2);
                if (is_hdr && mth == expect_mth) {
                    const uint64_t got = ((uint64_t)out85[i + 1u] << 32) | (uint64_t)out85[i + 2u];
                    if (got != expect_lim) return 2120 + (int)g;
                    saw_lim = true;
                    break;
                }
            }
            if (!saw_lim) return 2130 + (int)g;
        }
    }

    /* 86. P173 AMD RGB565 CB_COLOR0_INFO COMP_SWAP=SWAP_STD_REV(2) vs BGRA8888 SWAP_ALT(1) (Mesa ac_formats.c)
     *     + Intel Gen 8..Xe3 SURFTYPE_NULL 3DSTATE_DEPTH_BUFFER DW5 nonzero MOCS (gen80..gen125.xml) */
    {
        static const uint16_t amd_dids[5] = {
            0x6899u, /* TeraScale 2 (COMP_SWAP @ bit 15) */
            0x67DFu, /* Polaris (COMP_SWAP @ bit 11) */
            0x687Fu, /* Vega (COMP_SWAP @ bit 11) */
            0x744Cu, /* RDNA 3 (COMP_SWAP @ bit 11) */
            0x7550u, /* RDNA 4 / GFX12 (0x03B0, COMP_SWAP @ bit 11) */
        };
        static uint32_t st86[256], out86[256];
        for (unsigned g = 0u; g < 5u; ++g) {
            BareGpuProfile prof86;
            if (!bare_gpu_classify(0x1002u, amd_dids[g], &prof86)) return 2140 + (int)g;
            for (unsigned pass = 0u; pass < 2u; ++pass) {
                const uint32_t bpp = (pass == 0u) ? 2u : 4u;
                BareGpuTriOp op86; zero_mem(&op86, sizeof(op86));
                op86.state_cpu = st86; op86.state_gpu = 0x20000000ull; op86.shader_gpu = 0x20010000ull;
                op86.color_gpu = 0x10000000ull; op86.width = 64u; op86.height = 64u;
                op86.bpp = bpp; op86.color_pitch = 64u * bpp;
                const size_t n86 = bare_gpu_encode_triangle(&prof86, &op86, out86, 256u);
                if (n86 == 0u) return 2145 + (int)(g * 2u + pass);
                const uint32_t expect_swap = (bpp == 4u) ? 1u : 2u;
                const uint32_t shift = (g == 0u) ? 15u : 11u;
                bool saw_cb = false;
                for (size_t i = 0u; i + 2u < n86; ++i) {
                    if ((out86[i] >> 30) == 3u && ((out86[i] >> 8) & 0xFFu) == 0x69u) {
                        const uint32_t reg = out86[i + 1u];
                        if (g == 4u && reg == 0x03B0u) {
                            if (((out86[i + 2u] >> shift) & 3u) != expect_swap) return 2155 + (int)(g * 2u + pass);
                            saw_cb = true; break;
                        } else if (g != 4u && reg == 0x0318u && i + 6u < n86) {
                            if (((out86[i + 6u] >> shift) & 3u) != expect_swap) return 2155 + (int)(g * 2u + pass);
                            saw_cb = true; break;
                        }
                    }
                }
                if (!saw_cb) return 2165 + (int)(g * 2u + pass);
            }
        }
        /* Intel Gen 9 & Xe-HPG SURFTYPE_NULL 3DSTATE_DEPTH_BUFFER (DEPTH_TEST=0) MUST emit nonzero DW5 MOCS! */
        static const uint16_t intel_dids[2] = {0x1912u, 0x56A0u};
        for (unsigned g = 0u; g < 2u; ++g) {
            BareGpuProfile prof86;
            if (!bare_gpu_classify(0x8086u, intel_dids[g], &prof86)) return 2175 + (int)g;
            BareGpuTriOp op86; zero_mem(&op86, sizeof(op86));
            op86.state_cpu = st86; op86.state_gpu = 0x20000000ull; op86.shader_gpu = 0x20010000ull;
            op86.color_gpu = 0x10000000ull; op86.width = 64u; op86.height = 64u;
            op86.bpp = 4u; op86.color_pitch = 256u; /* flags = 0 -> DEPTH_TEST off */
            const size_t n86 = bare_gpu_encode_triangle(&prof86, &op86, out86, 256u);
            if (n86 == 0u) return 2177 + (int)g;
            bool saw_db = false;
            for (size_t i = 0u; i + 5u < n86; ++i) {
                if ((out86[i] >> 16) == 0x7805u) {
                    if ((out86[i + 1u] >> 29) != 7u || (out86[i + 5u] & 0x7Fu) == 0u) return 2180 + (int)g;
                    saw_db = true; break;
                }
            }
            if (!saw_db) return 2182 + (int)g;
        }
    }

    /* 87. P174 RGB565 Texture Alpha=1.0 Swizzle (AMD TeraScale SQ_SEL_1=5, GCN..RDNA4 SQ_SEL_1=1,
     *     NVIDIA TIC v1/v2 W_SOURCE=IN_ONE_FLOAT=7) vs ARGB1555/BGRA8888 alpha channel swizzle! */
    {
        static const struct { uint16_t v, d; uint32_t word_idx, shift, exp_rgb565, exp_alpha; } cases87[5] = {
            { 0x1002u, 0x6899u, 4u, 25u, 5u, 3u }, /* AMD TeraScale 2 */
            { 0x1002u, 0x67DFu, 3u,  9u, 1u, 7u }, /* AMD Polaris */
            { 0x1002u, 0x7550u, 3u,  9u, 1u, 7u }, /* AMD RDNA 4 */
            { 0x10DEu, 0x06C0u, 0u, 27u, 7u, 5u }, /* NVIDIA Fermi (TIC v1) */
            { 0x10DEu, 0x2684u, 0u, 28u, 7u, 5u }, /* NVIDIA Ada (TIC v2) */
        };
        static uint32_t st87[256], out87[256];
        for (unsigned g = 0u; g < 5u; ++g) {
            BareGpuProfile prof87;
            if (!bare_gpu_classify(cases87[g].v, cases87[g].d, &prof87)) return 2190 + (int)g;
            for (unsigned pass = 0u; pass < 2u; ++pass) {
                BareGpuTriOp op87; zero_mem(&op87, sizeof(op87));
                op87.state_cpu = st87; op87.state_gpu = 0x20000000ull; op87.shader_gpu = 0x20010000ull;
                op87.color_gpu = 0x10000000ull; op87.width = 64u; op87.height = 64u;
                op87.bpp = 4u; op87.color_pitch = 256u;
                op87.flags = BARE_GPU_3D_TEXTURE;
                op87.tex_gpu = 0x30000000ull; op87.tex_width = 16u; op87.tex_height = 16u;
                op87.tex_bpp = 2u; op87.tex_pitch = 32u;
                op87.tex_flags = (pass == 0u) ? 0u : WGPU_TEXTURE_ARGB1555;
                op87.v[0].q = op87.v[1].q = op87.v[2].q = 65535u;
                if (bare_gpu_encode_triangle(&prof87, &op87, out87, 256u) == 0u) return 2195 + (int)(g * 2u + pass);
                const uint32_t got = (st87[cases87[g].word_idx] >> cases87[g].shift) & 7u;
                const uint32_t exp = (pass == 0u) ? cases87[g].exp_rgb565 : cases87[g].exp_alpha;
                if (got != exp) return 2205 + (int)(g * 2u + pass);
            }
        }
    }

    /* 88. P176 Signed 16.16 UV float32 VBO encoding on per-axis clamped axes (WGPU_TEXTURE_REPEAT_U / MIRROR_V)
     *     across Intel Gen 9, AMD Polaris, and NVIDIA Ada (verifies -1.0f = 0xBF800000, -0.5f = 0xBF000000)! */
    {
        static const struct { uint16_t v, d; } gpus88[3] = {
            { 0x8086u, 0x1912u }, { 0x1002u, 0x67DFu }, { 0x10DEu, 0x2684u },
        };
        static uint32_t st88[256], out88[256];
        for (unsigned g = 0u; g < 3u; ++g) {
            BareGpuProfile prof88;
            if (!bare_gpu_classify(gpus88[g].v, gpus88[g].d, &prof88)) return 2220 + (int)g;
            BareGpuTriOp op88; zero_mem(&op88, sizeof(op88));
            op88.state_cpu = st88; op88.state_gpu = 0x20000000ull; op88.shader_gpu = 0x20010000ull;
            op88.color_gpu = 0x10000000ull; op88.width = 64u; op88.height = 64u;
            op88.bpp = 4u; op88.color_pitch = 256u;
            op88.flags = BARE_GPU_3D_TEXTURE;
            op88.tex_gpu = 0x30000000ull; op88.tex_width = 16u; op88.tex_height = 16u;
            op88.tex_bpp = 4u; op88.tex_pitch = 64u;
            op88.v[0].q = op88.v[1].q = op88.v[2].q = 65535u;
            /* Case A: WGPU_TEXTURE_REPEAT_U -> U unsigned (+2.0f), V signed clamped (-1.0f, -0.5f, +1.5f) */
            op88.tex_flags = WGPU_TEXTURE_REPEAT_U;
            op88.v[0].u = 2u * 65536u; op88.v[0].v = (uint32_t)(int32_t)-65536;
            op88.v[1].u = 0u;          op88.v[1].v = (uint32_t)(int32_t)-32768;
            op88.v[2].u = 65536u;      op88.v[2].v = 98304u;
            if (bare_gpu_encode_triangle(&prof88, &op88, out88, 256u) == 0u) return 2225 + (int)g;
            const uint32_t *vb = &st88[0x200u / 4u];
            if (vb[0 * 10 + 8] != 0x40000000u || vb[0 * 10 + 9] != 0xBF800000u) return 2230 + (int)g;
            if (vb[1 * 10 + 9] != 0xBF000000u || vb[2 * 10 + 9] != 0x3FC00000u) return 2235 + (int)g;
            /* Case B: WGPU_TEXTURE_MIRROR_V -> U signed clamped (-1.0f), V unsigned (+2.0f) */
            op88.tex_flags = WGPU_TEXTURE_MIRROR_V;
            op88.v[0].u = (uint32_t)(int32_t)-65536; op88.v[0].v = 2u * 65536u;
            if (bare_gpu_encode_triangle(&prof88, &op88, out88, 256u) == 0u) return 2240 + (int)g;
            if (vb[0 * 10 + 8] != 0xBF800000u || vb[0 * 10 + 9] != 0x40000000u) return 2245 + (int)g;
        }
    }

    /* 89. P178 True Hardware Perspective-Correct 4-Component Homogeneous clip_pos (ndc*w, w=q_max/q_i)
     *     across Intel Gen 9, AMD Polaris, and NVIDIA Ada (verifies exact clip_w=4.0f/2.0f/1.0f & clip_x)! */
    {
        static const struct { uint16_t v, d; } gpus89[3] = {
            { 0x8086u, 0x1912u }, { 0x1002u, 0x67DFu }, { 0x10DEu, 0x2684u },
        };
        static uint32_t st89[256], out89[256];
        for (unsigned g = 0u; g < 3u; ++g) {
            BareGpuProfile prof89;
            if (!bare_gpu_classify(gpus89[g].v, gpus89[g].d, &prof89)) return 2250 + (int)g;
            BareGpuTriOp op89; zero_mem(&op89, sizeof(op89));
            op89.state_cpu = st89; op89.state_gpu = 0x20000000ull; op89.shader_gpu = 0x20010000ull;
            op89.color_gpu = 0x10000000ull; op89.width = 64u; op89.height = 64u;
            op89.bpp = 4u; op89.color_pitch = 256u;
            op89.flags = BARE_GPU_3D_TEXTURE;
            op89.tex_gpu = 0x30000000ull; op89.tex_width = 16u; op89.tex_height = 16u;
            op89.tex_bpp = 4u; op89.tex_pitch = 64u;
            /* Perspective-varying q: q0=1000 (w=4.0), q1=2000 (w=2.0), q2=4000 (w=1.0)
             * Vertex 0 at x=0 (ndc_x=-1.0) -> clip_x=-4.0 (0xC0800000), clip_w=4.0 (0x40800000)
             * Vertex 1 at x=64*16 (ndc_x=+1.0) -> clip_x=+2.0 (0x40000000), clip_w=2.0 (0x40000000)
             * Vertex 2 at x=0 (ndc_x=-1.0) -> clip_x=-1.0 (0xBF800000), clip_w=1.0 (0x3F800000) */
            op89.v[0].x = 0u;      op89.v[0].y = 0u;      op89.v[0].q = 1000u;
            op89.v[1].x = 64u*16u; op89.v[1].y = 0u;      op89.v[1].q = 2000u;
            op89.v[2].x = 0u;      op89.v[2].y = 64u*16u; op89.v[2].q = 4000u;
            if (bare_gpu_encode_triangle(&prof89, &op89, out89, 256u) == 0u) return 2255 + (int)g;
            const uint32_t *vb = &st89[0x200u / 4u];
            if (vb[0*10 + 0] != 0xC0800000u || vb[0*10 + 3] != 0x40800000u) return 2260 + (int)g;
            if (vb[1*10 + 0] != 0x40000000u || vb[1*10 + 3] != 0x40000000u) return 2265 + (int)g;
            if (vb[2*10 + 0] != 0xBF800000u || vb[2*10 + 3] != 0x3F800000u) return 2270 + (int)g;
        }
    }

    /* 90. P189 Pre-DMA dst cache flush ordering before 2D BLT doorbell (bare_gpu_driver_fill & copy)
     *     across Intel Gen 9, AMD Polaris, and NVIDIA Ada (positive pre+post flush + negative overlap reject). */
    {
        static const struct { uint16_t v, d; } gpus90[3] = {
            { 0x8086u, 0x1912u }, { 0x1002u, 0x67DFu }, { 0x10DEu, 0x2684u },
        };
        for (unsigned g = 0u; g < 3u; ++g) {
            reset_mock(0x0300u, gpus90[g].v, gpus90[g].d);
            const BareGpuDriverCaps *caps90 = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!caps90 || !caps90->hw_ring_armed || !caps90->can_2d_fill) return 2280 + (int)g;

            /* 90a. Positive bare_gpu_driver_fill: dst MUST be flushed at index 0 (pre-DMA) AND at last index (post-DMA) */
            uint8_t *dst_fill = g_lfb + 0x100000u;
            const size_t expected_span = 15u * 256u + 16u * 4u; /* (height-1)*pitch + width*bpp = 3904 */
            g_mock.flush_count = 0u;
            if (!bare_gpu_driver_fill(dst_fill, 256u, 16u, 16u, 4u, 0xFF112233u)) return 2285 + (int)g;
            if (g_mock.flush_count < 3u) return 2290 + (int)g; /* pre-dst + ring/fence + post-dst */
            if (g_mock.flush_ptrs[0] != dst_fill || g_mock.flush_lens[0] != expected_span)
                return 2295 + (int)g; /* Missing pre-DMA dst flush before 2D BLT doorbell! */
            const uint32_t last_f = (g_mock.flush_count <= 64u) ? (g_mock.flush_count - 1u) : 63u;
            if (g_mock.flush_ptrs[last_f] != dst_fill || g_mock.flush_lens[last_f] != expected_span)
                return 2300 + (int)g; /* Missing post-DMA dst flush! */

            /* 90b. Positive bare_gpu_driver_copy: src @ [0], pre-DMA dst @ [1], post-DMA dst @ [last] */
            WgpuRectCommand copy90; zero_mem(&copy90, sizeof(copy90));
            copy90.op = WGPU_RECT_COPY;
            copy90.pixel_bytes = 4u;
            copy90.width = 16u; copy90.height = 16u;
            copy90.src.offset = 0x100000u; copy90.src.pitch = 256u;
            copy90.dst.offset = 0x120000u; copy90.dst.pitch = 256u;
            g_mock.flush_count = 0u;
            if (!bare_gpu_driver_copy(g_lfb, &copy90)) return 2305 + (int)g;
            if (g_mock.flush_count < 4u) return 2310 + (int)g; /* pre-src + pre-dst + ring/fence + post-dst */
            if (g_mock.flush_ptrs[0] != g_lfb + 0x100000u || g_mock.flush_lens[0] != expected_span)
                return 2315 + (int)g;
            if (g_mock.flush_ptrs[1] != g_lfb + 0x120000u || g_mock.flush_lens[1] != expected_span)
                return 2320 + (int)g; /* Missing pre-DMA dst flush in bare_gpu_driver_copy! */
            const uint32_t last_c = (g_mock.flush_count <= 64u) ? (g_mock.flush_count - 1u) : 63u;
            if (g_mock.flush_ptrs[last_c] != g_lfb + 0x120000u || g_mock.flush_lens[last_c] != expected_span)
                return 2325 + (int)g;

            /* 90c. Negative: overlapping src/dst copy MUST fail closed with zero DMA flushes */
            copy90.dst.offset = 0x100100u;
            g_mock.flush_count = 0u;
            if (bare_gpu_driver_copy(g_lfb, &copy90) || g_mock.flush_count != 0u)
                return 2330 + (int)g;
        }
    }

    /* 91. P224 Permanent Standalone Regression: AMD 16-bit RGB565 CP_DMA & DMA_DATA FILL + resident_fill
     *     across ALL 12 AMD architectures (TeraScale 1..RDNA 4) â€” positive & negative bounds! */
    {
        static const uint16_t amd12[12] = {
            0x9440u, 0x6898u, 0x6718u, /* TeraScale 1, 2, 3 (CP_DMA) */
            0x6798u, 0x6658u, 0x7300u, /* GCN 1 (CP_DMA), GCN 2, GCN 3 (DMA_DATA 21-bit) */
            0x67DFu, 0x687Fu, 0x731Fu, /* Polaris (DMA_DATA 21-bit), Vega, RDNA 1 (DMA_DATA 26-bit) */
            0x73BFu, 0x744Cu, 0x7550u, /* RDNA 2, RDNA 3, RDNA 4 (DMA_DATA 26-bit) */
        };
        static uint8_t ref91[64];
        for (unsigned g = 0u; g < 12u; ++g) {
            reset_mock(0x0300u, 0x1002u, amd12[g]);
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 2340 + (int)g;

            /* 91a. Exact check_amd_rgb565.py repro: 2x1 RGB565 color=0xF800 MUST write 0xF800F800! */
            *(uint32_t *)(g_lfb + 0x280000u - 4u) = 0xDEADBEEFu;
            *(uint32_t *)(g_lfb + 0x280000u)      = 0x12345678u;
            *(uint32_t *)(g_lfb + 0x280000u + 4u) = 0xCAFEBABEu;
            WgpuRectCommand r16; zero_mem(&r16, sizeof(r16));
            r16.op = WGPU_RECT_FILL; r16.pixel_bytes = 2u; r16.width = 2u; r16.height = 1u;
            r16.dst.offset = 0x280000u; r16.dst.pitch = 4u; r16.color = 0xF800u;
            g_mock.exec_2d_count = 0u; g_mock.spec_rejects = 0u;
            be.rectangle(be.opaque, &r16);
            if (g_mock.exec_2d_count != 1u || g_mock.spec_rejects != 0u) return 2360 + (int)g;
            if (*(uint32_t *)(g_lfb + 0x280000u) != 0xF800F800u) return 2380 + (int)g;
            if (*(uint32_t *)(g_lfb + 0x280000u - 4u) != 0xDEADBEEFu ||
                *(uint32_t *)(g_lfb + 0x280000u + 4u) != 0xCAFEBABEu) return 2400 + (int)g;

            /* 91b. Multi-row 16-bit FILL (6x3, pitch=16) preserving row padding & surround vs CPU! */
            for (unsigned i = 0u; i < 64u; ++i) { g_lfb[0x281000u + i] = 0xA5u; ref91[i] = 0xA5u; }
            for (unsigned y = 0u; y < 3u; ++y)
                for (unsigned x = 0u; x < 6u; ++x)
                    *(uint16_t *)(ref91 + 8u + y * 16u + x * 2u) = 0x07E0u;
            r16.width = 6u; r16.height = 3u; r16.dst.offset = 0x281008u; r16.dst.pitch = 16u; r16.color = 0x07E0u;
            g_mock.exec_2d_count = 0u;
            be.rectangle(be.opaque, &r16);
            if (g_mock.exec_2d_count != 3u || g_mock.spec_rejects != 0u) return 2420 + (int)g;
            for (unsigned i = 0u; i < 64u; ++i)
                if (g_lfb[0x281000u + i] != ref91[i]) return 2440 + (int)g;

            /* 91c. 32-bit FILL control (4x2, pitch=24) preserving padding */
            for (unsigned i = 0u; i < 64u; ++i) { g_lfb[0x282000u + i] = 0x5Au; ref91[i] = 0x5Au; }
            for (unsigned y = 0u; y < 2u; ++y)
                for (unsigned x = 0u; x < 4u; ++x)
                    *(uint32_t *)(ref91 + 8u + y * 24u + x * 4u) = 0x11223344u;
            WgpuRectCommand r32; zero_mem(&r32, sizeof(r32));
            r32.op = WGPU_RECT_FILL; r32.pixel_bytes = 4u; r32.width = 4u; r32.height = 2u;
            r32.dst.offset = 0x282008u; r32.dst.pitch = 24u; r32.color = 0x11223344u;
            g_mock.exec_2d_count = 0u;
            be.rectangle(be.opaque, &r32);
            if (g_mock.exec_2d_count != 2u || g_mock.spec_rejects != 0u) return 2460 + (int)g;
            for (unsigned i = 0u; i < 64u; ++i)
                if (g_lfb[0x282000u + i] != ref91[i]) return 2480 + (int)g;

            /* 91d. resident_fill 16-bit aligned (HW) vs odd-width/odd-X (safe CPU fail-closed) */
            const WgpuColorWindow w91 = { .color_offset = 0x290000u, .color_pitch = 32u, .x = 0u, .y = 0u, .width = 16u, .height = 8u };
            uint16_t *p91 = (uint16_t *)(g_lfb + 0x290000u);
            for (unsigned i = 0u; i < 16u * 8u; ++i) p91[i] = 0x1357u;
            if (!be.resident_begin(be.opaque, &w91)) return 2500 + (int)g;
            WgpuRectCommand rf; zero_mem(&rf, sizeof(rf));
            rf.op = WGPU_RECT_FILL; rf.pixel_bytes = 2u; rf.width = 6u; rf.height = 2u;
            rf.dst.offset = 0x290000u; rf.dst.pitch = 32u; rf.dst.x = 2u; rf.dst.y = 1u; rf.color = 0xF81Fu;
            g_mock.exec_2d_count = 0u;
            if (!be.resident_fill(be.opaque, &rf) || g_mock.exec_2d_count != 2u) return 2520 + (int)g;
            /* Odd-width (3 px) & odd-X (x=1) inside resident window MUST fail closed cleanly */
            rf.width = 3u;
            if (be.resident_fill(be.opaque, &rf)) return 2540 + (int)g;
            rf.width = 4u; rf.dst.x = 1u;
            if (be.resident_fill(be.opaque, &rf)) return 2560 + (int)g;
            if (!be.resident_end(be.opaque)) return 2580 + (int)g;
            for (unsigned y = 0u; y < 8u; ++y) {
                for (unsigned x = 0u; x < 16u; ++x) {
                    const uint16_t exp = (y >= 1u && y < 3u && x >= 2u && x < 8u) ? 0xF81Fu : 0x1357u;
                    if (p91[y * 16u + x] != exp) return 2600 + (int)g;
                }
            }

            /* 91e. Negative: unaligned 16-bit FILL (odd width / odd offset / odd pitch) rejected by HW driver */
            if (bare_gpu_driver_fill(g_lfb + 0x280000u, 16u, 3u, 1u, 2u, 0xF800u)) return 2620 + (int)g;
            if (bare_gpu_driver_fill(g_lfb + 0x280002u, 16u, 2u, 1u, 2u, 0xF800u)) return 2640 + (int)g;
            if (bare_gpu_driver_fill(g_lfb + 0x280000u, 6u,  2u, 2u, 2u, 0xF800u)) return 2660 + (int)g;
        }
    }

    /* 92. P225 Full-Surface 35-Arch 2D FILL/COPY vs CPU + Intel Pitch (P225a) + AMD 21/26-bit DMA_DATA
     *     Length & DIS_WC Guard (P225b) + NVIDIA Tesla NV5039/RAMFC/RAMHT/Runlist & Fermi..Volta (P225c) */
    {
        static const struct { uint16_t v, d; } all35[35] = {
            /* 13 Intel */
            {0x8086u,0x2A42u},{0x8086u,0x0046u},{0x8086u,0x0126u},{0x8086u,0x0166u},{0x8086u,0x0412u},
            {0x8086u,0x1616u},{0x8086u,0x1912u},{0x8086u,0x3E92u},{0x8086u,0x8A52u},{0x8086u,0x9A49u},
            {0x8086u,0x56A0u},{0x8086u,0x64A0u},{0x8086u,0xB080u},
            /* 12 AMD */
            {0x1002u,0x9440u},{0x1002u,0x6898u},{0x1002u,0x6718u},{0x1002u,0x6798u},{0x1002u,0x6658u},
            {0x1002u,0x7300u},{0x1002u,0x67DFu},{0x1002u,0x687Fu},{0x1002u,0x731Fu},{0x1002u,0x73BFu},
            {0x1002u,0x744Cu},{0x1002u,0x7550u},
            /* 10 NVIDIA */
            {0x10DEu,0x05E0u},{0x10DEu,0x06C0u},{0x10DEu,0x1180u},{0x10DEu,0x13C0u},{0x10DEu,0x1B80u},
            {0x10DEu,0x1D81u},{0x10DEu,0x1E87u},{0x10DEu,0x2204u},{0x10DEu,0x2684u},{0x10DEu,0x2B85u},
        };
        /* 92a. Full-surface multi-page (>8 KiB) + padding + surround 16-bit & 32-bit FILL & COPY across ALL 35! */
        static uint8_t ref_fill32[32u * 320u + 128u];
        static uint8_t ref_copy16[40u * 160u + 128u];
        /* Build CPU reference surfaces once */
        for (unsigned i = 0u; i < sizeof(ref_fill32); ++i) ref_fill32[i] = 0xCCu;
        for (unsigned y = 0u; y < 32u; ++y)
            for (unsigned x = 0u; x < 63u; ++x) /* Odd width 63 px! (252 B inside 320 B pitch = >10 KiB span) */
                *(uint32_t *)(ref_fill32 + 64u + y * 320u + x * 4u) = 0x12345678u;
        for (unsigned i = 0u; i < sizeof(ref_copy16); ++i) ref_copy16[i] = 0xDDu;
        for (unsigned y = 0u; y < 40u; ++y)
            for (unsigned x = 0u; x < 64u; ++x) /* 128 B rows inside 160 B pitch = 6400 B (>4 KiB cross-page) */
                *(uint16_t *)(ref_copy16 + 64u + y * 160u + x * 2u) = (uint16_t)(0xA000u + (y * 64u + x));

        for (unsigned a = 0u; a < 35u; ++a) {
            reset_mock(0x0300u, all35[a].v, all35[a].d);
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 2700 + (int)a;
            /* Multi-page 32-bit FILL with odd width 63, 68 B row padding & 64 B surround canaries */
            for (unsigned i = 0u; i < sizeof(ref_fill32); ++i) g_lfb[0x200000u + i] = 0xCCu;
            WgpuRectCommand f32; zero_mem(&f32, sizeof(f32));
            f32.op = WGPU_RECT_FILL; f32.pixel_bytes = 4u; f32.width = 63u; f32.height = 32u;
            f32.dst.offset = 0x200040u; f32.dst.pitch = 320u; f32.color = 0x12345678u;
            g_mock.exec_2d_count = 0u; g_mock.spec_rejects = 0u;
            be.rectangle(be.opaque, &f32);
            if (g_mock.spec_rejects != 0u) return 2740 + (int)a;
            if (g_mock.exec_2d_count == 0u) return 2780 + (int)a; /* ALL 35/35 incl. Tesla NV502D HW fill! */
            for (unsigned i = 0u; i < sizeof(ref_fill32); ++i)
                if (g_lfb[0x200000u + i] != ref_fill32[i]) return 2860 + (int)a;

            /* Multi-page 16-bit COPY (64x40, src pitch 144, dst pitch 160, 64 B surround canaries) */
            for (unsigned y = 0u; y < 40u; ++y)
                for (unsigned x = 0u; x < 64u; ++x)
                    *(uint16_t *)(g_lfb + 0x240040u + y * 144u + x * 2u) = (uint16_t)(0xA000u + (y * 64u + x));
            for (unsigned i = 0u; i < sizeof(ref_copy16); ++i) g_lfb[0x260000u + i] = 0xDDu;
            WgpuRectCommand c16; zero_mem(&c16, sizeof(c16));
            c16.op = WGPU_RECT_COPY; c16.pixel_bytes = 2u; c16.width = 64u; c16.height = 40u;
            c16.src.offset = 0x240040u; c16.src.pitch = 144u;
            c16.dst.offset = 0x260040u; c16.dst.pitch = 160u;
            g_mock.exec_2d_count = 0u; g_mock.spec_rejects = 0u;
            be.rectangle(be.opaque, &c16);
            if (g_mock.exec_2d_count == 0u || g_mock.spec_rejects != 0u) return 2900 + (int)a;
            for (unsigned i = 0u; i < sizeof(ref_copy16); ++i)
                if (g_lfb[0x260000u + i] != ref_copy16[i]) return 2940 + (int)a;
        }

        /* 92b. P225a Intel 13/13 pitch bounds (16-bit 0x7FFC vs 18-bit 0x40000 XY_FAST_COLOR_BLT, no wrap!) */
        for (unsigned i = 0u; i < 13u; ++i) {
            BareGpuProfile ip;
            if (!bare_gpu_classify(0x8086u, all35[i].d, &ip)) return 2980 + (int)i;
            uint32_t p64[64], pbig[64];
            BareGpuRectOp op; zero_mem(&op, sizeof(op));
            op.is_fill = false; op.src_gpu = 0x10000000ull; op.dst_gpu = 0x20000000ull;
            op.width_px = 4u; op.height_px = 2u; op.bpp = 4u; op.src_pitch = 64u; op.dst_pitch = 64u;
            if (bare_gpu_encode_rect(&ip, &op, p64, 64u) == 0u) return 3000 + (int)i;
            op.dst_pitch = 65600u; /* 64 + 65536 -> MUST reject on ALL 13/13 COPY! */
            if (bare_gpu_encode_rect(&ip, &op, pbig, 64u) != 0u) return 3020 + (int)i;
            op.dst_pitch = 64u; op.src_pitch = 65600u;
            if (bare_gpu_encode_rect(&ip, &op, pbig, 64u) != 0u) return 3040 + (int)i;
            /* Unaligned pitch (66) & pitch < row_bytes (12 < 16) MUST reject */
            op.src_pitch = 66u;
            if (bare_gpu_encode_rect(&ip, &op, pbig, 64u) != 0u) return 3060 + (int)i;
            op.src_pitch = 12u;
            if (bare_gpu_encode_rect(&ip, &op, pbig, 64u) != 0u) return 3080 + (int)i;

            /* FILL pitch=64 vs 65600 vs 262208 (18-bit wrap = 64 + 262144) */
            op.is_fill = true; op.dst_pitch = 64u; op.fill_color = 0xFF00AA55u;
            const size_t n64 = bare_gpu_encode_rect(&ip, &op, p64, 64u);
            if (n64 == 0u) return 3100 + (int)i;
            op.dst_pitch = 65600u;
            const size_t n65 = bare_gpu_encode_rect(&ip, &op, pbig, 64u);
            const bool is_fast18 = (ip.arch >= BARE_GPU_INTEL_XE_HPG);
            if (!is_fast18 && n65 != 0u) return 3120 + (int)i;
            if (is_fast18 && (n65 == 0u || (n65 == n64 && pbig[1] == p64[1]))) return 3140 + (int)i;
            op.dst_pitch = 262208u; /* 64 + 262144 -> MUST reject on ALL 13/13! */
            if (bare_gpu_encode_rect(&ip, &op, pbig, 64u) != 0u) return 3160 + (int)i;
            op.dst_pitch = 262144u; /* Exact max 18-bit (pitch-1 = 0x3FFFF) allowed ONLY on Xe-HPG+ */
            const size_t nmax18 = bare_gpu_encode_rect(&ip, &op, pbig, 64u);
            if (is_fast18 ? (nmax18 == 0u) : (nmax18 != 0u)) return 3180 + (int)i;

            /* Live 16-bit odd-width (5 px) & odd-X (+2 B) Intel HW FILL checking 2nd row & untouched surround! */
            if (i == 6u || i == 11u) { /* Gen 9 + Xe2 */
                reset_mock(0x0300u, 0x8086u, all35[i].d);
                WgpuBackend be;
                if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 3200 + (int)i;
                uint16_t *p16 = (uint16_t *)(g_lfb + 0x200000u);
                for (unsigned k = 0u; k < 64u; ++k) p16[k] = 0x7777u;
                WgpuRectCommand of; zero_mem(&of, sizeof(of));
                of.op = WGPU_RECT_FILL; of.pixel_bytes = 2u; of.width = 5u; of.height = 2u;
                of.dst.offset = 0x200002u; of.dst.pitch = 32u; of.color = 0x001Fu;
                g_mock.exec_2d_count = 0u; g_mock.spec_rejects = 0u;
                be.rectangle(be.opaque, &of);
                if (g_mock.exec_2d_count != 1u || g_mock.spec_rejects != 0u) return 3220 + (int)i;
                for (unsigned y = 0u; y < 3u; ++y)
                    for (unsigned x = 0u; x < 16u; ++x) {
                        const uint16_t exp = (y < 2u && x >= 1u && x < 6u) ? 0x001Fu : 0x7777u;
                        if (p16[y * 16u + x] != exp) return 3240 + (int)i;
                    }
            }
        }

        /* 92c. P225b AMD 21-bit (GCN2/GCN3/Polaris) vs 26-bit (Vega+) DMA_DATA BYTE_COUNT, DIS_WC=0,
         *      long single row, tight max_dwords, live >2 MiB copy/fill, and negative DIS_WC mutation! */
        {
            static const struct { uint16_t did; bool is_21bit; } amd_len_cases[6] = {
                { 0x6658u, true  }, /* GCN 2 */
                { 0x7300u, true  }, /* GCN 3 */
                { 0x67DFu, true  }, /* Polaris */
                { 0x687Fu, false }, /* Vega */
                { 0x731Fu, false }, /* RDNA 1 */
                { 0x744Cu, false }, /* RDNA 3 */
            };
            static uint32_t pkt_len[128];
            for (unsigned c = 0u; c < 6u; ++c) {
                BareGpuProfile ap;
                if (!bare_gpu_classify(0x1002u, amd_len_cases[c].did, &ap)) return 3260 + (int)c;
                for (unsigned is_cp = 0u; is_cp < 2u; ++is_cp) {
                    static const uint32_t heights[2] = { 512u, 513u }; /* 2 MiB exact & 2 MiB + 4 KiB */
                    for (unsigned h_i = 0u; h_i < 2u; ++h_i) {
                        BareGpuRectOp ro; zero_mem(&ro, sizeof(ro));
                        ro.is_fill = (is_cp == 0u);
                        ro.src_gpu = 0x10000000ull; ro.dst_gpu = 0x20000000ull;
                        ro.src_pitch = 4096u; ro.dst_pitch = 4096u;
                        ro.width_px = 1024u; ro.height_px = heights[h_i]; ro.bpp = 4u; ro.fill_color = 0x11223344u;
                        const size_t nw = bare_gpu_encode_rect(&ap, &ro, pkt_len, 128u);
                        if (nw < 7u) return 3270 + (int)c;
                        uint32_t dma_pkts = 0u;
                        uint64_t total_bc = 0ull;
                        for (size_t k = 0u; k + 7u <= nw; ) {
                            if ((pkt_len[k] >> 30) == 3u && ((pkt_len[k] >> 8) & 0xFFu) == 0x50u) {
                                const uint32_t dw6 = pkt_len[k + 6u];
                                if (amd_len_cases[c].is_21bit) {
                                    if ((dw6 & (1u << 21)) != 0u) return 3280 + (int)c; /* DIS_WC MUST be 0! */
                                    const uint32_t bc = dw6 & 0x1FFFFFu;
                                    if (bc == 0u || bc > 0x1FFFFCu) return 3290 + (int)c;
                                    total_bc += bc;
                                } else {
                                    if ((dw6 & (1u << 26)) != 0u) return 3300 + (int)c;
                                    const uint32_t bc = dw6 & 0x3FFFFFFu;
                                    if (bc == 0u || bc > 0x3FFFFFCu) return 3310 + (int)c;
                                    total_bc += bc;
                                }
                                dma_pkts++;
                                k += 7u;
                            } else {
                                const uint32_t cnt = ((pkt_len[k] >> 16) & 0x3FFFu) + 2u;
                                k += cnt;
                            }
                        }
                        const uint64_t expected_total = (uint64_t)heights[h_i] * 4096ull;
                        if (total_bc != expected_total) return 3320 + (int)c;
                        if (amd_len_cases[c].is_21bit && dma_pkts < 2u) return 3330 + (int)c;
                        if (!amd_len_cases[c].is_21bit && dma_pkts != 1u) return 3340 + (int)c;
                    }
                }
                /* Long single row (2 MiB, height=1) directly via AMD PM4 encoder + tight max_dwords guard */
                BareGpuRectOp lrow; zero_mem(&lrow, sizeof(lrow));
                lrow.is_fill = false; lrow.src_gpu = 0x10000000ull; lrow.dst_gpu = 0x20000000ull;
                lrow.src_pitch = 2097152u + 4096u; lrow.dst_pitch = 2097152u + 4096u; /* non-contiguous single row > 2 MiB */
                lrow.width_px = 524288u; lrow.height_px = 1u; lrow.bpp = 4u;
                if (bare_gpu_amd_encode_rect(&ap, &lrow, pkt_len, 128u) < (amd_len_cases[c].is_21bit ? 14u : 7u))
                    return 3350 + (int)c;
                if (amd_len_cases[c].is_21bit && bare_gpu_amd_encode_rect(&ap, &lrow, pkt_len, 24u) != 0u)
                    return 3360 + (int)c; /* Tight buffer (24 < 14 + 14 trailer) MUST fail closed! */
            }

            /* Live 2.1 MiB (528 x 1024 x 4 = 0x210000 B) FILL + COPY on Polaris (21-bit) & TeraScale 2 (CP_DMA)! */
            static const uint16_t live_amd[2] = { 0x67DFu, 0x6898u };
            for (unsigned m = 0u; m < 2u; ++m) {
                reset_mock(0x0300u, 0x1002u, live_amd[m]);
                WgpuBackend be;
                if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 3370 + (int)m;
                const uint32_t src_off = 0x100000u, dst_off = 0x400000u, span = 528u * 4096u;
                *(uint32_t *)(g_lfb + src_off - 4u)    = 0xAABBCCDDu;
                *(uint32_t *)(g_lfb + src_off + span)  = 0xEEFF0011u;
                *(uint32_t *)(g_lfb + dst_off - 4u)    = 0x22334455u;
                *(uint32_t *)(g_lfb + dst_off + span)  = 0x66778899u;
                WgpuRectCommand bf; zero_mem(&bf, sizeof(bf));
                bf.op = WGPU_RECT_FILL; bf.pixel_bytes = 4u; bf.width = 1024u; bf.height = 528u;
                bf.dst.offset = src_off; bf.dst.pitch = 4096u; bf.color = 0xCAFE1234u;
                g_mock.exec_2d_count = 0u; g_mock.spec_rejects = 0u;
                be.rectangle(be.opaque, &bf);
                if (g_mock.exec_2d_count == 0u || g_mock.spec_rejects != 0u) return 3375 + (int)m;
                /* Stamp unique markers at rows 0, 511, 512, 527 and COPY full 2.1 MiB! */
                *(uint32_t *)(g_lfb + src_off + 0u * 4096u)    = 0x11110001u;
                *(uint32_t *)(g_lfb + src_off + 511u * 4096u)  = 0x11110511u;
                *(uint32_t *)(g_lfb + src_off + 512u * 4096u)  = 0x11110512u;
                *(uint32_t *)(g_lfb + src_off + 527u * 4096u + 4092u) = 0x11110527u;
                WgpuRectCommand bc; zero_mem(&bc, sizeof(bc));
                bc.op = WGPU_RECT_COPY; bc.pixel_bytes = 4u; bc.width = 1024u; bc.height = 528u;
                bc.src.offset = src_off; bc.src.pitch = 4096u;
                bc.dst.offset = dst_off; bc.dst.pitch = 4096u;
                g_mock.exec_2d_count = 0u;
                be.rectangle(be.opaque, &bc);
                if (g_mock.exec_2d_count == 0u || g_mock.spec_rejects != 0u) return 3380 + (int)m;
                if (*(uint32_t *)(g_lfb + dst_off + 0u * 4096u)    != 0x11110001u ||
                    *(uint32_t *)(g_lfb + dst_off + 511u * 4096u)  != 0x11110511u ||
                    *(uint32_t *)(g_lfb + dst_off + 512u * 4096u)  != 0x11110512u ||
                    *(uint32_t *)(g_lfb + dst_off + 527u * 4096u + 4092u) != 0x11110527u ||
                    *(uint32_t *)(g_lfb + dst_off + 200u * 4096u + 16u) != 0xCAFE1234u ||
                    *(uint32_t *)(g_lfb + src_off - 4u)   != 0xAABBCCDDu ||
                    *(uint32_t *)(g_lfb + src_off + span) != 0xEEFF0011u ||
                    *(uint32_t *)(g_lfb + dst_off - 4u)   != 0x22334455u ||
                    *(uint32_t *)(g_lfb + dst_off + span) != 0x66778899u)
                    return 3385 + (int)m;
            }
            /* Negative mutation: bogus Polaris DMA_DATA with DW6=0x00200000 (DIS_WC=1, BYTE_COUNT=0) MUST be rejected! */
            reset_mock(0x0300u, 0x1002u, 0x67DFu);
            if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 3390;
            uint32_t *amd_rb = (uint32_t *)hw_mmu_walk((((uint64_t)g_mock.amd_rb_base_hi << 32) | g_mock.amd_rb_base) << 8);
            if (!amd_rb) return 3392;
            amd_rb[0] = (3u << 30) | (5u << 16) | (0x50u << 8);
            amd_rb[1] = (1u << 20);
            amd_rb[2] = 0x11223344u;
            amd_rb[3] = 0u;
            amd_rb[4] = 0x100000u;
            amd_rb[5] = 0u;
            amd_rb[6] = 0x00200000u; /* DIS_WC=1, BYTE_COUNT=0 */
            g_mock.amd_rb_rptr = 0u;
            g_mock.amd_rb_wptr = 7u;
            g_mock.spec_rejects = 0u;
            execute_amd_ring();
            if (g_mock.spec_rejects == 0u) return 3391;
        }

        /* 92d. P225c NVIDIA Tesla NV5039 (0x5039) + Real NV50/G84 RAMFC/RAMHT/Runlist + S3 + Negative Faults
         *      + Fermi/Pascal Real Channel Bind & Runlist Verification */
        {
            static const uint16_t tesla_dids[3] = { 0x05E0u, 0x0611u, 0x06E4u };
            for (unsigned t = 0u; t < 3u; ++t) {
                reset_mock(0x0300u, 0x10DEu, tesla_dids[t]);
                const BareGpuDriverCaps *tc = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (!tc || !tc->hw_ring_armed || tc->profile.hw_class_or_ip != 0x5039u) return 3400 + (int)t;
                /* Must program NV50/G84 0x2600 + 0x32F4 + 0x32EC, NOT Fermi 0x2270! */
                if ((g_mock.nv_nv50_chan0 & (1u << 31)) == 0u || g_mock.nv_nv50_rl_base == 0u ||
                    g_mock.nv_nv50_rl_submit != 1u || g_mock.nv_runlist_base != 0u)
                    return 3405 + (int)t;

                /* Verify encoded COPY packet uses NV5039 SET_OBJECT (0x5039) + DMA handles 0xFEED0000/1 */
                WgpuRectCommand cp; zero_mem(&cp, sizeof(cp));
                cp.op = WGPU_RECT_COPY; cp.pixel_bytes = 4u; cp.width = 16u; cp.height = 4u;
                cp.src.offset = 0x100000u; cp.src.pitch = 64u;
                cp.dst.offset = 0x120000u; cp.dst.pitch = 64u;
                uint32_t tpkt[64];
                const size_t tn = bare_gpu_driver_encode_rect(&cp, tpkt, 64u);
                if (tn < 16u || tpkt[1] != 0x5039u) return 3410 + (int)t;

                /* Live multi-page copy + S3 suspend (clears 0x2600/0x32EC) + S3 resume + post-S3 copy! */
                for (unsigned i = 0u; i < 64u; ++i) *(uint32_t *)(g_lfb + 0x100000u + i * 4u) = 0x50390000u + i;
                zero_mem(g_lfb + 0x120000u, 256u);
                g_mock.exec_2d_count = 0u; g_mock.spec_rejects = 0u;
                if (!bare_gpu_driver_copy(g_lfb, &cp) || g_mock.exec_2d_count != 1u || g_mock.spec_rejects != 0u)
                    return 3415 + (int)t;
                if (*(uint32_t *)(g_lfb + 0x120000u + 63u * 4u) != 0x5039003Fu) return 3420 + (int)t;
                if (!bare_gpu_driver_s3_suspend() || g_mock.nv_nv50_chan0 != 0u || g_mock.nv_nv50_rl_submit != 0u)
                    return 3425 + (int)t;
                if (!bare_gpu_driver_s3_resume() || (g_mock.nv_nv50_chan0 & (1u << 31)) == 0u ||
                    g_mock.nv_nv50_rl_submit != 1u)
                    return 3430 + (int)t;
                zero_mem(g_lfb + 0x120000u, 256u);
                if (!bare_gpu_driver_copy(g_lfb, &cp) || *(uint32_t *)(g_lfb + 0x120000u + 63u * 4u) != 0x5039003Fu)
                    return 3435 + (int)t;

                /* Negative 1: corrupted RAMHT handle lookup MUST fail with spec_rejects & quarantine! */
                g_mock.nv_reject_ramht_handle = true;
                if (bare_gpu_driver_copy(g_lfb, &cp) || g_mock.spec_rejects == 0u || !bare_gpu_driver_caps()->quarantined)
                    return 3440 + (int)t;

                /* Negative 2: broken/empty runlist MUST fail with spec_rejects & quarantine! */
                reset_mock(0x0300u, 0x10DEu, tesla_dids[t]);
                if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 3445 + (int)t;
                g_mock.nv_break_runlist = true;
                if (bare_gpu_driver_copy(g_lfb, &cp) || g_mock.spec_rejects == 0u || !bare_gpu_driver_caps()->quarantined)
                    return 3450 + (int)t;
            }
            /* Fermi (0x06C0) -> 0x3000 + 0x2270/0x2274; Pascal (0x1B80) -> 0x800000 + 0x2270/0x2274 */
            reset_mock(0x0300u, 0x10DEu, 0x06C0u);
            if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed ||
                (g_mock.nv_gf100_chan0 & (1u << 31)) == 0u || g_mock.nv_runlist_base == 0u || g_mock.nv_rl_submit != 1u)
                return 3455;
            if (!bare_gpu_driver_s3_suspend() || g_mock.nv_gf100_chan0 != 0u || g_mock.nv_rl_submit != 0u) return 3456;
            reset_mock(0x0300u, 0x10DEu, 0x1B80u);
            if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed ||
                (g_mock.nv_pccsr_chan0 & (1u << 31)) == 0u || g_mock.nv_runlist_base == 0u || g_mock.nv_rl_submit != 1u)
                return 3457;
            if (!bare_gpu_driver_s3_suspend() || g_mock.nv_pccsr_chan0 != 0u || g_mock.nv_rl_submit != 0u) return 3458;
        }
    }

    /* 93. P226 NVIDIA GSP-RM R570.144 Bi-Directional CMDQ/MSGQ Protocol, ABI (368B channel + 0x90F1 VASpace +
     *     GSP_RM_ALLOC=103 / FREE=10), GspFwWprMeta/Radix3/LibOS, Foreign-Warm Ownership Gate & S3 Negative Suite
     *     across ALL 4 GSP-RM architectures (Turing, Ampere, Ada, Blackwell) */
    {
        static const struct { uint16_t did; uint64_t exp_wpr_rev; } gsp4[4] = {
            { 0x1E87u, 1ull }, /* Turing (LibOS2 / rev 1) */
            { 0x2204u, 2ull }, /* Ampere (LibOS3 / rev 2) */
            { 0x2684u, 2ull }, /* Ada    (LibOS3 / rev 2) */
            { 0x2B85u, 2ull }, /* Blackwell (LibOS3 / rev 2) */
        };
        for (unsigned g = 0u; g < 4u; ++g) {
            /* 93a. Positive cold boot with LibOS 0x100C diag events + delayed RPC reply + full 7-object RM lifecycle + S3! */
            reset_mock(0x0300u, 0x10DEu, gsp4[g].did);
            g_mock.nv_gsp_diag_before_init = 2u;
            g_mock.nv_gsp_delay_polls = 5u;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c || !c->hw_ring_armed || !c->fw_verified || c->uses_cpu_fallback) return 3500 + (int)g;
            if (g_mock.spec_rejects != 0u || g_mock.nv_gsp_prequeued_cmds != 2u ||
                g_mock.nv_gsp_last_wpr_rev != gsp4[g].exp_wpr_rev ||
                g_mock.nv_gsp_rpc_allocs != 7u || g_mock.nv_gsp_handle_cnt != 7u ||
                g_mock.nv_gsp_doorbells < 7u)
                return 3510 + (int)g;
            /* Live 2D fill on armed GSP channel */
            *(uint32_t *)(g_lfb + 0x180000u) = 0u;
            if (!bare_gpu_driver_fill(g_lfb + 0x180000u, 64u, 8u, 2u, 4u, 0x13579BDFu) ||
                *(uint32_t *)(g_lfb + 0x180000u + 64u + 28u) != 0x13579BDFu)
                return 3520 + (int)g;
            /* S3 suspend MUST FREE all 7 handles in reverse hierarchy, halt GSP (ENGINE_RESET) & release DMA! */
            if (!bare_gpu_driver_s3_suspend()) return 3530 + (int)g;
            if (g_mock.nv_gsp_rpc_frees != 7u || g_mock.nv_gsp_handle_cnt != 0u ||
                !g_mock.nv_gsp_halted_on_teardown || g_live_allocs != 0)
                return 3540 + (int)g;
            /* S3 resume MUST cold-boot cleanly again & allow post-S3 2D fill! */
            if (!bare_gpu_driver_s3_resume()) return 3550 + (int)g;
            if (g_mock.nv_gsp_rpc_allocs != 14u || g_mock.nv_gsp_handle_cnt != 7u) return 3560 + (int)g;
            *(uint32_t *)(g_lfb + 0x180000u) = 0u;
            if (!bare_gpu_driver_fill(g_lfb + 0x180000u, 64u, 8u, 2u, 4u, 0x2468ACE0u) ||
                *(uint32_t *)(g_lfb + 0x180000u) != 0x2468ACE0u)
                return 3570 + (int)g;
            bare_gpu_driver_teardown();
            if (g_mock.nv_gsp_handle_cnt != 0u || g_live_allocs != 0) return 3580 + (int)g;

            /* 93b. Negative: Dropped/lost RPCs (zero allocs processed) MUST fail closed with 0 leaks! */
            reset_mock(0x0300u, 0x10DEu, gsp4[g].did);
            g_mock.nv_gsp_drop_rpc = true;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->fw_verified || g_mock.nv_gsp_rpc_allocs != 0u ||
                !g_mock.nv_gsp_halted_on_teardown || g_live_allocs != 0)
                return 3590 + (int)g;

            /* 93c. Negative: Missing GSP_INIT_DONE event MUST fail closed! */
            reset_mock(0x0300u, 0x10DEu, gsp4[g].did);
            g_mock.nv_gsp_drop_init_done = true;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->fw_verified || g_live_allocs != 0) return 3600 + (int)g;

            /* 93d. Negative: Corrupt/Foreign MSGQ replies (modes 1..6: bad_csum, wrong_fn, wrong_seq,
             *      wrong_tuple, stale_unsolicited_msgq, bad_alloc_status with partial-alloc FREE rollback) */
            for (uint32_t cm = 1u; cm <= 6u; ++cm) {
                reset_mock(0x0300u, 0x10DEu, gsp4[g].did);
                g_mock.nv_gsp_corrupt_mode = cm;
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (c->hw_ring_armed || c->fw_verified || !g_mock.nv_gsp_halted_on_teardown || g_live_allocs != 0)
                    return 3610 + (int)(g * 8u + cm);
                if (cm == 6u && g_mock.nv_gsp_handle_cnt != 0u)
                    return 3650 + (int)g; /* Failed alloc MUST reverse-FREE all previously allocated handles! */
            }

            /* 93e. Negative: Unowned/Foreign warm GSP state (MAILBOX0!=0, RISCV_ACTIVE=1, WPR2!=0) MUST fail closed! */
            for (unsigned wm = 0u; wm < 3u; ++wm) {
                reset_mock(0x0300u, 0x10DEu, gsp4[g].did);
                if (wm == 0u) g_mock.nv_gsp_ready = true;
                else if (wm == 1u) g_mock.nv_gsp_riscv_active = true;
                else g_mock.nv_wpr2_hi = 0x100u;
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (c->hw_ring_armed || c->fw_verified || g_mock.nv_gsp_rpc_allocs != 0u || g_live_allocs != 0)
                    return 3660 + (int)(g * 4u + wm);
            }

            /* 93f. Negative: S3 suspend with lost/failed FREE MUST fail closed, retain live handles/DMA/MMU,
             *      refuse repeat suspend/resume/reprobe, and cleanly recover once fault clears! */
            for (unsigned sm = 0u; sm < 2u; ++sm) {
                reset_mock(0x0300u, 0x10DEu, gsp4[g].did);
                if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 3680 + (int)g;
                const uint8_t *f93_orig = hw_mmu_walk(0x06002000ull);
                if (sm == 0u) g_mock.nv_gsp_fail_free = true;
                else g_mock.nv_gsp_drop_rpc = true;
                if (bare_gpu_driver_s3_suspend()) return 3690 + (int)(g * 2u + sm);
                if (!bare_gpu_driver_caps()->quarantined || bare_gpu_driver_caps()->hw_ring_armed ||
                    g_mock.nv_gsp_handle_cnt == 0u || g_live_allocs == 0 ||
                    !f93_orig || hw_mmu_walk(0x06002000ull) != f93_orig)
                    return 3690 + (int)(g * 2u + sm);
                if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                    return 3700 + (int)(g * 2u + sm);
                g_mock.nv_gsp_fail_free = false;
                g_mock.nv_gsp_drop_rpc = false;
                bare_gpu_driver_teardown();
                if (g_mock.nv_gsp_handle_cnt != 0u || !g_mock.nv_gsp_halted_on_teardown ||
                    g_live_allocs != 0 || hw_mmu_walk(0x06002000ull) != NULL)
                    return 3710 + (int)(g * 2u + sm);
            }
        }
    }

    /* 94. P225c-G84 Generation-Exact Tesla PFIFO RAMFC, Push Object Dereference (+0x48 = offset>>4), & 0x2600 Shift Audit:
     *     G84/G92/G98/GT200 (0x05e0, 0x0611, 0x06e4) MUST use 0x2600>>8, +0x48 push obj offset>>4 (-> 0x003D DMA obj),
     *     +0x80 RAMHT (4<<24 | 0x2000>>4), +0x88 cache, +0x98 inst>>12; G80/NV50 (0x0191) uses 0x2600>>12 + same +0x48/+0x80! */
    {
        static const uint16_t g84_ids[3] = { 0x05E0u, 0x0611u, 0x06E4u };
        for (unsigned k = 0u; k < 3u; ++k) {
            reset_mock(0x0300u, 0x10DEu, g84_ids[k]);
            if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 3720 + (int)k;
            const uint32_t bar_inst = g_mock.nv_bar2_block & 0x0FFFFFFFu;
            if (!bar_inst || (g_mock.nv_nv50_chan0 & 0x80000000u) == 0u ||
                (g_mock.nv_nv50_chan0 & 0x7FFFFFFFu) != (bar_inst << 4))
                return 3725 + (int)k;
            uint32_t *ramfc = (uint32_t *)bus_phys_to_host((uint64_t)bar_inst << 12);
            const uint32_t push_ptr = ramfc ? ramfc[0x48u / 4u] : 0u;
            if (!ramfc || ramfc[0x3Cu / 4u] != 0x403F6078u || ramfc[0x40u / 4u] != 0u ||
                push_ptr == 0u || push_ptr >= (0x4000u / 16u) || (ramfc[push_ptr * 4u] & 0xFFFFu) != 0x003Du ||
                ramfc[0x80u / 4u] != ((4u << 24) | (0x2000u >> 4)) ||
                ramfc[0x88u / 4u] == 0u || ramfc[0x98u / 4u] != bar_inst)
                return 3730 + (int)k;
            /* Negative mutation: corrupting RAMFC +0x48 to a software handle (0xFEED0000) MUST fail with spec_rejects! */
            WgpuRectCommand cp94; zero_mem(&cp94, sizeof(cp94));
            cp94.op = WGPU_RECT_COPY; cp94.pixel_bytes = 4u; cp94.width = 4u; cp94.height = 2u;
            cp94.src.offset = 0x100000u; cp94.src.pitch = 16u; cp94.dst.offset = 0x110000u; cp94.dst.pitch = 16u;
            ramfc[0x48u / 4u] = 0xFEED0000u;
            g_mock.spec_rejects = 0u;
            if (bare_gpu_driver_copy(g_lfb, &cp94) || g_mock.spec_rejects == 0u || !bare_gpu_driver_caps()->quarantined)
                return 3732 + (int)k;
            bare_gpu_driver_teardown();
        }
        /* Also verify GT216 (0x0A20) uses G84/G98 RAMFC + 0x2600>>8, G80 (0x0191) uses NV50 0x2600>>12,
         * and pre-Tesla NV40 (0x0040) falls back safely! */
        reset_mock(0x0300u, 0x10DEu, 0x0A20u);
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 3735;
        const uint32_t gt215_bar = g_mock.nv_bar2_block & 0x0FFFFFFFu;
        if (!gt215_bar || (g_mock.nv_nv50_chan0 & 0x7FFFFFFFu) != (gt215_bar << 4)) return 3736;
        bare_gpu_driver_teardown();
        reset_mock(0x0300u, 0x10DEu, 0x0191u);
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 3737;
        const uint32_t g80_bar = g_mock.nv_bar2_block & 0x0FFFFFFFu;
        if (!g80_bar || (g_mock.nv_nv50_chan0 & 0x7FFFFFFFu) != g80_bar) return 3738;
        bare_gpu_driver_teardown();
        reset_mock(0x0300u, 0x10DEu, 0x0040u);
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 3739;
    }

    /* 95. P226c/d/e Real ELF64 .fwimage/.fwsignature_<family> + RM_RISCV_UCODE_DESC v4/v5 + SEC2 IMEM/DMEM
     *     + 48B NV_VASPACE_ALLOCATION_PARAMETERS + ADDR_SYSMEM=1 + Negative Missing/Foreign Section & Version Mismatch */
    {
        static _Alignas(4096) uint8_t bl95[136u + 1536u], bt95[108u + 4096u], gsp95[16384u];
        const size_t bl_sz = build_nv_hs_booter(bl95, sizeof(bl95));
        const size_t bt_v4 = build_nv_bootloader(bt95, sizeof(bt95), 4u);
        const size_t gsp_tu10 = build_nv_gsp_elf64(gsp95, sizeof(gsp95), ".fwsignature_tu10x");

        /* 95a. Positive Turing TU106: exact unaligned .fwimage (@64, 8192B), .fwsignature_tu10x, bootloader (@100, 4096B)
         *      + SEC2 nonsec/sec IMEM + DMEM upload verified before STARTCPU! */
        reset_mock_base(0x0300u, 0x10DEu, 0x1F02u, false);
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_NV_BOOTER_LOAD, bl95, bl_sz) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_BOOTLOADER,  bt95, bt_v4) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GSP,         gsp95, gsp_tu10))
            return 3750;
        const BareGpuDriverCaps *c95 = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!c95 || !c95->hw_ring_armed || g_mock.spec_rejects != 0u ||
            g_mock.nv_gsp_wpr_img_sz != 8192ull || g_mock.nv_gsp_wpr_bt_sz != 4096ull ||
            g_mock.nv_gsp_wpr_code_off != 0ull || g_mock.nv_gsp_wpr_data_off != 0ull ||
            g_mock.nv_sec_imem_nonsec_dw != 64u || g_mock.nv_sec_imem_sec_dw != 64u ||
            g_mock.nv_sec_dmem_dw != 256u)
            return 3751;
        /* Verify WPR Radix3 & signature & boot payload byte-for-byte against parsed sections! */
        const uint64_t *wpr95 = (const uint64_t *)bus_phys_to_host(((uint64_t)g_mock.nv_sec_wpr_hi << 32) | g_mock.nv_sec_wpr_lo);
        const uint8_t *sig95  = wpr95 ? (const uint8_t *)bus_phys_to_host(wpr95[9]) : NULL;
        const uint8_t *boot95 = wpr95 ? (const uint8_t *)bus_phys_to_host(wpr95[4]) : NULL;
        const uint64_t *r0 = wpr95 ? (const uint64_t *)bus_phys_to_host(wpr95[2]) : NULL;
        const uint64_t *r1 = r0 ? (const uint64_t *)bus_phys_to_host(r0[0]) : NULL;
        const uint64_t *r2 = r1 ? (const uint64_t *)bus_phys_to_host(r1[0]) : NULL;
        const uint8_t *pg0 = r2 ? (const uint8_t *)bus_phys_to_host(r2[0]) : NULL;
        const uint8_t *pg1 = r2 ? (const uint8_t *)bus_phys_to_host(r2[1]) : NULL;
        if (!sig95 || !boot95 || !pg0 || !pg1) return 3752;
        for (unsigned i = 0u; i < 4096u; ++i) {
            if (sig95[i] != gsp95[8264u + i] || boot95[i] != bt95[100u + i] ||
                pg0[i] != gsp95[64u + i] || pg1[i] != gsp95[64u + 4096u + i])
                return 3753;
        }
        bare_gpu_driver_teardown();
        if (g_live_allocs != 0) return 3754;

        /* 95b. Positive Ampere GA102 (v5 desc: code=512, data=256, manifest=0) */
        const size_t bt_v5 = build_nv_bootloader(bt95, sizeof(bt95), 5u);
        const size_t gsp_ga10 = build_nv_gsp_elf64(gsp95, sizeof(gsp95), ".fwsignature_ga10x");
        reset_mock_base(0x0300u, 0x10DEu, 0x2204u, false);
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_NV_BOOTER_LOAD, bl95, bl_sz) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_BOOTLOADER,  bt95, bt_v5) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GSP,         gsp95, gsp_ga10))
            return 3755;
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed ||
            g_mock.nv_gsp_wpr_code_off != 512ull || g_mock.nv_gsp_wpr_data_off != 256ull ||
            g_mock.nv_gsp_wpr_manifest_off != 0ull)
            return 3756;
        bare_gpu_driver_teardown();

        /* 95c. Negative 1: Foreign signature section (.fwsignature_ga10x on Turing 0x1F02) MUST fail closed! */
        reset_mock_base(0x0300u, 0x10DEu, 0x1F02u, false);
        (void)build_nv_bootloader(bt95, sizeof(bt95), 4u);
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_NV_BOOTER_LOAD, bl95, bl_sz) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_BOOTLOADER,  bt95, bt_v4) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GSP,         gsp95, gsp_ga10))
            return 3757;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_live_allocs != 0)
            return 3758;

        /* 95d. Negative 2: Bootloader descriptor version mismatch (v5 on Turing or v4 on Ampere) MUST fail closed! */
        reset_mock_base(0x0300u, 0x10DEu, 0x1F02u, false);
        (void)build_nv_bootloader(bt95, sizeof(bt95), 5u);
        (void)build_nv_gsp_elf64(gsp95, sizeof(gsp95), ".fwsignature_tu10x");
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_NV_BOOTER_LOAD, bl95, bl_sz) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_BOOTLOADER,  bt95, bt_v5) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GSP,         gsp95, gsp_tu10))
            return 3759;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_live_allocs != 0)
            return 3760;

        /* 95e. Negative 3: Corrupted booter_load HS patch_loc (past DMEM) MUST fail closed! */
        reset_mock_base(0x0300u, 0x10DEu, 0x1F02u, false);
        (void)build_nv_bootloader(bt95, sizeof(bt95), 4u);
        mock_put32(bl95 + 76u, 512u + 1020u); /* patch_slot + 16 > dmem(1024)! */
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_NV_BOOTER_LOAD, bl95, bl_sz) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_BOOTLOADER,  bt95, bt_v4) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GSP,         gsp95, gsp_tu10))
            return 3761;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_live_allocs != 0)
            return 3762;
    }

    /* 96. P227: Authoritative zero-gap PCI ID classification, collisions, holes, zero unsafe MMIO & chip-exact FW! */
    {
        static const struct { uint16_t vid, did; BareGpuArch arch; BareGpuFwChip chip; } pos_ids[] = {
            /* NVIDIA collision & boundary fixes */
            {0x10DEu, 0x0191u, BARE_GPU_NV_TESLA,    BARE_GPU_FW_CHIP_NV_G80},
            {0x10DEu, 0x05E0u, BARE_GPU_NV_TESLA,    BARE_GPU_FW_CHIP_NV_TESLA_OTHER},
            {0x10DEu, 0x10C0u, BARE_GPU_NV_TESLA,    BARE_GPU_FW_CHIP_NV_TESLA_OTHER}, /* GT218 -> Tesla (was Kepler!) */
            {0x10DEu, 0x1080u, BARE_GPU_NV_FERMI,    BARE_GPU_FW_CHIP_NV_FERMI},       /* GF110 -> Fermi (gf100 csdata) */
            {0x10DEu, 0x1200u, BARE_GPU_NV_FERMI,    BARE_GPU_FW_CHIP_NV_GF104},       /* GF114 -> Fermi GF104 (was Kepler!) */
            {0x10DEu, 0x0DE0u, BARE_GPU_NV_FERMI,    BARE_GPU_FW_CHIP_NV_GF108},       /* GF108 -> Fermi GF108 */
            {0x10DEu, 0x1140u, BARE_GPU_NV_FERMI,    BARE_GPU_FW_CHIP_NV_GF117},       /* GF117 -> Fermi GF117 */
            {0x10DEu, 0x1040u, BARE_GPU_NV_FERMI,    BARE_GPU_FW_CHIP_NV_GF119},       /* GF119 -> Fermi GF119 */
            {0x1002u, 0x9440u, BARE_GPU_AMD_TERASCALE1, BARE_GPU_FW_CHIP_AMD_RV770},   /* RV770 -> TeraScale 1 */
            {0x1002u, 0x94B3u, BARE_GPU_AMD_TERASCALE1, BARE_GPU_FW_CHIP_AMD_RV730},   /* RV740 -> RV730 FW */
            {0x1002u, 0x689Cu, BARE_GPU_AMD_TERASCALE2, BARE_GPU_FW_CHIP_AMD_CYPRESS}, /* HEMLOCK -> CYPRESS FW */
            {0x1002u, 0x6720u, BARE_GPU_AMD_TERASCALE3, BARE_GPU_FW_CHIP_AMD_BARTS},   /* BARTS -> Evergreen sizes */
            {0x1002u, 0x6718u, BARE_GPU_AMD_TERASCALE3, BARE_GPU_FW_CHIP_AMD_CAYMAN},  /* CAYMAN -> Cayman sizes */
            {0x1002u, 0x9900u, BARE_GPU_AMD_TERASCALE3, BARE_GPU_FW_CHIP_AMD_ARUBA},   /* ARUBA -> Cayman sizes */
            {0x10DEu, 0x0FC0u, BARE_GPU_NV_KEPLER,   BARE_GPU_FW_CHIP_NV_KEPLER},      /* GK107 -> Kepler (was Fermi!) */
            {0x10DEu, 0x0FC1u, BARE_GPU_NV_KEPLER,   BARE_GPU_FW_CHIP_NV_KEPLER},      /* GK107 -> Kepler (was Fermi!) */
            {0x10DEu, 0x20B0u, BARE_GPU_NV_AMPERE,   BARE_GPU_FW_CHIP_NV_GA100},       /* GA100 -> Ampere LibOS2 (was Turing!) */
            {0x10DEu, 0x2182u, BARE_GPU_NV_TURING,   BARE_GPU_FW_CHIP_NV_TU11X},       /* TU116 -> Turing TU11x */
            {0x10DEu, 0x2204u, BARE_GPU_NV_AMPERE,   BARE_GPU_FW_CHIP_NV_GA10X},
            {0x10DEu, 0x2684u, BARE_GPU_NV_ADA,      BARE_GPU_FW_CHIP_NV_AD10X},
            {0x10DEu, 0x2901u, BARE_GPU_NV_BLACKWELL,BARE_GPU_FW_CHIP_NV_GB10X},
            {0x10DEu, 0x2B85u, BARE_GPU_NV_BLACKWELL,BARE_GPU_FW_CHIP_NV_GB20X},
            /* AMD collision & chip-exact fixes */
            {0x1002u, 0x6798u, BARE_GPU_AMD_GCN1,    BARE_GPU_FW_CHIP_AMD_TAHITI},
            {0x1002u, 0x6818u, BARE_GPU_AMD_GCN1,    BARE_GPU_FW_CHIP_AMD_PITCAIRN},
            {0x1002u, 0x6660u, BARE_GPU_AMD_GCN1,    BARE_GPU_FW_CHIP_AMD_HAINAN},
            {0x1002u, 0x6640u, BARE_GPU_AMD_GCN2,    BARE_GPU_FW_CHIP_AMD_BONAIRE},
            {0x1002u, 0x67A0u, BARE_GPU_AMD_GCN2,    BARE_GPU_FW_CHIP_AMD_HAWAII},     /* Hawaii -> GCN2 (was GCN1!) */
            {0x1002u, 0x67B1u, BARE_GPU_AMD_GCN2,    BARE_GPU_FW_CHIP_AMD_HAWAII},
            {0x1002u, 0x67C0u, BARE_GPU_AMD_POLARIS, BARE_GPU_FW_CHIP_AMD_POLARIS10},  /* Ellesmere -> Polaris (was GCN1!) */
            {0x1002u, 0x73F0u, BARE_GPU_AMD_RDNA3,   BARE_GPU_FW_CHIP_AMD_GC_11_0_2},  /* Navi33 -> RDNA3 (was RDNA2!) */
            {0x1002u, 0x7550u, BARE_GPU_AMD_RDNA4,   BARE_GPU_FW_CHIP_AMD_GC_12_0_1},  /* Navi48 -> GFX12.0.1 */
            {0x1002u, 0x7590u, BARE_GPU_AMD_RDNA4,   BARE_GPU_FW_CHIP_AMD_GC_12_0_0},  /* Navi44 -> GFX12.0.0 */
            /* Intel DRM coverage & chip-exact GuC fixes */
            {0x8086u, 0x9A49u, BARE_GPU_INTEL_XE_LP, BARE_GPU_FW_CHIP_INTEL_TGL},
            {0x8086u, 0x4905u, BARE_GPU_INTEL_XE_LP, BARE_GPU_FW_CHIP_INTEL_DG1},
            {0x8086u, 0x46A0u, BARE_GPU_INTEL_XE_LP, BARE_GPU_FW_CHIP_INTEL_ADLP},
            {0x8086u, 0x46A6u, BARE_GPU_INTEL_XE_LP, BARE_GPU_FW_CHIP_INTEL_ADLP},
            {0x8086u, 0xA7A0u, BARE_GPU_INTEL_XE_LP, BARE_GPU_FW_CHIP_INTEL_ADLP},
            {0x8086u, 0x56A0u, BARE_GPU_INTEL_XE_HPG,BARE_GPU_FW_CHIP_INTEL_DG2},
            {0x8086u, 0x7D40u, BARE_GPU_INTEL_XE_HPG,BARE_GPU_FW_CHIP_INTEL_MTL},
            {0x8086u, 0x6420u, BARE_GPU_INTEL_XE2,   BARE_GPU_FW_CHIP_INTEL_LNL},
            {0x8086u, 0xE202u, BARE_GPU_INTEL_XE2,   BARE_GPU_FW_CHIP_INTEL_BMG},
            {0x8086u, 0xE20Bu, BARE_GPU_INTEL_XE2,   BARE_GPU_FW_CHIP_INTEL_BMG},
            {0x8086u, 0xB080u, BARE_GPU_INTEL_XE3,   BARE_GPU_FW_CHIP_INTEL_PTL},
            {0x8086u, 0xD740u, BARE_GPU_INTEL_XE3,   BARE_GPU_FW_CHIP_INTEL_NVL},
        };
        for (size_t i = 0u; i < sizeof(pos_ids) / sizeof(pos_ids[0]); ++i) {
            BareGpuProfile p;
            if (!bare_gpu_classify(pos_ids[i].vid, pos_ids[i].did, &p) ||
                p.arch != pos_ids[i].arch || p.fw_chip != (uint16_t)pos_ids[i].chip)
                return 3770 + (int)i;
        }
        /* Negative: holes, non-GPU subfunctions (Audio/USB), unsupported Hopper GH100, unknown vendor MUST return false
         * AND probing them MUST perform ZERO MMIO reads and ZERO MMIO writes! */
        static const struct { uint16_t vid, did; } neg_ids[] = {
            {0x8086u, 0x0777u}, /* Hole inside old Haswell range */
            {0x8086u, 0x2A43u}, /* Non-primary GM45 companion function */
            {0x10DEu, 0x2302u}, /* GH100 Hopper (not Ampere!) */
            {0x10DEu, 0x10F8u}, /* TU104 HD Audio */
            {0x10DEu, 0x228Bu}, /* GA104 HD Audio */
            {0x10DEu, 0x1E00u}, /* Unassigned hole */
            {0x1002u, 0x7446u}, /* Navi 31 USB */
            {0x1002u, 0x74A0u}, /* Aqua Vanjaram CDNA3 compute-only */
            {0x1234u, 0x1111u}, /* Bochs VGA */
        };
        for (size_t i = 0u; i < sizeof(neg_ids) / sizeof(neg_ids[0]); ++i) {
            BareGpuProfile p;
            if (bare_gpu_classify(neg_ids[i].vid, neg_ids[i].did, &p))
                return 3810 + (int)i;
            reset_mock_base(0x0300u, neg_ids[i].vid, neg_ids[i].did, false);
            const BareGpuDriverCaps *cu = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!cu || cu->has_35arch_bridge || cu->hw_ring_armed ||
                g_mock.mmio_reads != 0u || g_mock.mmio_writes != 0u)
                return 3820 + (int)i;
            bare_gpu_driver_teardown();
        }
        /* Verify bare_gpu_fw_nv_gsp_sig_section rejects Hopper, Audio, holes, and maps GA100/TU11x/GB10x/GB20x */
        if (bare_gpu_fw_nv_gsp_sig_section(0x2302u) != NULL ||
            bare_gpu_fw_nv_gsp_sig_section(0x10F8u) != NULL ||
            bare_gpu_fw_nv_gsp_sig_section(0x228Bu) != NULL ||
            bare_gpu_fw_nv_gsp_sig_section(0x1E00u) != NULL ||
            bare_gpu_fw_nv_gsp_sig_section(0x1080u) != NULL)
            return 3830;
        const char *s_ga100 = bare_gpu_fw_nv_gsp_sig_section(0x20B0u);
        const char *s_tu116 = bare_gpu_fw_nv_gsp_sig_section(0x2182u);
        if (!s_ga100 || memcmp(s_ga100, ".fwsignature_ga100", 19u) != 0 ||
            !s_tu116 || memcmp(s_tu116, ".fwsignature_tu11x", 19u) != 0)
            return 3831;
        /* Verify chip-exact fail-closed bundle filter: chip-tagged entry MUST NOT load for wrong chip or chip==0! */
        static uint8_t chip_pak[16u + 48u + 64u];
        zero_mem(chip_pak, sizeof(chip_pak));
        mock_put32(chip_pak + 0u, BARE_GPU_FW_BUNDLE_MAGIC);
        mock_put32(chip_pak + 4u, BARE_GPU_FW_BUNDLE_VERSION);
        mock_put32(chip_pak + 8u, (uint32_t)sizeof(chip_pak));
        mock_put32(chip_pak + 12u, 1u);
        mock_put32(chip_pak + 16u + 0u, BARE_GPU_FW_INTEL_GUC);
        mock_put32(chip_pak + 16u + 4u, 64u);
        mock_put32(chip_pak + 16u + 8u, 64u);
        mock_put32(chip_pak + 16u + 12u, BARE_GPU_FW_TARGET(BARE_GPU_INTEL_XE2, BARE_GPU_FW_CHIP_INTEL_BMG));
        chip_pak[64u] = 0x5Au;
        bare_gpu_fw_sha256(chip_pak + 64u, 64u, chip_pak + 16u + 16u);
        if (bare_gpu_fw_load_bundle_for_arch(chip_pak, sizeof(chip_pak), BARE_GPU_INTEL_XE2, bare_gpu_driver_register_fw) != 0u)
            return 3832; /* Arch-only (chip==0) MUST refuse chip-specific BMG blob! */
        if (bare_gpu_fw_load_bundle_for_chip(chip_pak, sizeof(chip_pak), BARE_GPU_INTEL_XE2, BARE_GPU_FW_CHIP_INTEL_LNL, bare_gpu_driver_register_fw) != 0u)
            return 3833; /* LNL MUST refuse BMG blob! */
    }

    /* 97. P228: Exact R570.144 928B GspSystemInfo + 82B PACKED_REGISTRY_TABLE, 64-bit BARs & valid-checksum negative mutations! */
    {
        /* 97a. Positive across TU106, GA100 (Ampere LibOS2!), GA102, AD102, GB202 with 64-bit BAR1/BAR3 > 4 GiB */
        static const struct { uint16_t did; uint64_t want_wpr_rev; } gsp_devs[5] = {
            {0x1F02u, 1ull}, {0x20B0u, 1ull}, {0x2204u, 2ull}, {0x2684u, 2ull}, {0x2B85u, 2ull}
        };
        for (unsigned i = 0u; i < 5u; ++i) {
            reset_mock(0x0300u, 0x10DEu, gsp_devs[i].did);
            const BareGpuDriverCaps *c97 = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c97 || !c97->hw_ring_armed || g_mock.spec_rejects != 0u ||
                g_mock.nv_gsp_prequeued_cmds != 2u || g_mock.nv_gsp_last_wpr_rev != gsp_devs[i].want_wpr_rev)
                return 3840 + (int)i;
            bare_gpu_driver_teardown();
            if (g_live_allocs != 0) return 3845 + (int)i;
        }
        /* 97b. Negative PCI BAR/config checks BEFORE starting SEC2/GSP (zero/unaligned/overlap/IO BAR1, bad subsys) */
        for (uint32_t bad = 1u; bad <= 5u; ++bad) {
            reset_mock(0x0300u, 0x10DEu, 0x2204u);
            g_mock.pci_bar_bad_mode = bad;
            const BareGpuDriverCaps *cb = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!cb || cb->hw_ring_armed || g_mock.nv_sec_bootvec_set || g_live_allocs != 0)
                return 3850 + (int)bad;
            bare_gpu_driver_teardown();
        }
        /* 97c. Negative CMDQ boot packet mutations WITH recomputed valid checksums (1..5) + bad checksum (6)! */
        for (uint32_t mut = 1u; mut <= 6u; ++mut) {
            reset_mock(0x0300u, 0x10DEu, 0x1F02u);
            g_mock.nv_gsp_boot_mutate = mut;
            const BareGpuDriverCaps *cm = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!cm || cm->hw_ring_armed || g_mock.spec_rejects == 0u || g_live_allocs != 0)
                return 3860 + (int)mut;
            bare_gpu_driver_teardown();
        }
    }

    /* 98. P230: Real HW DMA & status-register protocols for NVIDIA FECS Falcon & Intel GuC (pos + neg + scattered + IOMMU)! */
    {
        /* 98a. NVIDIA FECS: deliberately unaligned (+37 B) multi-page (10240 B = 3 pages!) blobs under
         * SCATTERED NON-CONTIGUOUS PHYSICAL PAGES + MID-PAGE START (+0xE00 inside a 256B-aligned PAK span!).
         * Every 256B block MUST translate its own 4 KiB page and reconstruct exact IMEM & DMEM bytes! */
        static _Alignas(4096) uint8_t scattered_pak_buf[32768];
        static uint8_t unaligned_fecs_storage[256u + 12288u + 4096u + 576u + 192u + 2048u + 256u + 256u];
        uint8_t *f_bl   = unaligned_fecs_storage + 37u;
        uint8_t *f_sig  = f_bl   + 576u  + 19u;
        uint8_t *f_data = f_sig  + 192u  + 13u;
        uint8_t *f_inst = f_data + 1968u + 91u;
        uint8_t *g_inst = f_inst + 10240u + 17u;
        uint8_t *g_data = g_inst + 1792u + 23u;
        uint8_t *g_cs   = g_data + 108u  + 11u;
        const size_t bl_len = 576u, sig_len = 192u, data_len = 1968u, inst_len = 10240u;
        const size_t g_inst_len = 1792u, g_data_len = 108u, g_cs_len = 28u + 10u * 4u;
        for (size_t i = 0u; i < bl_len;   ++i) f_bl[i]   = (uint8_t)((i * 3u + 0x11u) & 0xFFu);
        for (size_t i = 0u; i < sig_len;  ++i) f_sig[i]  = (uint8_t)((i * 5u + 0x22u) & 0xFFu);
        for (size_t i = 0u; i < data_len; ++i) f_data[i] = (uint8_t)((i * 7u + 0x33u) & 0xFFu);
        for (size_t i = 0u; i < inst_len; ++i) f_inst[i] = (uint8_t)((i * 11u + 0x44u) & 0xFFu);
        for (size_t i = 0u; i < g_inst_len; ++i) g_inst[i] = (uint8_t)((i * 13u + 0x55u) & 0xFFu);
        for (size_t i = 0u; i < g_data_len; ++i) g_data[i] = (uint8_t)((i * 17u + 0x66u) & 0xFFu);
        /* Valid Nouveau hub/gpc DMEM list headers at [0..15] */
        mock_put32(f_data + 0u, (uint32_t)data_len); mock_put32(f_data + 4u, 0u);
        mock_put32(f_data + 8u, 0u); mock_put32(f_data + 12u, 0u);
        mock_put32(g_data + 0u, (uint32_t)g_data_len); mock_put32(g_data + 4u, 0u);
        mock_put32(g_data + 8u, 0u); mock_put32(g_data + 12u, 0u);
        /* Valid CSDT pack: 2 runs per section (hub, gpc_0, gpc_1, tpc, ppc) */
        mock_put32(g_cs + 0u, 0x54445343u); mock_put32(g_cs + 4u, 1u);
        for (unsigned p = 0u; p < 5u; ++p) mock_put32(g_cs + 8u + p * 4u, 2u);
        for (unsigned w = 0u; w < 10u; ++w) mock_put32(g_cs + 28u + w * 4u, 0x04000000u + w * 0x10u);

        /* Test 98a-1: Mid-page (+0xE00) REAL GPUF bundle zero-copy path across 4 scattered non-contiguous 4 KiB pages! */
        zero_mem(scattered_pak_buf, sizeof(scattered_pak_buf));
        uint8_t *mid_inst  = scattered_pak_buf + 0x0E00u; /* Starts 512 B before page 1 boundary! */
        uint8_t *mid_data  = scattered_pak_buf + 0x3E00u; /* Starts 512 B before page 4 boundary! */
        uint8_t *mid_ginst = scattered_pak_buf + 0x4E00u;
        uint8_t *mid_gdata = scattered_pak_buf + 0x5800u;
        uint8_t *mid_gcs   = scattered_pak_buf + 0x5A00u;
        memcpy(mid_inst, f_inst, inst_len);
        memcpy(mid_data, f_data, data_len);
        memcpy(mid_ginst, g_inst, g_inst_len);
        memcpy(mid_gdata, g_data, g_data_len);
        memcpy(mid_gcs, g_cs, g_cs_len);
        mock_put32(scattered_pak_buf + 0u,  BARE_GPU_FW_BUNDLE_MAGIC);
        mock_put32(scattered_pak_buf + 4u,  BARE_GPU_FW_BUNDLE_VERSION);
        mock_put32(scattered_pak_buf + 8u,  (uint32_t)sizeof(scattered_pak_buf));
        mock_put32(scattered_pak_buf + 12u, 5u);
        const struct { uint32_t kind, off, sz; const uint8_t *ptr; } sents[5] = {
            { BARE_GPU_FW_NV_FECS_INST,     0x0E00u, (uint32_t)inst_len,   mid_inst  },
            { BARE_GPU_FW_NV_FECS_DATA,     0x3E00u, (uint32_t)data_len,   mid_data  },
            { BARE_GPU_FW_NV_GPCCS_INST,    0x4E00u, (uint32_t)g_inst_len, mid_ginst },
            { BARE_GPU_FW_NV_GPCCS_DATA,    0x5800u, (uint32_t)g_data_len, mid_gdata },
            { BARE_GPU_FW_NV_GRCTX_CSDATA,  0x5A00u, (uint32_t)g_cs_len,   mid_gcs   },
        };
        for (unsigned e = 0u; e < 5u; ++e) {
            uint8_t *ep = scattered_pak_buf + 16u + (size_t)e * 48u;
            mock_put32(ep + 0u,  sents[e].kind);
            mock_put32(ep + 4u,  sents[e].off);
            mock_put32(ep + 8u,  sents[e].sz);
            mock_put32(ep + 12u, BARE_GPU_FW_TARGET(BARE_GPU_NV_KEPLER, BARE_GPU_FW_CHIP_NV_KEPLER));
            bare_gpu_fw_sha256(sents[e].ptr, sents[e].sz, ep + 16u);
        }

        /* P237a Negative: unpinned synthetic blobs in GPUFW.PAK for NV_KEPLER MUST be rejected by manifest! */
        reset_mock_base(0x0300u, 0x10DEu, 0x1180u, false);
        g_mock.nv_fecs_ready = false;
        bare_gpu_driver_set_fw_bundle((BareSpan){(uint64_t)(uintptr_t)scattered_pak_buf, sizeof(scattered_pak_buf)});
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
            return 3870;

        /* Positive scattered-page mid-page-offset DMA test (registered directly at mid_inst/mid_data offsets)! */
        reset_mock_base(0x0300u, 0x10DEu, 0x1180u, false); /* GK104 Kepler */
        g_mock.nv_fecs_ready = false;
        g_mock.scatter_dma_active = true;
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_INST,    mid_inst,  inst_len)   ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_DATA,    mid_data,  data_len)   ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_INST,   mid_ginst, g_inst_len) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_DATA,   mid_gdata, g_data_len) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GRCTX_CSDATA, mid_gcs,   g_cs_len))
            return 38701;
        const BareGpuDriverCaps *cf1 = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!cf1 || !cf1->hw_ring_armed || !cf1->fw_verified || g_mock.spec_rejects != 0u ||
            g_mock.scatter_calls < 6u || g_mock.nv_fecs_ctx_size_reads == 0u ||
            g_mock.nv_fecs_imem_max_end < inst_len ||
            g_mock.nv_fecs_dmem_max_end < ((data_len + 255u) & ~255u))
            return 3871;
        for (size_t i = 0u; i < inst_len; ++i)
            if (g_mock.nv_fecs_imem[i] != f_inst[i]) return 3872;
        for (size_t i = 8u; i < data_len; ++i) /* [4..7] updated by gf100_gr_init_csdata hub tail */
            if (g_mock.nv_fecs_dmem[i] != f_data[i]) return 3873;
        if (mock_get32(g_mock.nv_fecs_dmem + 4u) != (uint32_t)data_len + 8u ||
            mock_get32(g_mock.nv_gpccs_dmem + 12u) != (uint32_t)g_data_len + 32u ||
            memcmp(g_mock.nv_gpccs_imem, g_inst, g_inst_len) != 0)
            return 3874;
        bare_gpu_driver_teardown();
        if (g_live_allocs != 0) return 3875;

        /* Test 98a-2: Unaligned (+37 B) staged path under scattered non-contiguous pages on GM107 (1380)! */
        reset_mock(0x0300u, 0x10DEu, 0x1380u);
        g_mock.nv_fecs_ready = false;
        g_mock.scatter_dma_active = true;
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_DATA, f_data, data_len) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_INST, f_inst, inst_len) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_DATA, g_data, g_data_len) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_INST, g_inst, g_inst_len) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GRCTX_CSDATA, g_cs, g_cs_len))
            return 3876;
        const BareGpuDriverCaps *cf_un = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!cf_un || !cf_un->hw_ring_armed || !cf_un->fw_verified || g_mock.spec_rejects != 0u ||
            memcmp(g_mock.nv_fecs_imem, f_inst, inst_len) != 0 ||
            memcmp(g_mock.nv_gpccs_imem, g_inst, g_inst_len) != 0 ||
            mock_get32(g_mock.nv_fecs_dmem + 4u) != (uint32_t)data_len + 8u)
            return 3877;
        bare_gpu_driver_teardown();
        if (g_live_allocs != 0) return 3878;

        /* Test 98a-3: Negative â€” refused 2nd page translation, >40-bit addr, missing GPCCS/CSDATA, bit0-only, 0 ctx_size! */
        reset_mock_base(0x0300u, 0x10DEu, 0x1180u, false);
        g_mock.nv_fecs_ready = false;
        g_mock.scatter_dma_active = true;
        g_mock.scatter_fail_on_call = 2u; /* Refuse 2nd page translation! */
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_INST,    mid_inst,  inst_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_DATA,    mid_data,  data_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_INST,   mid_ginst, g_inst_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_DATA,   mid_gdata, g_data_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GRCTX_CSDATA, mid_gcs,   g_cs_len);
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed ||
            g_mock.nv_fecs_startcpu_count != 0u || g_live_allocs != 0)
            return 3879;

        reset_mock(0x0300u, 0x10DEu, 0x1180u);
        g_mock.nv_fecs_ready = false;
        g_mock.scatter_dma_active = true;
        g_mock.scatter_force_high = 0x0000020000000000ull; /* Above 40-bit NV V1 MMU limit! */
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_DATA, f_data, data_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_INST, f_inst, inst_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_DATA, g_data, g_data_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_INST, g_inst, g_inst_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GRCTX_CSDATA, g_cs, g_cs_len);
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed ||
            g_mock.nv_fecs_startcpu_count != 0u || g_live_allocs != 0)
            return 3880;

        /* P230d Negative 1: Missing GPCCS/CSDATA MUST fail closed before STARTCPU! */
        reset_mock_base(0x0300u, 0x10DEu, 0x1180u, false);
        g_mock.nv_fecs_ready = false;
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_DATA, f_data, data_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_INST, f_inst, inst_len);
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_mock.nv_fecs_startcpu_count != 0u)
            return 3868;
        /* P230d Negative 2: 0x409804 == 0 context size MUST fail closed! */
        reset_mock_base(0x0300u, 0x10DEu, 0x1180u, false);
        g_mock.nv_fecs_ready = false;
        g_mock.nv_fecs_zero_ctx_size = true;
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_INST,    mid_inst,  inst_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_DATA,    mid_data,  data_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_INST,   mid_ginst, g_inst_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_DATA,   mid_gdata, g_data_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GRCTX_CSDATA, mid_gcs,   g_cs_len);
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_mock.nv_fecs_ctx_size_reads == 0u)
            return 3869;

        /* 98b. NVIDIA FECS under active IOMMU (g_iova_active=true): positive + timeout unmap leak check! */
        static const BareGpuDmaOps fecs_iova_ops = {
            mock_translate_dma, mock_iommu_active, &g_mock,
            mock_iova_map_dma, mock_iova_unmap_dma, 0x000000FFFFFFFFFFull, true
        };
        reset_mock(0x0300u, 0x10DEu, 0x1180u);
        g_mock.nv_fecs_ready = false;
        g_mock.iommu_active = true;
        iova_reset(0x50000000ull, -1);
        bare_gpu_driver_set_dma_ops(&fecs_iova_ops);
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_DATA, f_data, data_len) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_INST, f_inst, inst_len) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_DATA, g_data, g_data_len) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_INST, g_inst, g_inst_len) ||
            !bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GRCTX_CSDATA, g_cs, g_cs_len))
            return 3881;
        const BareGpuDriverCaps *cf2 = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!cf2 || !cf2->hw_ring_armed || !cf2->fw_verified || g_mock.spec_rejects != 0u ||
            memcmp(g_mock.nv_fecs_imem, f_inst, inst_len) != 0)
            return 3882;
        bare_gpu_driver_teardown();
        g_iova_active = false;
        if (g_iova_live != 0u || g_live_allocs != 0) return 3883;

        /* Negative IOMMU timeout: nv_fecs_dma_hang=true MUST fail closed AND unmap EVERY IOVA (0 leaks)! */
        reset_mock(0x0300u, 0x10DEu, 0x1180u);
        g_mock.nv_fecs_ready = false;
        g_mock.nv_fecs_dma_hang = true;
        g_mock.iommu_active = true;
        iova_reset(0x50000000ull, -1);
        bare_gpu_driver_set_dma_ops(&fecs_iova_ops);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_DATA, f_data, data_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_INST, f_inst, inst_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_DATA, g_data, g_data_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GPCCS_INST, g_inst, g_inst_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_GRCTX_CSDATA, g_cs, g_cs_len);
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) return 3884;
        g_iova_active = false;
        if (g_iova_live != 0u || g_live_allocs != 0) return 3885;

        /* 98c. Signed LS Maxwell2/Pascal/Volta (GM200..GV100) cold boot MUST FAIL CLOSED when ACR/GPCCS blobs are missing! */
        static const uint16_t signed_ls_devs[7] = { 0x13C2u, 0x1401u, 0x1B80u, 0x1C03u, 0x1C82u, 0x1D01u, 0x1D81u };
        for (unsigned k = 0u; k < 7u; ++k) {
            reset_mock_base(0x0300u, 0x10DEu, signed_ls_devs[k], false);
            g_mock.nv_fecs_ready = false;
            (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_BL,   f_bl,   bl_len);
            (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_SIG,  f_sig,  sig_len);
            (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_DATA, f_data, data_len);
            (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_INST, f_inst, inst_len);
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed ||
                g_mock.nv_fecs_startcpu_count != 0u || g_mock.nv_fecs_imem_blocks != 0u || g_live_allocs != 0)
                return 3886;
        }
        /* Negative: Kepler boot failure (nv_fecs_fail_boot=true, MB0 stays 0) MUST fail closed! */
        reset_mock(0x0300u, 0x10DEu, 0x1180u);
        g_mock.nv_fecs_ready = false;
        g_mock.nv_fecs_fail_boot = true;
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_DATA, f_data, data_len);
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_NV_FECS_INST, f_inst, inst_len);
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_live_allocs != 0)
            return 3886;

        /* 98d. Intel GuC: RSA-2048 (TGL 9a49) & RSA-3072 (DG2 56a0, LNL 6420, PTL b080) exact GGTT+RSA+status! */
        static uint8_t guc2048[128u + 4096u + 256u];
        static uint8_t guc3072[128u + 8192u + 384u];
        zero_mem(guc2048, sizeof(guc2048));
        zero_mem(guc3072, sizeof(guc3072));
        for (size_t i = 128u; i < sizeof(guc2048); ++i) guc2048[i] = (uint8_t)((i * 13u + 0x5Au) & 0xFFu);
        for (size_t i = 128u; i < sizeof(guc3072); ++i) guc3072[i] = (uint8_t)((i * 17u + 0xA5u) & 0xFFu);
        mock_put32(guc2048 + 0x00u, 6u); mock_put32(guc2048 + 0x04u, 0xA1u);
        mock_put32(guc2048 + 0x08u, 0x00010000u); mock_put32(guc2048 + 0x10u, 0x8086u);
        mock_put32(guc2048 + 0x18u, (uint32_t)(sizeof(guc2048) / 4u) + 64u + 1u);
        mock_put32(guc2048 + 0x1Cu, 64u); mock_put32(guc2048 + 0x20u, 64u); mock_put32(guc2048 + 0x24u, 1u);
        mock_put32(guc3072 + 0x00u, 6u); mock_put32(guc3072 + 0x04u, 0xE1u);
        mock_put32(guc3072 + 0x08u, 0x00010000u); mock_put32(guc3072 + 0x10u, 0x8086u);
        mock_put32(guc3072 + 0x18u, (uint32_t)(sizeof(guc3072) / 4u) + 96u + 1u);
        mock_put32(guc3072 + 0x1Cu, 96u); mock_put32(guc3072 + 0x20u, 96u); mock_put32(guc3072 + 0x24u, 1u);

        /* Compute expected FNV-1a hashes of [CSS+uCode] and [RSA] independently */
        uint32_t h2048_fw = 2166136261u, h2048_rsa = 2166136261u;
        for (size_t i = 0u; i < 128u + 4096u; ++i) { h2048_fw ^= guc2048[i]; h2048_fw *= 16777619u; }
        for (size_t i = 128u + 4096u; i < sizeof(guc2048); ++i) { h2048_rsa ^= guc2048[i]; h2048_rsa *= 16777619u; }
        uint32_t h3072_fw = 2166136261u, h3072_rsa = 2166136261u;
        for (size_t i = 0u; i < 128u + 8192u; ++i) { h3072_fw ^= guc3072[i]; h3072_fw *= 16777619u; }
        for (size_t i = 128u + 8192u; i < sizeof(guc3072); ++i) { h3072_rsa ^= guc3072[i]; h3072_rsa *= 16777619u; }

        /* Positive RSA-2048 (TGL 9a49) */
        reset_mock(0x0300u, 0x8086u, 0x9A49u);
        g_mock.intel_guc_ready = false;
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_INTEL_GUC, guc2048, sizeof(guc2048))) return 3887;
        const BareGpuDriverCaps *cg1 = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!cg1 || !cg1->hw_ring_armed || !cg1->fw_verified || g_mock.spec_rejects != 0u ||
            g_mock.intel_guc_xfer_bytes != 128u + 4096u || g_mock.intel_guc_xfer_fnv != h2048_fw ||
            g_mock.intel_guc_rsa_fnv != h2048_rsa || g_mock.intel_guc_rsa_writes != 64u ||
            !g_mock.intel_guc_dma_disable_seen || (g_intel_ggtt64[24640u] & 1ull) != 0ull)
            return 3888;
        bare_gpu_driver_teardown();

        /* Positive RSA-3072 under active IOMMU (DG2 56a0, LNL 6420, PTL b080) */
        static const uint16_t guc3072_devs[3] = { 0x56A0u, 0x6420u, 0xB080u };
        for (unsigned k = 0u; k < 3u; ++k) {
            reset_mock(0x0300u, 0x8086u, guc3072_devs[k]);
            g_mock.intel_guc_ready = false;
            g_mock.iommu_active = true;
            iova_reset(0x60000000ull, -1);
            bare_gpu_driver_set_dma_ops(&fecs_iova_ops);
            if (!bare_gpu_driver_register_fw(BARE_GPU_FW_INTEL_GUC, guc3072, sizeof(guc3072))) return 3890 + (int)k;
            const BareGpuDriverCaps *cg2 = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!cg2 || !cg2->hw_ring_armed || !cg2->fw_verified || g_mock.spec_rejects != 0u ||
                g_mock.intel_guc_xfer_bytes != 128u + 8192u || g_mock.intel_guc_xfer_fnv != h3072_fw ||
                g_mock.intel_guc_rsa_fnv != h3072_rsa || g_mock.intel_guc_rsa_writes != 1u ||
                !g_mock.intel_guc_dma_disable_seen || (g_intel_ggtt64[24640u] & 1ull) != 0ull)
                return 3893 + (int)k;
            bare_gpu_driver_teardown();
            g_iova_active = false;
            if (g_iova_live != 0u || g_live_allocs != 0) return 3896 + (int)k;
        }

        /* 98e. Negative Intel GuC status & DMA failures:
         *   0x400001E0 (AUTH_BAD, uKernel=1), 0x8000F0A0 (BootROM RSA_FAILED=0x50),
         *   0x8000F0ED (MIA_IN_RESET=1), 0x000001E0 (old wrong bitfield), and DMA_CTRL hang! */
        static const uint32_t bad_guc_st[4] = { 0x400001E0u, 0x8000F0A0u, 0x8000F0EDu, 0x000001E0u };
        for (unsigned k = 0u; k < 4u; ++k) {
            reset_mock(0x0300u, 0x8086u, 0x56A0u);
            g_mock.intel_guc_ready = false;
            g_mock.intel_guc_status_override = bad_guc_st[k];
            (void)bare_gpu_driver_register_fw(BARE_GPU_FW_INTEL_GUC, guc3072, sizeof(guc3072));
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_live_allocs != 0)
                return 3900 + (int)k;
        }
        reset_mock(0x0300u, 0x8086u, 0x56A0u);
        g_mock.intel_guc_ready = false;
        g_mock.intel_guc_dma_hang = true;
        (void)bare_gpu_driver_register_fw(BARE_GPU_FW_INTEL_GUC, guc3072, sizeof(guc3072));
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed ||
            (g_intel_ggtt64[24640u] & 1ull) != 0ull || g_live_allocs != 0)
            return 3905;
    }

    /* 99. P231: Real Linux v6.14 Intel Xe GuC HXG / CTB / ADS / LRC / SCHED_CONTEXT protocol (pos + neg + backpressure)! */
    {
        static const uint16_t xe_devs[4] = { 0x9A49u, 0x56A0u, 0x6420u, 0xB080u };
        for (unsigned k = 0u; k < 4u; ++k) {
            /* 99a. Positive with BUSY (0xB0000000) x 3 -> RESPONSE_SUCCESS + full SELF_CFG/CONTROL_CTB/REGISTER_CONTEXT/SCHED_CONTEXT! */
            reset_mock(0x0300u, 0x8086u, xe_devs[k]);
            g_mock.intel_guc_mmio_busy_polls = 3u;
            WgpuBackend be;
            if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be)) return 3910 + (int)k;
            if (!g_mock.intel_guc_ctb_enabled || g_mock.intel_guc_self_cfg_mask != 0x3Fu ||
                !g_mock.intel_guc_ctx_registered || !g_mock.intel_guc_ctx_enabled ||
                g_mock.spec_rejects != 0u)
                return 3914 + (int)k;
            /* Submit a real 3D triangle -> MUST emit CT+HOST FAST_REQUEST SCHED_CONTEXT (0x1000) with ctx_id=1! */
            WgpuTriangleCommand t; zero_mem(&t, sizeof(t));
            t.color_offset = 0x200000u; t.color_pitch = 64u; t.width = 16u; t.height = 16u; t.pixel_bytes = 4u;
            t.color = 0xFF112233u;
            t.vertices[0].x = 0u; t.vertices[0].y = 0u;
            t.vertices[1].x = 240u; t.vertices[1].y = 0u;
            t.vertices[2].x = 0u; t.vertices[2].y = 240u;
            be.triangle(be.opaque, &t);
            if (g_mock.intel_guc_sched_submits == 0u || g_mock.spec_rejects != 0u)
                return 3918 + (int)k;
            /* Teardown MUST deregister context (0x4503) & disable CTB (0x4509, 0)! */
            bare_gpu_driver_teardown();
            if (g_mock.intel_guc_dereg_count == 0u || g_mock.intel_guc_ctb_enabled || g_mock.spec_rejects != 0u)
                return 3922 + (int)k;

            /* 99b. Negative: HOST FAST_REQUEST (0x20000000) MUST NEVER be accepted as GuC response! */
            reset_mock(0x0300u, 0x8086u, xe_devs[k]);
            g_mock.intel_guc_mmio_force_reply = 0x20000000u;
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 3926 + (int)k;

            /* 99c. Negative: GUC RESPONSE_FAILURE (0xE0000000) MUST be rejected! */
            reset_mock(0x0300u, 0x8086u, xe_devs[k]);
            g_mock.intel_guc_mmio_force_reply = 0xE0000000u;
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 3930 + (int)k;
        }
        /* 99d. Negative: G2H MODE_DONE failures (1=drop, 2=wrong_ctx, 3=truncated, 4=fake_resp, 5=disabled(0), 6=bad_state(2), 7=missing_state(ndw=2)) + wrap positive (8)! */
        for (uint32_t mm = 1u; mm <= 7u; ++mm) {
            reset_mock(0x0300u, 0x8086u, 0x56A0u);
            g_mock.intel_guc_mode_done_mode = mm;
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_mock.intel_guc_ctb_enabled)
                return 3930 + (int)mm;
        }
        reset_mock(0x0300u, 0x8086u, 0x56A0u);
        g_mock.intel_guc_mode_done_mode = 8u; /* Wrapped G2H MODE_DONE across ring end (1022..1) MUST succeed! */
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_mock.spec_rejects != 0u)
            return 3938;
        bare_gpu_driver_teardown();
        /* 99d2. Positive ADS lifetime check: cold boot maps all 4 ADS pages & keeps them mapped across runtime! */
        reset_mock(0x0300u, 0x8086u, 0x6420u);
        g_mock.intel_guc_ready = false;
        static uint8_t guc_ads_test[128u + 4096u + 384u];
        zero_mem(guc_ads_test, sizeof(guc_ads_test));
        mock_put32(guc_ads_test + 0x00u, 6u); mock_put32(guc_ads_test + 0x04u, 0xE1u);
        mock_put32(guc_ads_test + 0x08u, 0x00010000u); mock_put32(guc_ads_test + 0x10u, 0x8086u);
        mock_put32(guc_ads_test + 0x18u, (uint32_t)(sizeof(guc_ads_test) / 4u) + 96u + 1u);
        mock_put32(guc_ads_test + 0x1Cu, 96u); mock_put32(guc_ads_test + 0x20u, 96u); mock_put32(guc_ads_test + 0x24u, 1u);
        if (!bare_gpu_driver_register_fw(BARE_GPU_FW_INTEL_GUC, guc_ads_test, sizeof(guc_ads_test))) return 3942;
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || !g_mock.intel_guc_ads_verified ||
            (g_mock.intel_guc_scratch[5] & 1u) != 0u)
            return 3943;
        for (uint32_t ap = 0u; ap < 4u; ++ap) {
            if (!hw_mmu_walk((uint64_t)g_mock.intel_guc_ads_gva + (uint64_t)ap * 4096ull))
                return 3944;
        }
        bare_gpu_driver_teardown();
        /* 99e. Negative: CTB backpressure (stalled H2G head & non-zero CTB status) -> fail closed! */
        reset_mock(0x0300u, 0x8086u, 0x56A0u);
        g_mock.intel_guc_ctb_stall = true;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
            return 3938;
        /* Backpressure during active submission: fill CTB while head is stalled -> must reject cleanly! */
        reset_mock(0x0300u, 0x8086u, 0x56A0u);
        WgpuBackend be_bp;
        if (!wgpu_platform_backend(1u, g_lfb, sizeof(g_lfb), &be_bp)) return 3939;
        uint32_t *h2g_d = (uint32_t *)hw_mmu_walk(g_mock.intel_guc_h2g_desc_gva);
        if (!h2g_d) return 3940;
        h2g_d[2] = 1u; /* GUC_CTB_STATUS_OVERFLOW -> MUST refuse further submits! */
        WgpuTriangleCommand tb; zero_mem(&tb, sizeof(tb));
        tb.color_offset = 0x200000u; tb.color_pitch = 64u; tb.width = 16u; tb.height = 16u; tb.pixel_bytes = 4u;
        tb.color = 0xFF00FF00u;
        tb.vertices[0].x = 0u; tb.vertices[0].y = 0u;
        tb.vertices[1].x = 240u; tb.vertices[1].y = 0u;
        tb.vertices[2].x = 0u; tb.vertices[2].y = 240u;
        const uint32_t before_bp = g_mock.intel_guc_sched_submits;
        be_bp.triangle(be_bp.opaque, &tb);
        if (g_mock.intel_guc_sched_submits != before_bp) return 3941;
        h2g_d[2] = 0u;
        bare_gpu_driver_teardown();
    }

    /* 100. P230c: Genuine HS ACR/LS WPR authentication (GM200..GV100) + strict warm-mailbox ownership gate! */
    {
        /* 100a. Positive HS ACR/LS cold boot + S3 suspend/resume across ALL 9 signed chips (v0 PMU & v1 SEC2)! */
        static const uint16_t acr_devs[9] = {
            0x13C2u, 0x1401u, 0x15C2u, /* ACR v0 on PMU (0x10A000): GM200, GM206, GP100 */
            0x1B00u, 0x1B80u, 0x1C03u, 0x1C82u, 0x1D01u, 0x1D81u /* ACR v1 on SEC2 (0x084000): GP102..GV100 */
        };
        for (unsigned k = 0u; k < 9u; ++k) {
            const bool is_v1 = (k >= 3u);
            reset_mock(0x0300u, 0x10DEu, acr_devs[k]);
            const BareGpuDriverCaps *ca = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            /* This synthetic ACR fixture has no GP107 graphics tables.
             * The full package is exercised separately by the cold probe. */
            if (acr_devs[k] == 0x1C82u) {
                if (!ca || ca->hw_ring_armed || !ca->uses_cpu_fallback ||
                    g_mock.nv_acr_boot_count || g_mock.nv_acr_authenticated ||
                    g_mock.nv_wpr1_start || g_mock.mmio_writes)
                    return 19901;
                bare_gpu_driver_teardown();
                if (g_live_allocs) return 19902;
                continue;
            }
            if (!ca || !ca->hw_ring_armed || !ca->fw_verified || !g_mock.nv_acr_authenticated ||
                g_mock.nv_acr_boot_count != 1u || g_mock.nv_wpr1_start == 0ull || g_mock.nv_vram_wpr_base == 0ull ||
                !g_mock.nv_fecs_watchdog_set || g_mock.nv_fecs_method_mask != 7u ||
                (is_v1 && (g_mock.nv_sec2_bootstrapped_mask & 0xCu) != 0xCu) ||
                g_mock.spec_rejects != 0u)
                return 3950 + (int)k;
            /* S3 suspend MUST run HS ACR unload (unlocking WPR1 via PMU!) & S3 resume MUST re-authenticate! */
            if (!bare_gpu_driver_s3_suspend() || g_mock.nv_acr_authenticated ||
                g_mock.nv_wpr1_start != 0ull || g_mock.nv_acr_unload_count != 1u ||
                (is_v1 && !g_mock.nv_sec2_unloaded))
                return 3960 + (int)k;
            if (!bare_gpu_driver_s3_resume() || !g_mock.nv_acr_authenticated || g_mock.nv_acr_boot_count != 2u ||
                g_mock.spec_rejects != 0u)
                return 3970 + (int)k;
            bare_gpu_driver_teardown();
            if (g_mock.nv_acr_authenticated || g_mock.nv_acr_unload_count != 2u || g_live_allocs != 0)
                return 3980 + (int)k;
        }
        /* 100b. Negative HS ACR auth, WPR bounds (short/long), SEC2 RTOS, & FECS ext discovery (0x10/0x16/0x25)! */
        reset_mock(0x0300u, 0x10DEu, 0x13C2u); g_mock.nv_acr_fail_mbox = true;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_live_allocs != 0) return 3990;
        reset_mock(0x0300u, 0x10DEu, 0x1B80u); g_mock.nv_acr_fail_mbox = true;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_live_allocs != 0) return 3991;
        reset_mock(0x0300u, 0x10DEu, 0x1B80u); g_mock.nv_acr_no_wpr_lock = true;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_live_allocs != 0) return 3992;
        reset_mock(0x0300u, 0x10DEu, 0x1D81u); g_mock.nv_acr_hang = true;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_live_allocs != 0) return 3993;
        /* Short WPR (fault=1) & Long WPR (fault=2) MUST both be rejected! */
        for (uint32_t wf = 1u; wf <= 2u; ++wf) {
            reset_mock(0x0300u, 0x10DEu, 0x1B80u); g_mock.nv_acr_wpr_fault = wf;
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_live_allocs != 0) return 4000 + (int)wf;
        }
        /* SEC2 RTOS bootstrap error & dropped reply MUST fail closed and unload ACR! */
        reset_mock(0x0300u, 0x10DEu, 0x1B80u); g_mock.nv_sec2_fail_bootstrap = true;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_mock.nv_acr_authenticated || g_live_allocs != 0)
            return 4003;
        reset_mock(0x0300u, 0x10DEu, 0x1D81u); g_mock.nv_sec2_drop_reply = true;
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || !bare_gpu_driver_caps()->quarantined ||
            !g_mock.nv_acr_authenticated || !g_mock.nv_sec2_rtos_running)
            return 4004;
        g_mock.nv_sec2_drop_reply = false;
        bare_gpu_driver_teardown();
        if (g_mock.nv_acr_authenticated || g_mock.nv_sec2_rtos_running || g_live_allocs != 0)
            return 4004;
        /* External FECS method failures: timeout on 0x10 (1), 0x16 (2), 0x25 (3), or 0xFFFFFFFF (4) -> fail closed! */
        for (uint32_t ef = 1u; ef <= 4u; ++ef) {
            reset_mock(0x0300u, 0x10DEu, 0x13C2u); g_mock.nv_fecs_ext_fault = ef;
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_mock.nv_acr_authenticated || g_live_allocs != 0)
                return 4005 + (int)ef;
        }
        /* 100c. Negative: Stale/foreign 0x409800=1 without valid WPR1/ctx_size MUST NEVER arm on Kepler..Volta! */
        static const uint16_t warm_devs[4] = { 0x0FC0u, 0x1340u, 0x13C2u, 0x1D81u };
        for (unsigned k = 0u; k < 4u; ++k) {
            reset_mock_base(0x0300u, 0x10DEu, warm_devs[k], false);
            g_mock.nv_fecs_bit0_only = true;
            g_mock.nv_fecs_zero_ctx_size = true;
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_live_allocs != 0)
                return 3995 + (int)k;
        }
    }

    /* 101. P230c: Atomic GPUFW.PAK bundle registration & duplicate-(kind,target) rejection! */
    {
        /* Build a minimal valid 2-entry GPUFW.PAK (FECS_SIG + GPCCS_SIG for GM200) and test:
         *  (a) Duplicate (kind, target) key -> bare_gpu_fw_load_bundle_for_chip returns 0 (rejected!)
         *  (b) Late callback rejection on entry 2 (invalid CSDT kind=19 with valid SHA-256!) -> clears partial entry 1! */
        static uint8_t mini_pak[4096];
        zero_mem(mini_pak, sizeof(mini_pak));
        const uint32_t gm200_tgt = BARE_GPU_FW_TARGET(BARE_GPU_NV_MAXWELL, BARE_GPU_FW_CHIP_NV_GM200);
        uint8_t sig_blob[76];
        zero_mem(sig_blob, sizeof(sig_blob));
        sig_blob[0] = 0x55u; mock_put32(sig_blob + 64u, 1u); mock_put32(sig_blob + 72u, 2u);
        uint8_t sha[32];
        bare_gpu_fw_sha256(sig_blob, sizeof(sig_blob), sha);
        const uint32_t data_off = 16u + 2u * 48u;
        const uint32_t total_sz = data_off + (uint32_t)sizeof(sig_blob);
        mock_put32(mini_pak + 0u,  BARE_GPU_FW_BUNDLE_MAGIC);
        mock_put32(mini_pak + 4u,  BARE_GPU_FW_BUNDLE_VERSION);
        mock_put32(mini_pak + 8u,  total_sz);
        mock_put32(mini_pak + 12u, 2u);
        for (unsigned e = 0u; e < 2u; ++e) {
            uint8_t *ep = mini_pak + 16u + e * 48u;
            mock_put32(ep + 0u,  BARE_GPU_FW_NV_FECS_SIG);
            mock_put32(ep + 4u,  data_off);
            mock_put32(ep + 8u,  (uint32_t)sizeof(sig_blob));
            mock_put32(ep + 12u, gm200_tgt);
            for (unsigned b = 0u; b < 32u; ++b) ep[16u + b] = sha[b];
        }
        for (unsigned b = 0u; b < sizeof(sig_blob); ++b) mini_pak[data_off + b] = sig_blob[b];
        /* (a) Duplicate (kind=FECS_SIG, target=GM200) MUST return 0! */
        if (bare_gpu_fw_load_bundle_for_chip(mini_pak, total_sz, BARE_GPU_NV_MAXWELL, BARE_GPU_FW_CHIP_NV_GM200,
                                             bare_gpu_driver_register_fw) != 0u)
            return 4010;
        /* (b) Distinct kind=19 (CSDT) with valid SHA-256 but invalid CSDT payload -> callback fails -> returns 0! */
        mock_put32(mini_pak + 16u + 48u + 0u, BARE_GPU_FW_NV_GRCTX_CSDATA);
        if (bare_gpu_fw_load_bundle_for_chip(mini_pak, total_sz, BARE_GPU_NV_MAXWELL, BARE_GPU_FW_CHIP_NV_GM200,
                                             bare_gpu_driver_register_fw) != 0u)
            return 4011;
        /* (c) P237a: Unpinned synthetic blobs tagged for GM200 MUST be rejected by manifest (return 0);
         *     with wildcard target=0 (no pinned chip), valid distinct kinds (FECS_SIG + GPCCS_SIG) -> returns 2! */
        mock_put32(mini_pak + 16u + 48u + 0u, BARE_GPU_FW_NV_GPCCS_SIG);
        if (bare_gpu_fw_load_bundle_for_chip(mini_pak, total_sz, BARE_GPU_NV_MAXWELL, BARE_GPU_FW_CHIP_NV_GM200,
                                             bare_gpu_driver_register_fw) != 0u)
            return 4012;
        mock_put32(mini_pak + 16u + 0u  + 12u, 0u);
        mock_put32(mini_pak + 16u + 48u + 12u, 0u);
        if (bare_gpu_fw_load_bundle(mini_pak, total_sz, bare_gpu_driver_register_fw) != 2u)
            return 40121;
        /* (c2) Negative target metadata bounds (out-of-range arch / chip / chip-without-arch) MUST fail closed! */
        mock_put32(mini_pak + 16u + 0u + 12u, BARE_GPU_FW_TARGET(BARE_GPU_ARCH_COUNT, 0u));
        if (bare_gpu_fw_load_bundle(mini_pak, total_sz, bare_gpu_driver_register_fw) != 0u)
            return 40122;
        mock_put32(mini_pak + 16u + 0u + 12u, BARE_GPU_FW_TARGET(BARE_GPU_NV_MAXWELL, BARE_GPU_FW_CHIP_COUNT));
        if (bare_gpu_fw_load_bundle(mini_pak, total_sz, bare_gpu_driver_register_fw) != 0u)
            return 40123;
        mock_put32(mini_pak + 16u + 0u + 12u, BARE_GPU_FW_TARGET(0u, BARE_GPU_FW_CHIP_NV_GM200));
        if (bare_gpu_fw_load_bundle(mini_pak, total_sz, bare_gpu_driver_register_fw) != 0u)
            return 40124;
        mock_put32(mini_pak + 16u + 0u + 12u, 0u);
        /* (d) Profiles that do NOT require FW (e.g. Intel Gen 8) MUST NOT be blocked by a bundle with 0 matches! */
        reset_mock_base(0x0300u, 0x8086u, 0x1616u, false);
        bare_gpu_driver_set_fw_bundle((BareSpan){ (uint64_t)(uintptr_t)mini_pak, total_sz });
        if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
            return 4013;
        bare_gpu_driver_teardown();
    }

    /* 102. P232: Genuine cold-boot microcode & S3 suspend/resume for NVIDIA Fermi (GF100..GF119) & AMD TeraScale 1-3! */
    {
        /* (a) Missing firmware on cold boot MUST fail closed without arming HW or claiming fw_verified! */
        static const struct { uint16_t v, d; } legacy_ids[] = {
            {0x10DEu, 0x06C0u}, /* GF100 */
            {0x10DEu, 0x1200u}, /* GF114 (GF104) */
            {0x10DEu, 0x1140u}, /* GF117 */
            {0x1002u, 0x9440u}, /* RV770 */
            {0x1002u, 0x6898u}, /* Cypress */
            {0x1002u, 0x6720u}, /* Barts */
            {0x1002u, 0x6718u}, /* Cayman */
        };
        for (unsigned i = 0u; i < sizeof(legacy_ids) / sizeof(legacy_ids[0]); ++i) {
            reset_mock_base(0x0300u, legacy_ids[i].v, legacy_ids[i].d, false);
            g_mock.amd_cp_halted = true;
            g_mock.nv_fecs_ready = false;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->fw_verified || g_live_allocs != 0)
                return 4020 + (int)i;
            /* Foreign warm bit 0 on Fermi MUST also fail closed! */
            if (legacy_ids[i].v == 0x10DEu) {
                reset_mock_base(0x0300u, legacy_ids[i].v, legacy_ids[i].d, false);
                g_mock.nv_fecs_bit0_only = true;
                g_mock.nv_fecs_zero_ctx_size = true;
                if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_live_allocs != 0)
                    return 4030 + (int)i;
            }
        }
        /* (b) AMD TeraScale 1/2/3 genuine BE32 upload, wrong-gen size rejection, unhalt timeout & S3 cycle! */
        static const struct { uint16_t d; uint32_t pfp_dw, me_dw; bool need_rst; } ts_cases[] = {
            {0x9400u,  576u, 5376u, true},  /* R600 (ME-before-PFP, 3x ME words, ME_INIT w2=3) */
            {0x9710u,  576u, 5376u, true},  /* RS880 -> RS780 (4 ctx) */
            {0x9440u,  848u, 1360u, true},  /* RV770 (R700) */
            {0x6898u, 1120u, 1376u, false}, /* Cypress (Evergreen) */
            {0x6720u, 1120u, 1376u, false}, /* Barts (NI Evergreen-class) */
            {0x6718u, 2176u, 2176u, false}, /* Cayman (NI Cayman-class) */
        };
        for (unsigned i = 0u; i < sizeof(ts_cases) / sizeof(ts_cases[0]); ++i) {
            /* Negative: unverified warm CP_ME_CNTL==0 without FW MUST fail closed (never skip init)! */
            reset_mock_base(0x0300u, 0x1002u, ts_cases[i].d, false);
            g_mock.amd_cp_halted = false;
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 4035 + (int)i;
            reset_mock_base(0x0300u, 0x1002u, ts_cases[i].d, false);
            g_mock.amd_cp_halted = true;
            BareGpuProfile tp;
            if (!bare_gpu_classify(0x1002u, ts_cases[i].d, &tp))
                return 4040 + (int)i;
            /* Negative: wrong-generation size MUST reject! */
            const size_t wrong_pfp = (ts_cases[i].pfp_dw == 2176u) ? 3392u : 8704u;
            const size_t wrong_me  = (ts_cases[i].me_dw  == 2176u) ? 5440u : 8704u;
            (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PFP, g_def_amd_legacy_pfp, wrong_pfp);
            (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_ME,  g_def_amd_legacy_me,  wrong_me);
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 4050 + (int)i;
            /* Negative: unhalt timeout MUST reject AND leave CP halted + ring disabled! */
            reset_mock_base(0x0300u, 0x1002u, ts_cases[i].d, false);
            g_mock.amd_cp_halted = true;
            g_mock.amd_legacy_unhalt_fail = true;
            register_default_amd_legacy_fw(&tp);
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed ||
                !g_mock.amd_cp_halted || g_mock.amd_rb_cntl != 0u)
                return 4060 + (int)i;
            /* Negative: RPTR stall after ME_INITIALIZE MUST halt CP & disable ring BEFORE unmap! */
            reset_mock_base(0x0300u, 0x1002u, ts_cases[i].d, false);
            g_mock.amd_cp_halted = true;
            g_mock.amd_legacy_rptr_stall = true;
            register_default_amd_legacy_fw(&tp);
            {
                const BareGpuDriverCaps *sc = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (sc->hw_ring_armed || sc->fw_verified || !g_mock.amd_cp_halted || g_mock.amd_rb_cntl != 0u)
                    return 4066 + (int)i;
            }
            /* Positive: exact chip BE32 PFP+ME upload, verify decoded big-endian words, soft-reset, unhalt & S3! */
            reset_mock_base(0x0300u, 0x1002u, ts_cases[i].d, false);
            g_mock.amd_cp_halted = true;
            register_default_amd_legacy_fw(&tp);
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || !c->fw_verified || g_mock.amd_cp_halted ||
                g_mock.amd_legacy_pfp_dwords != ts_cases[i].pfp_dw ||
                g_mock.amd_legacy_me_dwords  != ts_cases[i].me_dw  ||
                g_mock.amd_legacy_pfp_buf[0] != 0xA1000000u ||
                g_mock.amd_legacy_pfp_buf[ts_cases[i].pfp_dw - 1u] != (0xA1000000u | (ts_cases[i].pfp_dw - 1u)) ||
                g_mock.amd_legacy_me_buf[0]  != 0xB2000000u ||
                g_mock.amd_legacy_me_buf[ts_cases[i].me_dw - 1u] != (0xB2000000u | (ts_cases[i].me_dw - 1u)) ||
                (ts_cases[i].need_rst && g_mock.amd_grbm_cp_reset_pulses == 0u) ||
                g_mock.amd_legacy_unhalt_count != 1u)
                return 4070 + (int)i;
            /* S3 suspend MUST halt CP (0x86D8 = 0x14000000) and S3 resume MUST re-upload & unhalt! */
            if (!bare_gpu_driver_s3_suspend() || !g_mock.amd_cp_halted)
                return 4080 + (int)i;
            if (!bare_gpu_driver_s3_resume() || g_mock.amd_cp_halted || g_mock.amd_legacy_unhalt_count != 2u)
                return 4090 + (int)i;
            bare_gpu_driver_teardown();
        }
        /* Negative: partial single-bit HALT (PFP only or ME only) on S3 suspend MUST fail & quarantine! */
        for (unsigned pm = 1u; pm <= 2u; ++pm) {
            reset_mock_base(0x0300u, 0x1002u, 0x6898u, false);
            g_mock.amd_cp_halted = true;
            BareGpuProfile tp;
            bare_gpu_classify(0x1002u, 0x6898u, &tp);
            register_default_amd_legacy_fw(&tp);
            if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 4088 + (int)pm;
            /* Verify subsequent 2D submit also preserves 16-DW WPTR alignment! */
            if (!bare_gpu_driver_fill(g_lfb + 4096u, 64u, 4u, 4u, 4u, 0x11223344u) ||
                (g_mock.amd_rb_wptr & 15u) != 0u)
                return 4090 + (int)pm;
            g_mock.amd_legacy_partial_halt = pm;
            if (bare_gpu_driver_s3_suspend() || !bare_gpu_driver_caps()->quarantined)
                return 4092 + (int)pm;
            g_mock.amd_legacy_partial_halt = 0u;
            bare_gpu_driver_teardown();
        }
        /* Negative: unstoppable CP MUST retain quarantine & DMA/IOMMU mappings across repeat suspend,
         * resume, teardown & probe until full ME+PFP halt is genuinely confirmed, then release cleanly! */
        reset_mock_base(0x0300u, 0x1002u, 0x9440u, false);
        g_mock.amd_cp_halted = true;
        {
            BareGpuProfile tp;
            bare_gpu_classify(0x1002u, 0x9440u, &tp);
            register_default_amd_legacy_fw(&tp);
            if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 4093;
            const uint64_t ring_gva = (uint64_t)g_mock.amd_rb_base << 8;
            if (!g_mock.amd_vm0_base || !hw_mmu_walk(ring_gva))
                return 4094;
            g_mock.amd_legacy_halt_fail = true;
            if (bare_gpu_driver_s3_suspend() || !bare_gpu_driver_caps()->quarantined ||
                !g_mock.amd_vm0_base || !hw_mmu_walk(ring_gva))
                return 4095;
            if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                return 4096;
            bare_gpu_driver_teardown();
            if (!g_mock.amd_vm0_base || !hw_mmu_walk(ring_gva) ||
                bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 4097;
            /* Once CP genuinely confirms full ME+PFP halt, teardown releases mappings & allocs cleanly! */
            g_mock.amd_legacy_halt_fail = false;
            bare_gpu_driver_teardown();
            if (!g_mock.amd_cp_halted || hw_mmu_walk(ring_gva) != NULL || g_live_allocs != 0)
                return 4098;
        }
        /* (c) NVIDIA Fermi genuine cold boot + S3 suspend/resume clears 0x409800 and re-runs ctxctl! */
        reset_mock_base(0x0300u, 0x10DEu, 0x06C0u, false);
        g_mock.nv_fecs_ready = false;
        BareGpuProfile fp;
        if (!bare_gpu_classify(0x10DEu, 0x06C0u, &fp))
            return 4100;
        register_default_nv_gr_fw(&fp);
        const BareGpuDriverCaps *fc = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!fc->hw_ring_armed || !fc->fw_verified || !g_mock.nv_fecs_ready || g_mock.nv_fecs_startcpu_count != 1u)
            return 4101;
        if (!bare_gpu_driver_s3_suspend() || g_mock.nv_fecs_ready)
            return 4102;
        if (!bare_gpu_driver_s3_resume() || !g_mock.nv_fecs_ready || g_mock.nv_fecs_startcpu_count != 2u)
            return 4103;
        bare_gpu_driver_teardown();
    }

    /* Test 103 (P233): Per-generation AMD VM / GART / GMC / GFXHUB positive & negative verification
     * across ALL 8 AMD VM register classes (R600, RV770, Evergreen, Cayman, GCN1-4, Vega/RDNA1-2, RDNA3, RDNA4). */
    {
        static const uint16_t p233_devs[12] = {
            0x9400u, /* R600 (0x1574/1594/15B4 + 1490/14B0/1470 + 5480) */
            0x9440u, /* RV770 (0x153C/155C/157C + 1490/14B0/1470 + HDP_DEBUG1 2F34) */
            0x6898u, /* Evergreen Cypress (0x153C + 1470 + 5480) */
            0x6718u, /* Cayman NI (0x153C + 2064 + 1478/147C + 5480) */
            0x6780u, /* GCN1 Tahiti (GMC v6) */
            0x67A0u, /* GCN2 Hawaii (GMC v7) */
            0x6920u, /* GCN3 Tonga (GMC v8) */
            0x67DFu, /* Polaris10 (GMC v8) */
            0x6860u, /* Vega10 (GFXHUB v1.0 / GC 9.0) */
            0x7310u, /* RDNA1 Navi10 (GFXHUB v2.0 / GC 10.1) */
            0x7448u, /* RDNA3 Navi31 (GFXHUB v3.0 / GC 11.0) */
            0x7590u, /* RDNA4 Navi48 (GFXHUB v12.0 / GC 12.0) */
        };
        /* 103a. Positive: cold boot, L1/L2/Context0/PT_BASE/START/END/FAULT_DEF/TLB-ack, 2D fill, S3 halt->disable->resume */
        for (unsigned k = 0u; k < 12u; ++k) {
            reset_mock(0x0300u, 0x1002u, p233_devs[k]);
            g_mock.amd_cp_halted = true;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || !c->fw_verified || g_mock.amd_cp_halted ||
                (g_mock.amd_vm_l2_cntl & 1u) == 0u || (g_mock.amd_vm_l1_cntl & 1u) == 0u ||
                (g_mock.amd_vm_ctx0_cntl & 1u) == 0u || g_mock.amd_vm_inv_count == 0u)
                return 4110 + (int)k;
            if (k < 8u && (!g_mock.amd_vm_hdp_flushed || g_mock.amd_vm0_base == 0u || g_mock.amd_vm_fault_def_lo == 0u))
                return 4130 + (int)k;
            if (k >= 8u && ((g_mock.amd_gcvm0_base_lo & 1u) == 0u || g_mock.amd_vm_inv_range_lo != 0xFFFFFFFFu))
                return 4140 + (int)k;
            *(uint32_t *)(g_lfb + 0x1000u) = 0x11223344u;
            if (!bare_gpu_driver_fill(g_lfb + 0x1000u, 64u, 4u, 1u, 4u, 0xAABBCCDDu) ||
                *(uint32_t *)(g_lfb + 0x1000u) != 0xAABBCCDDu)
                return 4150 + (int)k;
            if (!bare_gpu_driver_s3_suspend() || !g_mock.amd_cp_halted ||
                (g_mock.amd_vm_ctx0_cntl & 1u) != 0u || (g_mock.amd_vm_l2_cntl & 1u) != 0u ||
                (g_mock.amd_vm_l1_cntl & 1u) != 0u || g_live_allocs != 0)
                return 4160 + (int)k;
            if (!bare_gpu_driver_s3_resume() || g_mock.amd_cp_halted ||
                (g_mock.amd_vm_ctx0_cntl & 1u) == 0u || (g_mock.amd_vm_l2_cntl & 1u) == 0u)
                return 4180 + (int)k;
            bare_gpu_driver_teardown();
        }
        /* 103b. Negative: TLB flush timeout MUST fail closed & disable VM Context0 across all 8 VM classes! */
        static const uint16_t hang_devs[8] = { 0x9400u, 0x9440u, 0x6898u, 0x6718u, 0x67DFu, 0x6860u, 0x7448u, 0x7590u };
        for (unsigned k = 0u; k < 8u; ++k) {
            reset_mock(0x0300u, 0x1002u, hang_devs[k]);
            g_mock.amd_cp_halted = true;
            g_mock.amd_tlb_flush_hang = true;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || (g_mock.amd_vm_ctx0_cntl & 1u) != 0u || g_live_allocs != 0)
                return 4200 + (int)k;
            bare_gpu_driver_teardown();
        }
        /* 103c. Negative: R600/RV770/Evergreen TLB flush response==2 (HW error) MUST fail closed & disable VM! */
        for (unsigned k = 0u; k < 3u; ++k) {
            reset_mock(0x0300u, 0x1002u, hang_devs[k]);
            g_mock.amd_cp_halted = true;
            g_mock.amd_tlb_flush_err2 = true;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || (g_mock.amd_vm_ctx0_cntl & 1u) != 0u)
                return 4210 + (int)k;
            bare_gpu_driver_teardown();
        }
        /* 103d. Negative: Late-mapping TLB flush timeout during headless late-bind & resident slot MUST fail closed! */
        for (unsigned k = 0u; k < 3u; ++k) {
            static const uint16_t late_devs[3] = { 0x9400u, 0x67DFu, 0x7448u };
            reset_mock(0x0300u, 0x1002u, late_devs[k]);
            g_mock.amd_cp_halted = true;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(NULL, 0u);
            if (!c->hw_ring_armed || c->fb_mapped_bytes != 0u)
                return 4220 + (int)k;
            g_mock.amd_tlb_flush_hang = true;
            c = bare_gpu_driver_probe(g_lfb, 65536u);
            if (c->fb_mapped_bytes != 0u || hw_mmu_walk(0ull) != NULL)
                return 4225 + (int)k;
            g_mock.amd_tlb_flush_hang = false;
            c = bare_gpu_driver_probe(g_lfb, 65536u);
            if (c->fb_mapped_bytes != 65536u)
                return 4230 + (int)k;
            const WgpuColorWindow rw = { .color_offset = 0u, .color_pitch = 64u, .x = 0u, .y = 0u, .width = 16u, .height = 16u };
            g_mock.amd_tlb_flush_hang = true;
            if (bare_gpu_driver_resident_begin(g_lfb, &rw))
                return 4235 + (int)k;
            g_mock.amd_tlb_flush_hang = false;
            bare_gpu_driver_teardown();
        }
        /* 103e. Negative: Unverified CP halt on GCN/Polaris/Vega/RDNA3 suspend MUST quarantine & keep VM enabled! */
        static const uint16_t halt_devs[4] = { 0x67DFu, 0x6860u, 0x7448u, 0x7590u };
        for (unsigned k = 0u; k < 4u; ++k) {
            reset_mock(0x0300u, 0x1002u, halt_devs[k]);
            g_mock.amd_cp_halted = true;
            if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 4240 + (int)k;
            const uint64_t ring_gva = (uint64_t)g_mock.amd_rb_base << 8;
            g_mock.amd_legacy_halt_fail = true;
            if (bare_gpu_driver_s3_suspend() || !bare_gpu_driver_caps()->quarantined ||
                (g_mock.amd_vm_ctx0_cntl & 1u) == 0u || !hw_mmu_walk(ring_gva))
                return 4245 + (int)k;
            if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                return 4250 + (int)k;
            g_mock.amd_legacy_halt_fail = false;
            bare_gpu_driver_teardown();
            if (!g_mock.amd_cp_halted || (g_mock.amd_vm_ctx0_cntl & 1u) != 0u || hw_mmu_walk(ring_gva) != NULL)
                return 4255 + (int)k;
        }
        /* 103f. Negative: >40-bit DMA address on R600..Polaris MUST fail closed (never truncate 32-bit PT_BASE)! */
        reset_mock(0x0300u, 0x1002u, 0x9400u);
        g_mock.amd_cp_halted = true;
        g_mock.dma_bias = (1ull << 40);
        if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) {
            g_mock.dma_bias = 0ull;
            return 4260;
        }
        g_mock.dma_bias = 0ull;
        bare_gpu_driver_teardown();
    }

    /* 104. P233a: AMD warm & partial-halt CP ownership + halt-before-VM/RB + missing-FW rejection */
    {
        static const uint16_t warm_devs[6] = { 0x6780u, 0x6920u, 0x6860u, 0x7310u, 0x7448u, 0x7590u };
        for (unsigned k = 0u; k < 6u; ++k) {
            /* 104a. Warm CP (CP_ME_CNTL=0) WITH valid FW -> must halt CP, load FW, arm with fw_verified! */
            reset_mock(0x0300u, 0x1002u, warm_devs[k]);
            g_mock.amd_cp_halted = false;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || !c->fw_verified || g_mock.amd_cp_halted)
                return 4300 + (int)k;
            bare_gpu_driver_teardown();

            /* 104b. Warm CP (CP_ME_CNTL=0) WITHOUT FW -> MUST fail closed (never arm unverified ring)! */
            reset_mock_base(0x0300u, 0x1002u, warm_devs[k], false);
            g_mock.amd_cp_halted = false;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->fw_verified || (g_mock.amd_vm_ctx0_cntl & 1u) != 0u)
                return 4310 + (int)k;
            bare_gpu_driver_teardown();

            /* 104c. Partial halt (only ME_HALT 0x10000000 stuck) -> MUST fail closed BEFORE VM/RB writes! */
            reset_mock(0x0300u, 0x1002u, warm_devs[k]);
            g_mock.amd_cp_halted = false;
            g_mock.amd_legacy_partial_halt = 2u;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || (g_mock.amd_vm_ctx0_cntl & 1u) != 0u || g_mock.amd_rb_cntl != 0u)
                return 4320 + (int)k;
            g_mock.amd_legacy_partial_halt = 0u;
            bare_gpu_driver_teardown();
        }
    }

    /* 105. P233b: RDNA 3/4 per-IP PSP v13/v14 KM GPCOM ring & MES v11/v12 protocol + fault injection */
    {
        static const uint16_t psp_devs[3] = { 0x7448u, 0x7590u, 0x15BFu /* Phoenix APU GC 11.0.1 */ };
        for (unsigned k = 0u; k < 3u; ++k) {
            /* 105a. Positive control: full PSP SOS/ring + separate CP_MES(33)/MES_STACK(34) + exact 64-bit PC
             *       bracketed by soc21_grbm_select(ME=3, pipe=0) + ordered SOS components + S3 */
            reset_mock(0x0300u, 0x1002u, psp_devs[k]);
            g_mock.amd_cp_halted = true;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            const uint64_t got_pc = (uint64_t)g_mock.amd_mes_prgrm_lo | ((uint64_t)g_mock.amd_mes_prgrm_hi << 32);
            const bool is_apu_k = (psp_devs[k] == 0x15BFu);
            if (!c->hw_ring_armed || !c->fw_verified || g_mock.amd_psp_ring_created != 1u ||
                g_mock.amd_psp_seen_mes_code != 1u || g_mock.amd_psp_seen_mes_data != 1u ||
                got_pc != (0x0000000100001000ull >> 2) ||
                g_mock.amd_mes_pc_grbm_lo != 0x0Cu || g_mock.amd_mes_pc_grbm_hi != 0x0Cu ||
                g_mock.amd_grbm_gfx_cntl != 0u ||
                (!is_apu_k && (g_mock.amd_psp_bl_loaded_mask != ((1u << 1) | (1u << 2) | (1u << 3)) ||
                               g_mock.amd_psp_bl_sys_first_dw != 0x53595302u ||
                               g_mock.amd_psp_bl_sos_first_dw != 0x534F5301u)) ||
                (g_mock.amd_mes_cntl & 0x04000000u) == 0u || (g_mock.amd_mes_cntl & 0x40000000u) != 0u)
                return 4330 + (int)k;
            if (!bare_gpu_driver_s3_suspend() || g_mock.amd_psp_ring_destroyed != 1u ||
                (g_mock.amd_mes_cntl & 0x40000000u) == 0u || !g_mock.amd_cp_halted)
                return 4335 + (int)k;
            if (!bare_gpu_driver_s3_resume() || g_mock.amd_psp_ring_created != 2u || g_mock.amd_cp_halted)
                return 4340 + (int)k;
            bare_gpu_driver_teardown();

            /* 105g. Negative: DESTROY_RINGS error 0x80000001 on S3 suspend MUST quarantine & retain PSP ring mapping
             *       across repeat S3/resume/teardown/probe until DESTROY succeeds! */
            reset_mock(0x0300u, 0x1002u, psp_devs[k]);
            g_mock.amd_cp_halted = true;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            const uint64_t psp_ring_gva = (uint64_t)g_mock.amd_psp_c2pmsg69 | ((uint64_t)g_mock.amd_psp_c2pmsg70 << 32);
            const uint8_t *psp_ring_orig = hw_mmu_walk(psp_ring_gva);
            if (!c->hw_ring_armed || !psp_ring_orig)
                return 4368 + (int)k;
            g_mock.amd_psp_destroy_fault = 0x80000001u;
            if (bare_gpu_driver_s3_suspend() || !c->quarantined || c->hw_ring_armed ||
                hw_mmu_walk(psp_ring_gva) != psp_ring_orig)
                return 4369 + (int)k;
            if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                return 4370 + (int)k;
            bare_gpu_driver_teardown();
            if (hw_mmu_walk(psp_ring_gva) != psp_ring_orig ||
                bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 4371 + (int)k;
            g_mock.amd_psp_destroy_fault = 0u;
            bare_gpu_driver_teardown();
            if (hw_mmu_walk(psp_ring_gva) != NULL || g_live_allocs != 0)
                return 4372 + (int)k;

            /* 105h. Negative: Swapped GC11/GC12 IP major tag in MES header MUST fail closed BEFORE HW writes! */
            reset_mock(0x0300u, 0x1002u, psp_devs[k]);
            g_mock.amd_cp_halted = true;
            {
                static uint8_t wrong_ip_mes[512];
                const uint16_t bad_ip = (psp_devs[k] == 0x7590u) ? 11u : 12u;
                build_amd_mes_ucode(wrong_ip_mes, sizeof(wrong_ip_mes), bad_ip, 0x1000ull, 0x66660000u);
                if (!bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_MES, wrong_ip_mes, sizeof(wrong_ip_mes)))
                    return 4373 + (int)k;
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (c->hw_ring_armed || c->fw_verified || g_mock.amd_psp_ring_created != 0u)
                    return 4374 + (int)k;
                bare_gpu_driver_teardown();
            }

            /* 105b. Negative: C2PMSG_64 error 0x80000001 -> MUST fail closed BEFORE MES writes! */
            reset_mock(0x0300u, 0x1002u, psp_devs[k]);
            g_mock.amd_cp_halted = true;
            g_mock.amd_psp_c2p64_fault = 0x80000001u;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->fw_verified || g_mock.amd_mes_cntl_writes != 0u)
                return 4345 + (int)k;
            bare_gpu_driver_teardown();

            /* 105c. Negative: C2PMSG_64 bus fault 0xFFFFFFFF -> MUST fail closed BEFORE MES writes! */
            reset_mock(0x0300u, 0x1002u, psp_devs[k]);
            g_mock.amd_cp_halted = true;
            g_mock.amd_psp_c2p64_fault = 0xFFFFFFFFu;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->fw_verified || g_mock.amd_mes_cntl_writes != 0u)
                return 4350 + (int)k;
            bare_gpu_driver_teardown();

            /* 105d. Negative: PSP ring command resp.status != 0 (TEE error) -> MUST destroy ring & fail closed! */
            reset_mock(0x0300u, 0x1002u, psp_devs[k]);
            g_mock.amd_cp_halted = true;
            g_mock.amd_psp_cmd_status_fault = 0xFFFF0002u; /* TEE_ERROR_CANCEL */
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->fw_verified || g_mock.amd_mes_cntl_writes != 0u ||
                g_mock.amd_psp_ring_destroyed == 0u)
                return 4355 + (int)k;
            bare_gpu_driver_teardown();

            /* 105e. Negative: PSP ring fence timeout -> MUST destroy ring & fail closed! */
            reset_mock(0x0300u, 0x1002u, psp_devs[k]);
            g_mock.amd_cp_halted = true;
            g_mock.amd_psp_fence_timeout = true;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->fw_verified || g_mock.amd_mes_cntl_writes != 0u ||
                g_mock.amd_psp_ring_destroyed == 0u)
                return 4360 + (int)k;
            bare_gpu_driver_teardown();

            /* 105f. Negative: MES enable fault -> MUST halt MES, destroy PSP ring & fail closed! */
            reset_mock(0x0300u, 0x1002u, psp_devs[k]);
            g_mock.amd_cp_halted = true;
            g_mock.amd_mes_enable_fault = true;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->fw_verified || g_mock.amd_psp_ring_destroyed == 0u)
                return 4365 + (int)k;
            bare_gpu_driver_teardown();
        }
        /* 105i. Negative: Malformed mes_firmware_header_v1_0 with VALID CRC32 MUST all be rejected! */
        {
            static const struct { uint32_t word, val; } mes_muts[7] = {
                {  9u, 0u          }, /* zero code size */
                { 10u, 32u         }, /* code inside header */
                { 12u, 0u          }, /* zero data size */
                { 13u, 256u        }, /* data overlaps code */
                { 13u, 512u        }, /* data starts at EOF */
                { 12u, 0xFFFFFFFCu }, /* 32-bit wraparound size */
                {  1u, 32u         }, /* truncated header (< 72 B) */
            };
            static uint8_t mbuf[512];
            for (unsigned m = 0u; m < 7u; ++m) {
                build_amd_mes_ucode(mbuf, sizeof(mbuf), 11u, 0x1000ull, 0x77770000u);
                mock_put32(mbuf + mes_muts[m].word * 4u, mes_muts[m].val);
                mock_put32(mbuf + 0x1Cu, bare_gpu_fw_crc32(mbuf + 32u, sizeof(mbuf) - 32u));
                BareGpuFwParsed mp; zero_mem(&mp, sizeof(mp));
                if (bare_gpu_fw_parse_amd(BARE_GPU_FW_AMD_MES, mbuf, sizeof(mbuf), &mp) || mp.valid)
                    return 4376 + (int)m;
            }
        }
        /* 105j. Negative: Malformed psp_firmware_header_v2_0 & swapped PSP IP (13 vs 14) & BL fault MUST fail closed! */
        {
            static uint8_t sbuf[512];
            for (unsigned m = 0u; m < 5u; ++m) {
                build_amd_psp_sos_ucode(sbuf, sizeof(sbuf), 13u);
                if (m == 0u) mock_put32(sbuf + 68u + 0u, 4u);            /* Missing SOS(1) */
                else if (m == 1u) mock_put32(sbuf + 52u + 0u, 4u);       /* Missing SYS_DRV(2) */
                else if (m == 2u) mock_put32(sbuf + 68u + 8u, 512u);     /* SOS offset past EOF */
                else if (m == 3u) mock_put32(sbuf + 68u + 12u, 0xFFFFFFFCu); /* 32-bit wraparound size */
                else if (m == 4u) mock_put32(sbuf + 36u + 0u, 2u);       /* Duplicate SYS_DRV(2) */
                mock_put32(sbuf + 0x1Cu, bare_gpu_fw_crc32(sbuf + 32u, sizeof(sbuf) - 32u));
                BareGpuFwParsed sp; zero_mem(&sp, sizeof(sp));
                if (bare_gpu_fw_parse_amd(BARE_GPU_FW_AMD_PSP_SOS, sbuf, sizeof(sbuf), &sp) || sp.valid)
                    return 4383 + (int)m;
            }
            /* Swapped PSP 14 blob on RDNA3 (0x7448) MUST fail closed before HW writes! */
            reset_mock(0x0300u, 0x1002u, 0x7448u);
            g_mock.amd_cp_halted = true;
            build_amd_psp_sos_ucode(sbuf, sizeof(sbuf), 14u);
            if (!bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PSP_SOS, sbuf, sizeof(sbuf)))
                return 4388;
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_mock.amd_psp_bl_loaded_mask != 0u)
                return 4389;
            bare_gpu_driver_teardown();
            /* Bootloader fault (C2PMSG_35 = 0x80000001) on discrete RDNA3 MUST fail closed! */
            reset_mock(0x0300u, 0x1002u, 0x7448u);
            g_mock.amd_cp_halted = true;
            g_mock.amd_psp_bl_fault = true;
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_mock.amd_psp_ring_created != 0u)
                return 4390;
            bare_gpu_driver_teardown();
        }
        /* 105k. P235a: Permanent PSP DMA staging lifetime, quarantine, late completion, BL/INIT/TLB faults & recovery */
        for (unsigned k = 0u; k < 3u; ++k) {
            const uint16_t dev = psp_devs[k];
            const bool is_apu_k = (dev == 0x15BFu);

            /* 105k-1: Fence timeout where DESTROY_RINGS succeeds: staging MUST stay mapped UNTIL DESTROY_RINGS,
             *         then be cleanly unmapped/freed, and subsequent re-probe MUST re-arm HW acceleration! */
            reset_mock(0x0300u, 0x1002u, dev);
            g_mock.amd_cp_halted = true;
            g_mock.amd_psp_fence_timeout = true;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->fw_verified || c->quarantined ||
                g_mock.amd_psp_destroy_fw_alive != 1u || g_mock.amd_psp_ring_destroyed != 1u ||
                hw_mmu_walk(g_mock.amd_psp_last_fw_gva) != NULL || g_live_allocs != 0)
                return 4450 + (int)k;
            g_mock.amd_psp_fence_timeout = false;
            bare_gpu_driver_teardown();
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            *(uint32_t *)(g_lfb + 0x2000u) = 0x11223344u;
            if (!c->hw_ring_armed || !c->fw_verified || c->quarantined ||
                !bare_gpu_driver_fill(g_lfb + 0x2000u, 64u, 4u, 1u, 4u, 0xCAFE1234u) ||
                *(uint32_t *)(g_lfb + 0x2000u) != 0xCAFE1234u)
                return 4455 + (int)k;
            bare_gpu_driver_teardown();

            /* 105k-2: Fence timeout + failing DESTROY_RINGS (0x80000001) + late fence completion + retry/S3/teardown/probe + recovery */
            reset_mock(0x0300u, 0x1002u, dev);
            g_mock.amd_cp_halted = true;
            g_mock.amd_psp_fence_timeout = true;
            g_mock.amd_psp_destroy_fault = 0x80000001u;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            const uint64_t fw_gva_k = g_mock.amd_psp_last_fw_gva;
            const uint8_t *fw_orig_k = g_mock.amd_psp_last_fw_page;
            const uint64_t ring_gva_k = (uint64_t)g_mock.amd_psp_c2pmsg69 | ((uint64_t)g_mock.amd_psp_c2pmsg70 << 32);
            const uint8_t *ring_orig_k = hw_mmu_walk(ring_gva_k);
            if (c->hw_ring_armed || c->fw_verified || !c->quarantined || !fw_orig_k || !ring_orig_k ||
                g_mock.amd_psp_destroy_fw_alive != 1u ||
                hw_mmu_walk(fw_gva_k) != fw_orig_k || g_live_allocs <= 0)
                return 4460 + (int)k;
            /* Simulate late PSP DMA completion while ring destroy still fails: staging & fence pages MUST remain valid! */
            if (!g_mock.amd_psp_pending_fence_ptr || hw_mmu_walk(fw_gva_k) != fw_orig_k)
                return 4463 + (int)k;
            __atomic_store_n(g_mock.amd_psp_pending_fence_ptr, g_mock.amd_psp_pending_fence_val, __ATOMIC_RELEASE);
            if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                return 4466 + (int)k;
            bare_gpu_driver_teardown();
            if (hw_mmu_walk(fw_gva_k) != fw_orig_k || hw_mmu_walk(ring_gva_k) != ring_orig_k ||
                g_live_allocs <= 0 || bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 4469 + (int)k;
            /* Clear DESTROY fault -> recovery teardown MUST release staging & ring cleanly, then re-probe MUST re-arm! */
            g_mock.amd_psp_destroy_fault = 0u;
            g_mock.amd_psp_fence_timeout = false;
            bare_gpu_driver_teardown();
            if (hw_mmu_walk(fw_gva_k) != NULL || hw_mmu_walk(ring_gva_k) != NULL || g_live_allocs != 0)
                return 4472 + (int)k;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            *(uint32_t *)(g_lfb + 0x2000u) = 0x0u;
            if (!c->hw_ring_armed || !c->fw_verified || c->quarantined ||
                !bare_gpu_driver_fill(g_lfb + 0x2000u, 64u, 4u, 1u, 4u, 0x00A5B6C7u) ||
                *(uint32_t *)(g_lfb + 0x2000u) != 0x00A5B6C7u ||
                !bare_gpu_driver_s3_suspend() || !bare_gpu_driver_s3_resume())
                return 4475 + (int)k;
            bare_gpu_driver_teardown();

            /* 105k-3 & 105k-4: Bootloader pre-SOS and SOS timeout retention & recovery (discrete RDNA3/4) */
            if (!is_apu_k) {
                for (unsigned bl_case = 0u; bl_case < 2u; ++bl_case) {
                    reset_mock(0x0300u, 0x1002u, dev);
                    g_mock.amd_cp_halted = true;
                    if (bl_case == 0u) g_mock.amd_psp_bl_timeout = true;
                    else               g_mock.amd_psp_bl_sos_timeout = true;
                    c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                    const uint64_t bl_gva = (uint64_t)g_mock.amd_psp_c2pmsg36 << 20;
                    const uint8_t *bl_orig = hw_mmu_walk(bl_gva);
                    if (c->hw_ring_armed || c->fw_verified || !c->quarantined ||
                        bl_gva == 0ull || !bl_orig || g_live_allocs <= 0)
                        return 4480 + (int)(k * 2u + bl_case);
                    if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                        return 4486 + (int)(k * 2u + bl_case);
                    bare_gpu_driver_teardown();
                    if (hw_mmu_walk(bl_gva) != bl_orig || g_live_allocs <= 0 ||
                        bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                        return 4492 + (int)(k * 2u + bl_case);
                    /* Late bootloader completion -> teardown frees staging & VM, re-probe arms HW! */
                    g_mock.amd_psp_bl_timeout = false;
                    g_mock.amd_psp_bl_sos_timeout = false;
                    g_mock.amd_psp_c2pmsg35 = 0x80000000u;
                    if (bl_case == 1u) {
                        g_mock.amd_psp_c2pmsg81 = 1u;
                        g_mock.amd_psp_c2pmsg64 = 0x80000000u;
                    }
                    bare_gpu_driver_teardown();
                    if (hw_mmu_walk(bl_gva) != NULL || g_live_allocs != 0)
                        return 4498 + (int)(k * 2u + bl_case);
                    c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                    if (!c->hw_ring_armed || !c->fw_verified || c->quarantined)
                        return 4504 + (int)(k * 2u + bl_case);
                    bare_gpu_driver_teardown();
                }
            }

            /* 105k-5: INIT_GPCOM_RING timeout + failing DESTROY_RINGS retention & recovery */
            reset_mock(0x0300u, 0x1002u, dev);
            g_mock.amd_cp_halted = true;
            g_mock.amd_psp_init_timeout = true;
            g_mock.amd_psp_destroy_fault = 0x80000001u;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            const uint64_t init_ring_gva = (uint64_t)g_mock.amd_psp_c2pmsg69 | ((uint64_t)g_mock.amd_psp_c2pmsg70 << 32);
            const uint8_t *init_ring_orig = hw_mmu_walk(init_ring_gva);
            if (c->hw_ring_armed || c->fw_verified || !c->quarantined || !init_ring_orig)
                return 4510 + (int)k;
            if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                return 4513 + (int)k;
            bare_gpu_driver_teardown();
            if (hw_mmu_walk(init_ring_gva) != init_ring_orig ||
                bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 4516 + (int)k;
            g_mock.amd_psp_init_timeout = false;
            g_mock.amd_psp_destroy_fault = 0u;
            bare_gpu_driver_teardown();
            if (hw_mmu_walk(init_ring_gva) != NULL || g_live_allocs != 0)
                return 4519 + (int)k;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || !c->fw_verified || c->quarantined)
                return 4522 + (int)k;
            bare_gpu_driver_teardown();

            /* 105k-6: TLB invalidation failure during PSP staging unmap -> MUST retain heap buffer & VM until TLB ACK recovers! */
            reset_mock(0x0300u, 0x1002u, dev);
            g_mock.amd_cp_halted = true;
            g_mock.amd_psp_tlb_hang_on_cmd = true;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->fw_verified || !c->quarantined || g_live_allocs <= 0)
                return 4525 + (int)k;
            if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                return 4528 + (int)k;
            bare_gpu_driver_teardown();
            if (g_live_allocs <= 0 || bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 4531 + (int)k;
            g_mock.amd_tlb_flush_hang = false;
            g_mock.amd_psp_tlb_hang_on_cmd = false;
            bare_gpu_driver_teardown();
            if (g_live_allocs != 0)
                return 4534 + (int)k;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || !c->fw_verified || c->quarantined)
                return 4537 + (int)k;
            bare_gpu_driver_teardown();
        }

        /* 105l. P236a + P237c: RDNA 3/4 (GC11/GC12) full graphics PSP cold-boot sequence
         *       (IMU_I/D -> MES -> CP PFP+ME v1/v2 -> RLC slices -> AUTOLOAD_RLC=0x21 -> RLC_BOOTLOAD_STATUS ->
         *       RS64 start-PC & pipe resets -> RLC_SRM_CNTL -> MES enable -> RB0 before unhalt; compute-only MEC omitted),
         *       payload byte FNVs, missing/swapped/mismatched/corrupted blobs, per-phase rejection & P235a retention */
        {
            static const struct { uint16_t did; uint16_t ip; bool is_apu; uint32_t exp_n; uint32_t exp_types[20]; } cp_cases[4] = {
                { 0x7448u, 11u, false, 17u, { 68u, 69u, 33u, 34u, 87u, 90u, 91u, 88u, 92u, 93u, 20u, 21u, 26u, 48u, 25u,  7u,  8u } }, /* GC11.0.0 discrete */
                { 0x73F0u, 11u, false, 17u, { 68u, 69u, 33u, 34u, 87u, 90u, 91u, 88u, 92u, 93u, 20u, 21u, 26u, 48u, 25u,  7u,  8u } }, /* GC11.0.2 discrete */
                { 0x15BFu, 11u, true,  12u, { 68u, 69u, 33u, 34u,  2u,  1u, 20u, 21u, 26u, 48u, 25u,  8u } },                         /* GC11.0.1 APU */
                { 0x7590u, 12u, false, 13u, { 68u, 69u, 33u, 34u, 87u, 90u, 88u, 92u, 20u, 21u, 26u, 48u,  8u } },                    /* GC12.0.0 discrete */
            };
            static uint8_t pfp_b[512], me_b[512], mes_b[512], sos_b[512], imu_b[512], rlc_b[768];
            for (unsigned ci = 0u; ci < 4u; ++ci) {
                const uint16_t dev = cp_cases[ci].did;
                const uint16_t ip  = cp_cases[ci].ip;
                const bool apu     = cp_cases[ci].is_apu;
                const uint16_t psp_ip = (ip == 11u) ? 13u : 14u;
                const uint64_t pfp_pc_raw = 0x0007000000003000ull + (uint64_t)ci * 0x100ull;
                const uint64_t me_pc_raw  = 0x0007000000004000ull + (uint64_t)ci * 0x100ull;

                /* 105l-1. Positive: exact PSP frame sequence (IMU+MES+CP+RLC+AUTOLOAD_RLC), FNVs, RS64 PC, RLC_SRM, RB0, S3 */
                reset_mock_base(0x0300u, 0x1002u, dev, false);
                g_mock.amd_cp_halted = true;
                build_amd_psp_sos_ucode(sos_b, sizeof(sos_b), psp_ip);
                build_amd_mes_ucode(mes_b, sizeof(mes_b), ip, 0x0000000100001000ull, 0x55550000u);
                build_amd_imu_ucode(imu_b, sizeof(imu_b), ip, 0x61000000u + ci * 0x1000u);
                build_amd_rlc_ucode(rlc_b, sizeof(rlc_b), ip, apu, 0x71000000u + ci * 0x1000u);
                if (apu) {
                    build_amd_cp_v1_ucode(pfp_b, sizeof(pfp_b), ip, 0xA1000000u + ci * 0x1000u);
                    build_amd_cp_v1_ucode(me_b,  sizeof(me_b),  ip, 0xB2000000u + ci * 0x1000u);
                } else {
                    build_amd_cp_v2_ucode(pfp_b, sizeof(pfp_b), ip, pfp_pc_raw, 0xA1000000u + ci * 0x1000u);
                    build_amd_cp_v2_ucode(me_b,  sizeof(me_b),  ip, me_pc_raw,  0xB2000000u + ci * 0x1000u);
                }
                if ((!apu && !bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PSP_SOS, sos_b, sizeof(sos_b))) ||
                    !bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_MES, mes_b, sizeof(mes_b)) ||
                    !bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_IMU, imu_b, sizeof(imu_b)) ||
                    !bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_RLC, rlc_b, sizeof(rlc_b)) ||
                    !bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PFP, pfp_b, sizeof(pfp_b)) ||
                    !bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_ME,  me_b,  sizeof(me_b)))
                    return 4540 + (int)ci;
                const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (!c->hw_ring_armed || !c->fw_verified || g_mock.amd_cp_halted ||
                    g_mock.amd_psp_fw_count != cp_cases[ci].exp_n ||
                    g_mock.amd_psp_autoload_count != 1u ||
                    g_mock.amd_psp_cmd_submits != cp_cases[ci].exp_n + 1u ||
                    g_mock.amd_rlc_cntl != 1u || g_mock.amd_rlc_srm_cntl != 3u ||
                    g_mock.amd_rb_active != 1u || g_mock.amd_cp_max_context != 7u ||
                    g_mock.amd_cp_device_id != 1u || g_mock.amd_rb_cntl != 0x00000709u)
                    return 4545 + (int)ci;
                for (unsigned f = 0u; f < cp_cases[ci].exp_n; ++f) {
                    const uint32_t ft = g_mock.amd_psp_fw_types[f];
                    /* Compute-only MEC (89, 94..97) MUST NEVER be submitted in direct graphics CP_RB0 mode! */
                    if (ft != cp_cases[ci].exp_types[f] || ft == 89u || (ft >= 94u && ft <= 97u))
                        return 4550 + (int)(ci * 20u + f);
                }
                /* Verify exact FNV-1a of IMU IRAM/DRAM, PFP & ME code/data, and RLC_G transferred over PSP! */
                uint32_t fnv_imu_i = 2166136261u, fnv_imu_d = 2166136261u, fnv_rlc_g = 2166136261u;
                uint32_t fnv_pfp_c = 2166136261u, fnv_pfp_d = 2166136261u;
                uint32_t fnv_me_c  = 2166136261u, fnv_me_d  = 2166136261u;
                for (uint32_t j = 256u; j < 384u; ++j) fnv_imu_i = (fnv_imu_i ^ imu_b[j]) * 16777619u;
                for (uint32_t j = 384u; j < 512u; ++j) fnv_imu_d = (fnv_imu_d ^ imu_b[j]) * 16777619u;
                for (uint32_t j = 256u; j < 320u; ++j) fnv_rlc_g = (fnv_rlc_g ^ rlc_b[j]) * 16777619u;
                if (g_mock.amd_psp_fw_sizes[0] != 128u || g_mock.amd_psp_fw_fnvs[0] != fnv_imu_i ||
                    g_mock.amd_psp_fw_sizes[1] != 128u || g_mock.amd_psp_fw_fnvs[1] != fnv_imu_d ||
                    g_mock.amd_psp_fw_sizes[cp_cases[ci].exp_n - 1u] != 64u ||
                    g_mock.amd_psp_fw_fnvs[cp_cases[ci].exp_n - 1u] != fnv_rlc_g)
                    return 4580 + (int)ci;
                if (apu) {
                    for (uint32_t j = 256u; j < 512u; ++j) fnv_pfp_c = (fnv_pfp_c ^ pfp_b[j]) * 16777619u;
                    for (uint32_t j = 256u; j < 512u; ++j) fnv_me_c  = (fnv_me_c  ^ me_b[j])  * 16777619u;
                    if (g_mock.amd_psp_fw_sizes[4] != 256u || g_mock.amd_psp_fw_fnvs[4] != fnv_pfp_c ||
                        g_mock.amd_psp_fw_sizes[5] != 256u || g_mock.amd_psp_fw_fnvs[5] != fnv_me_c)
                        return 4585 + (int)ci;
                } else {
                    for (uint32_t j = 256u; j < 384u; ++j) fnv_pfp_c = (fnv_pfp_c ^ pfp_b[j]) * 16777619u;
                    for (uint32_t j = 384u; j < 512u; ++j) fnv_pfp_d = (fnv_pfp_d ^ pfp_b[j]) * 16777619u;
                    for (uint32_t j = 256u; j < 384u; ++j) fnv_me_c  = (fnv_me_c  ^ me_b[j])  * 16777619u;
                    for (uint32_t j = 384u; j < 512u; ++j) fnv_me_d  = (fnv_me_d  ^ me_b[j])  * 16777619u;
                    const unsigned me_idx = (ip == 11u) ? 7u : 6u;
                    if (g_mock.amd_psp_fw_sizes[4] != 128u || g_mock.amd_psp_fw_fnvs[4] != fnv_pfp_c ||
                        g_mock.amd_psp_fw_sizes[5] != 128u || g_mock.amd_psp_fw_fnvs[5] != fnv_pfp_d ||
                        (ip == 11u && (g_mock.amd_psp_fw_sizes[6] != 128u || g_mock.amd_psp_fw_fnvs[6] != fnv_pfp_d)) ||
                        g_mock.amd_psp_fw_sizes[me_idx] != 128u || g_mock.amd_psp_fw_fnvs[me_idx] != fnv_me_c ||
                        g_mock.amd_psp_fw_sizes[me_idx + 1u] != 128u || g_mock.amd_psp_fw_fnvs[me_idx + 1u] != fnv_me_d ||
                        (ip == 11u && (g_mock.amd_psp_fw_sizes[me_idx + 2u] != 128u || g_mock.amd_psp_fw_fnvs[me_idx + 2u] != fnv_me_d)))
                        return 4590 + (int)ci;
                    const uint64_t got_pfp_p0 = (uint64_t)g_mock.amd_pfp_prgrm_lo[0] | ((uint64_t)g_mock.amd_pfp_prgrm_hi[0] << 32);
                    const uint64_t got_me_p0  = (uint64_t)g_mock.amd_me_prgrm_lo[0]  | ((uint64_t)g_mock.amd_me_prgrm_hi[0]  << 32);
                    if (got_pfp_p0 != (pfp_pc_raw >> 2) || got_me_p0 != (me_pc_raw >> 2))
                        return 4595 + (int)ci;
                    if (ip == 11u) {
                        const uint64_t got_pfp_p1 = (uint64_t)g_mock.amd_pfp_prgrm_lo[1] | ((uint64_t)g_mock.amd_pfp_prgrm_hi[1] << 32);
                        const uint64_t got_me_p1  = (uint64_t)g_mock.amd_me_prgrm_lo[1]  | ((uint64_t)g_mock.amd_me_prgrm_hi[1]  << 32);
                        if (got_pfp_p1 != (pfp_pc_raw >> 2) || got_me_p1 != (me_pc_raw >> 2) ||
                            g_mock.amd_gc11_pfp_rst_done != 0x000C0000u || g_mock.amd_gc11_me_rst_done != 0x00300000u)
                            return 4600 + (int)ci;
                    } else if (g_mock.amd_pfp_prgrm_lo[1] != 0u || g_mock.amd_me_prgrm_lo[1] != 0u ||
                               g_mock.amd_gc11_pfp_rst_done != 0x00040000u || g_mock.amd_gc11_me_rst_done != 0x00100000u) {
                        return 4605 + (int)ci;
                    }
                }
                if (!bare_gpu_driver_s3_suspend() || g_mock.amd_rb_active != 0u ||
                    g_mock.amd_rlc_cntl != 0u || g_mock.amd_rlc_srm_cntl != 0u ||
                    !bare_gpu_driver_s3_resume() || g_mock.amd_rb_active != 1u ||
                    g_mock.amd_rlc_cntl != 1u || g_mock.amd_rlc_srm_cntl != 3u ||
                    g_mock.amd_psp_autoload_count != 2u)
                    return 4610 + (int)ci;
                bare_gpu_driver_teardown();

                /* 105l-2. Negative: Missing PFP alone or missing ME alone MUST fail closed BEFORE PSP writes! */
                for (unsigned miss = 0u; miss < 2u; ++miss) {
                    reset_mock_base(0x0300u, 0x1002u, dev, false);
                    g_mock.amd_cp_halted = true;
                    if (!apu) (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PSP_SOS, sos_b, sizeof(sos_b));
                    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_MES, mes_b, sizeof(mes_b));
                    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_IMU, imu_b, sizeof(imu_b));
                    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_RLC, rlc_b, sizeof(rlc_b));
                    if (miss == 0u) (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_ME,  me_b,  sizeof(me_b));
                    else            (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PFP, pfp_b, sizeof(pfp_b));
                    c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                    if (c->hw_ring_armed || c->fw_verified || g_mock.amd_psp_ring_created != 0u)
                        return 4615 + (int)(ci * 2u + miss);
                    bare_gpu_driver_teardown();
                }

                /* 105l-3. Negative: Swapped GC11/GC12 IP tag or wrong v1/v2 CP header version MUST fail closed BEFORE PSP writes! */
                for (unsigned bad_mode = 0u; bad_mode < 3u; ++bad_mode) {
                    static uint8_t bad_pfp[512], bad_me[512];
                    const uint16_t other_ip = (ip == 11u) ? 12u : 11u;
                    reset_mock_base(0x0300u, 0x1002u, dev, false);
                    g_mock.amd_cp_halted = true;
                    if (!apu) (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PSP_SOS, sos_b, sizeof(sos_b));
                    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_MES, mes_b, sizeof(mes_b));
                    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_IMU, imu_b, sizeof(imu_b));
                    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_RLC, rlc_b, sizeof(rlc_b));
                    if (bad_mode == 0u) {
                        /* Swapped GC11 <-> GC12 IP major */
                        if (apu) {
                            build_amd_cp_v1_ucode(bad_pfp, sizeof(bad_pfp), other_ip, 0xC1000000u);
                            build_amd_cp_v1_ucode(bad_me,  sizeof(bad_me),  other_ip, 0xC2000000u);
                        } else {
                            build_amd_cp_v2_ucode(bad_pfp, sizeof(bad_pfp), other_ip, pfp_pc_raw, 0xC1000000u);
                            build_amd_cp_v2_ucode(bad_me,  sizeof(bad_me),  other_ip, me_pc_raw,  0xC2000000u);
                        }
                    } else if (bad_mode == 1u) {
                        /* Wrong header version for chip (v1 on discrete, v2 on APU) */
                        if (apu) {
                            build_amd_cp_v2_ucode(bad_pfp, sizeof(bad_pfp), ip, pfp_pc_raw, 0xD1000000u);
                            build_amd_cp_v2_ucode(bad_me,  sizeof(bad_me),  ip, me_pc_raw,  0xD2000000u);
                        } else {
                            build_amd_cp_v1_ucode(bad_pfp, sizeof(bad_pfp), ip, 0xD1000000u);
                            build_amd_cp_v1_ucode(bad_me,  sizeof(bad_me),  ip, 0xD2000000u);
                        }
                    } else {
                        /* Mismatched PFP v2 + ME v1 (or PFP v1 + ME v2) */
                        build_amd_cp_v2_ucode(bad_pfp, sizeof(bad_pfp), ip, pfp_pc_raw, 0xE1000000u);
                        build_amd_cp_v1_ucode(bad_me,  sizeof(bad_me),  ip, 0xE2000000u);
                    }
                    if (!bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PFP, bad_pfp, sizeof(bad_pfp)) ||
                        !bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_ME,  bad_me,  sizeof(bad_me)))
                        return 4625 + (int)(ci * 3u + bad_mode);
                    c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                    if (c->hw_ring_armed || c->fw_verified || g_mock.amd_psp_ring_created != 0u)
                        return 4640 + (int)(ci * 3u + bad_mode);
                    bare_gpu_driver_teardown();
                }

                /* 105l-4. Negative: Per-phase PSP TEE error rejection on EVERY submit index (IMU/MES/CP/RLC/AUTOLOAD)! */
                for (uint32_t fail_idx = 1u; fail_idx <= cp_cases[ci].exp_n + 1u; ++fail_idx) {
                    reset_mock(0x0300u, 0x1002u, dev);
                    g_mock.amd_cp_halted = true;
                    g_mock.amd_psp_fail_cmd_idx = fail_idx;
                    c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                    if (c->hw_ring_armed || c->fw_verified || c->quarantined ||
                        g_mock.amd_psp_cmd_submits != fail_idx || g_mock.amd_psp_ring_destroyed != 1u ||
                        g_mock.amd_rlc_cntl != 0u || g_mock.amd_mes_cntl_writes != 0u || g_live_allocs != 0)
                        return 4660 + (int)(ci * 20u + fail_idx);
                    g_mock.amd_psp_fail_cmd_idx = 0u;
                    bare_gpu_driver_teardown();
                    c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                    if (!c->hw_ring_armed || !c->fw_verified)
                        return 4900 + (int)(ci * 20u + fail_idx);
                    bare_gpu_driver_teardown();
                }

                /* 105l-5. Negative: Fence timeout during last LOAD_IP_FW (RLC_G) + failing DESTROY_RINGS -> P235a DMA retention! */
                reset_mock(0x0300u, 0x1002u, dev);
                g_mock.amd_cp_halted = true;
                g_mock.amd_psp_timeout_cmd_idx = cp_cases[ci].exp_n;
                g_mock.amd_psp_destroy_fault = 0x80000001u;
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                const uint64_t cp_fw_gva = g_mock.amd_psp_last_fw_gva;
                const uint8_t *cp_fw_orig = g_mock.amd_psp_last_fw_page;
                if (c->hw_ring_armed || c->fw_verified || !c->quarantined || !cp_fw_orig ||
                    g_mock.amd_psp_cmd_submits != cp_cases[ci].exp_n ||
                    g_mock.amd_psp_destroy_fw_alive != 1u ||
                    hw_mmu_walk(cp_fw_gva) != cp_fw_orig || g_live_allocs <= 0)
                    return 4730 + (int)ci;
                g_mock.amd_psp_timeout_cmd_idx = 0u;
                g_mock.amd_psp_destroy_fault = 0u;
                bare_gpu_driver_teardown();
                if (hw_mmu_walk(cp_fw_gva) != NULL || g_live_allocs != 0)
                    return 4735 + (int)ci;
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (!c->hw_ring_armed || !c->fw_verified || c->quarantined)
                    return 4740 + (int)ci;
                bare_gpu_driver_teardown();
            }

            /* 105l-6. Negative: Malformed gfx_firmware_header_v2_0 (and truncated v1_0) with VALID CRC32 MUST all be rejected! */
            static const struct { uint32_t word, val; } cp_v2_muts[9] = {
                {  1u, 44u         }, /* truncated v2 header (< 60 B) */
                {  9u, 0u          }, /* zero code size */
                { 10u, 260u        }, /* code_offset != uc_off */
                { 11u, 0u          }, /* zero data size */
                { 12u, 256u        }, /* data overlaps code */
                { 12u, 512u        }, /* data starts at EOF */
                { 11u, 0xFFFFFFFCu }, /* 32-bit wraparound data size */
                { 13u, 0x00003002u }, /* unaligned ucode_start_addr */
                {  9u, 64u         }, /* code_size + data_size != uc_bytes */
            };
            static uint8_t cbuf[512];
            for (unsigned m = 0u; m < 9u; ++m) {
                build_amd_cp_v2_ucode(cbuf, sizeof(cbuf), 11u, 0x0007000000003000ull, 0x99990000u);
                mock_put32(cbuf + cp_v2_muts[m].word * 4u, cp_v2_muts[m].val);
                mock_put32(cbuf + 0x1Cu, bare_gpu_fw_crc32(cbuf + 32u, sizeof(cbuf) - 32u));
                BareGpuFwParsed cp; zero_mem(&cp, sizeof(cp));
                if (bare_gpu_fw_parse_amd(BARE_GPU_FW_AMD_PFP, cbuf, sizeof(cbuf), &cp) || cp.valid)
                    return 4745 + (int)m;
            }
            /* Zero ucode_start_addr (both lo & hi == 0) with valid CRC32 MUST be rejected */
            build_amd_cp_v2_ucode(cbuf, sizeof(cbuf), 11u, 0x0007000000003000ull, 0x99990000u);
            mock_put32(cbuf + 0x34u, 0u);
            mock_put32(cbuf + 0x38u, 0u);
            mock_put32(cbuf + 0x1Cu, bare_gpu_fw_crc32(cbuf + 32u, sizeof(cbuf) - 32u));
            {
                BareGpuFwParsed cp; zero_mem(&cp, sizeof(cp));
                if (bare_gpu_fw_parse_amd(BARE_GPU_FW_AMD_ME, cbuf, sizeof(cbuf), &cp) || cp.valid)
                    return 4755;
            }
            /* Truncated v1.0 header (hdr_size = 32 < 44) with valid CRC32 MUST be rejected */
            build_amd_cp_v1_ucode(cbuf, sizeof(cbuf), 11u, 0x88880000u);
            mock_put32(cbuf + 0x04u, 32u);
            mock_put32(cbuf + 0x1Cu, bare_gpu_fw_crc32(cbuf + 32u, sizeof(cbuf) - 32u));
            {
                BareGpuFwParsed cp; zero_mem(&cp, sizeof(cp));
                if (bare_gpu_fw_parse_amd(BARE_GPU_FW_AMD_PFP, cbuf, sizeof(cbuf), &cp) || cp.valid)
                    return 4756;
            }
        }
    }

    /* 106. P233c: Per-family VRAM GART root placement, exact CONFIG_MEMSIZE units, full 4 KiB scratch zeroing,
     *      independent VRAM vs PCI DMA, HDP readback & allocation guards */
    {
        /* 106f. Exact Linux v6.14 CONFIG_MEMSIZE units (bytes ONLY on R600/RV7xx/Palm/Sumo/Sumo2; MiB on discrete Evergreen/NI/GCN)! */
        static const struct { uint16_t d; bool bytes_unit; } unit_devs[11] = {
            { 0x9400u, true  }, /* R600 (bytes) */
            { 0x9440u, true  }, /* RV770 (bytes) */
            { 0x9802u, true  }, /* Palm IGP (bytes) */
            { 0x9640u, true  }, /* Sumo IGP (bytes) */
            { 0x6898u, false }, /* Cypress discrete (MiB) */
            { 0x6720u, false }, /* Barts discrete (MiB) */
            { 0x6740u, false }, /* Turks discrete (MiB) */
            { 0x6760u, false }, /* Caicos discrete (MiB) */
            { 0x6718u, false }, /* Cayman (MiB) */
            { 0x9900u, false }, /* Aruba (MiB) */
            { 0x6780u, false }, /* Tahiti GCN1 (MiB) */
        };
        for (unsigned u = 0u; u < 11u; ++u) {
            reset_mock(0x0300u, 0x1002u, unit_devs[u].d);
            g_mock.amd_cp_halted = true;
            g_mock.amd_fb_location = 0x005F0040u; /* 512 MiB MC 0x40000000..0x5FFFFFFF */
            g_mock.amd_config_memsize = unit_devs[u].bytes_unit ? (512u << 20) : 512u;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            /* Expect >= 1024 DWORDs for full 4 KiB scratch page + 39424*2 DWORDs for GART table! */
            if (!c->hw_ring_armed || !c->fw_verified || g_mock.amd_vram_protected_faults != 0u ||
                g_mock.amd_vram_writes < 1024u + 39424u * 2u)
                return 4420 + (int)u;
            bare_gpu_driver_teardown();
        }
        static const uint16_t root_devs[5] = { 0x9400u, 0x9440u, 0x6780u, 0x67A0u, 0x6920u };
        for (unsigned k = 0u; k < 5u; ++k) {
            /* 106a. Shifting ONLY host PCI DMA by +256 MiB MUST NOT move VM0 VRAM root, while 2D DMA still works! */
            uint32_t root0 = 0u, root1 = 0u;
            for (unsigned pass = 0u; pass < 2u; ++pass) {
                reset_mock(0x0300u, 0x1002u, root_devs[k]);
                g_mock.amd_cp_halted = true;
                g_mock.dma_bias = pass ? 0x10000000ull : 0ull;
                const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (!c->hw_ring_armed || !c->fw_verified || g_mock.amd_vram_protected_faults != 0u ||
                    !g_mock.amd_vram_hdp_readback_seen || g_mock.amd_vram_reads == 0u)
                    return 4370 + (int)(k * 2u + pass);
                *(uint32_t *)(g_lfb + 0x2000u) = 0x01020304u;
                if (!bare_gpu_driver_fill(g_lfb + 0x2000u, 64u, 4u, 1u, 4u, 0x55AA33CCu) ||
                    *(uint32_t *)(g_lfb + 0x2000u) != 0x55AA33CCu)
                    return 4380 + (int)(k * 2u + pass);
                if (pass == 0u) root0 = g_mock.amd_vm0_base;
                else root1 = g_mock.amd_vm0_base;
                bare_gpu_driver_teardown();
            }
            if (root0 == 0u || root0 != root1)
                return 4390 + (int)k;

            /* 106b. Shifting ONLY MC_VM_FB_LOCATION by +256 MiB MUST shift VM0 root by +256 MiB (0x10000 pages)! */
            reset_mock(0x0300u, 0x1002u, root_devs[k]);
            g_mock.amd_cp_halted = true;
            g_mock.amd_fb_location = 0x002F0020u; /* MC 0x20000000..0x2FFFFFFF */
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || g_mock.amd_vm0_base != root0 + 0x10000u || g_mock.amd_vram_protected_faults != 0u)
                return 4395 + (int)k;
            bare_gpu_driver_teardown();

            /* 106c. Negative: Overlapping MC_VM_FB_LOCATION at MC 0 (collides with GART) -> MUST fail closed! */
            reset_mock(0x0300u, 0x1002u, root_devs[k]);
            g_mock.amd_cp_halted = true;
            g_mock.amd_fb_location = 0x000F0000u; /* MC 0x00000000..0x0FFFFFFF overlaps GART! */
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_mock.amd_vram_writes != 0u)
                return 4400 + (int)k;
            bare_gpu_driver_teardown();

            /* 106d. Negative: Too-small VRAM (16 MiB leaves no room outside protected VBIOS regions) -> fail closed! */
            reset_mock(0x0300u, 0x1002u, root_devs[k]);
            g_mock.amd_cp_halted = true;
            g_mock.amd_config_memsize = (k < 2u) ? (16u * 1024u * 1024u) : 16u;
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || g_mock.amd_vram_writes != 0u)
                return 4405 + (int)k;
            bare_gpu_driver_teardown();

            /* 106e. Negative: VRAM HDP readback bus fault (0xFFFFFFFF) -> MUST fail closed! */
            reset_mock(0x0300u, 0x1002u, root_devs[k]);
            g_mock.amd_cp_halted = true;
            g_mock.amd_vram_read_fault = true;
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 4410 + (int)k;
            bare_gpu_driver_teardown();
        }
    }

    /* 105m. P237a & P237b: Independent manifest identity binding, residual-registration check,
     *       and AMD RB0 RPTR/WPTR writeback, doorbell disable, residue clear, wraparound, S3 & teardown! */
    {
        /* 105m-1. P237a: Verify PINNED_FW_MANIFEST_SHA256 rejects role swaps, same-IP chip swaps,
         *         MES/SOS swaps, wildcard bypasses, and invalid target metadata! */
        static const uint8_t gc11_0_0_pfp_sha[32] = {
            0x0eu,0x19u,0x74u,0x49u,0x73u,0x11u,0x09u,0x05u,0x17u,0xeau,0x85u,0x33u,0x1au,0xe6u,0x27u,0x5cu,
            0x6au,0xf0u,0x93u,0x10u,0x2au,0xc5u,0x42u,0x02u,0xe3u,0x8bu,0xcau,0x38u,0xd9u,0x7cu,0xf4u,0x44u
        };
        /* Check metadata bounds & role/chip/wildcard rejections using bare_gpu_fw_verify_chip_digest directly */
        if (bare_gpu_fw_verify_chip_digest(BARE_GPU_FW_AMD_PFP, BARE_GPU_ARCH_COUNT, 0u, gc11_0_0_pfp_sha, true) ||
            bare_gpu_fw_verify_chip_digest(BARE_GPU_FW_AMD_PFP, BARE_GPU_AMD_RDNA3, BARE_GPU_FW_CHIP_COUNT, gc11_0_0_pfp_sha, true) ||
            bare_gpu_fw_verify_chip_digest(BARE_GPU_FW_AMD_PFP, 0u, BARE_GPU_FW_CHIP_AMD_GC_11_0_0, gc11_0_0_pfp_sha, true))
            return 4760;
        /* Dummy unpinned SHA MUST fail for any pinned chip (require_manifest_entry = true),
         * even if caller tries wildcard chip=0 on a known chip target! */
        static const uint8_t fake_sha[32] = { 0xDEu,0xADu,0xBEu,0xEFu, 1u,2u,3u,4u };
        if (bare_gpu_fw_verify_chip_digest(BARE_GPU_FW_AMD_PFP, BARE_GPU_AMD_RDNA3, BARE_GPU_FW_CHIP_AMD_GC_11_0_0, fake_sha, true) ||
            bare_gpu_fw_verify_chip_digest(BARE_GPU_FW_AMD_ME,  BARE_GPU_AMD_RDNA3, BARE_GPU_FW_CHIP_AMD_GC_11_0_0, fake_sha, true) ||
            bare_gpu_fw_verify_chip_digest(BARE_GPU_FW_AMD_MES, BARE_GPU_AMD_RDNA3, BARE_GPU_FW_CHIP_AMD_GC_11_0_0, fake_sha, true) ||
            bare_gpu_fw_verify_chip_digest(BARE_GPU_FW_AMD_PSP_SOS, BARE_GPU_AMD_RDNA3, BARE_GPU_FW_CHIP_AMD_GC_11_0_0, fake_sha, true))
            return 4761;
        /* Verify zero residual registrations after a failed bundle load on RDNA 3 (7448)! */
        reset_mock_base(0x0300u, 0x1002u, 0x7448u, false);
        g_mock.amd_cp_halted = true;
        {
            static uint8_t bad_r3_pak[2048];
            zero_mem(bad_r3_pak, sizeof(bad_r3_pak));
            mock_put32(bad_r3_pak + 0u,  BARE_GPU_FW_BUNDLE_MAGIC);
            mock_put32(bad_r3_pak + 4u,  BARE_GPU_FW_BUNDLE_VERSION);
            mock_put32(bad_r3_pak + 8u,  sizeof(bad_r3_pak));
            mock_put32(bad_r3_pak + 12u, 1u);
            mock_put32(bad_r3_pak + 16u, BARE_GPU_FW_AMD_PFP);
            mock_put32(bad_r3_pak + 20u, 256u);
            mock_put32(bad_r3_pak + 24u, 512u);
            mock_put32(bad_r3_pak + 28u, BARE_GPU_FW_TARGET(BARE_GPU_AMD_RDNA3, BARE_GPU_FW_CHIP_AMD_GC_11_0_0));
            bare_gpu_fw_sha256(bad_r3_pak + 256u, 512u, bad_r3_pak + 32u);
            bare_gpu_driver_set_fw_bundle((BareSpan){ (uint64_t)(uintptr_t)bad_r3_pak, sizeof(bad_r3_pak) });
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 4762;
            /* Clearing bundle and re-probing MUST NOT find any residual FW from prior failed attempt! */
            bare_gpu_driver_teardown();
            bare_gpu_driver_set_fw_bundle((BareSpan){ 0u, 0u });
            if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 4763;
            bare_gpu_driver_teardown();
        }

        /* 105m-2. P237b: Owned mapped RPTR/WPTR writeback, prior-owner residue clearing, doorbell disable,
         *         64-bit monotonic WPTR wraparound (>1024 DW), RPTR readback fault, S3 & teardown
         *         across GCN 1 (6780), Polaris (67DF), Vega (6860), RDNA 2 (73BF), RDNA 3 (7448/15BF), RDNA 4 (7550)! */
        static const uint16_t rb_devs[7] = { 0x6780u, 0x67DFu, 0x6860u, 0x73BFu, 0x7448u, 0x15BFu, 0x7550u };
        for (unsigned k = 0u; k < 7u; ++k) {
            const uint16_t dev = rb_devs[k];
            const bool is_r34 = (dev == 0x7448u || dev == 0x15BFu || dev == 0x7550u);
            const bool is_vega_plus = (k >= 2u);

            /* (a) Pre-seed dirty prior-owner RB_ACTIVE, WPTR_POLL_CNTL, DOORBELL_CONTROL, DOORBELL_RANGE, RPTR_ADDR! */
            reset_mock(0x0300u, 0x1002u, dev);
            g_mock.amd_cp_halted = true;
            g_mock.amd_rb_active = 1u;
            g_mock.amd_rb_wptr_poll_cntl = 0x12345678u;
            g_mock.amd_rb_doorbell_cntl  = 0x40000100u; /* Prior-owner DOORBELL_EN=1 */
            g_mock.amd_rb_doorbell_lo    = 0x00000100u;
            g_mock.amd_rb_doorbell_hi    = 0x00000200u;
            g_mock.amd_rb_rptr_addr_lo   = 0xDEAD0000u;
            g_mock.amd_rb_rptr_addr_hi   = 0x0000BEEFu;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || !c->fw_verified || g_mock.spec_rejects != 0u)
                return 4770 + (int)k;
            const uint64_t rptr_wb = ((uint64_t)g_mock.amd_rb_rptr_addr_hi << 32) | g_mock.amd_rb_rptr_addr_lo;
            const uint64_t wptr_wb = ((uint64_t)g_mock.amd_rb_wptr_poll_hi << 32) | g_mock.amd_rb_wptr_poll_lo;
            if (rptr_wb == 0ull || (rptr_wb & 3ull) != 0ull || !hw_mmu_walk(rptr_wb) ||
                wptr_wb != rptr_wb + 0x40ull || !hw_mmu_walk(wptr_wb) ||
                g_mock.amd_rb_wptr_poll_cntl != 0u ||
                ((dev != 0x6780u) && (g_mock.amd_rb_doorbell_cntl & 0x40000000u) != 0u) ||
                (is_vega_plus && (g_mock.amd_rb_doorbell_lo != 0u || g_mock.amd_rb_doorbell_hi != 0u)))
                return 4780 + (int)k;

            /* (b) Submit enough 2D fills to wrap ring_2d (>1024 DW) and verify real RPTR writeback + monotonic WPTR! */
            const unsigned n_fills = is_r34 ? 6u : 120u;
            for (unsigned f = 0u; f < n_fills; ++f) {
                if (!bare_gpu_driver_fill(g_lfb, 64u, 4u, 2u, 4u, 0x00112200u + f))
                    return 4790 + (int)k;
            }
            if (g_mock.spec_rejects != 0u || g_mock.amd_rb_rptr_wb_writes < n_fills)
                return 4800 + (int)k;
            if (is_r34) {
                /* 6 x 256 DW = 1536 DW (>1024 DW wraparound!), monotonic 64-bit WPTR! */
                if (g_mock.amd_rb_wptr != 1536u || g_mock.amd_rb_wptr_hi != 0u ||
                    mock_get32(hw_mmu_walk(rptr_wb)) != (1536u % 1024u) ||
                    mock_get32(hw_mmu_walk(wptr_wb)) != 1536u)
                    return 4810 + (int)k;
            }

            /* (c) S3 suspend MUST clear RB_ACTIVE, CNTL, RPTR_ADDR, WPTR_POLL, DOORBELL & unmap WB page;
             *     S3 resume MUST re-arm cleanly with fresh owned WB page and execute another fill! */
            if (!bare_gpu_driver_s3_suspend())
                return 4820 + (int)k;
            if (g_mock.amd_rb_cntl != 0u || g_mock.amd_rb_rptr_addr_lo != 0u || g_mock.amd_rb_rptr_addr_hi != 0u ||
                g_mock.amd_rb_wptr_poll_lo != 0u || g_mock.amd_rb_wptr_poll_hi != 0u ||
                (is_r34 && g_mock.amd_rb_active != 0u) || hw_mmu_walk(rptr_wb) != NULL)
                return 4830 + (int)k;
            if (!bare_gpu_driver_s3_resume() || !bare_gpu_driver_caps()->hw_ring_armed ||
                !bare_gpu_driver_fill(g_lfb, 64u, 4u, 2u, 4u, 0x00AABBCCu) || g_mock.spec_rejects != 0u)
                return 4840 + (int)k;
            bare_gpu_driver_teardown();
            if (g_mock.amd_rb_rptr_addr_lo != 0u || g_mock.amd_rb_cntl != 0u || hw_mmu_walk(rptr_wb) != NULL)
                return 4850 + (int)k;

            /* (d) Negative: RPTR_ADDR readback mismatch MUST fail closed BEFORE CP_RB_ACTIVE=1 and clean up! */
            reset_mock(0x0300u, 0x1002u, dev);
            g_mock.amd_cp_halted = true;
            g_mock.amd_rptr_addr_fault = true;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->fw_verified || g_mock.amd_rb_active != 0u || g_mock.amd_rb_cntl != 0u)
                return 4860 + (int)k;
            bare_gpu_driver_teardown();
        }
    }

    /* 105n. P237c: RDNA 3/4 (GC11/GC12) RLC + IMU negative guards, AUTOLOAD_RLC readiness/fault/retention & header fuzzing! */
    {
        static const struct { uint16_t did; uint16_t ip; bool is_apu; uint32_t autoload_idx; } rlc_cases[4] = {
            { 0x7448u, 11u, false, 18u }, /* GC11.0.0 discrete */
            { 0x73F0u, 11u, false, 18u }, /* GC11.0.2 discrete */
            { 0x15BFu, 11u, true,  13u }, /* GC11.0.1 APU */
            { 0x7590u, 12u, false, 14u }, /* GC12.0.0 discrete */
        };
        static uint8_t s_sos[512], s_mes[512], s_pfp[512], s_me[512], s_imu[512], s_rlc[768];
        for (unsigned ci = 0u; ci < 4u; ++ci) {
            const uint16_t dev = rlc_cases[ci].did;
            const uint16_t ip  = rlc_cases[ci].ip;
            const bool apu     = rlc_cases[ci].is_apu;
            const uint16_t psp_ip = (ip == 11u) ? 13u : 14u;
            const uint16_t other_ip = (ip == 11u) ? 12u : 11u;

            build_amd_psp_sos_ucode(s_sos, sizeof(s_sos), psp_ip);
            build_amd_mes_ucode(s_mes, sizeof(s_mes), ip, 0x0000000100001000ull, 0x55550000u);
            build_amd_imu_ucode(s_imu, sizeof(s_imu), ip, 0x61000000u);
            build_amd_rlc_ucode(s_rlc, sizeof(s_rlc), ip, apu, 0x71000000u);
            if (apu) {
                build_amd_cp_v1_ucode(s_pfp, sizeof(s_pfp), ip, 0xA1000000u);
                build_amd_cp_v1_ucode(s_me,  sizeof(s_me),  ip, 0xB2000000u);
            } else {
                build_amd_cp_v2_ucode(s_pfp, sizeof(s_pfp), ip, 0x0007000000003000ull, 0xA1000000u);
                build_amd_cp_v2_ucode(s_me,  sizeof(s_me),  ip, 0x0007000000004000ull, 0xB2000000u);
            }

            /* 105n-1. Missing IMU alone or missing RLC alone MUST fail closed BEFORE PSP ring creation! */
            for (unsigned miss = 0u; miss < 2u; ++miss) {
                reset_mock_base(0x0300u, 0x1002u, dev, false);
                g_mock.amd_cp_halted = true;
                if (!apu) (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PSP_SOS, s_sos, sizeof(s_sos));
                (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_MES, s_mes, sizeof(s_mes));
                (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PFP, s_pfp, sizeof(s_pfp));
                (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_ME,  s_me,  sizeof(s_me));
                if (miss == 0u) (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_RLC, s_rlc, sizeof(s_rlc));
                else            (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_IMU, s_imu, sizeof(s_imu));
                const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (c->hw_ring_armed || c->fw_verified || g_mock.amd_psp_ring_created != 0u)
                    return 5000 + (int)(ci * 2u + miss);
                bare_gpu_driver_teardown();
            }

            /* 105n-2. Swapped GC11/GC12 IP tag in IMU or RLC MUST fail closed BEFORE PSP ring creation! */
            for (unsigned bad = 0u; bad < 2u; ++bad) {
                static uint8_t b_imu[512], b_rlc[768];
                reset_mock_base(0x0300u, 0x1002u, dev, false);
                g_mock.amd_cp_halted = true;
                if (!apu) (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PSP_SOS, s_sos, sizeof(s_sos));
                (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_MES, s_mes, sizeof(s_mes));
                (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_PFP, s_pfp, sizeof(s_pfp));
                (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_ME,  s_me,  sizeof(s_me));
                if (bad == 0u) {
                    build_amd_imu_ucode(b_imu, sizeof(b_imu), other_ip, 0x62000000u);
                    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_IMU, b_imu, sizeof(b_imu));
                    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_RLC, s_rlc, sizeof(s_rlc));
                } else {
                    build_amd_rlc_ucode(b_rlc, sizeof(b_rlc), other_ip, apu, 0x72000000u);
                    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_IMU, s_imu, sizeof(s_imu));
                    (void)bare_gpu_driver_register_fw(BARE_GPU_FW_AMD_RLC, b_rlc, sizeof(b_rlc));
                }
                const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (c->hw_ring_armed || c->fw_verified || g_mock.amd_psp_ring_created != 0u)
                    return 5010 + (int)(ci * 2u + bad);
                bare_gpu_driver_teardown();
            }

            /* 105n-3. AUTOLOAD_RLC (0x21) fence timeout + failing DESTROY_RINGS -> quarantine & ring retention + clean recovery! */
            reset_mock(0x0300u, 0x1002u, dev);
            g_mock.amd_cp_halted = true;
            g_mock.amd_psp_timeout_cmd_idx = rlc_cases[ci].autoload_idx;
            g_mock.amd_psp_destroy_fault = 0x80000001u;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            const uint64_t r_gva = (uint64_t)g_mock.amd_psp_c2pmsg69 | ((uint64_t)g_mock.amd_psp_c2pmsg70 << 32);
            const uint8_t *r_orig = hw_mmu_walk(r_gva);
            if (c->hw_ring_armed || c->fw_verified || !c->quarantined || !r_orig ||
                g_mock.amd_psp_autoload_count != 1u || g_mock.amd_rlc_cntl != 0u)
                return 5020 + (int)ci;
            if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                return 5025 + (int)ci;
            bare_gpu_driver_teardown();
            if (hw_mmu_walk(r_gva) != r_orig || bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 5030 + (int)ci;
            g_mock.amd_psp_timeout_cmd_idx = 0u;
            g_mock.amd_psp_destroy_fault = 0u;
            bare_gpu_driver_teardown();
            if (hw_mmu_walk(r_gva) != NULL || g_live_allocs != 0)
                return 5035 + (int)ci;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || !c->fw_verified || c->quarantined || g_mock.amd_rlc_cntl != 1u)
                return 5040 + (int)ci;
            bare_gpu_driver_teardown();

            /* 105n-4. CP_STAT busy & RLC_RLCS_BOOTLOAD_STATUS hang -> stop RLC, destroy PSP ring, fail closed & recover! */
            for (unsigned h = 0u; h < 2u; ++h) {
                reset_mock(0x0300u, 0x1002u, dev);
                g_mock.amd_cp_halted = true;
                if (h == 0u) g_mock.amd_cp_stat_busy = true;
                else         g_mock.amd_rlc_boot_hang = true;
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (c->hw_ring_armed || c->fw_verified || g_mock.amd_rlc_cntl != 0u ||
                    g_mock.amd_psp_ring_destroyed != 1u || g_mock.amd_mes_cntl_writes != 0u || g_live_allocs != 0)
                    return 5050 + (int)(ci * 2u + h);
                g_mock.amd_cp_stat_busy = false;
                g_mock.amd_rlc_boot_hang = false;
                bare_gpu_driver_teardown();
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (!c->hw_ring_armed || !c->fw_verified || g_mock.amd_rlc_cntl != 1u)
                    return 5060 + (int)(ci * 2u + h);
                bare_gpu_driver_teardown();
            }

            /* 105n-5. RLC_SRM_CNTL bus fault (0xFFFFFFFF) -> stop RLC, destroy PSP ring, fail closed & recover! */
            reset_mock(0x0300u, 0x1002u, dev);
            g_mock.amd_cp_halted = true;
            g_mock.amd_rlc_srm_fault = true;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (c->hw_ring_armed || c->fw_verified || g_mock.amd_rlc_cntl != 0u ||
                g_mock.amd_psp_ring_destroyed != 1u || g_mock.amd_mes_cntl_writes != 0u || g_live_allocs != 0)
                return 5070 + (int)ci;
            g_mock.amd_rlc_srm_fault = false;
            bare_gpu_driver_teardown();
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || !c->fw_verified || g_mock.amd_rlc_srm_cntl != 3u)
                return 5075 + (int)ci;
            bare_gpu_driver_teardown();

            /* 105n-7. Unverified RLC stop (0xFFFFFFFF read OR disable write ignored) on S3 suspend & cold-boot rollback:
             *         MUST reject suspend, quarantine, keep PSP ring & VM mapped across repeat S3/resume/teardown/probe,
             *         and cleanly stop + unmap + re-arm once the fault clears! */
            for (unsigned mode = 0u; mode < 2u; ++mode) {
                /* (a) S3 suspend RLC stop fault */
                reset_mock(0x0300u, 0x1002u, dev);
                g_mock.amd_cp_halted = true;
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                const uint64_t s3_r_gva = (uint64_t)g_mock.amd_psp_c2pmsg69 | ((uint64_t)g_mock.amd_psp_c2pmsg70 << 32);
                const uint8_t *s3_r_orig = hw_mmu_walk(s3_r_gva);
                if (!c->hw_ring_armed || !s3_r_orig || g_mock.amd_rlc_cntl != 1u)
                    return 5100 + (int)(ci * 2u + mode);
                if (mode == 0u) g_mock.amd_rlc_cntl_read_fault = true;
                else            g_mock.amd_rlc_stop_ignore = true;
                if (bare_gpu_driver_s3_suspend() || !c->quarantined || c->hw_ring_armed ||
                    (g_mock.amd_rlc_cntl & 1u) == 0u || g_mock.amd_psp_ring_destroyed != 0u ||
                    (g_mock.amd_vm_ctx0_cntl & 1u) == 0u || hw_mmu_walk(s3_r_gva) != s3_r_orig)
                    return 5110 + (int)(ci * 2u + mode);
                /* Repeat S3 suspend/resume/teardown/probe while fault persists MUST stay quarantined & mapped! */
                if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                    return 5120 + (int)(ci * 2u + mode);
                bare_gpu_driver_teardown();
                if (hw_mmu_walk(s3_r_gva) != s3_r_orig || (g_mock.amd_vm_ctx0_cntl & 1u) == 0u ||
                    bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                    return 5130 + (int)(ci * 2u + mode);
                /* Clear fault -> bounded recovery MUST stop RLC, destroy PSP ring, unmap VM, and allow clean re-probe! */
                g_mock.amd_rlc_cntl_read_fault = false;
                g_mock.amd_rlc_stop_ignore = false;
                bare_gpu_driver_teardown();
                if ((g_mock.amd_rlc_cntl & 1u) != 0u || g_mock.amd_rlc_srm_cntl != 0u ||
                    g_mock.amd_psp_ring_destroyed != 1u || (g_mock.amd_vm_ctx0_cntl & 1u) != 0u ||
                    hw_mmu_walk(s3_r_gva) != NULL || g_live_allocs != 0)
                    return 5140 + (int)(ci * 2u + mode);
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (!c->hw_ring_armed || !c->fw_verified || c->quarantined || g_mock.amd_rlc_cntl != 1u)
                    return 5150 + (int)(ci * 2u + mode);
                bare_gpu_driver_teardown();

                /* (b) Cold-boot rollback RLC stop fault (RLC_SRM_CNTL fault while RLC cannot be verified stopped) */
                reset_mock(0x0300u, 0x1002u, dev);
                g_mock.amd_cp_halted = true;
                g_mock.amd_rlc_srm_fault = true;
                if (mode == 0u) g_mock.amd_rlc_cntl_read_fault = true;
                else            g_mock.amd_rlc_stop_ignore = true;
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                const uint64_t rb_r_gva = (uint64_t)g_mock.amd_psp_c2pmsg69 | ((uint64_t)g_mock.amd_psp_c2pmsg70 << 32);
                const uint8_t *rb_r_orig = hw_mmu_walk(rb_r_gva);
                if (c->hw_ring_armed || c->fw_verified || !c->quarantined || !rb_r_orig ||
                    g_mock.amd_psp_ring_destroyed != 0u || (g_mock.amd_vm_ctx0_cntl & 1u) == 0u)
                    return 5160 + (int)(ci * 2u + mode);
                g_mock.amd_rlc_srm_fault = false;
                g_mock.amd_rlc_cntl_read_fault = false;
                g_mock.amd_rlc_stop_ignore = false;
                bare_gpu_driver_teardown();
                if ((g_mock.amd_rlc_cntl & 1u) != 0u || g_mock.amd_psp_ring_destroyed != 1u ||
                    hw_mmu_walk(rb_r_gva) != NULL || g_live_allocs != 0)
                    return 5170 + (int)(ci * 2u + mode);
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (!c->hw_ring_armed || !c->fw_verified || c->quarantined)
                    return 5180 + (int)(ci * 2u + mode);
                bare_gpu_driver_teardown();
            }
        }

        /* 105n-6. Malformed imu_firmware_header_v1_0 (7 mutations w/ valid CRC32) & rlc_firmware_header_v2_2/v2_3 (8 mutations)! */
        static const struct { uint32_t word, val; } imu_muts[7] = {
            {  1u, 32u         }, /* truncated header (< 48 B) */
            {  8u, 0u          }, /* zero IRAM size */
            { 10u, 0u          }, /* zero DRAM size */
            { 11u, 0u          }, /* DRAM overlaps IRAM */
            { 11u, 256u        }, /* DRAM starts at EOF */
            { 10u, 0xFFFFFFFCu }, /* 32-bit wraparound DRAM size */
            {  8u, 64u         }, /* non-contiguous gap between IRAM & DRAM */
        };
        static uint8_t ibuf[512];
        for (unsigned m = 0u; m < 7u; ++m) {
            build_amd_imu_ucode(ibuf, sizeof(ibuf), 11u, 0x63000000u);
            mock_put32(ibuf + imu_muts[m].word * 4u, imu_muts[m].val);
            mock_put32(ibuf + 0x1Cu, bare_gpu_fw_crc32(ibuf + 32u, sizeof(ibuf) - 32u));
            BareGpuFwParsed ip_out; zero_mem(&ip_out, sizeof(ip_out));
            if (bare_gpu_fw_parse_amd(BARE_GPU_FW_AMD_IMU, ibuf, sizeof(ibuf), &ip_out) || ip_out.valid)
                return 5080 + (int)m;
        }
        static const struct { uint32_t off, val; } rlc_muts[8] = {
            { 0x08u, 0x00030001u }, /* wrong hdr_major=1 (must be 2) */
            { 0x04u, 160u        }, /* truncated v2.3 header (< 204 B) */
            { 0x14u, 0u          }, /* zero RLC_G size */
            { 0x88u, 256u        }, /* GPM overlaps RLC_G */
            { 0x88u, 324u        }, /* gap between RLC_G and GPM */
            { 0xA4u, 32u         }, /* total slice bytes < EOF (gap after DRAM) */
            { 0xA4u, 0xFFFFFFFCu }, /* 32-bit wraparound DRAM size */
            { 0x18u, 258u        }, /* unaligned RLC_G offset */
        };
        static uint8_t rbuf[768];
        for (unsigned m = 0u; m < 8u; ++m) {
            build_amd_rlc_ucode(rbuf, sizeof(rbuf), 11u, false, 0x73000000u);
            mock_put32(rbuf + rlc_muts[m].off, rlc_muts[m].val);
            BareGpuFwParsed rp_out; zero_mem(&rp_out, sizeof(rp_out));
            if (bare_gpu_fw_parse_amd(BARE_GPU_FW_AMD_RLC, rbuf, sizeof(rbuf), &rp_out) || rp_out.valid)
                return 5090 + (int)m;
        }
    }

    /* 107. P238a: Separate command admission from hardware ownership on submission timeout,
     *      quiesce before reporting suspend success or unmapping fence/VM/IOMMU, retain mappings
     *      on unconfirmed stop across repeat suspend/resume/teardown/probe, recover cleanly, and
     *      cover mixed 2D/3D engine use across AMD (6860/7310/7448/7590), Intel Xe, and NVIDIA! */
    {
        const uint64_t fence_gva = 24578ull * 4096ull;
        static const uint16_t p238_amd_dids[4] = { 0x6860u, 0x7310u, 0x7448u, 0x7590u };
        WgpuTriangleCommand tri107; zero_mem(&tri107, sizeof(tri107));
        tri107.color_offset = 0x220000u; tri107.color_pitch = 64u;
        tri107.width = 16u; tri107.height = 16u; tri107.pixel_bytes = 4u;
        tri107.color = 0xFF336699u;
        tri107.vertices[0].x = 0u;   tri107.vertices[0].y = 0u;
        tri107.vertices[1].x = 240u; tri107.vertices[1].y = 0u;
        tri107.vertices[2].x = 0u;   tri107.vertices[2].y = 240u;

        for (unsigned ci = 0u; ci < 4u; ++ci) {
            const uint16_t did = p238_amd_dids[ci];
            const bool is_rdna34 = (ci >= 2u);

            /* 107a. Timeout -> S3 suspend quiesces CP/MES/RLC/PSP & unmaps fence page before returning true,
             *       then teardown + reprobe cleanly recovers and completes normal 2D + 3D work! */
            reset_mock(0x0300u, 0x1002u, did);
            g_mock.amd_cp_halted = true;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            const uint8_t *fence_orig = hw_mmu_walk(fence_gva);
            if (!c->hw_ring_armed || !fence_orig || g_mock.amd_cp_halted)
                return 5200 + (int)ci;
            if (!bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x11223344u))
                return 5205 + (int)ci;
            if (*(uint32_t *)(g_lfb + 0x200000u) != 0x11223344u || c->hw_completions != 1u)
                return 5210 + (int)ci;
            /* Drop next fill -> timeout quarantines admission ONLY, keeps HW owned & fence mapped */
            g_mock.suppress_doorbell = true;
            if (bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0xAABBCCDDu))
                return 5215 + (int)ci;
            if (c->hw_ring_armed || !c->quarantined || c->hw_completions != 1u ||
                *(uint32_t *)(g_lfb + 0x200000u) != 0x11223344u || hw_mmu_walk(fence_gva) != fence_orig)
                return 5220 + (int)ci;
            /* While quarantined & un-quiesced, admission is closed, resume fails, reprobe stays quarantined! */
            g_mock.suppress_doorbell = false;
            if (bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x55667788u) ||
                bare_gpu_driver_triangle(g_lfb, &tri107, NULL) ||
                bare_gpu_driver_s3_resume() ||
                bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed ||
                hw_mmu_walk(fence_gva) != fence_orig)
                return 5225 + (int)ci;
            /* S3 suspend MUST quiesce live engines AND unmap fence page before reporting success! */
            if (!bare_gpu_driver_s3_suspend())
                return 5230 + (int)ci;
            if (!g_mock.amd_cp_halted || (g_mock.amd_vm_ctx0_cntl & 1u) != 0u ||
                hw_mmu_walk(fence_gva) != NULL ||
                (is_rdna34 && (g_mock.amd_rlc_cntl != 0u || g_mock.amd_psp_ring_destroyed != 1u || g_mock.amd_rb_active != 0u)))
                return 5235 + (int)ci;
            /* Teardown + reprobe recovers cleanly -> normal 2D fill + 3D triangle work again! */
            bare_gpu_driver_teardown();
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || c->quarantined || g_mock.amd_cp_halted)
                return 5240 + (int)ci;
            if (!bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x55AA1122u) ||
                *(uint32_t *)(g_lfb + 0x200000u) != 0x55AA1122u ||
                !bare_gpu_driver_triangle(g_lfb, &tri107, NULL) ||
                *(uint32_t *)(g_lfb + 0x220000u) != 0xFF336699u)
                return 5245 + (int)ci;
            bare_gpu_driver_teardown();

            /* 107b. Timeout -> direct teardown() MUST halt CP before unmapping fence page, and recover on reprobe! */
            reset_mock(0x0300u, 0x1002u, did);
            g_mock.amd_cp_halted = true;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || !bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x10203040u))
                return 5250 + (int)ci;
            g_mock.suppress_doorbell = true;
            if (bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0xDEADBEEFu) || !c->quarantined)
                return 5255 + (int)ci;
            g_mock.suppress_doorbell = false;
            bare_gpu_driver_teardown();
            if (!g_mock.amd_cp_halted || (g_mock.amd_vm_ctx0_cntl & 1u) != 0u ||
                hw_mmu_walk(fence_gva) != NULL || g_live_allocs != 0 ||
                (is_rdna34 && (g_mock.amd_rlc_cntl != 0u || g_mock.amd_psp_ring_destroyed != 1u)))
                return 5260 + (int)ci;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || c->quarantined ||
                !bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x22446688u) ||
                *(uint32_t *)(g_lfb + 0x200000u) != 0x22446688u)
                return 5265 + (int)ci;
            bare_gpu_driver_teardown();

            /* 107c. Timeout + unconfirmed CP halt -> MUST fail suspend, retain fence & VM across repeat
             *       suspend/resume/teardown/probe, then cleanly stop, unmap & recover once halt fault clears! */
            reset_mock(0x0300u, 0x1002u, did);
            g_mock.amd_cp_halted = true;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            fence_orig = hw_mmu_walk(fence_gva);
            if (!c->hw_ring_armed || !fence_orig ||
                !bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x13579BDFu))
                return 5270 + (int)ci;
            g_mock.suppress_doorbell = true;
            if (bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x2468ACE0u))
                return 5275 + (int)ci;
            g_mock.suppress_doorbell = false;
            g_mock.amd_legacy_halt_fail = true;
            if (bare_gpu_driver_s3_suspend() || g_mock.amd_cp_halted ||
                (g_mock.amd_vm_ctx0_cntl & 1u) == 0u || hw_mmu_walk(fence_gva) != fence_orig)
                return 5280 + (int)ci;
            if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                return 5285 + (int)ci;
            bare_gpu_driver_teardown();
            if (hw_mmu_walk(fence_gva) != fence_orig || (g_mock.amd_vm_ctx0_cntl & 1u) == 0u ||
                bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 5290 + (int)ci;
            /* Clear halt fault -> teardown/suspend now halts CP, unmaps fence, and reprobe re-arms! */
            g_mock.amd_legacy_halt_fail = false;
            bare_gpu_driver_teardown();
            if (!g_mock.amd_cp_halted || (g_mock.amd_vm_ctx0_cntl & 1u) != 0u ||
                hw_mmu_walk(fence_gva) != NULL || g_live_allocs != 0)
                return 5295 + (int)ci;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || c->quarantined ||
                !bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0xCAFEBABEu) ||
                *(uint32_t *)(g_lfb + 0x200000u) != 0xCAFEBABEu)
                return 5300 + (int)ci;
            bare_gpu_driver_teardown();
        }

        /* 107d. Mixed-engine timeout (Intel Xe BCS 2D timeout & RCS 3D timeout) + NVIDIA Ada GSP timeout:
         *       ALL engines (BCS+RCS+GuC / GSP+PFIFO) MUST quiesce & unmap fence on suspend/teardown and recover! */
        for (unsigned dir = 0u; dir < 2u; ++dir) {
            reset_mock(0x0300u, 0x8086u, 0x56A0u);
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            const uint8_t *f_orig = hw_mmu_walk(fence_gva);
            if (!c->hw_ring_armed || !f_orig || !g_mock.intel_guc_ctx_registered || !g_mock.intel_guc_ctb_enabled)
                return 5310 + (int)dir;
            if (!bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x11112222u) ||
                !bare_gpu_driver_triangle(g_lfb, &tri107, NULL))
                return 5314 + (int)dir;
            g_mock.suppress_doorbell = true;
            const bool dropped = (dir == 0u)
                ? bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x33334444u)
                : bare_gpu_driver_triangle(g_lfb, &tri107, NULL);
            g_mock.suppress_doorbell = false;
            if (dropped || !c->quarantined || c->hw_ring_armed || hw_mmu_walk(fence_gva) != f_orig)
                return 5318 + (int)dir;
            /* Ring-stop refusal retains mappings; clearing allows full BCS+RCS+GuC quiesce & reprobe! */
            g_mock.intel_ring_stop_ignore = true;
            if (bare_gpu_driver_s3_suspend() || hw_mmu_walk(fence_gva) != f_orig)
                return 5322 + (int)dir;
            g_mock.intel_ring_stop_ignore = false;
            bare_gpu_driver_teardown();
            if (g_mock.intel_guc_ctx_registered || g_mock.intel_guc_ctb_enabled ||
                (g_mock.intel_rcs_ctl & 1u) != 0u || (g_mock.intel_bcs_ctl & 1u) != 0u ||
                hw_mmu_walk(fence_gva) != NULL || g_mock.spec_rejects != 0u)
                return 5326 + (int)dir;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || c->quarantined ||
                !bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x55556666u) ||
                !bare_gpu_driver_triangle(g_lfb, &tri107, NULL))
                return 5330 + (int)dir;
            bare_gpu_driver_teardown();
        }
        /* NVIDIA Ada GSP timeout -> S3 suspend MUST free/halt GSP & unmap fence page! */
        reset_mock(0x0300u, 0x10DEu, 0x2684u);
        {
            const BareGpuDriverCaps *cn = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            const uint8_t *nf_orig = hw_mmu_walk(fence_gva);
            if (!cn->hw_ring_armed || !nf_orig ||
                !bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x778899AAu))
                return 5335;
            g_mock.suppress_doorbell = true;
            if (bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x11223344u) ||
                !cn->quarantined || hw_mmu_walk(fence_gva) != nf_orig)
                return 5336;
            g_mock.suppress_doorbell = false;
            if (!bare_gpu_driver_s3_suspend() || g_mock.nv_gsp_rpc_frees != 7u ||
                hw_mmu_walk(fence_gva) != NULL || g_live_allocs != 0)
                return 5337;
            bare_gpu_driver_teardown();
            cn = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!cn->hw_ring_armed || cn->quarantined ||
                !bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0xAABB1122u))
                return 5338;
            bare_gpu_driver_teardown();
        }
    }

    /* 108. P238b: 32-bit Fence Rollover (0xFFFFFFFE -> 0xFFFFFFFF -> 1 -> 2, never 0),
     *      Stale High/Zero Fence Rejection, Bounded Timeouts, & Valid 2D/3D Rollover Submissions! */
    {
        /* 108a. Direct BareVelocityBridge 2D & 3D fence rollover (0xFFFFFFFE -> 0xFFFFFFFF -> 1 -> 2, and 0 -> 1) */
        static const struct { uint16_t v, d; } roll_devs[6] = {
            { 0x1002u, 0x6860u }, { 0x1002u, 0x7310u }, { 0x1002u, 0x7448u },
            { 0x1002u, 0x7590u }, { 0x8086u, 0x56A0u }, { 0x10DEu, 0x2684u },
        };
        static uint32_t st108[1024];
        for (unsigned k = 0u; k < 6u; ++k) {
            BareVelocityBridge br;
            if (!bare_velocity_bridge_init(&br, roll_devs[k].v, roll_devs[k].d,
                                           0x00000000ull, 0x04000000ull, 0x05000000ull, 0x06002000ull))
                return 5350 + (int)k;
            bare_velocity_bridge_set_state_buffers(&br, 0x06003000ull, st108, 0x06004000ull);
            WgpuRectCommand rc; zero_mem(&rc, sizeof(rc));
            rc.op = WGPU_RECT_FILL; rc.pixel_bytes = 4u; rc.width = 4u; rc.height = 4u;
            rc.dst.pitch = 64u; rc.color = 0x12345678u;
            uint32_t pkt[512];
            /* Seed at 0xFFFFFFFE: 2D rect must advance 0xFFFFFFFE -> 0xFFFFFFFF -> 1 -> 2 (never 0!) */
            br.next_fence = 0xFFFFFFFEu;
            if (bare_velocity_bridge_encode_wgpu_rect(&br, &rc, pkt, 512u) == 0u || br.next_fence != 0xFFFFFFFFu)
                return 5360 + (int)k;
            if (bare_velocity_bridge_encode_wgpu_rect(&br, &rc, pkt, 512u) == 0u || br.next_fence != 1u)
                return 5370 + (int)k;
            if (bare_velocity_bridge_encode_wgpu_rect(&br, &rc, pkt, 512u) == 0u || br.next_fence != 2u)
                return 5380 + (int)k;
            /* Seed at 0 (invalid): 2D rect must normalize 0 -> 1 and advance to 2! */
            br.next_fence = 0u;
            if (bare_velocity_bridge_encode_wgpu_rect(&br, &rc, pkt, 512u) == 0u || br.next_fence != 2u)
                return 5390 + (int)k;
            /* Same rollover & zero-normalization on 3D triangle encoder! */
            WgpuTriangleCommand tc; zero_mem(&tc, sizeof(tc));
            tc.color_pitch = 64u; tc.width = 16u; tc.height = 16u; tc.pixel_bytes = 4u; tc.color = 0xFF00FF00u;
            tc.vertices[1].x = 128u; tc.vertices[2].y = 128u;
            BareGpuShaderKind sk = BARE_SHADER_FLAT_COLOR;
            br.next_fence = 0xFFFFFFFEu;
            if (bare_velocity_bridge_encode_wgpu_tri_addrs(&br, &tc, NULL, 0ull, 0ull, 0ull, &sk, pkt, 512u) == 0u ||
                br.next_fence != 0xFFFFFFFFu)
                return 5400 + (int)k;
            if (bare_velocity_bridge_encode_wgpu_tri_addrs(&br, &tc, NULL, 0ull, 0ull, 0ull, &sk, pkt, 512u) == 0u ||
                br.next_fence != 1u)
                return 5410 + (int)k;
            if (bare_velocity_bridge_encode_wgpu_tri_addrs(&br, &tc, NULL, 0ull, 0ull, 0ull, &sk, pkt, 512u) == 0u ||
                br.next_fence != 2u)
                return 5420 + (int)k;
            br.next_fence = 0u;
            if (bare_velocity_bridge_encode_wgpu_tri_addrs(&br, &tc, NULL, 0ull, 0ull, 0ull, &sk, pkt, 512u) == 0u ||
                br.next_fence != 2u)
                return 5430 + (int)k;
        }

        /* 108b. Runtime stale high/matching/zero fence values on BOTH 2D (fill, copy) AND 3D (triangle)
         *       across all 4 AMD chips (6860, 7310, 7448, 7590), Intel Xe (56A0), and NVIDIA Ada (2684):
         *       - Pre-existing stale high value (0xFFFFFFFF / 0x7FFFFFFF / expected_fence) before dropped submit
         *       - Stale high/zero value written during dropped doorbell (0xFFFFFFFF / 0x7FFFFFFF / 0)
         *       - MUST time out boundedly, leave pixels & hw_completions unchanged, quarantine, and quiesce!
         *       - Valid 2D fill, 2D copy, and 3D triangle with pre-existing 0xFFFFFFFF MUST still succeed! */
        const uint64_t fence_gva = 24578ull * 4096ull;
        for (unsigned k = 0u; k < 6u; ++k) {
            /* Positive: pre-existing 0xFFFFFFFF in fence page (rollover residue) + VALID 2D fill, 2D copy, 3D tri */
            reset_mock(0x0300u, roll_devs[k].v, roll_devs[k].d);
            if (roll_devs[k].v == 0x1002u) g_mock.amd_cp_halted = true;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            uint32_t *fp = (uint32_t *)hw_mmu_walk(fence_gva);
            if (!c->hw_ring_armed || !fp)
                return 5440 + (int)k;
            fp[0] = 0xFFFFFFFFu;
            if (!bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x1234ABCDu) ||
                *(uint32_t *)(g_lfb + 0x200000u) != 0x1234ABCDu || c->hw_completions != 1u || fp[0] != 1u)
                return 5450 + (int)k;
            fp[0] = 0xFFFFFFFFu;
            WgpuRectCommand cp; zero_mem(&cp, sizeof(cp));
            cp.op = WGPU_RECT_COPY; cp.pixel_bytes = 4u; cp.width = 4u; cp.height = 4u;
            cp.src.offset = 0x200000u; cp.src.pitch = 64u;
            cp.dst.offset = 0x240000u; cp.dst.pitch = 64u;
            if (!bare_gpu_driver_copy(g_lfb, &cp) ||
                *(uint32_t *)(g_lfb + 0x240000u) != 0x1234ABCDu || c->hw_completions != 2u || fp[0] != 2u)
                return 5460 + (int)k;
            fp[0] = 0xFFFFFFFFu;
            WgpuTriangleCommand t108; zero_mem(&t108, sizeof(t108));
            t108.color_offset = 0x260000u; t108.color_pitch = 64u;
            t108.width = 16u; t108.height = 16u; t108.pixel_bytes = 4u;
            t108.color = 0xFF4488CCu;
            t108.vertices[1].x = 240u; t108.vertices[2].y = 240u;
            if (!bare_gpu_driver_triangle(g_lfb, &t108, NULL) ||
                *(uint32_t *)(g_lfb + 0x260000u) != 0xFF4488CCu || c->hw_completions != 3u || fp[0] != 3u)
                return 5470 + (int)k;
            bare_gpu_driver_teardown();

            /* Negative: 3 ops (0=2D fill, 1=2D copy, 2=3D tri) x 2 stale modes (pre-set 0xFFFFFFFF vs on-drop stale high) */
            for (unsigned op_kind = 0u; op_kind < 3u; ++op_kind) {
                for (unsigned smode = 0u; smode < 2u; ++smode) {
                    reset_mock(0x0300u, roll_devs[k].v, roll_devs[k].d);
                    if (roll_devs[k].v == 0x1002u) g_mock.amd_cp_halted = true;
                    c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                    fp = (uint32_t *)hw_mmu_walk(fence_gva);
                    if (!c->hw_ring_armed || !fp)
                        return 5480 + (int)(k * 6u + op_kind * 2u + smode);
                    /* Baseline valid fill first */
                    if (!bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x0A0B0C0Du))
                        return 5520 + (int)(k * 6u + op_kind * 2u + smode);
                    *(uint32_t *)(g_lfb + 0x240000u) = 0x55555555u;
                    *(uint32_t *)(g_lfb + 0x260000u) = 0x66666666u;
                    const uint32_t comp_before = c->hw_completions;
                    const uint64_t t_before = fake_us;
                    fp[0] = (smode == 0u) ? 0xFFFFFFFFu : 0x7FFFFFFFu;
                    g_mock.suppress_doorbell = true;
                    if (smode == 1u) {
                        g_mock.stale_fence_on_drop = true;
                        g_mock.stale_fence_val = (op_kind == 2u) ? 0x00000000u : 0xFFFFFFFFu;
                    }
                    bool res = false;
                    if (op_kind == 0u)
                        res = bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0xDEADBEEFu);
                    else if (op_kind == 1u)
                        res = bare_gpu_driver_copy(g_lfb, &cp);
                    else
                        res = bare_gpu_driver_triangle(g_lfb, &t108, NULL);
                    const uint64_t elapsed_us = fake_us - t_before;
                    g_mock.suppress_doorbell = false;
                    g_mock.stale_fence_on_drop = false;
                    if (res || !c->quarantined || c->hw_ring_armed || c->hw_completions != comp_before ||
                        elapsed_us < 50000ull || elapsed_us > 100000ull)
                        return 5560 + (int)(k * 6u + op_kind * 2u + smode);
                    if (*(uint32_t *)(g_lfb + 0x200000u) != 0x0A0B0C0Du ||
                        *(uint32_t *)(g_lfb + 0x240000u) != 0x55555555u ||
                        *(uint32_t *)(g_lfb + 0x260000u) != 0x66666666u)
                        return 5600 + (int)(k * 6u + op_kind * 2u + smode);
                    /* Suspend MUST still quiesce HW and unmap fence page cleanly! */
                    if (!bare_gpu_driver_s3_suspend() || hw_mmu_walk(fence_gva) != NULL)
                        return 5640 + (int)(k * 6u + op_kind * 2u + smode);
                    bare_gpu_driver_teardown();
                }
            }
        }
    }

    /* 109. P238i: Intel GuC Suspend/Deregister/CONTROL_CTB Failures, Verification, Retention,
     *      Bounded Retry, Staged Recovery & Clean Reprobe across ALL 9 Xe Silicon Families! */
    {
        const uint64_t fence_gva = 24578ull * 4096ull;
        static const uint16_t xe9_devs[9] = {
            0x9A49u, /* TGL (Xe-LP) */
            0x4C8Au, /* RKL (Xe-LP) */
            0x4905u, /* DG1 (Xe-LP) */
            0x46A6u, /* ADL (Xe-LP) */
            0x56A0u, /* DG2 (Xe-HPG) */
            0x7D55u, /* MTL (Xe-HPG) */
            0x6420u, /* LNL (Xe2) */
            0xE20Bu, /* BMG (Xe2) */
            0xB080u, /* PTL (Xe3) */
        };
        static uint8_t guc_fw109[128u + 4096u + 384u];
        zero_mem(guc_fw109, sizeof(guc_fw109));
        mock_put32(guc_fw109 + 0x00u, 6u); mock_put32(guc_fw109 + 0x04u, 0xE1u);
        mock_put32(guc_fw109 + 0x08u, 0x00010000u); mock_put32(guc_fw109 + 0x10u, 0x8086u);
        mock_put32(guc_fw109 + 0x18u, (uint32_t)(sizeof(guc_fw109) / 4u) + 96u + 1u);
        mock_put32(guc_fw109 + 0x1Cu, 96u); mock_put32(guc_fw109 + 0x20u, 96u); mock_put32(guc_fw109 + 0x24u, 1u);

        WgpuTriangleCommand t109; zero_mem(&t109, sizeof(t109));
        t109.color_offset = 0x220000u; t109.color_pitch = 64u;
        t109.width = 16u; t109.height = 16u; t109.pixel_bytes = 4u;
        t109.color = 0xFF77AAEEu;
        t109.vertices[1].x = 240u; t109.vertices[2].y = 240u;

        for (unsigned k = 0u; k < 9u; ++k) {
            /* 109a. Cold probe -> stall CTB + reject CONTROL_CTB -> suspend MUST return false,
             *       retain fence mapping while ctx_registered & ctb_enabled stay true, protect repeat
             *       suspend/resume/teardown/probe, then staged recovery (stall off -> deregister drains,
             *       reject off -> CTB disables & fence unmaps) + clean reprobe & 2D/3D submit! */
            reset_mock(0x0300u, 0x8086u, xe9_devs[k]);
            g_mock.intel_guc_ready = false;
            if (!bare_gpu_driver_register_fw(BARE_GPU_FW_INTEL_GUC, guc_fw109, sizeof(guc_fw109)))
                return 5700 + (int)k;
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            const uint8_t *f_orig = hw_mmu_walk(fence_gva);
            if (!c->hw_ring_armed || !f_orig || !g_mock.intel_guc_ctx_registered || !g_mock.intel_guc_ctb_enabled)
                return 5710 + (int)k;
            if (!bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x11223344u) ||
                !bare_gpu_driver_triangle(g_lfb, &t109, NULL) || g_mock.intel_guc_sched_submits == 0u)
                return 5720 + (int)k;
            /* Inject BOTH CTB stall AND CONTROL_CTB rejection */
            g_mock.intel_guc_ctb_stall = true;
            g_mock.intel_guc_reject_ctb = true;
            if (bare_gpu_driver_s3_suspend() || !c->quarantined || c->hw_ring_armed ||
                !g_mock.intel_guc_ctx_registered || !g_mock.intel_guc_ctb_enabled ||
                hw_mmu_walk(fence_gva) != f_orig || g_mock.spec_rejects != 0u)
                return 5730 + (int)k;
            /* Repeat suspend/resume/teardown/probe while faults persist MUST retain fence & stay quarantined! */
            if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                return 5740 + (int)k;
            bare_gpu_driver_teardown();
            if (hw_mmu_walk(fence_gva) != f_orig || !g_mock.intel_guc_ctx_registered ||
                !g_mock.intel_guc_ctb_enabled || bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                return 5750 + (int)k;
            /* Staged recovery step 1: clear CTB stall ONLY -> deregister drains, CONTROL_CTB(0) still rejected! */
            g_mock.intel_guc_ctb_stall = false;
            if (bare_gpu_driver_s3_suspend() || g_mock.intel_guc_ctx_registered ||
                g_mock.intel_guc_dereg_count == 0u || !g_mock.intel_guc_ctb_enabled ||
                hw_mmu_walk(fence_gva) != f_orig || g_mock.spec_rejects != 0u)
                return 5760 + (int)k;
            /* Staged recovery step 2: clear CONTROL_CTB rejection -> CTB disables, rings stop, fence unmaps! */
            g_mock.intel_guc_reject_ctb = false;
            if (!bare_gpu_driver_s3_suspend() || g_mock.intel_guc_ctx_registered ||
                g_mock.intel_guc_ctb_enabled || (g_mock.intel_rcs_ctl & 1u) != 0u ||
                (g_mock.intel_bcs_ctl & 1u) != 0u || hw_mmu_walk(fence_gva) != NULL ||
                g_mock.spec_rejects != 0u)
                return 5770 + (int)k;
            /* Clean teardown + reprobe MUST re-arm and execute normal 2D & 3D commands! */
            bare_gpu_driver_teardown();
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || c->quarantined || !g_mock.intel_guc_ctx_registered ||
                !g_mock.intel_guc_ctb_enabled ||
                !bare_gpu_driver_fill(g_lfb + 0x200000u, 64u, 8u, 8u, 4u, 0x55667788u) ||
                *(uint32_t *)(g_lfb + 0x200000u) != 0x55667788u ||
                !bare_gpu_driver_triangle(g_lfb, &t109, NULL) ||
                *(uint32_t *)(g_lfb + 0x220000u) != 0xFF77AAEEu ||
                g_mock.spec_rejects != 0u)
                return 5780 + (int)k;
            bare_gpu_driver_teardown();

            /* 109b. Stall CTB ONLY (reject_ctb == false) -> MUST NOT prematurely disable CTB while ctx is
             *       still registered; clearing stall drains deregister then cleanly disables CTB! */
            reset_mock(0x0300u, 0x8086u, xe9_devs[k]);
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            f_orig = hw_mmu_walk(fence_gva);
            if (!c->hw_ring_armed || !f_orig)
                return 5790 + (int)k;
            g_mock.intel_guc_ctb_stall = true;
            if (bare_gpu_driver_s3_suspend() || !g_mock.intel_guc_ctx_registered ||
                !g_mock.intel_guc_ctb_enabled || hw_mmu_walk(fence_gva) != f_orig)
                return 5800 + (int)k;
            g_mock.intel_guc_ctb_stall = false;
            bare_gpu_driver_teardown();
            if (g_mock.intel_guc_ctx_registered || g_mock.intel_guc_ctb_enabled ||
                hw_mmu_walk(fence_gva) != NULL || g_mock.spec_rejects != 0u)
                return 5810 + (int)k;
            c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || c->quarantined || g_mock.spec_rejects != 0u)
                return 5820 + (int)k;
            bare_gpu_driver_teardown();
        }
    }

    /* 110. P238d+e Permanent Regressions:
     *      110a: NVIDIA GSP-RM FREE drop/error S3 shutdown retention & clean recovery (1f02/2204/2684/2b85)
     *      110b: NVIDIA HS ACR unload mbox/hang & v1 SEC2 UNLOAD drop retention & recovery (13c2/1b80/1d81)
     *      110c: Intel Xe GuC SCHED_CONTEXT failure after RING_TAIL write quarantine & recovery (9a49/56a0/6420/b080)
     *      110d: NVIDIA Tesla NV502D (0x502D) HW 2D solid fill (16/32bpp, boundaries, padding, S3, negative guards) */
    {
        const uint64_t fence_gva = 0x06002000ull;

        /* 110a. NVIDIA GSP-RM FREE timeout & RM status error across all 4 GSP families */
        static const uint16_t gsp110_devs[4] = { 0x1F02u, 0x2204u, 0x2684u, 0x2B85u };
        for (unsigned i = 0u; i < 4u; ++i) {
            for (unsigned mode = 0u; mode < 2u; ++mode) {
                reset_mock(0x0300u, 0x10DEu, gsp110_devs[i]);
                g_mock.nv_gsp_ready = false;
                const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                const uint8_t *f_orig = hw_mmu_walk(fence_gva);
                if (!c->hw_ring_armed || !c->fw_verified || !f_orig || g_mock.nv_gsp_handle_cnt != 7u ||
                    !bare_gpu_driver_fill(g_lfb + 4096u, 64u, 4u, 4u, 4u, 0x11223344u))
                    return 5830 + (int)(i * 2u + mode);
                if (mode == 0u) g_mock.nv_gsp_drop_rpc = true;
                else            g_mock.nv_gsp_fail_free = true;
                if (bare_gpu_driver_s3_suspend() || !c->quarantined || c->hw_ring_armed ||
                    hw_mmu_walk(fence_gva) != f_orig || g_mock.nv_gsp_handle_cnt == 0u || g_live_allocs == 0)
                    return 5840 + (int)(i * 2u + mode);
                if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                    return 5850 + (int)(i * 2u + mode);
                bare_gpu_driver_teardown();
                if (hw_mmu_walk(fence_gva) != f_orig || bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                    return 5860 + (int)(i * 2u + mode);
                g_mock.nv_gsp_drop_rpc = false;
                g_mock.nv_gsp_fail_free = false;
                bare_gpu_driver_teardown();
                if (g_mock.nv_gsp_handle_cnt != 0u || !g_mock.nv_gsp_halted_on_teardown ||
                    hw_mmu_walk(fence_gva) != NULL || g_live_allocs != 0)
                    return 5870 + (int)(i * 2u + mode);
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (!c->hw_ring_armed || !c->fw_verified || c->quarantined ||
                    !bare_gpu_driver_fill(g_lfb + 4096u, 64u, 4u, 4u, 4u, 0x55667788u) ||
                    mock_get32(g_lfb + 4096u) != 0x55667788u)
                    return 5880 + (int)(i * 2u + mode);
                bare_gpu_driver_teardown();
            }
        }

        /* 110b. NVIDIA HS ACR unload mbox/hang (v0+v1) & v1 SEC2 UNLOAD drop-reply retention & recovery */
        static const uint16_t acr110_devs[3] = { 0x13C2u, 0x1B80u, 0x1D81u };
        for (unsigned i = 0u; i < 3u; ++i) {
            const unsigned nmodes = (i == 0u) ? 2u : 3u;
            for (unsigned mode = 0u; mode < nmodes; ++mode) {
                reset_mock(0x0300u, 0x10DEu, acr110_devs[i]);
                g_mock.nv_fecs_ready = false;
                const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                const uint8_t *f_orig = hw_mmu_walk(fence_gva);
                if (!c->hw_ring_armed || !c->fw_verified || !f_orig || !g_mock.nv_acr_authenticated ||
                    g_mock.nv_wpr1_limit == 0ull ||
                    !bare_gpu_driver_fill(g_lfb + 4096u, 64u, 4u, 4u, 4u, 0x22334455u))
                    return 5890 + (int)(i * 4u + mode);
                if (mode == 0u)      g_mock.nv_acr_fail_mbox = true;
                else if (mode == 1u) g_mock.nv_acr_hang = true;
                else                 g_mock.nv_sec2_drop_reply = true;
                if (bare_gpu_driver_s3_suspend() || !c->quarantined || c->hw_ring_armed ||
                    hw_mmu_walk(fence_gva) != f_orig || !g_mock.nv_acr_authenticated || g_mock.nv_wpr1_limit == 0ull)
                    return 5910 + (int)(i * 4u + mode);
                if (bare_gpu_driver_s3_suspend() || bare_gpu_driver_s3_resume())
                    return 5930 + (int)(i * 4u + mode);
                bare_gpu_driver_teardown();
                if (hw_mmu_walk(fence_gva) != f_orig || bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed)
                    return 5950 + (int)(i * 4u + mode);
                g_mock.nv_acr_fail_mbox = false;
                g_mock.nv_acr_hang = false;
                g_mock.nv_sec2_drop_reply = false;
                bare_gpu_driver_teardown();
                if (g_mock.nv_acr_authenticated || g_mock.nv_wpr1_limit != 0ull || g_mock.nv_sec2_rtos_running ||
                    hw_mmu_walk(fence_gva) != NULL || g_live_allocs != 0)
                    return 5970 + (int)(i * 4u + mode);
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (!c->hw_ring_armed || !c->fw_verified || c->quarantined ||
                    !bare_gpu_driver_fill(g_lfb + 4096u, 64u, 4u, 4u, 4u, 0x66778899u) ||
                    mock_get32(g_lfb + 4096u) != 0x66778899u)
                    return 5990 + (int)(i * 4u + mode);
                bare_gpu_driver_teardown();
            }
        }

        /* 110c. Intel Xe GuC SCHED_CONTEXT failure after RING_TAIL write (status error & full H2G backpressure) */
        static const uint16_t xe110_devs[4] = { 0x9A49u, 0x56A0u, 0x6420u, 0xB080u };
        WgpuTriangleCommand t110; zero_mem(&t110, sizeof(t110));
        t110.color_offset = 0x220000u; t110.color_pitch = 256u; t110.width = 16u; t110.height = 16u;
        t110.pixel_bytes = 4u; t110.color = 0xFF336699u;
        t110.vertices[0].x = 16u; t110.vertices[0].y = 16u;
        t110.vertices[1].x = 200u; t110.vertices[1].y = 16u;
        t110.vertices[2].x = 16u; t110.vertices[2].y = 200u;
        for (unsigned i = 0u; i < 4u; ++i) {
            for (unsigned mode = 0u; mode < 2u; ++mode) {
                reset_mock(0x0300u, 0x8086u, xe110_devs[i]);
                const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                const uint8_t *f_orig = hw_mmu_walk(fence_gva);
                uint32_t *h2g_desc = (uint32_t *)hw_mmu_walk(g_mock.intel_guc_h2g_desc_gva);
                if (!c->hw_ring_armed || !c->fw_verified || !f_orig || !h2g_desc)
                    return 6010 + (int)(i * 2u + mode);
                g_mock.intel_guc_ctb_stall = true;
                uint32_t saved_tail = h2g_desc[1];
                if (mode == 0u) {
                    h2g_desc[2] = 1u; /* GUC_CTB_STATUS_OVERFLOW */
                } else {
                    /* Simulate full H2G ring (backpressure exhaustion) */
                    h2g_desc[1] = (h2g_desc[0] + 1023u) % 1024u;
                }
                if (bare_gpu_driver_triangle(g_lfb, &t110, NULL) || !c->quarantined || c->hw_ring_armed)
                    return 6020 + (int)(i * 2u + mode);
                if (bare_gpu_driver_fill(g_lfb + 4096u, 64u, 4u, 4u, 4u, 0xAABBCCDDu))
                    return 6030 + (int)(i * 2u + mode);
                if (bare_gpu_driver_s3_suspend() || hw_mmu_walk(fence_gva) != f_orig)
                    return 6040 + (int)(i * 2u + mode);
                h2g_desc[2] = 0u;
                h2g_desc[1] = saved_tail;
                g_mock.intel_guc_ctb_stall = false;
                bare_gpu_driver_teardown();
                if (g_mock.intel_guc_ctx_registered || g_mock.intel_guc_ctb_enabled || hw_mmu_walk(fence_gva) != NULL)
                    return 6050 + (int)(i * 2u + mode);
                c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                if (!c->hw_ring_armed || c->quarantined ||
                    !bare_gpu_driver_triangle(g_lfb, &t110, NULL))
                    return 6060 + (int)(i * 2u + mode);
                bare_gpu_driver_teardown();
            }
        }

        /* 110d. NVIDIA Tesla NV502D (0x502D) HW 2D Solid Fill (G80 + G84/G92/G98/GT200):
         *       32bpp & 16bpp odd-width fills, untouched surround/padding sentinels, mixed COPY(0x5039)+3D(0x5097),
         *       S3 suspend/resume, and negative bounds/alignment/RAMHT rejections */
        static const uint16_t tesla110_devs[5] = { 0x0191u, 0x05E0u, 0x05E2u, 0x0611u, 0x06E4u };
        for (unsigned i = 0u; i < 5u; ++i) {
            reset_mock(0x0300u, 0x10DEu, tesla110_devs[i]);
            const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
            if (!c->hw_ring_armed || !c->can_2d_fill || !(c->profile.caps & BARE_GPU_CAP_RECT_FILL))
                return 6070 + (int)i;
            /* 32bpp fill with sentinel padding before, between rows, and after */
            uint8_t *dst32 = g_lfb + 0x140000u;
            for (unsigned b = 0u; b < 1024u; ++b) dst32[b] = 0xA5u;
            const unsigned e0 = g_mock.exec_2d_count;
            if (!bare_gpu_driver_fill(dst32 + 64u, 64u, 5u, 3u, 4u, 0x11223344u) ||
                g_mock.exec_2d_count != e0 + 1u || g_mock.spec_rejects != 0u)
                return 6080 + (int)i;
            for (unsigned b = 0u; b < 64u; ++b)
                if (dst32[b] != 0xA5u) return 6085 + (int)i;
            for (unsigned y = 0u; y < 3u; ++y) {
                for (unsigned x = 0u; x < 5u; ++x)
                    if (mock_get32(dst32 + 64u + y * 64u + x * 4u) != 0x11223344u) return 6090 + (int)i;
                for (unsigned pad = 20u; pad < 64u; ++pad)
                    if (dst32[64u + y * 64u + pad] != 0xA5u) return 6095 + (int)i;
            }
            for (unsigned b = 64u + 3u * 64u; b < 512u; ++b)
                if (dst32[b] != 0xA5u) return 6100 + (int)i;

            /* 16bpp RGB565 odd-width (7x3) fill with sentinel padding */
            uint8_t *dst16 = g_lfb + 0x150000u;
            for (unsigned b = 0u; b < 512u; ++b) dst16[b] = 0x5Au;
            if (!bare_gpu_driver_fill(dst16 + 32u, 32u, 7u, 3u, 2u, 0xF81Fu) ||
                g_mock.exec_2d_count != e0 + 2u || g_mock.spec_rejects != 0u)
                return 6105 + (int)i;
            for (unsigned y = 0u; y < 3u; ++y) {
                for (unsigned x = 0u; x < 7u; ++x)
                    if (*(uint16_t *)(dst16 + 32u + y * 32u + x * 2u) != 0xF81Fu) return 6110 + (int)i;
                for (unsigned pad = 14u; pad < 32u; ++pad)
                    if (dst16[32u + y * 32u + pad] != 0x5Au) return 6115 + (int)i;
            }

            /* S3 suspend/resume + post-S3 fill + NV5039 copy + NV5097 triangle on same channel */
            if (!bare_gpu_driver_s3_suspend() || !bare_gpu_driver_s3_resume())
                return 6120 + (int)i;
            if (!bare_gpu_driver_fill(dst32 + 64u, 64u, 4u, 2u, 4u, 0xAABBCCDDu) ||
                mock_get32(dst32 + 64u + 64u + 12u) != 0xAABBCCDDu || g_mock.spec_rejects != 0u)
                return 6125 + (int)i;
            WgpuRectCommand cp110; zero_mem(&cp110, sizeof(cp110));
            cp110.op = WGPU_RECT_COPY; cp110.pixel_bytes = 4u; cp110.width = 4u; cp110.height = 2u;
            cp110.src.offset = 0x140040u; cp110.src.pitch = 64u;
            cp110.dst.offset = 0x160000u; cp110.dst.pitch = 64u;
            zero_mem(g_lfb + 0x160000u, 256u);
            if (!bare_gpu_driver_copy(g_lfb, &cp110) ||
                mock_get32(g_lfb + 0x160000u + 64u + 12u) != 0xAABBCCDDu ||
                !bare_gpu_driver_triangle(g_lfb, &t110, NULL) || g_mock.spec_rejects != 0u)
                return 6130 + (int)i;

            /* Negative encoder bounds: width > 65535, misaligned dst, 40-bit VA overflow -> return 0 */
            BareGpuRectOp bad_op; zero_mem(&bad_op, sizeof(bad_op));
            uint32_t tmp_pkt[64];
            bad_op.is_fill = true; bad_op.bpp = 4u; bad_op.width_px = 65536u; bad_op.height_px = 1u;
            bad_op.dst_pitch = 65536u * 4u; bad_op.dst_gpu = 0x02000000ull; bad_op.fence_gpu = fence_gva; bad_op.fence_value = 1u;
            if (bare_gpu_encode_rect(&c->profile, &bad_op, tmp_pkt, 64u) != 0u) return 6135 + (int)i;
            bad_op.width_px = 4u; bad_op.dst_pitch = 16u; bad_op.dst_gpu = 0x02000002ull; /* misaligned 4B */
            if (bare_gpu_encode_rect(&c->profile, &bad_op, tmp_pkt, 64u) != 0u) return 6140 + (int)i;
            bad_op.dst_gpu = (1ull << 40); /* > 40-bit Tesla VA */
            if (bare_gpu_encode_rect(&c->profile, &bad_op, tmp_pkt, 64u) != 0u) return 6145 + (int)i;

            /* Negative runtime RAMHT handle rejection on NV502D fill */
            g_mock.nv_reject_ramht_handle = true;
            if (bare_gpu_driver_fill(dst32 + 64u, 64u, 4u, 2u, 4u, 0xCAFEBABEu) ||
                g_mock.spec_rejects == 0u || !c->quarantined)
                return 6150 + (int)i;
            bare_gpu_driver_teardown();
        }
    }

    return 0;
}

static int check_gen9_list(void)
{
    static BareVelocityBridge b;
    static uint32_t state[1025], expected[29][30], packet[512];
    static WgpuTextureTriangleCommand items[30];
    b.profile.vendor = BARE_GPU_VENDOR_INTEL;
    b.profile.arch = BARE_GPU_INTEL_GEN9;
    b.ready = b.shaders_ready = true;
    b.state_cpu_ptr = state;
    b.state_gpu_addr = 0x300000;
    b.shader_gpu_addr = 0x400000;
    b.fence_gpu_addr = 0x500000;
    state[1024] = 0x87654321;
    for (unsigned i = 0; i < 29; ++i) {
        WgpuTriangleCommand *t = &items[i].triangle;
        WgpuTriangleTexture *x = &items[i].texture;
        t->color_pitch = 1280;
        t->width = 640;
        t->height = 480;
        t->flags = WGPU_TRIANGLE_GOURAUD;
        t->color = i * 0x050403u;
        x->width = x->height = 64;
        x->pitch = 128;
        x->flags = WGPU_TEXTURE_MODULATE;
        for (unsigned j = 0; j < 3; ++j) {
            t->vertices[j].x = i*100 + (j == 1 ? 64 : 0);
            t->vertices[j].y = i*110 + (j == 2 ? 80 : 0);
            x->vertices[j].q = i + j + 1;
            x->vertices[j].u = j * 256;
        }
        if (!bare_velocity_bridge_encode_wgpu_tri_addrs(&b,t,x,0x100000,0,0x200000,NULL,packet,512)) return 1;
        for (unsigned j = 0; j < 30; ++j) expected[i][j] = state[128+j];
    }
#define LIST_DRAW(n) bare_velocity_bridge_encode_wgpu_tri_list(&b, items, n, \
        0x100000, 0, 0x200000, NULL, packet, 512)
    for (unsigned n = 2; n <= 29; ++n) {
        unsigned before = b.next_fence;
        size_t len = LIST_DRAW(n);
        if (!len || b.next_fence != before + 1 || state[1024] != 0x87654321) return 2;
        unsigned found = 0;
        for (size_t j = 0; j + 4 < len; ++j) {
            if (packet[j] == 0x78080003 && packet[j+4] == 120*n) ++found;
            if (packet[j] == 0x7b000005 && packet[j+1] == 4 && packet[j+2] == 3*n) ++found;
        }
        if (found != 2) return 3;
        for (unsigned i = 0; i < n; ++i)
            for (unsigned j = 0; j < 30; ++j)
                if (state[128+i*30+j] != expected[i][j]) return 4;
    }
    WgpuColorWindow full = {.width = 640, .height = 480, .color_pitch = 1280};
    for (unsigned i = 0; i < 29; ++i) {
        items[i].triangle.pixel_bytes = 2;
        items[i].texture.flags |= WGPU_TEXTURE_FOG;
        items[i].texture.vertices[1].q |= 0x80ff0000u;
    }
    if (bare_gen9_resident_prefix(items, 29, &full, 1280) != 27 ||
        LIST_DRAW(28) || !LIST_DRAW(1) || !LIST_DRAW(27) || state[1024] != 0x87654321) return 20;
    for (unsigned i = 0; i < 27; ++i) {
        const uint32_t *v = state + 128 + i * 33;
        if (v[10] || v[21] != 0x3f800000u || v[32]) return 21;
        for (unsigned j = 0; j < 30; ++j)
            if (v[j + j/10] != expected[i][j]) return 22;
    }
    items[7].texture.vertices[1].q ^= 0x01000000u;
    if (bare_gen9_resident_prefix(items, 27, &full, 1280) != 7 || LIST_DRAW(8)) return 23;
    if (!bare_gpu_shader_build(&b.profile, BARE_SHADER_TEX2D_MODULATE, &b.shaders[BARE_SHADER_TEX2D_MODULATE])) return 27;
    const BareGpuShaderProgram *ps = &b.shaders[BARE_SHADER_TEX2D_MODULATE];
    uint32_t kernel[512];
    const uint8_t rgb[3] = {255,128,0};
    if (bare_gpu_gen9_fog_kernel(ps, kernel, ps->dword_count + 39, rgb) ||
        !bare_gpu_gen9_fog_kernel(ps, kernel, 512, rgb)) return 24;
    if (kernel[ps->dword_count + 3] != 0xbf800000u ||
        kernel[ps->dword_count + 15] != 0xbf008081u) return 25;
    for (unsigned j = 0; j < 4; ++j)
        if (kernel[ps->dword_count + 36 + j] != ps->code[ps->dword_count - 4 + j]) return 26;
    for (unsigned i = 0; i < 29; ++i) {
        items[i].texture.flags &= ~WGPU_TEXTURE_FOG;
        items[i].texture.vertices[1].q &= 65535u;
    }
    unsigned fence = b.next_fence;
    if (LIST_DRAW(30)) return 5;
    items[1].texture.offset = 4096;
    if (LIST_DRAW(2)) return 6;
    items[1].texture.offset = 0;
    items[1].triangle.flags |= WGPU_TRIANGLE_BLEND_ADDITIVE;
    if (LIST_DRAW(2)) return 7;
    items[1].triangle.flags = items[0].triangle.flags;
    items[1].texture.vertices[0].q = 0;
    if (LIST_DRAW(2) || b.next_fence != fence) return 8;
#undef LIST_DRAW
    WgpuColorWindow win = {.width = 640, .height = 480, .color_pitch = 1280};
    items[1].texture.vertices[0].q = 1;
    for (unsigned i = 0; i < 29; ++i) items[i].triangle.pixel_bytes = 2;
    if (bare_gen9_resident_prefix(items, 30, &win, 1280) != 29) return 9;
    items[5].triangle.depth_offset = 4096;
    if (bare_gen9_resident_prefix(items, 29, &win, 1280) != 5) return 10;
    items[4].texture.flags ^= WGPU_TEXTURE_MODULATE;
    if (bare_gen9_resident_prefix(items, 29, &win, 1280) != 4) return 11;
    items[3].triangle.vertices[2].x = 640 * WGPU_TRIANGLE_SUBPIXEL + 1;
    if (bare_gen9_resident_prefix(items, 29, &win, 1280) != 3) return 12;
    items[2].triangle.vertices[2] = items[2].triangle.vertices[1];
    if (bare_gen9_resident_prefix(items, 29, &win, 1280) != 2) return 13;
    win.x = 1;
    if (bare_gen9_resident_prefix(items, 29, &win, 1280) != 1) return 14;
    return 0;
}

void start(void) {
    const int list_error = check_gen9_list();
    if (list_error) ExitProcess(15000 + list_error);
    ExitProcess((unsigned)run_all_tests());
}
