// VT-x setup for a real-mode-capable guest (EPT + unrestricted guest).

#include "lib.h"
#include "vm.h"
#ifdef FENIX86_BUILD
#include "vmx_session.h"
#include "../../native/scalar_io.h"
#include "pc.h"
#include "vga.h"
#include "cpu_profile.h"
#include "wgpu_cpu.h"
#include "i8259.h"
#include "guest_cpu_features.h"
#include "pat_msr.h"
#include "v2_access.h"
static BareVmxControls native_controls;
static bool native_host_ready;
static vm_t *native_guest;

/* An external interrupt must return to the BSP scheduler still pending.
 * Acknowledging it in VMX would bypass the host PIC interrupt gate. */
bool bare_vmx_host_irq_ready(void)
{
    return native_host_ready && native_guest && (native_controls.pin & PIN_EXT_INTR_EXIT) &&
           !(native_controls.exit & EXIT_ACK_INTR);
}

typedef struct NativeVmAllocation {
    struct NativeVmAllocation *next;
} NativeVmAllocation;
static NativeVmAllocation *native_vm_allocations;

static const char *native_vm_create_failed(vm_t *vm, const char *error)
{
    const char *close_error = bare_vmx_close();
    native_host_ready = false;
    memset(vm, 0, sizeof(*vm));
    while (native_vm_allocations) {
        NativeVmAllocation *allocation = native_vm_allocations;
        native_vm_allocations = allocation->next;
        free(allocation);
    }
    return close_error ? close_error : error;
}
#endif

#define MSR_FEATURE_CONTROL     0x3A
#define MSR_VMX_BASIC           0x480
#define MSR_VMX_CR0_FIXED0      0x486
#define MSR_VMX_CR0_FIXED1      0x487
#define MSR_VMX_CR4_FIXED0      0x488
#define MSR_VMX_CR4_FIXED1      0x489
#define MSR_VMX_PROCBASED2      0x48B
#define MSR_VMX_TRUE_PINBASED   0x48D
#define MSR_VMX_TRUE_PROCBASED  0x48E
#define MSR_VMX_TRUE_EXIT       0x48F
#define MSR_VMX_TRUE_ENTRY      0x490
#define MSR_PAT                 0x277
#define MSR_EFER                0xC0000080
#define MSR_FS_BASE             0xC0000100
#define MSR_GS_BASE             0xC0000101

#ifndef FENIX86_BUILD
static uint64_t vmxon_phys, vmcs_phys;
#endif

static void *alloc_pages(uint64_t pages, uint64_t align) {
#ifdef FENIX86_BUILD
    /* Keep the underlying heap pointer so setup can release pages on failure. */
    if (pages != 1 || align != 4096)
        return NULL;
    NativeVmAllocation *allocation = malloc(sizeof(*allocation) + 4095 + 4096);
    if (!allocation)
        return NULL;
    allocation->next = native_vm_allocations;
    native_vm_allocations = allocation;
    uintptr_t page = ((uintptr_t)(allocation + 1) + 4095) & ~(uintptr_t)4095;
    memset((void *)page, 0, 4096);
    return (void *)page;
#else
    EFI_PHYSICAL_ADDRESS a;
    uint64_t extra = align > 4096 ? align / 4096 : 0;
    if (EFI_ERROR(gBS->AllocatePages(AllocateAnyPages, EfiLoaderData, pages + extra, &a))) return NULL;
    if (align > 4096) a = (a + align - 1) & ~(align - 1);
    memset((void *)a, 0, pages * 4096);
    return (void *)a;
#endif
}

