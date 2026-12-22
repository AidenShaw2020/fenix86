/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Classic VT-x backend for processors without EPT, included by vmx.c. */
#include <stdlib.h>

extern bool bare_classic_host(void);
extern bool bare_classic_timer_open(void);
extern void bare_classic_timer_arm(void);
extern bool bare_classic_timer_finish(void);
extern void bare_classic_timer_close(void);
static _Alignas(4096) uint32_t classic_pd[1024], classic_pt[1024];
static _Alignas(4096) uint8_t classic_code[4096];
static bool classic_write(const BareVmxControls *c)
{
#define CW(k, v)                                                                                             \
    do {                                                                                                     \
        if (vmx_vmwrite((k), (v))) {                                                                         \
            return false;                                                                                    \
        }                                                                                                    \
    } while (0)
    CW(VMCS_PIN_CTLS, c->pin);
    CW(VMCS_PROC_CTLS, c->primary);
    if (c->secondary)
        CW(VMCS_PROC_CTLS2, c->secondary);
    CW(VMCS_EXIT_CTLS, c->exit);
    CW(VMCS_ENTRY_CTLS, c->entry);
    CW(VMCS_EXCEPTION_BITMAP, UINT32_MAX);
    CW(VMCS_PF_ERR_MASK, 0);
    CW(VMCS_PF_ERR_MATCH, 0);
    CW(VMCS_CR3_TARGET_COUNT, 0);
    CW(VMCS_EXIT_MSR_STORE_COUNT, 0);
    CW(VMCS_EXIT_MSR_LOAD_COUNT, 0);
    CW(VMCS_ENTRY_MSR_LOAD_COUNT, 0);
    CW(VMCS_ENTRY_INTR_INFO, 0);
    CW(VMCS_LINK_POINTER, UINT64_MAX);
    CW(VMCS_CR0_MASK, UINT32_MAX);
    CW(VMCS_CR4_MASK, UINT32_MAX);
    CW(VMCS_CR0_SHADOW, 0x80010031u);
    CW(VMCS_CR4_SHADOW, 0);
    CW(VMCS_GUEST_CR0, 0x80010039u);
    CW(VMCS_GUEST_CR3, (uintptr_t)classic_pd);
    CW(VMCS_GUEST_CR4, CR4_VMXE);
    CW(VMCS_GUEST_DR7, 0x400);
    CW(VMCS_GUEST_RSP, 0x2000);
    CW(VMCS_GUEST_RIP, 0x1000);
    CW(VMCS_GUEST_RFLAGS, 2);
    for (unsigned i = 0; i < 6; i++) {
        CW(VMCS_GUEST_ES_SEL + 2 * i, i == 1 ? 11 : 19);
        CW(VMCS_GUEST_ES_BASE + 2 * i, 0);
        CW(VMCS_GUEST_ES_LIMIT + 2 * i, UINT32_MAX);
        CW(VMCS_GUEST_ES_AR + 2 * i, i == 1 ? 0xc0fb : 0xc0f3);
    }
    CW(VMCS_GUEST_LDTR_SEL, 0);
    CW(VMCS_GUEST_LDTR_BASE, 0);
    CW(VMCS_GUEST_LDTR_LIMIT, 0);
    CW(VMCS_GUEST_LDTR_AR, 0x10000);
    CW(VMCS_GUEST_TR_SEL, 24);
    CW(VMCS_GUEST_TR_BASE, 0);
    CW(VMCS_GUEST_TR_LIMIT, 103);
    CW(VMCS_GUEST_TR_AR, 0x8b);
    CW(VMCS_GUEST_GDTR_BASE, 0);
    CW(VMCS_GUEST_GDTR_LIMIT, 0);
    CW(VMCS_GUEST_IDTR_BASE, 0);
    CW(VMCS_GUEST_IDTR_LIMIT, 0);
    CW(VMCS_GUEST_INTERRUPTIBILITY, 0);
    CW(VMCS_GUEST_ACTIVITY, 0);
    CW(VMCS_GUEST_PENDING_DBG, 0);
    CW(VMCS_GUEST_DEBUGCTL, 0);
    CW(VMCS_GUEST_SYSENTER_CS, 0);
    CW(VMCS_GUEST_SYSENTER_ESP, 0);
    CW(VMCS_GUEST_SYSENTER_EIP, 0);
    return true;
}

/* A single read-only user page. No physical RAM from the PC is exposed. */
#include "wgpu_cpu.h"
static PC *classic_pc;
static uint32_t classic_cache_caps;
static void classic_probe(PC *pc)
{
    BareVmxControls ctl;
    if ((uintptr_t)classic_code > UINT32_MAX || (uintptr_t)classic_pt > UINT32_MAX ||
        (uintptr_t)classic_pd > UINT32_MAX)
        return;
    if (open_session_mode(&ctl, false, true))
        return;
    static const uint8_t test[] = {0xb8, 0x34, 0x12, 0, 0,    0x40, 0x0f, 0xa2, 0xb9,
                                   0,    0,    0x20, 0, 0xe2, 0xfe, 0x0f, 0xa2};
    memcpy(classic_code, test, sizeof(test));
    classic_pd[0] = (uintptr_t)classic_pt | 7;
    classic_pt[1] = (uintptr_t)classic_code | 5;
    guest_regs_t regs = {0};
    if (classic_write(&ctl) && bare_classic_host()) {
        if (!bare_classic_timer_open()) {
            (void)bare_vmx_close();
            return;
        }
        if (!vmx_run(&regs, 0) && vmx_vmread(VMCS_EXIT_REASON) == 10 && regs.rax == 0x1235 &&
            vmx_vmread(VMCS_GUEST_RIP) == 0x1006) {
            /* Check the deadline independently before trusting guest code. */
            if (!vmx_vmwrite(VMCS_GUEST_RIP, 0x1008)) {
                bare_classic_timer_arm();
                int failed = vmx_run(&regs, 1);
                bool fired = bare_classic_timer_finish();
                if (!failed && fired && vmx_vmread(VMCS_EXIT_REASON) == EXIT_EXTERNAL_INTR &&
                    vmx_vmread(VMCS_GUEST_RIP) == 0x100d && regs.rcx && regs.rcx < 0x200000) {
                    uint32_t host[4];
                    cpuid(1, 0, host);
                    classic_cache_caps = wgpu_cpu_native_caps(host[1], host[3]);
                    classic_pc = pc;
                    memset(classic_pd, 0, sizeof(classic_pd));
                    return;
                }
            }
        }
        bare_classic_timer_close();
    }
    (void)bare_vmx_close();
}
#include "vmx_shadow.h"
#include "../efi/src/guest_video_range.h"
#include "vga.h"

/* CPL0 uses the interpreter on pre-EPT hosts. Share the private driver
 * contract with hardware slices without changing architectural CPUID. */
uint32_t bare_classic_cache_caps(const CPUI386 *cpu)
{
    return classic_pc && cpu == classic_pc->cpu && classic_pc->wgpu ? classic_cache_caps : 0;
}

void bare_classic_flush_line(CPUI386 *cpu, uint32_t physical)
{
    PC *pc = classic_pc;
    if (!(bare_classic_cache_caps(cpu) & WGPU_CPU_FLUSH64))
        return;
    /* Never use an untranslated guest pointer or touch device registers.
     * Only RAM and validated guest video windows have CPU cache lines. */
    const vm_t desc = {.a20_enabled = true, .ram_size = cpu->phys_mem_size};
    GuestVideoWindow view = {0};
    physical &= ~63u;
    if (physical < desc.ram_size && desc.ram_size - physical >= 64 &&
        !(physical >= 0xa0000 && physical < 0x100000)) {
        __asm__ volatile("clflush (%0)" :: "r"(cpu->phys_mem + physical) : "memory");
        return;
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (guest_video_range(&desc, pc, i != 0, &view) && physical - view.base < view.size) {
            __asm__ volatile("clflush (%0)" :: "r"(view.memory + (physical - view.base)) : "memory");
            return;
        }
    }
}
enum { CLASSIC_TABLES = 12, CLASSIC_EXTRA = 36 };
static _Alignas(4096) uint32_t shadow_tables[CLASSIC_TABLES][1024];
static unsigned shadow_count;
static uint32_t (*extra_tables)[1024];
static bool extra_checked;

static unsigned classic_capacity(void)
{
    return CLASSIC_TABLES + (extra_tables ? CLASSIC_EXTRA : 0);
}