static inline __attribute__((unused)) void wrmsr(uint32_t msr, uint64_t v) {
    __asm__ volatile("wrmsr" :: "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}
#ifndef FENIX86_BUILD
static inline void write_cr0(uint64_t v) { __asm__ volatile("mov %0, %%cr0" :: "r"(v)); }
static inline void write_cr4(uint64_t v) { __asm__ volatile("mov %0, %%cr4" :: "r"(v)); }
#endif
static inline uint64_t read_cr3(void) { uintptr_t v; __asm__ volatile("mov %%cr3, %0" : "=r"(v)); return v; }

uint64_t vm_read(uint64_t field) { return vmx_vmread(field); }

static int vmwrite_errors;
void vm_write(uint64_t field, uint64_t value) {
    if (vmx_vmwrite(field, value)) {
        if (vmwrite_errors++ < 8) printf("vmwrite %llx failed\n", field);
    }
}

#ifndef FENIX86_BUILD
static uint32_t adjust_ctls(uint32_t want, uint32_t msr) {
    uint64_t v = rdmsr(msr);
    want |= (uint32_t)v;            // allowed-0: bits that must be 1
    want &= (uint32_t)(v >> 32);    // allowed-1: bits that may be 1
    return want;
}
#endif

//--------------------------------------------------------------------+
// Host GDT with a TSS: VM exits need a non-zero host TR, UEFI has none
//--------------------------------------------------------------------+

typedef struct __attribute__((packed)) {
    uint16_t limit;
    uintptr_t base;
} dtr_t;

static uint64_t host_gdt[64] __attribute__((aligned(16)));
static uint8_t host_tss[104] __attribute__((aligned(16)));
static uint16_t host_tr_sel;
static dtr_t vmx_host_gdtr;

static bool host_gdt_prepare(void) {
    dtr_t gdtr;
    __asm__ volatile("sgdt %0" : "=m"(gdtr));
    uint32_t n = (gdtr.limit + 1) / 8;
#ifdef FENIX86_BUILD
    if (!gdtr.base || n == 0 || n > 60 || ((gdtr.limit + 1) & 7))
        return false;
#else
    if (n > 60) n = 60;
#endif
    memcpy(host_gdt, (void *)gdtr.base, n * 8);
    // 16-byte TSS descriptor at index n (aligned to 8, fine)
    uint64_t base = (uint64_t)host_tss;
    uint64_t limit = sizeof(host_tss) - 1;
    host_gdt[n] = (limit & 0xffff) | ((base & 0xffffff) << 16) | (0x89ULL << 40) |
                  (((limit >> 16) & 0xf) << 48) | (((base >> 24) & 0xff) << 56);
    host_gdt[n + 1] = base >> 32;
    host_tr_sel = (uint16_t)(n * 8);
    host_tss[102] = sizeof(host_tss);
    vmx_host_gdtr = (dtr_t){(uint16_t)((n + 2) * 8 - 1), (uintptr_t)host_gdt};
    return true;
}

static void host_gdt_load(void) {
    __asm__ volatile("lgdt %0" :: "m"(vmx_host_gdtr) : "memory");
    __asm__ volatile("ltr %0" :: "r"(host_tr_sel) : "memory");
}

const char *vmx_host_init(void) {
#ifdef FENIX86_BUILD
    const char *error = bare_vmx_open(&native_controls);
    if (!error)
        native_host_ready = true;
    return error;
#else
    uint32_t r[4];
    cpuid(1, 0, r);
    if (!(r[2] & (1 << 5))) return "no VMX";
    uint64_t fc = rdmsr(MSR_FEATURE_CONTROL);
    if (!(fc & 1) || !(fc & 4)) return "VMX disabled in IA32_FEATURE_CONTROL";

    uint64_t basic = rdmsr(MSR_VMX_BASIC);
    const uint32_t vmcs_revision = (uint32_t)basic & 0x7fffffff;

    uint32_t *vmxon = alloc_pages(1, 4096), *vmcs = alloc_pages(1, 4096);
    if (!vmxon || !vmcs) return "out of memory";
    vmxon[0] = vmcs_revision;
    vmcs[0] = vmcs_revision;
    vmxon_phys = (uint64_t)vmxon;
    vmcs_phys = (uint64_t)vmcs;

    if (!host_gdt_prepare()) return "invalid host GDT";
    host_gdt_load();

    uint64_t cr0 = read_cr0(), cr4 = read_cr4();
    cr0 |= rdmsr(MSR_VMX_CR0_FIXED0);
    cr0 &= rdmsr(MSR_VMX_CR0_FIXED1);
    cr4 |= rdmsr(MSR_VMX_CR4_FIXED0);
    cr4 &= rdmsr(MSR_VMX_CR4_FIXED1);
    write_cr0(cr0);
    write_cr4(cr4);

    if (vmx_vmxon(&vmxon_phys)) return "VMXON failed";
    if (vmx_vmclear(&vmcs_phys)) return "VMCLEAR failed";
    if (vmx_vmptrld(&vmcs_phys)) return "VMPTRLD failed";
    return NULL;
#endif
}

//--------------------------------------------------------------------+
// EPT: guest RAM identity-mapped onto the host buffer, 4 KB pages below 2 MB
// (so the VGA window can be carved out), with large pages for aligned RAM.
//--------------------------------------------------------------------+

#define EPT_R       1ULL
#define EPT_W       2ULL
#define EPT_X       4ULL
#define EPT_RWX     (EPT_R | EPT_W | EPT_X)
#define EPT_WB      (6ULL << 3)
#define EPT_LARGE   (1ULL << 7)
#define EPT_ADDR    0x000ffffffffff000ULL
#define EPT_IGNORE_PAT (1ULL << 6)
#define EPT_UC_IPAT EPT_IGNORE_PAT     // memory type 0 (uncached), the guest's PAT ignored

static uint64_t *ept_pml4, *ept_pdpt, *ept_pd[4], *ept_pt_low;
static uint64_t eptp;

static uint64_t *ept_pte(uint64_t gpa);

static bool ept_build(vm_t *vm) {
    ept_pml4 = alloc_pages(1, 4096);
    ept_pdpt = alloc_pages(1, 4096);
    if (!ept_pml4 || !ept_pdpt) return false;
    ept_pml4[0] = (uint64_t)ept_pdpt | EPT_RWX;
    for (int i = 0; i < 4; i++) {
        ept_pd[i] = alloc_pages(1, 4096);
        if (!ept_pd[i]) return false;
        ept_pdpt[i] = (uint64_t)ept_pd[i] | EPT_RWX;
    }
    ept_pt_low = alloc_pages(1, 4096);
    if (!ept_pt_low) return false;
    ept_pd[0][0] = (uint64_t)ept_pt_low | EPT_RWX;
    for (uint64_t p = 0; p < 512 && p * 4096 < vm->ram_size; p++) {
        uint64_t gpa = p * 4096;
        if (gpa >= 0xA0000 && gpa < 0xC0000) continue;  // VGA window: trapped
        ept_pt_low[p] = ((uint64_t)vm->ram + gpa) | EPT_RWX | EPT_WB;
#ifdef FENIX86_BUILD
        if (gpa >= 0xf0000 && gpa < 0x100000)
            ept_pt_low[p] &= ~(uint64_t)EPT_W;
#endif
    }
    for (uint64_t gpa = 0x200000; gpa < vm->ram_size;) {
        uint64_t hpa = (uintptr_t)vm->ram + gpa;
        if (!(hpa & 0x1fffff) && !(gpa & 0x1fffff) && vm->ram_size - gpa >= 0x200000) {
            uint64_t pdi = gpa >> 21;
            ept_pd[pdi / 512][pdi % 512] = hpa | EPT_RWX | EPT_WB | EPT_LARGE;
            gpa += 0x200000;
        } else {
            uint64_t *pte = ept_pte(gpa);
            if (!pte) return false;
            *pte = hpa | EPT_RWX | EPT_WB;
            gpa += 4096;
        }
    }
#ifdef FENIX86_BUILD
    /* The PC ROM at F0000 is also visible at the x86 reset vector.
     * Keep the high alias read-only, with all neighboring MMIO unmapped. */
    for (uint64_t offset = 0; offset < 0x10000; offset += 4096) {
        uint64_t *pte = ept_pte(0xffff0000ULL + offset);
        if (!pte) return false;
        *pte = ((uintptr_t)vm->ram + 0xf0000 + offset) | EPT_R | EPT_X | EPT_WB;
    }
#endif
    eptp = (uint64_t)ept_pml4 | (3 << 3) | 6;   // 4-level walk, WB paging structures
    return true;
}

static bool ept_flush(void) {
    uint64_t desc[2] = {eptp, 0};
    return vmx_invept(1, desc) == 0;    // single-context
}

// 4 KB mapping helper: splits a 2 MB page into a page table when needed
static uint64_t *ept_pte(uint64_t gpa) {
    uint64_t pdpti = gpa >> 30, pdi = (gpa >> 21) & 511;
    if (pdpti >= 4) return NULL;
    uint64_t *pde = &ept_pd[pdpti][pdi];
    if (!(*pde & EPT_RWX) || (*pde & EPT_LARGE)) {
        uint64_t old = *pde;
        uint64_t *pt = alloc_pages(1, 4096);
        if (!pt) return NULL;
        if (old & EPT_LARGE) {
            uint64_t base = old & EPT_ADDR & ~0x1fffffULL;
            for (int i = 0; i < 512; i++) pt[i] = (base + i * 4096) | (old & (EPT_RWX | (7ULL << 3) | EPT_IGNORE_PAT));
        }
        *pde = (uint64_t)pt | EPT_RWX;
    }
    uint64_t *pt = (uint64_t *)(*pde & EPT_ADDR);
    return &pt[(gpa >> 12) & 511];
}

#ifdef FENIX86_BUILD
/* Only guest RAM participates in the A20 alias. Do not alter the high
 * reset-ROM alias or allocate mappings beyond installed RAM. */
static bool ept_set_a20(vm_t *vm, bool enabled)
{
    const uint64_t bit = UINT64_C(1) << 20;
    const unsigned half_entries = 256;
    if (vm->a20_enabled == enabled)
        return true;

    /* Finish splitting large pages before changing any translations. */
    for (uint64_t gpa = bit; gpa < vm->ram_size; gpa += 2 * bit)
        if (!ept_pte(gpa))
            return false;

    bool changed = false;
    for (uint64_t gpa = bit; gpa < vm->ram_size; gpa += 2 * bit) {
        uint64_t *leaf = ept_pte(gpa - bit);
        for (unsigned i = 0; i < half_entries && gpa + (uint64_t)i * 4096 < vm->ram_size; ++i) {
            const uint64_t hpa = (uintptr_t)vm->ram + gpa + (uint64_t)i * 4096;
            leaf[half_entries + i] = enabled ? hpa | EPT_RWX | EPT_WB : leaf[i];
        }
        changed = true;
    }
    if (changed && !ept_flush())
        return false;
    vm->a20_enabled = enabled;
    return true;
}
#endif

void vm_map(vm_t *vm, uint64_t gpa, void *host, uint64_t size, bool writable) {
    (void)vm;
    for (uint64_t off = 0; off < size; off += 4096) {
        uint64_t *pte = ept_pte(gpa + off);
        if (!pte) continue;
        *pte = host ? (((uint64_t)host + off) | EPT_R | EPT_X | (writable ? EPT_W : 0) | EPT_WB) : 0;
    }
    ept_flush();
}

static uint8_t *io_bitmap_a, *io_bitmap_b, *msr_bitmap;

void vm_flush_tlb(void) { ept_flush(); }

void vm_io_trap(uint16_t port, bool trap) {
    uint8_t *bm = port < 0x8000 ? io_bitmap_a : io_bitmap_b;
    uint16_t p = port & 0x7fff;
    if (trap) bm[p >> 3] |= (uint8_t)(1 << (p & 7));
    else bm[p >> 3] &= (uint8_t)~(1 << (p & 7));
}

void vm_map_mmio(vm_t *vm, uint64_t gpa, uint64_t hpa, uint64_t size) {
    (void)vm;
    for (uint64_t off = 0; off < size; off += 4096) {
        uint64_t *pte = ept_pte(gpa + off);
        if (pte) *pte = (hpa + off) | EPT_RWX | EPT_UC_IPAT;
    }
    ept_flush();
}

void vm_map_wc(vm_t *vm, uint64_t gpa, void *host, uint64_t size) {
    (void)vm;
    for (uint64_t off = 0; off < size; off += 4096) {
        uint64_t *pte = ept_pte(gpa + off);
        if (pte) *pte = ((uint64_t)host + off) | EPT_RWX | (1ULL << 3) | EPT_IGNORE_PAT;   // type 1 (WC), PAT ignored
    }
    ept_flush();
}

//--------------------------------------------------------------------+
// VMCS
//--------------------------------------------------------------------+

static WyseFxState guest_fx, host_fx;

static void vmcs_host_state(bool extended) {
    uint16_t cs, ss, ds, es;
    __asm__ volatile("mov %%cs, %0" : "=r"(cs));
    __asm__ volatile("mov %%ss, %0" : "=r"(ss));
    __asm__ volatile("mov %%ds, %0" : "=r"(ds));
    __asm__ volatile("mov %%es, %0" : "=r"(es));
    vm_write(VMCS_HOST_CS_SEL, cs & 0xf8);
    vm_write(VMCS_HOST_SS_SEL, ss & 0xf8);
    vm_write(VMCS_HOST_DS_SEL, ds & 0xf8);
    vm_write(VMCS_HOST_ES_SEL, es & 0xf8);
    vm_write(VMCS_HOST_FS_SEL, 0);
    vm_write(VMCS_HOST_GS_SEL, 0);
    vm_write(VMCS_HOST_TR_SEL, host_tr_sel);
    vm_write(VMCS_HOST_CR0, read_cr0());
    vm_write(VMCS_HOST_CR3, read_cr3());
    vm_write(VMCS_HOST_CR4, read_cr4());
#if UINTPTR_MAX == UINT32_MAX
    vm_write(VMCS_HOST_FS_BASE, 0);
    vm_write(VMCS_HOST_GS_BASE, 0);
#else
    vm_write(VMCS_HOST_FS_BASE, rdmsr(MSR_FS_BASE));
    vm_write(VMCS_HOST_GS_BASE, rdmsr(MSR_GS_BASE));
#endif
    vm_write(VMCS_HOST_TR_BASE, (uint64_t)host_tss);
    dtr_t idtr;
    __asm__ volatile("sidt %0" : "=m"(idtr));
    vm_write(VMCS_HOST_GDTR_BASE, vmx_host_gdtr.base);
    vm_write(VMCS_HOST_IDTR_BASE, idtr.base);
    vm_write(VMCS_HOST_SYSENTER_CS, 0);
    vm_write(VMCS_HOST_SYSENTER_ESP, 0);
    vm_write(VMCS_HOST_SYSENTER_EIP, 0);
    if (!extended) return;
    vm_write(VMCS_HOST_PAT, rdmsr(MSR_PAT));
    vm_write(VMCS_HOST_EFER, rdmsr(MSR_EFER));
}

#if defined(FENIX86_BUILD) && defined(FENIX86_CLASSIC_VMX)
bool bare_classic_host(void) {
    if (!host_gdt_prepare()) return false;
    vmwrite_errors = 0;
    vmcs_host_state(false);
    if (vmwrite_errors) return false;
    host_gdt_load();
    return true;
}
#endif

static void vmcs_controls(void) {
#ifdef FENIX86_BUILD
    const uint32_t pin = native_controls.pin;
    const uint32_t proc = native_controls.primary;
    const uint32_t proc2 = native_controls.secondary;
    const uint32_t exitc = native_controls.exit;
    const uint32_t entry = native_controls.entry;
#else
    uint32_t pin = adjust_ctls(PIN_EXT_INTR_EXIT | PIN_NMI_EXIT, MSR_VMX_TRUE_PINBASED);
    uint32_t proc = adjust_ctls(PROC_HLT_EXIT | PROC_USE_IO_BITMAPS | PROC_USE_MSR_BITMAPS | PROC_SECONDARY,
                                MSR_VMX_TRUE_PROCBASED);
    uint32_t proc2 = adjust_ctls(PROC2_EPT | PROC2_UNRESTRICTED_GUEST | PROC2_VPID | PROC2_RDTSCP, MSR_VMX_PROCBASED2);
    uint32_t exitc = adjust_ctls(EXIT_HOST_64BIT | EXIT_SAVE_PAT | EXIT_LOAD_PAT | EXIT_SAVE_EFER | EXIT_LOAD_EFER,
                                 MSR_VMX_TRUE_EXIT);
    uint32_t entry = adjust_ctls(ENTRY_LOAD_PAT | ENTRY_LOAD_EFER, MSR_VMX_TRUE_ENTRY);
#endif
    vm_write(VMCS_PIN_CTLS, pin);
    vm_write(VMCS_PROC_CTLS, proc);
    vm_write(VMCS_PROC_CTLS2, proc2);
    vm_write(VMCS_EXIT_CTLS, exitc);
    vm_write(VMCS_ENTRY_CTLS, entry);
    vm_write(VMCS_EXCEPTION_BITMAP, 0);
    vm_write(VMCS_PF_ERR_MASK, 0);
    vm_write(VMCS_PF_ERR_MATCH, 0);
    vm_write(VMCS_CR3_TARGET_COUNT, 0);
    vm_write(VMCS_EXIT_MSR_STORE_COUNT, 0);
    vm_write(VMCS_EXIT_MSR_LOAD_COUNT, 0);
    vm_write(VMCS_ENTRY_MSR_LOAD_COUNT, 0);
    vm_write(VMCS_ENTRY_INTR_INFO, 0);
    vm_write(VMCS_IO_BITMAP_A, (uint64_t)io_bitmap_a);
    vm_write(VMCS_IO_BITMAP_B, (uint64_t)io_bitmap_b);
    vm_write(VMCS_MSR_BITMAP, (uint64_t)msr_bitmap);
    vm_write(VMCS_EPT_POINTER, eptp);
    if (proc2 & PROC2_VPID)
        vm_write(VMCS_VPID, 1);
    vm_write(VMCS_LINK_POINTER, ~0ULL);

    // The guest owns CR0/CR4 except for the bits VMX pins: NE (CR0) and VMXE (CR4)
    // are forced on and hidden behind the read shadows; CD/NW are kept off so guest
    // memory stays cached whatever the guest writes there.
    vm_write(VMCS_CR0_MASK, (1 << 5) | (1u << 29) | (1u << 30));
    vm_write(VMCS_CR4_MASK, 1 << 13);
}

void vm_reset_real(vm_t *vm, uint16_t cs, uint16_t ip) {
    memset(&vm->regs, 0, sizeof(vm->regs));
#ifdef FENIX86_BUILD
    vm->blocked = false;
    vm->halted = false;
    vm->cr2 = 0;
    vm->interrupted_event = false;
    guest_fx = (WyseFxState){.control = 0x37f, .mxcsr = 0x1f80};
    vm_write(VMCS_ENTRY_INTR_INFO, 0);
#endif
    vm_write(VMCS_GUEST_CR0, 0x00000030);      // ET | NE, real mode, no paging
    vm_write(VMCS_CR0_SHADOW, 0x60000010);     // what a reset CPU shows
    vm_write(VMCS_GUEST_CR3, 0);
    vm_write(VMCS_GUEST_CR4, 1 << 13);
    vm_write(VMCS_CR4_SHADOW, 0);
    vm_write(VMCS_GUEST_DR7, 0x400);
    vm_write(VMCS_GUEST_RSP, 0);
    vm_write(VMCS_GUEST_RIP, ip);
    vm_write(VMCS_GUEST_RFLAGS, 0x2);

    static const uint32_t sel[] = {VMCS_GUEST_ES_SEL, VMCS_GUEST_CS_SEL, VMCS_GUEST_SS_SEL,
                                   VMCS_GUEST_DS_SEL, VMCS_GUEST_FS_SEL, VMCS_GUEST_GS_SEL};
    for (int i = 0; i < 6; i++) {
        uint16_t s = (i == 1) ? cs : 0;
        vm_write(sel[i], s);
        vm_write(VMCS_GUEST_ES_BASE + i * 2, (uint64_t)s << 4);
        vm_write(VMCS_GUEST_ES_LIMIT + i * 2, 0xffff);
        vm_write(VMCS_GUEST_ES_AR + i * 2, i == 1 ? 0x9b : 0x93);
    }
    if (cs == 0xf000) vm_write(VMCS_GUEST_CS_BASE, 0xffff0000);
    vm_write(VMCS_GUEST_LDTR_SEL, 0);
    vm_write(VMCS_GUEST_LDTR_BASE, 0);
    vm_write(VMCS_GUEST_LDTR_LIMIT, 0xffff);
    vm_write(VMCS_GUEST_LDTR_AR, 0x82);
    vm_write(VMCS_GUEST_TR_SEL, 0);
    vm_write(VMCS_GUEST_TR_BASE, 0);
    vm_write(VMCS_GUEST_TR_LIMIT, 0xffff);
    vm_write(VMCS_GUEST_TR_AR, 0x8b);
    vm_write(VMCS_GUEST_GDTR_BASE, 0);
    vm_write(VMCS_GUEST_GDTR_LIMIT, 0xffff);
    vm_write(VMCS_GUEST_IDTR_BASE, 0);
    vm_write(VMCS_GUEST_IDTR_LIMIT, 0xffff);
    vm_write(VMCS_GUEST_INTERRUPTIBILITY, 0);
    vm_write(VMCS_GUEST_ACTIVITY, 0);
    vm_write(VMCS_GUEST_PENDING_DBG, 0);
    vm_write(VMCS_GUEST_DEBUGCTL, 0);
    vm_write(VMCS_GUEST_PAT, 0x0007040600070406ULL);
    vm_write(VMCS_GUEST_EFER, 0);
    vm_write(VMCS_GUEST_SYSENTER_CS, 0);
    vm_write(VMCS_GUEST_SYSENTER_ESP, 0);
    vm_write(VMCS_GUEST_SYSENTER_EIP, 0);
    vm->regs.rdx = 0x0600;   // reset signature, like a 386
}

const char *vm_create(vm_t *vm, void *ram, uint64_t ram_size) {
#ifdef FENIX86_BUILD
    if (!native_host_ready || native_guest)
        return "VMX host is not ready to create a guest";
#endif
    memset(vm, 0, sizeof(*vm));
#ifdef FENIX86_BUILD
    if (!ram || ((uintptr_t)ram & 4095) || ram_size < 0x100000 || (ram_size & 4095) ||
        ram_size > 0xffff0000ULL ||
#if UINTPTR_MAX > UINT32_MAX
        (uintptr_t)ram >= EPT_ADDR + 4096 ||
#else
        ram_size > UINT64_C(0x100000000) - (uintptr_t)ram ||
#endif
        ram_size > (EPT_ADDR + 4096) - (uintptr_t)ram)
        return native_vm_create_failed(vm, "invalid guest RAM span");
    vm->ram = ram;
    vm->ram_size = ram_size;
    vm->a20_enabled = true;
#else
    vm->ram_size = (ram_size + 0x1fffff) & ~0x1fffffULL;
    vm->ram = ram ? ram : alloc_pages(vm->ram_size / 4096, 0x200000);
    if (!vm->ram) return "cannot allocate guest RAM";
    if ((uint64_t)vm->ram & 0x1fffff) return "guest RAM not 2 MB aligned";
#endif
#ifndef FENIX86_BUILD
    __asm__ volatile("fninit");
    __asm__ volatile("fxsave64 %0" : "=m"(guest_fx));
#endif

    io_bitmap_a = alloc_pages(1, 4096);
    io_bitmap_b = alloc_pages(1, 4096);
    msr_bitmap = alloc_pages(1, 4096);
    if (!io_bitmap_a || !io_bitmap_b || !msr_bitmap) {
#ifdef FENIX86_BUILD
        return native_vm_create_failed(vm, "cannot allocate VMX bitmaps");
#else
        return "out of memory";
#endif
    }
    memset(io_bitmap_a, 0xff, 4096);    // every port traps
    memset(io_bitmap_b, 0xff, 4096);
    memset(msr_bitmap, 0xff, 4096);     // every MSR traps

#ifdef FENIX86_BUILD
    if (!ept_build(vm))
        return native_vm_create_failed(vm, "cannot allocate EPT");
    if (!ept_flush())
        return native_vm_create_failed(vm, "cannot initialize EPT translations");
    if (!host_gdt_prepare())
        return native_vm_create_failed(vm, "invalid host GDT");
    vmwrite_errors = 0;
#else
    if (!ept_build(vm)) return "cannot allocate EPT";
#endif
    vmcs_host_state(true);
    vmcs_controls();
    vm_reset_real(vm, 0xf000, 0xfff0);
#ifdef FENIX86_BUILD
    if (vmwrite_errors)
        return native_vm_create_failed(vm, "cannot initialize VMCS");
    host_gdt_load();
    native_guest = vm;
#endif
    return NULL;
}

bool vm_x87_store_prepare(uint64_t *bits, bool wide, bool pop, WyseFxState *next) {
    if (!wyse_x87_store(&guest_fx, next, bits, wide, pop)) return false;
    next->ip = vm_read(VMCS_GUEST_CS_BASE) + vm_read(VMCS_GUEST_RIP);
    next->dp = vm_read(VMCS_GUEST_LINEAR_ADDR);
    return true;
}

void vm_x87_store_commit(const WyseFxState *next) {
    guest_fx = *next;
}

bool vm_run(vm_t *vm) {
    // the guest's x87/SSE state lives in the hardware registers while it runs
    __asm__ volatile("cli");
    __asm__ volatile(WYSE_FXSAVE "%0" : "=m"(host_fx));
    __asm__ volatile(WYSE_FXRSTOR "%0" :: "m"(guest_fx));
#ifdef FENIX86_BUILD
    uintptr_t host_cr2, guest_cr2 = vm->cr2;
    __asm__ volatile("mov %%cr2, %0" : "=r"(host_cr2));
    __asm__ volatile("mov %0, %%cr2" :: "r"(guest_cr2) : "memory");
#endif
    int failed = vmx_run(&vm->regs, vm->launched);
#ifdef FENIX86_BUILD
    __asm__ volatile("mov %%cr2, %0" : "=r"(guest_cr2));
    __asm__ volatile("mov %0, %%cr2" :: "r"(host_cr2) : "memory");
    vm->cr2 = (uint32_t)guest_cr2;
#endif
    __asm__ volatile(WYSE_FXSAVE "%0" : "=m"(guest_fx));
    __asm__ volatile(WYSE_FXRSTOR "%0" :: "m"(host_fx));
#ifndef FENIX86_BUILD
    __asm__ volatile("sti");
#endif
    if (failed) {
        vm->exit_reason = 0x80000000u | (uint32_t)vm_read(VMCS_VM_INSTR_ERROR);
        return false;
    }
    vm->launched = true;
    vm->exit_reason = (uint32_t)vm_read(VMCS_EXIT_REASON);
    vm->exit_qual = vm_read(VMCS_EXIT_QUALIFICATION);
    vm->exit_instr_len = (uint32_t)vm_read(VMCS_EXIT_INSTR_LEN);
    vm->exit_intr_info = (uint32_t)vm_read(VMCS_EXIT_INTR_INFO);
    uint32_t reason = vm->exit_reason & 0xffff;
    if (reason == EXIT_EPT_VIOLATION || reason == EXIT_EPT_MISCONFIG) {
        vm->exit_gpa = vm_read(VMCS_GUEST_PHYS_ADDR);
        vm->exit_gla = vm_read(VMCS_GUEST_LINEAR_ADDR);
    }
    return true;
}

void vm_skip_instr(vm_t *vm) {
    vm_write(VMCS_GUEST_RIP, vm_read(VMCS_GUEST_RIP) + vm->exit_instr_len);
    // an instruction that completes ends any STI/MOV SS blocking
    uint64_t intr = vm_read(VMCS_GUEST_INTERRUPTIBILITY);
    if (intr & 3) vm_write(VMCS_GUEST_INTERRUPTIBILITY, intr & ~3ULL);
}

#ifdef FENIX86_BUILD
#include "video_windows.h"

static bool vmx_vga_window(vm_t *vm, VGAState *v)
{
    const bool simple = v && vm->a20_enabled && v->vga_ram &&
        !((uintptr_t)v->vga_ram & 4095) && v->vga_ram_size >= 65536 && v->vga_ram_capacity >= 65536 &&
        !vga_vbe_on(v) && vga_chain4_simple(v);
    if (vm->chain_window == simple)
        return true;
    if (simple)
        __atomic_store_n(&v->direct_vram, true, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 16; ++i)
        ept_pt_low[0xa0 + i] = simple ?
            ((uintptr_t)v->vga_ram + 4096u * i) | EPT_R | EPT_W | EPT_WB : 0;
    vm->chain_window = simple;
    return ept_flush();
}

bool bare_vmx_rebind_host(vm_t *vm)
{
    if (!vm || vm != native_guest || !native_host_ready || vm->blocked ||
        vm->launched || vmwrite_errors || !ept_flush())
        return false;
    /* LTR requires an available TSS. Reuse the original descriptor slot,
     * including on rollback when the firmware never entered S3. */
    host_gdt[host_tr_sel >> 3] &= ~(UINT64_C(2) << 40);
    host_gdt_load();
    vmcs_host_state(true);
    return !vmwrite_errors;
}

bool bare_vmx_reset_guest(vm_t *vm)
{
    if (vm != native_guest || !native_host_ready)
        return false;
    int errors = vmwrite_errors;
    if (!sync_video_windows(vm, NULL) || !vmx_vga_window(vm, NULL)) {
        vm->blocked = true;
        return false;
    }
    vm_reset_real(vm, 0xf000, 0xfff0);
    if (vmwrite_errors != errors || !ept_flush()) {
        vm->blocked = true;
        return false;
    }
    return true;
}

void bare_vmx_bind_pc_cpu(vm_t *vm, CPUI386 *cpu)
{
    vm->pc_cpu = cpu;
    if (cpu) {
        vm->cpu_gen = cpu->gen;
        /* Defer ROM writes to the same PAM-aware path as the interpreter. */
        for (unsigned off = 0; off < cpu->vga_rom_size && off < 0x30000; off += 4096)
            ept_pt_low[(0xc0000 + off) >> 12] &= ~(uint64_t)EPT_W;
        if (!ept_flush())
            vm->blocked = true;
    }
}

static bool vmx_sync_a20(vm_t *vm)
{
    /* Retire the VGA view before the A20 aliases copy the low pages. */
    if (vm->pc_cpu && !cpu_get_a20(vm->pc_cpu) &&
        ((vm->chain_window && !vmx_vga_window(vm, NULL)) ||
         ((vm->video[0].size || vm->video[1].size) && !sync_video_windows(vm, NULL))))
        return false;
    return !vm->pc_cpu || ept_set_a20(vm, cpu_get_a20(vm->pc_cpu));
}

bool bare_vmx_scalar_io(vm_t *vm, const CPU_CB *bus) {
    const uint64_t qualification = vm->exit_qual;
    if (vm->exit_reason != EXIT_IO || !vm->exit_instr_len || vm->exit_instr_len > 15 ||
        (qualification & ((1u << 4) | (1u << 5))))
        return false;
    unsigned bytes = (qualification & 7) + 1;
    const uint16_t port = qualification >> 16;
    const bool input = (qualification & 8) != 0;
    if (!bare_scalar_io(bus, port, bytes, input, &vm->regs.rax))
        return false;
    vm_skip_instr(vm);
    return true;
}

enum { VMX_EVENT_VALID = UINT32_C(1) << 31, VMX_GUEST_IF = 1u << 9 };

typedef enum { VMX_PIC_IDLE, VMX_PIC_WAKE, VMX_PIC_FAILED } VmxPicResult;

static VmxPicResult vmx_queue_pic(const CPU_CB *bus) {
    if (vm_read(VMCS_ENTRY_INTR_INFO) & VMX_EVENT_VALID)
        return VMX_PIC_WAKE;
    const bool pending = bus && bus->pic && bus->pic_read_irq && i8259_irq_pending(bus->pic);
    const bool wait = pending && (!(vm_read(VMCS_GUEST_RFLAGS) & VMX_GUEST_IF) ||
                                  (vm_read(VMCS_GUEST_INTERRUPTIBILITY) & 3));
    /* Windows can unmask IRQs only between two PIT reads. Arrange to
     * return as soon as the guest can accept one, then recheck the PIC
     * before acknowledging. Never inject through CLI or STI/MOV SS. */
    const uint32_t active = vm_read(VMCS_PROC_CTLS);
    const uint32_t desired = wait ? active | PROC_INTR_WINDOW_EXIT : active & ~PROC_INTR_WINDOW_EXIT;
    if (native_controls.interrupt_window && desired != active && vmx_vmwrite(VMCS_PROC_CTLS, desired))
        return VMX_PIC_FAILED;
    if (!pending || wait)
        return VMX_PIC_IDLE;

    /* Consult the shared PIC only after VM entry can accept the vector. The
     * callback acknowledges the pending IRQ and changes PIC state. */
    const int vector = bus->pic_read_irq(bus->pic);
    if (vector < 0 || vector > 255 || vmx_vmwrite(VMCS_ENTRY_INTR_INFO, VMX_EVENT_VALID | (uint8_t)vector))
        return VMX_PIC_FAILED;
    return VMX_PIC_WAKE;
}

static bool vmx_queue_gp(uint32_t cr0)
{
    enum { GP_VECTOR = 13, HARDWARE_EXCEPTION = 3u << 8, DELIVER_ERROR = 1u << 11 };
    if (vm_read(VMCS_ENTRY_INTR_INFO) & VMX_EVENT_VALID)
        return false;
    uint32_t event = VMX_EVENT_VALID | HARDWARE_EXCEPTION | GP_VECTOR;
    /* Real-mode exception frames do not include an error code. */
    if (cr0 & 1) {
        vm_write(VMCS_ENTRY_EXC_ERRCODE, 0);
        event |= DELIVER_ERROR;
    }
    vm_write(VMCS_ENTRY_INTR_INFO, event);
    return true;
}

static bool vmx_guest_msr(vm_t *vm)
{
    if (vm->exit_instr_len < 2 || vm->exit_instr_len > 15)
        return false;

    const uint32_t msr = (uint32_t)vm->regs.rcx;
    const uint64_t cr0 = vm_read(VMCS_GUEST_CR0);
    const unsigned cpl = wyse_guest_cpl(cr0, vm_read(VMCS_GUEST_RFLAGS),
                                      vm_read(VMCS_GUEST_CS_SEL));
    const bool write = (vm->exit_reason & 0xffffu) == EXIT_WRMSR;
    uint64_t value = ((uint64_t)(uint32_t)vm->regs.rdx << 32) | (uint32_t)vm->regs.rax;
    int result = write ? wyse_sysenter_msr_write(msr, cpl, value)
                       : wyse_sysenter_msr_read(msr, cpl, &value);
    if (result == WYSE_SYSENTER_NOT_HANDLED)
        result = write ? wyse_pat_msr_write(msr, cpl, value)
                       : wyse_pat_msr_read(msr, cpl, &value);
    if (result == WYSE_SYSENTER_GP ||
        (result == WYSE_SYSENTER_NOT_HANDLED && (cpl || !pc_cpu_native_platform_msr(msr, write, &value))))
        return vmx_queue_gp((uint32_t)cr0);

    if (!write) {
        vm->regs.rax = (uint32_t)value;
        vm->regs.rdx = (uint32_t)(value >> 32);
    }
    vm_skip_instr(vm);
    return true;
}

static bool vmx_guest_cache_op(vm_t *vm)
{
    if (vm->exit_instr_len < 2 || vm->exit_instr_len > 15)
        return false;
    const uint32_t cr0 = (uint32_t)vm_read(VMCS_GUEST_CR0);
    if (wyse_guest_cpl(cr0, vm_read(VMCS_GUEST_RFLAGS), vm_read(VMCS_GUEST_CS_SEL)))
        return vmx_queue_gp(cr0);
    /* No host device or cache state is owned by this virtual PC. */
    vm_skip_instr(vm);
    return true;
}

static uint32_t vmx_guest_control(uint32_t field, uint32_t mask_field, uint32_t shadow_field)
{
    const uint32_t mask = (uint32_t)vm_read(mask_field);
    return ((uint32_t)vm_read(field) & ~mask) | ((uint32_t)vm_read(shadow_field) & mask);
}

static uint64_t *vmx_legacy_gpr(vm_t *vm, unsigned reg)
{
    uint64_t *const regs[] = {&vm->regs.rax, &vm->regs.rcx, &vm->regs.rdx, &vm->regs.rbx,
                              NULL, &vm->regs.rbp, &vm->regs.rsi, &vm->regs.rdi};
    return regs[reg];
}

static bool vmx_write_cr0(vm_t *vm, uint32_t value, uint32_t old)
{
    enum { PE = 1u, ET = 1u << 4, NE = 1u << 5, WP = 1u << 16,
           NW = 1u << 29, CD = 1u << 30, PG = 1u << 31 };
    const uint32_t supported = PE | 0x0eu | ET | NE | WP | (1u << 18) | NW | CD | PG;
    if (((value & PG) && !(value & PE)) || ((value & NW) && !(value & CD)))
        return vmx_queue_gp(old);
    value = (value & supported) | ET;
    vm_write(VMCS_CR0_SHADOW, value);
    vm_write(VMCS_GUEST_CR0, (value | NE) & ~(NW | CD));
    if (((value ^ old) & (PG | WP | PE)) && !ept_flush())
        vm->blocked = true;
    vm_skip_instr(vm);
    return true;
}

static bool vmx_guest_cr_access(vm_t *vm)
{
    enum { MOV_TO_CR, MOV_FROM_CR, CLTS, LMSW, TS = 1u << 3, VMXE = 1u << 13 };
    const uint64_t q = vm->exit_qual;
    unsigned control = q & 15, operation = (q >> 4) & 3, reg = (q >> 8) & 15;
    if (vm->exit_instr_len < 2 || vm->exit_instr_len > 15 ||
        (operation <= MOV_FROM_CR && reg >= 8) ||
        (control != 0 && control != 3 && control != 4) ||
        (operation >= CLTS && control != 0))
        return false;
    const uint32_t cr0 = vmx_guest_control(VMCS_GUEST_CR0, VMCS_CR0_MASK, VMCS_CR0_SHADOW);
    if (wyse_guest_cpl(cr0, vm_read(VMCS_GUEST_RFLAGS), vm_read(VMCS_GUEST_CS_SEL)))
        return vmx_queue_gp(cr0);
    if (operation == CLTS)
        return vmx_write_cr0(vm, cr0 & ~TS, cr0);
    if (operation == LMSW)
        return vmx_write_cr0(vm, (cr0 & ~0x0eu) | ((uint32_t)(q >> 16) & 0x0fu), cr0);

    uint64_t *gpr = vmx_legacy_gpr(vm, reg);
    if (operation == MOV_FROM_CR) {
        uint32_t value = cr0;
        if (control == 3)
            value = (uint32_t)vm_read(VMCS_GUEST_CR3);
        else if (control == 4)
            value = vmx_guest_control(VMCS_GUEST_CR4, VMCS_CR4_MASK, VMCS_CR4_SHADOW);
        if (gpr)
            *gpr = value;
        else
            vm_write(VMCS_GUEST_RSP, value);
    } else {
        const uint32_t value = (uint32_t)(gpr ? *gpr : vm_read(VMCS_GUEST_RSP));
        if (control == 0)
            return vmx_write_cr0(vm, value, cr0);
        if (control == 4) {
            /* Currently only VMXE is masked. Guests cannot enable nested
             * VMX. Leave other exits for the caller if the mask changes. */
            if (value & VMXE)
                return vmx_queue_gp(cr0);
            return false;
        }
        vm_write(VMCS_GUEST_CR3, value);
        if (!ept_flush())
            vm->blocked = true;
    }
    vm_skip_instr(vm);
    return true;
}

/* Real-mode VGA checksums can read every byte of a plane. Decode only
 * LODS byte with ES override, ADD r16,AX, DEC CX, JNZ back to LODS.
 * Run whole iterations in the ordinary interpreter, including VGA read
 * latches, flags and the final branch. Never interpret the fall-through. */
static unsigned vmx_vga_checksum_steps(const vm_t *vm, const WyseCpuState *s)
{
    if (vm->exit_reason != EXIT_EPT_VIOLATION || (vm->exit_qual & 7) != 1 ||
        vm->exit_gpa < 0xa0000 || vm->exit_gpa >= 0xb0000 || !vm->a20_enabled ||
        (s->cr0 & 0x80000001u) || (s->eflags & ((1u << 17) | (1u << 10) | (1u << 8))) ||
        (s->seg[1].ar & (1u << 14)) || (vm_read(VMCS_GUEST_INTERRUPTIBILITY) & 3))
        return 0;
    const unsigned si = (uint16_t)s->gpr[6], cx = (uint16_t)s->gpr[1];
    const unsigned n = cx > 64 ? 64 : cx;
    const uint64_t pc = (uint64_t)s->seg[1].base + s->eip;
    if (n < 2 || s->eip > 0xfff8 || s->eip + 6 > s->seg[1].limit ||
        pc + 7 > 0xa0000 || pc + 7 > vm->ram_size ||
        (uint64_t)s->seg[0].base + si != vm->exit_gpa ||
        si + n > 0x10000 || si + n - 1 > s->seg[0].limit ||
        vm->exit_gpa + n > 0xb0000)
        return 0;

    const uint8_t *op = vm->ram + pc;
    const unsigned dst = (op[3] >> 3) & 7;
    if (op[0] != 0x26 || op[1] != 0xac || op[2] != 0x03 || (op[3] & 0xc7) != 0xc0 ||
        dst == 1 || dst == 6 || op[4] != 0x49 || op[5] != 0x75 || op[6] != 0xf9)
        return 0;
    return n * 4;
}

/* Return to the monitor after one device instruction or a bounded
 * chunk of a read-only VGA loop to reconsider interrupts and deadlines. */
static bool vmx_step_device(vm_t *vm, bool planar)
{
    enum { CR0_PG = 1u << 31, CR4_PSE = 1u << 4, CR4_PAE = 1u << 5,
           RFLAGS_TF = 1u << 8, RFLAGS_RF = 1u << 16 };
    if (!vm->pc_cpu || (vm_read(VMCS_ENTRY_INTR_INFO) & VMX_EVENT_VALID) ||
        (vm_read(VMCS_GUEST_DR7) & 0xff) || vm_read(VMCS_GUEST_PENDING_DBG))
        return false;
    WyseCpuState state = {
        .eip = (uint32_t)vm_read(VMCS_GUEST_RIP),
        .eflags = (uint32_t)vm_read(VMCS_GUEST_RFLAGS),
        .cr0 = vmx_guest_control(VMCS_GUEST_CR0, VMCS_CR0_MASK, VMCS_CR0_SHADOW),
        .cr2 = vm->cr2,
        .cr3 = (uint32_t)vm_read(VMCS_GUEST_CR3),
        .cr4 = vmx_guest_control(VMCS_GUEST_CR4, VMCS_CR4_MASK, VMCS_CR4_SHADOW),
        .gdt_base = (uint32_t)vm_read(VMCS_GUEST_GDTR_BASE),
        .gdt_limit = (uint32_t)vm_read(VMCS_GUEST_GDTR_LIMIT),
        .idt_base = (uint32_t)vm_read(VMCS_GUEST_IDTR_BASE),
        .idt_limit = (uint32_t)vm_read(VMCS_GUEST_IDTR_LIMIT)
    };
    if ((state.eflags & RFLAGS_TF) ||
        ((state.cr0 & CR0_PG) && (state.cr4 & (CR4_PSE | CR4_PAE))))
        return false;

    /* A fault-like exit already passed the hardware breakpoint checks. */
    state.eflags &= ~RFLAGS_RF;
    for (unsigned i = 0; i < 8; ++i) {
        const uint64_t *gpr = vmx_legacy_gpr(vm, i);
        state.gpr[i] = (uint32_t)(gpr ? *gpr : vm_read(VMCS_GUEST_RSP));
        state.seg[i].sel = (uint16_t)vm_read(VMCS_GUEST_ES_SEL + 2 * i);
        state.seg[i].base = (uint32_t)vm_read(VMCS_GUEST_ES_BASE + 2 * i);
        state.seg[i].limit = (uint32_t)vm_read(VMCS_GUEST_ES_LIMIT + 2 * i);
        state.seg[i].ar = (uint32_t)vm_read(VMCS_GUEST_ES_AR + 2 * i);
    }

    CPUI386 *cpu = vm->pc_cpu;
    cpui386_import_state(cpu, &state);
    WyseCpuState before = {0};
    cpui386_export_state(cpu, &before);
    enum { DEVICE_REPEAT_LIMIT = 256 };
    unsigned steps = vmx_vga_checksum_steps(vm, &state);
    if (steps)
        cpui386_step(cpu, steps);
    else {
        /* Only planar video accesses can start a short integer run. Stay
         * single-step in real mode, VM86 and 16-bit protected code. */
        const bool batch = planar && (state.cr0 & 1) && !(state.eflags & (1u << 17)) &&
                           (state.seg[SEG_CS].ar & (1u << 14));
        if (!cpui386_step_device(cpu, batch, DEVICE_REPEAT_LIMIT))
            return false;
    }
    cpui386_export_state(cpu, &state);

    for (unsigned i = 0; i < 8; ++i) {
        if (state.gpr[i] != before.gpr[i]) {
            uint64_t *gpr = vmx_legacy_gpr(vm, i);
            if (gpr)
                *gpr = state.gpr[i];
            else
                vm_write(VMCS_GUEST_RSP, state.gpr[i]);
        }
        /* Retain native descriptor fields for segments the decoder kept. */
        if (state.seg[i].sel != before.seg[i].sel || state.seg[i].base != before.seg[i].base ||
            state.seg[i].limit != before.seg[i].limit || state.seg[i].ar != before.seg[i].ar) {
            vm_write(VMCS_GUEST_ES_SEL + 2 * i, state.seg[i].sel);
            vm_write(VMCS_GUEST_ES_BASE + 2 * i, state.seg[i].base);
            vm_write(VMCS_GUEST_ES_LIMIT + 2 * i, state.seg[i].limit);
            vm_write(VMCS_GUEST_ES_AR + 2 * i, state.seg[i].ar);
        }
    }
    vm_write(VMCS_GUEST_RIP, state.eip);
    vm_write(VMCS_GUEST_RFLAGS, state.eflags | 2);
    vm->cr2 = state.cr2;
    if (state.cr3 != before.cr3) {
        vm_write(VMCS_GUEST_CR3, state.cr3);
        if (!ept_flush())
            vm->blocked = true;
    }
    /* A guest task switch sets CR0.TS. Keep the hardware and guest
     * views in sync without changing the other control bits. */
    if (vm->exit_reason == EXIT_TASK_SWITCH && (state.cr0 ^ before.cr0) == 8 &&
        (state.cr0 & 8)) {
        vm_write(VMCS_GUEST_CR0, vm_read(VMCS_GUEST_CR0) | 8);
        vm_write(VMCS_CR0_SHADOW, vm_read(VMCS_CR0_SHADOW) | 8);
        before.cr0 = state.cr0;
    }
    /* Stop on control or table changes the return path cannot represent. */
    if (state.cr0 != before.cr0 || state.gdt_base != before.gdt_base ||
        state.gdt_limit != before.gdt_limit || state.idt_base != before.idt_base ||
        state.idt_limit != before.idt_limit || state.halted)
        vm->blocked = true;
    const uint64_t shadow = vm_read(VMCS_GUEST_INTERRUPTIBILITY);
    if (shadow & 3)
        vm_write(VMCS_GUEST_INTERRUPTIBILITY, shadow & ~UINT64_C(3));
    return true;
}

/* Fetch only from normal guest RAM. The CPU already checked the fetch
 * and data permissions. Keep other paging modes on the usual decoder. */
static bool v2_code_page(const vm_t *vm, uint32_t linear, uint32_t cr0, uint32_t *phys)
{
    uint32_t address = linear;
    if (cr0 & (1u << 31)) {
        if (vm_read(VMCS_GUEST_CR4) & ((1u << 4) | (1u << 5))) return false;
        uint32_t table = (uint32_t)vm_read(VMCS_GUEST_CR3) & ~4095u;
        for (int bit = 22; bit >= 12; bit -= 10) {
            if ((uint64_t)table + 4096 > vm->ram_size || (table >= 0xa0000 && table < 0x100000))
                return false;
            uint32_t entry;
            memcpy(&entry, vm->ram + table + 4 * ((linear >> bit) & 1023), 4);
            if (!(entry & 1) || (bit == 22 && (entry & 128))) return false;
            table = entry & ~4095u;
        }
        address = table | (linear & 4095);
    }
    if (address >= vm->ram_size || (address >= 0xa0000 && address < 0x100000))
        return false;
    *phys = address;
    return true;
}

#include "planar.h"
#ifdef FENIX86_CLASSIC_VMX
/* Shadow CR3 refers to host tables. Only accept flat, unpaged guest accesses. */
bool bare_classic_planar(PC *pc, guest_regs_t *regs, uint32_t address)
{
    if (vm_read(VMCS_CR0_SHADOW) & 0x80000000u) return false;
    vm_t ctx = { .ram=(uint8_t *)pc->phys_mem, .ram_size=pc->phys_mem_size,
                 .regs=*regs, .a20_enabled=true, .exit_qual=2, .exit_gpa=address };
    if (!planar_run_mode(&ctx,pc,true)) return false;
    *regs=ctx.regs;
    return true;
}
#endif

static bool vmx_graphics_access(vm_t *vm, const PC *pc)
{
    uint32_t offset;
    if (!vm->a20_enabled || vm->exit_gpa > UINT32_MAX)
        return false;
    /* WGPU takes precedence in the PC bus callbacks too. Only accelerate
     * aligned register MOVs. The BAR remains trapped and submissions still
     * run all descriptor, surface and fence checks in wgpu_write(). */
    const uint32_t addr = (uint32_t)vm->exit_gpa;
    const bool wgpu = addr >= vm->ram_size && wgpu_register_dword(pc->wgpu, addr);
    if (!wgpu && (!pc->voodoo2 || !voodoo2_decode(pc->voodoo2, addr, 1, &offset)))
        return false;
    const uint32_t cr0 = vmx_guest_control(VMCS_GUEST_CR0, VMCS_CR0_MASK, VMCS_CR0_SHADOW);
    const uint32_t flags = (uint32_t)vm_read(VMCS_GUEST_RFLAGS);
    if (!(cr0 & 1) || (flags & ((1u << 17) | (1u << 8))) ||
        !(vm_read(VMCS_GUEST_CS_AR) & (1u << 14)) ||
        (vm_read(VMCS_GUEST_DR7) & 255) || vm_read(VMCS_GUEST_PENDING_DBG) ||
        (vm_read(VMCS_ENTRY_INTR_INFO) & VMX_EVENT_VALID))
        return false;
    const uint32_t ip = (uint32_t)vm_read(VMCS_GUEST_RIP);
    const uint32_t linear = (uint32_t)vm_read(VMCS_GUEST_CS_BASE) + ip;
    uint32_t phys;
    if (!v2_code_page(vm, linear, cr0, &phys)) return false;
    uint8_t bytes[15];
    unsigned n = 4096 - (linear & 4095);
    if (n > sizeof(bytes)) n = sizeof(bytes);
    if (n > vm->ram_size - phys) return false;
    memcpy(bytes, vm->ram + phys, n);
    V2Access a;
    if (!v2_decode_access(bytes, n, &a)) {
        if (n == sizeof(bytes) || linear > UINT32_MAX - n ||
            !v2_code_page(vm, linear + n, cr0, &phys) || sizeof(bytes) - n > vm->ram_size - phys)
            return false;
        memcpy(bytes + n, vm->ram + phys, sizeof(bytes) - n);
        if (!v2_decode_access(bytes, sizeof(bytes), &a)) return false;
    }
    if (wgpu && (a.width != 4 || a.kind == V2_FST || a.kind == V2_FSTP))
        return false;
    if ((addr & (a.width - 1)) || (vm->exit_qual & 3) != (a.kind == V2_LOAD ? 1u : 2u) ||
        (uint64_t)ip + a.length - 1 > vm_read(VMCS_GUEST_CS_LIMIT) ||
        (!wgpu && !voodoo2_decode(pc->voodoo2, addr, a.width, &offset))) return false;
    uint64_t *reg = vmx_legacy_gpr(vm, a.reg);
    if (a.kind == V2_FST || a.kind == V2_FSTP) {
        WyseFxState next;
        uint64_t bits;
        if ((cr0 & 12) || !vm_x87_store_prepare(&bits, false, a.kind == V2_FSTP, &next))
            return false;
        if (!(next.status & 0x80) &&
            !voodoo2_write(pc->voodoo2, addr, 4, (uint32_t)bits)) return false;
        vm_x87_store_commit(&next);
    } else {
        const uint32_t old = (uint32_t)(reg ? *reg : vm_read(VMCS_GUEST_RSP));
        if (a.kind == V2_LOAD) {
            uint32_t value;
            if (wgpu ? !wgpu_read(pc->wgpu, addr, 4, &value) :
                       !voodoo2_read(pc->voodoo2, addr, a.width, &value))
                return false;
            if (a.width == 2) value = (old & ~65535u) | (value & 65535u);
            if (reg) *reg = value;
            else vm_write(VMCS_GUEST_RSP, value);
        } else {
            uint32_t value = a.kind == V2_IMM ? a.value : old;
            if (wgpu ? !wgpu_write(pc->wgpu, addr, 4, value) :
                       !voodoo2_write(pc->voodoo2, addr, a.width, a.width == 2 ? value & 65535 : value))
                return false;
        }
    }
    vm_write(VMCS_GUEST_RIP, ip + a.length);
    if (flags & (1u << 16)) vm_write(VMCS_GUEST_RFLAGS, flags & ~(1u << 16));
    const uint64_t shadow = vm_read(VMCS_GUEST_INTERRUPTIBILITY);
    if (shadow & 3) vm_write(VMCS_GUEST_INTERRUPTIBILITY, shadow & ~UINT64_C(3));
    return true;
}

static bool vmx_is_device_access(const vm_t *vm)
{
    enum { EPT_FETCH = 1u << 2, EPT_GLA_VALID = 1u << 7, EPT_FINAL_ADDRESS = 1u << 8 };
    if ((vm->exit_qual & (EPT_FETCH | EPT_GLA_VALID | EPT_FINAL_ADDRESS)) !=
        (EPT_GLA_VALID | EPT_FINAL_ADDRESS))
        return false;
    uint64_t gpa = vm->exit_gpa;
    if (!vm->a20_enabled && gpa < vm->ram_size)
        gpa &= ~(UINT64_C(1) << 20);
    /* SeaBIOS also probes the guest IOAPIC and PCI apertures above RAM.
     * Route final 32-bit data cycles to the PC bus (including open bus).
     * Keep the reset ROM, instruction fetches and page walks unmapped
     * by this path. No host memory is mapped for these accesses. */
    if (gpa >= vm->ram_size && gpa < UINT64_C(0xffff0000) && (vm->exit_qual & 3))
        return true;
    if (gpa >= 0xa0000 && gpa < 0xc0000)
        return true;
    return (vm->exit_qual & 2) && gpa >= 0xc0000 && gpa < 0x100000 &&
           !(ept_pt_low[gpa >> 12] & EPT_W);
}

static BareVmxSliceResult vmx_slice_failed(vm_t *vm) {
    vm->blocked = true;
    return BARE_VMX_SLICE_FAILED;
}

BareVmxSliceResult bare_vmx_run_slice(vm_t *vm, const PC *pc, uint32_t timer_ticks) {
    const CPU_CB *bus = &pc->cpu->cb;
    enum { MAX_ENTRIES = 64 };
    const uint32_t entry_failed = UINT32_C(1) << 31;
    if (!vm || vm != native_guest || !native_host_ready || vm->blocked)
        return BARE_VMX_SLICE_FAILED;
    if (!timer_ticks)
        return BARE_VMX_SLICE_YIELD;
    if (!vmx_sync_a20(vm))
        return vmx_slice_failed(vm);

    const bool saved_timer = (native_controls.exit & EXIT_SAVE_PREEMPT) != 0;
    for (unsigned entry = 0; entry < MAX_ENTRIES && pc->shutdown_state != 8; ++entry) {
        if (vm->interrupted_event &&
            !(vm_read(VMCS_ENTRY_INTR_INFO) & VMX_EVENT_VALID))
            return BARE_VMX_SLICE_EXIT_PENDING;

        /* Arm once, before an IRQ acknowledge. A parked HLT with no queued
         * interrupt returns to the scheduler without entering the guest. */
        if (!entry && vmx_vmwrite(VMCS_PREEMPTION_TIMER, timer_ticks < 2 ? 2 : timer_ticks))
            return vmx_slice_failed(vm);
        const VmxPicResult pic = vmx_queue_pic(bus);
        if (pic == VMX_PIC_FAILED)
            return vmx_slice_failed(vm);
        if (pic == VMX_PIC_WAKE)
            vm->halted = false;
        if (vm->halted)
            return BARE_VMX_SLICE_HALTED;
        if (!vm_run(vm) || (vm->exit_reason & entry_failed))
            return vmx_slice_failed(vm);

        /* An event being delivered belongs to the scheduler. Handling the
         * exit or re-entering here could lose that guest event. */
        vm->interrupted_event = (vm_read(VMCS_IDT_VECTORING_INFO) & VMX_EVENT_VALID) != 0;
        if (vm->interrupted_event)
            return BARE_VMX_SLICE_EXIT_PENDING;
        const int errors = vmwrite_errors;
        bool stepped_device = false;
        switch (vm->exit_reason & 0xffffu) {
        case EXIT_INTR_WINDOW:
            /* Retry the pending PIC request at the next entry. */
            break;
        case EXIT_PREEMPTION_TIMER:
            return BARE_VMX_SLICE_YIELD;
        case EXIT_EXTERNAL_INTR:
            return BARE_VMX_SLICE_HOST_INTERRUPT;
        case EXIT_HLT:
            if (!vm->exit_instr_len || vm->exit_instr_len > 15)
                return BARE_VMX_SLICE_EXIT_PENDING;
            vm_skip_instr(vm);
            if (vmwrite_errors != errors)
                return vmx_slice_failed(vm);
            vm->halted = true;
            return BARE_VMX_SLICE_HALTED;
        case EXIT_IO:
            if (vm->exit_qual & (1u << 4)) {
                if (!vm->exit_instr_len || vm->exit_instr_len > 15 || !vmx_step_device(vm, false))
                    return BARE_VMX_SLICE_EXIT_PENDING;
                stepped_device = true;
            } else if ((vm->exit_qual >> 16) == 0x8900 && bus && bus->io == pc) {
                PC *io_pc = bus->io;
                io_pc->apm_exit_ip = vm_read(VMCS_GUEST_CS_BASE) + vm_read(VMCS_GUEST_RIP);
                const bool ok = bare_vmx_scalar_io(vm, bus);
                io_pc->apm_exit_ip = 0;
                if (!ok) return BARE_VMX_SLICE_EXIT_PENDING;
            } else if (!bus || !bare_vmx_scalar_io(vm, bus)) {
                return BARE_VMX_SLICE_EXIT_PENDING;
            }
            if (!vmx_sync_a20(vm))
                return vmx_slice_failed(vm);
            if (!vmx_video_unchanged_io(vm->exit_qual) &&
                (!vmx_vga_window(vm, pc->vga) || !sync_video_windows(vm, pc)))
                return vmx_slice_failed(vm);
            break;
        case EXIT_TASK_SWITCH:
            /* CALL, IRET and JMP are decoded exactly once by the PC
             * interpreter. An IDT task gate needs event delivery instead. */
            if (((vm->exit_qual >> 30) & 3) == 3 || !vm->exit_instr_len ||
                vm->exit_instr_len > 15 || !vmx_step_device(vm, false))
                return BARE_VMX_SLICE_EXIT_PENDING;
            if (!vmx_sync_a20(vm) || !ept_flush())
                return vmx_slice_failed(vm);
            stepped_device = true;
            break;
        case EXIT_EPT_VIOLATION:
            if (!vmx_is_device_access(vm))
                return BARE_VMX_SLICE_EXIT_PENDING;
            if (planar_run(vm, pc) || vmx_graphics_access(vm, pc)) break;
            if (vm->exit_gpa >= vm->ram_size) {
                int mapped = map_video_fault(vm, pc);
                if (mapped < 0)
                    return vmx_slice_failed(vm);
                if (mapped)
                    break;
            }
            if (!vmx_step_device(vm,
                    vm->exit_gpa >= 0xa0000 && vm->exit_gpa < 0xb0000 &&
                    pc->vga && !vga_vbe_on(pc->vga) && vga_get_mode(pc->vga) == 2 &&
                    !(pc->vga->gr[5] & 0x60) && !(pc->vga->sr[4] & 8) &&
                    !(vm_read(VMCS_GUEST_INTERRUPTIBILITY) & 3)))
                return BARE_VMX_SLICE_EXIT_PENDING;
            stepped_device = true;
            if (!vmx_sync_a20(vm) || !vmx_vga_window(vm, pc->vga) ||
                !sync_video_windows(vm, pc))
                return vmx_slice_failed(vm);
            break;
        case EXIT_INVD:
        case EXIT_WBINVD:
            if (!vmx_guest_cache_op(vm))
                return BARE_VMX_SLICE_EXIT_PENDING;
            break;
        case EXIT_CR_ACCESS:
            if (!vmx_guest_cr_access(vm))
                return BARE_VMX_SLICE_EXIT_PENDING;
            break;
        case EXIT_RDMSR:
        case EXIT_WRMSR:
            if (!vmx_guest_msr(vm))
                return BARE_VMX_SLICE_EXIT_PENDING;
            break;
        case EXIT_CPUID: {
            if (vm->exit_instr_len < 2 || vm->exit_instr_len > 15)
                return BARE_VMX_SLICE_EXIT_PENDING;
            uint32_t a, b, c, d;
            /* Match the WGPU driver query independently of the selected
             * guest CPU. Return only cache operations available here. */
            if (pc->wgpu && (uint32_t)vm->regs.rax == WGPU_CPU_QUERY && !(uint32_t)vm->regs.rcx) {
                uint32_t host[4];
                cpuid(1, 0, host);
                a = WGPU_CPU_SIGNATURE;
                b = c = 0;
                d = wgpu_cpu_native_caps(host[1], host[3]);
            } else {
                pc_cpu_native_cpuid(vm->cpu_gen, (uint32_t)vm->regs.rax, &a, &b, &c, &d);
            }
            vm->regs.rax = a;
            vm->regs.rbx = b;
            vm->regs.rcx = c;
            vm->regs.rdx = d;
            vm_skip_instr(vm);
            break;
        }
        default:
            return BARE_VMX_SLICE_EXIT_PENDING;
        }
        if (vm->blocked || vmwrite_errors != errors)
            return vmx_slice_failed(vm);
        if (stepped_device || !saved_timer || vm_read(VMCS_PREEMPTION_TIMER) < 2)
            return BARE_VMX_SLICE_YIELD;
    }
    return BARE_VMX_SLICE_YIELD;
}
#endif