/* Avoid growing the BIOS runtime image. The single VM owns this pool
 * for its lifetime. Keep the static tables if low RAM is unavailable. */
static void classic_expand(void)
{
    if (extra_checked)
        return;
    extra_checked = true;
    const size_t bytes = CLASSIC_EXTRA * 4096u;
    void *block = malloc(bytes + 4095);
    if (!block)
        return;
    uintptr_t base = classic_table_base((uintptr_t)block, bytes);
    if (!base) {
        free(block);
        return;
    }
    extra_tables = (uint32_t (*)[1024])base;
}

/* One bit per physical 4 KiB page. Allocate once on the first paged
 * slice so flat guests and the two embedded BIOS images need no bitmap. */
static uint8_t *protected_pages;

static void protect_tables(const ClassicMemory *m, bool set)
{
    if (!m->paging)
        return;
    const uint32_t *pd = (const uint32_t *)(m->ram + m->root);
    for (unsigned i = 0; i < 1024; i++) {
        uint32_t entry = pd[i];
        if ((entry & 0x81) != 1)
            continue;
        uint8_t *b = protected_pages + (entry >> 15);
        if (set)
            *b |= 1u << ((entry >> 12) & 7);
        else
            *b = 0;
    }
}
static bool shadow_map(const ClassicMemory *m, uint32_t linear, bool write)
{
    unsigned di = linear >> 22, ti = (linear >> 12) & 1023;
    uint32_t page;
    bool rw;
    if (!classic_translate(m, linear, &page, &rw) || (write && !rw))
        return false;
    uintptr_t host = classic_host(m, page);
    if ((host & 4095) || host > UINT32_MAX)
        return false;
    if (!classic_pd[di]) {
        if (shadow_count == classic_capacity())
            return false;
        unsigned slot = shadow_count++;
        uint32_t *p = slot < CLASSIC_TABLES ? shadow_tables[slot] : extra_tables[slot - CLASSIC_TABLES];
        if ((uintptr_t)p > UINT32_MAX)
            return false;
        classic_fill_shadow(m, p, di, ti);
        classic_pd[di] = (uint32_t)(uintptr_t)p | 7;
        return p[ti] && (!write || (p[ti] & 2));
    }
    uint32_t *pt = (uint32_t *)(uintptr_t)(classic_pd[di] & ~4095u);
    if (pt[ti] && (!write || (pt[ti] & 2)))
        return false;
    pt[ti] = (uint32_t)host | (rw ? 7 : 5);
    return true;
}

extern void classic_fpu_export(FPU *, uint8_t *);
extern void classic_fpu_import(FPU *, const uint8_t *);
static _Alignas(16) uint8_t host_area[512], guest_area[512] = {[24] = 0x80, [25] = 0x1f};
static bool classic_load(const WyseCpuState *s)
{
    CW(VMCS_GUEST_CR0, 0x80010031u | (s->cr0 & 14));
    CW(VMCS_CR0_SHADOW, s->cr0);
    CW(VMCS_CR4_SHADOW, 0);
    /* Win9x user code queries selectors. An unusable LDT or an empty
     * GDT can silently return a different result instead of exiting.
     * Keep the descriptor pages out of the shadow mappings so that
     * descriptor accesses are handled by the interpreter. */
    const bool user = (s->seg[SEG_CS].sel & 3u) == 3 && (s->cr0 & 0x80000000u);
    const bool ldt = user && !(s->seg[SEG_LDT].ar & 0x10000u);
    CW(VMCS_GUEST_GDTR_LIMIT, user ? s->gdt_limit : 0);
    CW(VMCS_GUEST_IDTR_LIMIT, 0);
    CW(VMCS_GUEST_GDTR_BASE, user ? s->gdt_base : 0);
    CW(VMCS_GUEST_IDTR_BASE, 0);
    CW(VMCS_GUEST_LDTR_SEL, ldt ? s->seg[SEG_LDT].sel : 0);
    CW(VMCS_GUEST_LDTR_BASE, ldt ? s->seg[SEG_LDT].base : 0);
    CW(VMCS_GUEST_LDTR_LIMIT, ldt ? s->seg[SEG_LDT].limit : 0);
    CW(VMCS_GUEST_LDTR_AR, ldt ? s->seg[SEG_LDT].ar : 0x10000u);
    CW(VMCS_GUEST_RIP, s->eip);
    CW(VMCS_GUEST_RSP, s->gpr[4]);
    CW(VMCS_GUEST_RFLAGS, s->eflags);
    CW(VMCS_GUEST_INTERRUPTIBILITY, 0);
    CW(VMCS_GUEST_PENDING_DBG, 0);
    for (unsigned i = 0; i < 6; i++) {
        CW(VMCS_GUEST_ES_SEL + 2 * i, s->seg[i].sel);
        CW(VMCS_GUEST_ES_BASE + 2 * i, s->seg[i].base);
        CW(VMCS_GUEST_ES_LIMIT + 2 * i, s->seg[i].limit);
        CW(VMCS_GUEST_ES_AR + 2 * i, s->seg[i].ar);
    }
    return true;
}
#undef CW

extern bool bare_classic_planar(PC *, guest_regs_t *, uint32_t);

/* Flat supervisor code may run independently of the display mode.
 * Only RAM translations survive a slice. VGA and PCI apertures must
 * still exit even if the guest changed video modes between slices. */
static bool classic_flat_guest(const CPUI386 *cpu)
{
    return cpu->cpl == 0 && (session.controls.secondary & PROC2_WBINVD_EXIT) &&
           !(cpu->cr0 & 0x80000000u) && cpu->next_ip >= 0x100000 &&
           !cpu->seg[SEG_CS].base && !cpu->seg[SEG_SS].base && !cpu->seg[SEG_DS].base;
}

static bool classic_planar_mode(VGAState *v)
{
    return v && !vga_vbe_on(v) && !(v->sr[4] & 8) &&
           (v->gr[6] & 15) == 5 && (v->gr[5] & 0x60) == 0x40;
}

static bool classic_step(PC *pc)
{
    CPUI386 *cpu = pc->cpu;
    const bool flat = classic_flat_guest(cpu);
    if ((!flat && cpu->cpl != 3) || cpu->halt || (cpu->intr && (cpu->flags & 512)) || cpu->code16 || !(cpu->cr0 & 1) ||
        cpu->a20_mask != UINT32_MAX || (cpu->flags & 0x20100u) || (cpu->dr[7] & 255) ||
        cpu->phys_mem_size < 4096 || cpu->phys_mem != (uint8_t *)pc->phys_mem ||
        cpu->phys_mem_size != pc->phys_mem_size)
        return false;
    WyseCpuState s = {0};
    cpui386_export_state(cpu, &s);
    guest_regs_t regs = {0};
    uint64_t slots[8];
    for (unsigned i = 0; i < 8; i++)
        slots[i] = s.gpr[i];
    memcpy(&regs, slots, sizeof(slots));
    if ((cpu->cr0 >> 31) && !protected_pages) {
        protected_pages = calloc(1, 1u << 17);
        if (!protected_pages)
            return false;
    }
    ClassicMemory m = {cpu->phys_mem,     (uint32_t)cpu->phys_mem_size,
                       cpu->cr3 & ~4095u, !!(cpu->cr0 >> 31),
                       protected_pages,   NULL,
                       s.gdt_base, s.gdt_limit, s.seg[SEG_LDT].base,
                       s.seg[SEG_LDT].limit, !(s.seg[SEG_LDT].ar & 0x10000u), 0, 0, NULL};
    /* Only the emulated VGA linear framebuffer. Recheck PCI conflicts
     * on every paged entry and discard mappings after each slice. */
    if (m.paging && pc->vga) {
        const vm_t desc = {.a20_enabled = true, .ram_size = m.size};
        GuestVideoWindow view = {0};
        if (guest_video_range(&desc, pc, false, &view) &&
            (uintptr_t)view.memory <= UINT32_MAX - (view.size - 1)) {
            m.lfb_base = view.base;
            m.lfb_size = view.size;
            m.lfb = view.memory;
            /* Direct stores do not increment the emulated VRAM write counter. */
            __atomic_store_n(&pc->vga->direct_vram, true, __ATOMIC_RELEASE);
        }
    }
    VGAState *v = pc->vga;
    if (!flat && v && v->vga_ram && !((uintptr_t)v->vga_ram & 4095) && v->vga_ram_size >= 65536 &&
        v->vga_ram_capacity >= 65536 && !vga_vbe_on(v) && vga_chain4_simple(v)) {
        m.chain4 = v->vga_ram;
        __atomic_store_n(&v->direct_vram, true, __ATOMIC_RELEASE);
    }
    if (m.paging && !classic_ram_page(&m, m.root))
        return false;
    if (m.paging)
        classic_expand();
    protect_tables(&m, true);
    /* Flat mappings depend only on RAM. Never carry paged translations
     * across exits to the interpreter or across device changes. */
    static uint8_t *flat_ram;
    static uint32_t flat_size;
    if (!flat || flat_ram != m.ram || flat_size != m.size || shadow_count == classic_capacity()) {
        memset(classic_pd, 0, sizeof(classic_pd));
        shadow_count = 0;
        flat_ram = flat ? m.ram : NULL;
        flat_size = m.size;
    }
    uint32_t ip = s.seg[SEG_CS].base + s.eip;
    classic_touch(&m, ip, false);
    uint32_t page;
    bool writable;
    if (!classic_translate(&m, ip, &page, &writable) || !classic_ram_page(&m, page) ||
        (classic_host(&m, page) & 4095) || classic_host(&m, page) > UINT32_MAX) {
        protect_tables(&m, false);
        return false;
    }
    if (!classic_pd[ip >> 22] && !shadow_map(&m, ip, false)) {
        protect_tables(&m, false);
        return false;
    }
    shadow_map(&m, s.seg[SEG_SS].base + s.gpr[4], false);
    static ClassicHints hints;
    classic_hints_select(&hints, &m);
    for (unsigned i = 0; i < hints.used; ++i) {
        uint32_t hint = classic_hint_at(&hints, i);
        /* Reserve four tables for new demand faults. */
        if (!classic_pd[hint >> 22] && shadow_count >= classic_capacity() - 4)
            continue;
        uint32_t dir = classic_pd[hint >> 22];
        if (dir && ((uint32_t *)(uintptr_t)(dir & ~4095u))[(hint >> 12) & 1023])
            continue;
        (void)shadow_map(&m, hint, false);
    }
    if (!cpu->fpu || !classic_load(&s)) {
        protect_tables(&m, false);
        return false;
    }
    uintptr_t old_cr2;
    __asm__ volatile("mov %%cr2,%0" : "=r"(old_cr2));
    classic_fpu_export(cpu->fpu, guest_area);
    unsigned entered = 0;
    uint32_t exit = 0;
    bool video = false, consumed = false;
    for (unsigned retry = 0; retry < 24; retry++) {
        bare_classic_timer_arm();
        __asm__ volatile("fxsave %0" : "=m"(host_area)::"memory");
        __asm__ volatile("fxrstor %0" ::"m"(guest_area) : "memory");
        int failed = vmx_run(&regs, 1);
        __asm__ volatile("fxsave %0" : "=m"(guest_area)::"memory");
        __asm__ volatile("fxrstor %0" ::"m"(host_area) : "memory");
        bool fired = bare_classic_timer_finish();
        if (failed)
            break;
        exit = vmx_vmread(VMCS_EXIT_REASON);
        if (exit >> 31)
            break;
        entered++;
        consumed = false;
        if (fired)
            break;
        /* Keep the same virtual clock as pc/i386.c and retain interception.
         * Resuming here avoids rebuilding the shadow tables for every timer
         * read. The usual exit budget and pending IRQ checks still apply. */
        if (exit == EXIT_RDTSC &&
            classic_clock_exit(s.cr4, vmx_vmread(VMCS_EXIT_INSTR_LEN),
                               vmx_vmread(VMCS_GUEST_INTERRUPTIBILITY), vmx_vmread(VMCS_GUEST_RFLAGS))) {
            extern uint64_t time_us_64(void);
            uint32_t rip = vmx_vmread(VMCS_GUEST_RIP);
            uint64_t stamp = time_us_64();
            if (vmx_vmwrite(VMCS_GUEST_RIP, (uint32_t)(rip + 2)))
                break;
            regs.rax = (uint32_t)stamp;
            regs.rdx = stamp >> 32;
            consumed = true;
            if (cpu->intr)
                break;
            continue;
        }
        /* DOS renderers switch write planes between spans. Keep port
         * interception enabled and use the same virtual bus as EPT. */
        if (flat && exit == EXIT_IO && classic_planar_mode(v)) {
            uint32_t q = vmx_vmread(VMCS_EXIT_QUALIFICATION);
            unsigned port = q >> 16;
            if ((port == 0x3c4 || port == 0x3c5) && !(q & 0x38) &&
                (q & 7) <= (0x3c5 - port)) {
                vm_t io = {.regs = regs, .exit_reason = EXIT_IO, .exit_qual = q,
                           .exit_instr_len = vmx_vmread(VMCS_EXIT_INSTR_LEN)};
                if (bare_vmx_scalar_io(&io, &cpu->cb)) {
                    consumed = true;
                    if (classic_planar_mode(v) && !cpu->intr)
                        continue;
                }
            }
            break;
        }
        if (exit != EXIT_EXCEPTION_NMI)
            break;
        unsigned vec = vmx_vmread(VMCS_EXIT_INTR_INFO) & 255;
        if (vec != 14)
            break;
        uint32_t addr = vmx_vmread(VMCS_EXIT_QUALIFICATION);
        bool write = (vmx_vmread(VMCS_EXIT_INTR_ERRCODE) & 2) != 0;
        if (flat && addr >= 0xa0000 && addr < 0xb0000 && classic_planar_mode(v)) {
            if (write && bare_classic_planar(pc, &regs, addr)) {
                consumed = true;
                continue;
            }
            video = true;
            break;
        }
        /* Repeated writes to a device aperture would otherwise require
         * a fresh VM entry for each individual store. No device page
         * may be installed in the persistent flat RAM map. */
        if (flat && !classic_ram_page(&m, addr & ~4095u)) {
            video = true;
            break;
        }
        classic_touch(&m, addr, write);
        if (shadow_map(&m, addr, write)) {
            if (m.paging)
                classic_hint_add(&hints, addr);
        } else {
            if (m.paging)
                video = true;
            break;
        }
    }
    __asm__ volatile("mov %0,%%cr2" ::"r"(old_cr2) : "memory");
    protect_tables(&m, false);
    if (!entered)
        return false;
    classic_fpu_import(cpu->fpu, guest_area);
    memcpy(slots, &regs, sizeof(slots));
    for (unsigned i = 0; i < 8; i++)
        s.gpr[i] = (uint32_t)slots[i];
    s.gpr[4] = vmx_vmread(VMCS_GUEST_RSP);
    s.eip = vmx_vmread(VMCS_GUEST_RIP);
    s.eflags = vmx_vmread(VMCS_GUEST_RFLAGS);
    for (unsigned i = 0; i < 6; i++) {
        s.seg[i].sel = vmx_vmread(VMCS_GUEST_ES_SEL + 2 * i);
        s.seg[i].base = vmx_vmread(VMCS_GUEST_ES_BASE + 2 * i);
        s.seg[i].limit = vmx_vmread(VMCS_GUEST_ES_LIMIT + 2 * i);
        s.seg[i].ar = vmx_vmread(VMCS_GUEST_ES_AR + 2 * i);
    }
    if (flat) {
        if (vmx_vmread(VMCS_GUEST_GDTR_LIMIT) || vmx_vmread(VMCS_GUEST_GDTR_BASE)) {
            s.gdt_limit = vmx_vmread(VMCS_GUEST_GDTR_LIMIT);
            s.gdt_base = vmx_vmread(VMCS_GUEST_GDTR_BASE);
        }
        if (vmx_vmread(VMCS_GUEST_IDTR_LIMIT) || vmx_vmread(VMCS_GUEST_IDTR_BASE)) {
            s.idt_limit = vmx_vmread(VMCS_GUEST_IDTR_LIMIT);
            s.idt_base = vmx_vmread(VMCS_GUEST_IDTR_BASE);
        }
    }
    bool pending = cpu->intr;
    cpui386_import_state(cpu, &s);
    cpu->intr = pending;
    if (video) {
        cpu->flags &= ~(1u << 16);
        /* Use the normal interpreter slice for non-planar accesses.
         * The planar path has its own short, plane-aware burst. */
        if (m.paging || !classic_planar_mode(v))
            cpui386_step(cpu, 512);
        else if (!cpui386_step_device(cpu, true, 256))
            cpui386_step(cpu, 1);
    } else if (!consumed && exit != EXIT_EXTERNAL_INTR)
        cpui386_step(cpu, 1);
    return true;
}
