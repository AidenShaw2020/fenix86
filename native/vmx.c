/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "boot.h"
#include "pc.h"
#include "vmx_guest.h"
#include "../efi/src/vm.h"
#include "x86.h"
#include "../efi/src/vmx_session.h"
#include <string.h>

enum {
    FEATURE_CONTROL = 0x3a,
    VMX_BASIC = 0x480,
    VMX_MISC = 0x485,
    VMX_CR0_FIXED0 = 0x486,
    VMX_CR0_FIXED1 = 0x487,
    VMX_CR4_FIXED0 = 0x488,
    VMX_CR4_FIXED1 = 0x489,
    VMX_EPT_VPID_CAP = 0x48c,
    CR0_NE = 1u << 5,
    CR4_VMXE = 1u << 13
};

static _Alignas(4096) uint32_t vmxon_region[1024];
static _Alignas(4096) uint32_t vmcs_region[1024];

static void write_cr0(uintptr_t value)
{
    __asm__ volatile("mov %0, %%cr0" :: "r"(value) : "memory");
}

static void write_cr4(uintptr_t value)
{
    __asm__ volatile("mov %0, %%cr4" :: "r"(value) : "memory");
}

static struct {
    uint64_t cr0, cr4, vmcs, basic;
    uint32_t signature, apic;
    BareVmxControls controls;
    bool active;
} session;

static void leave_vmx(void)
{
    if (vmx_vmxoff()) {
        bare_serial("Fenix86: VMXOFF failed; cannot restore host control registers\n");
        bare_halt();
    }
}

const char *bare_vmx_close(void)
{
    if (!session.active)
        return NULL;
    const bool clear_failed = vmx_vmclear(&session.vmcs) != 0;
    leave_vmx();
    write_cr4(session.cr4);
    write_cr0(session.cr0);
    session.active = false;
    return clear_failed ? "VMCS clear failed" : NULL;
}

#ifdef FENIX86_CLASSIC_VMX
#include "vmx_classic_controls.h"
#endif

static const char *open_session_mode(BareVmxControls *selected, bool restore, bool classic)
{
    if (session.active)
        return "VMX session already active";
    uint32_t cpu[4];
    cpuid(1, 0, cpu);
    if (!(cpu[2] & (1u << 5)))
        return "not exposed by CPU";
    /* Firmware owns FEATURE_CONTROL. Leave the setting and lock untouched. */
    if ((rdmsr(FEATURE_CONTROL) & 5) != 5)
        return "not enabled and locked by firmware";

    uint64_t basic = rdmsr(VMX_BASIC);
    unsigned size = (basic >> 32) & 0x1fff;
    if (!size || size > sizeof(vmxon_region) || ((basic >> 50) & 15) != 6)
        return "unsupported VMCS region";
    uint64_t vmxon = (uintptr_t)vmxon_region, vmcs = (uintptr_t)vmcs_region;
    if ((basic & (UINT64_C(1) << 48)) && ((vmxon | vmcs) >> 32))
        return "VMCS region must be below 4 GiB";

    BareVmxControls controls;
#ifdef FENIX86_CLASSIC_VMX
    if (classic) {
        if (restore || !bare_classic_controls(basic, rdmsr, &controls))
            return "unsupported classic controls";
    } else
#else
    (void)classic;
#endif
    if (!bare_vmx_controls(basic, rdmsr, &controls))
        return "missing required VMX controls";

    enum {
        EPT_WALK4 = 1u << 6, EPT_WB = 1u << 14, EPT_2M = 1u << 16,
        EPT_INVEPT = 1u << 20, EPT_INVEPT_SINGLE = 1u << 25
    };
    const uint32_t ept = EPT_WALK4 | EPT_WB | EPT_2M | EPT_INVEPT | EPT_INVEPT_SINGLE;
    if (!classic && (rdmsr(VMX_EPT_VPID_CAP) & ept) != ept)
        return "missing EPT mapping or invalidation support";

    uintptr_t cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    uint64_t cr4 = read_cr4();
    if (cr4 & CR4_VMXE)
        return "VMXE already set";
    uint64_t vmx_cr0 = cr0 | CR0_NE;
    uint64_t vmx_cr4 = cr4 | CR4_VMXE;
    uint64_t required_cr0 = rdmsr(VMX_CR0_FIXED0), required_cr4 = rdmsr(VMX_CR4_FIXED0);
    if ((vmx_cr0 & required_cr0) != required_cr0 ||
        (vmx_cr0 & ~rdmsr(VMX_CR0_FIXED1)) ||
        (vmx_cr4 & required_cr4) != required_cr4 ||
        (vmx_cr4 & ~rdmsr(VMX_CR4_FIXED1)))
        return "incompatible host control registers";

    memset(vmxon_region, 0, sizeof(vmxon_region));
    vmxon_region[0] = (uint32_t)basic & 0x7fffffff;
    if (restore) {
        const BareVmxControls *old = &session.controls;
        if (cpu[0] != session.signature || (cpu[1] >> 24) != session.apic ||
            basic != session.basic || vmcs != session.vmcs ||
            vmcs_region[0] != vmxon_region[0] || vmcs_region[1] ||
            controls.pin != old->pin || controls.primary != old->primary ||
            controls.secondary != old->secondary || controls.entry != old->entry ||
            controls.exit != old->exit || controls.interrupt_window != old->interrupt_window)
            return "incompatible VMX resume state";
    } else {
        memset(vmcs_region, 0, sizeof(vmcs_region));
        vmcs_region[0] = vmxon_region[0];
    }
    write_cr0(vmx_cr0);
    write_cr4(vmx_cr4);
    const char *error = NULL;
    if (vmx_vmxon(&vmxon))
        error = "VMXON failed";
    else if ((!restore && vmx_vmclear(&vmcs)) || vmx_vmptrld(&vmcs)) {
        error = "VMCS initialization failed";
        leave_vmx();
    }
    if (error) {
        write_cr4(cr4);
        write_cr0(cr0);
        return error;
    }

    session.cr0 = cr0;
    session.cr4 = cr4;
    session.vmcs = vmcs;
    session.signature = cpu[0];
    session.apic = cpu[1] >> 24;
    session.basic = basic;
    session.controls = controls;
    session.active = true;
    if (selected)
        *selected = controls;
    return NULL;
}

static const char *open_session(BareVmxControls *selected, bool restore)
{
    return open_session_mode(selected, restore, false);
}

#ifdef FENIX86_CLASSIC_VMX
#include "vmx_classic.h"

bool bare_vmx_classic_active(void)
{
    return classic_pc != NULL;
}
#endif

const char *bare_vmx_open(BareVmxControls *selected)
{
    return open_session(selected, false);
}

static const char *probe_vmx(void)
{
    const char *error = bare_vmx_open(NULL);
    if (error)
        return error;
    const bool field_verified = !vmx_vmwrite(VMCS_GUEST_RIP, 0x7c00) &&
                                vmx_vmread(VMCS_GUEST_RIP) == 0x7c00;
    error = bare_vmx_close();
    if (error)
        return error;
    return field_verified ? "VMCS read/write verified" : "VMCS read/write failed";
}

void bare_vmx_probe(void)
{
    bare_serial("Fenix86: VT-x probe: ");
    bare_serial(probe_vmx());
    bare_serial("\n");
}


static struct {
    PC *pc;
    vm_t vm;
    uint32_t slice_ticks;
    bool stopped, parked;
} live_vmx;

static uint64_t vmx_tsc(void)
{
    uint32_t low, high;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) :: "memory");
    return (uint64_t)high << 32 | low;
}

static uint32_t vmx_slice_ticks(void)
{
    enum { CALIBRATION_US = 1000, SLICE_US = 250 };
    const unsigned shift = (unsigned)rdmsr(VMX_MISC) & 31u;
    const uint64_t start_us = bare_time_us();
    const uint64_t start_ticks = vmx_tsc();
    uint64_t elapsed = 0;
    for (unsigned poll = 0; poll < 400000 && elapsed < CALIBRATION_US; ++poll)
        elapsed = bare_time_us() - start_us;
    const uint64_t delta = vmx_tsc() - start_ticks;
    if (elapsed < CALIBRATION_US || elapsed > 20000 ||
        delta < 100 * elapsed || delta > 12000 * elapsed)
        return 0;
    const uint32_t ticks = (uint32_t)(((delta * SLICE_US) / elapsed) >> shift);
    return ticks >= 2 ? ticks : 0;
}

bool bare_vmx_start(PC *pc)
{
    if (!pc)
        return false;
    uint32_t cpu[4];
    cpuid(1, 0, cpu);
    const char *error = NULL;
    uint32_t ticks = 0;
    if (!(cpu[2] & (1u << 5)))
        error = "not exposed by CPU";
    else if ((rdmsr(FEATURE_CONTROL) & 5) != 5)
        error = "not enabled and locked by firmware";
    else if (!(cpu[3] & (1u << 4)) || !(ticks = vmx_slice_ticks()))
        error = "preemption timer calibration failed";
    if (!error)
        error = vmx_host_init();
    if (!error)
        error = vm_create(&live_vmx.vm, pc->phys_mem, (size_t)pc->phys_mem_size);
    if (error) {
#ifdef FENIX86_CLASSIC_VMX
        if (!session.active && (cpu[2] & 32) && (rdmsr(FEATURE_CONTROL) & 5) == 5)
            classic_probe(pc);
        if (classic_pc==pc) return true;
#endif
        bare_serial("Fenix86: VT-x guest unavailable: ");
        bare_serial(error);
        bare_serial("\n");
        return false;
    }
    bare_vmx_bind_pc_cpu(&live_vmx.vm, pc->cpu);
    live_vmx.pc = pc;
    live_vmx.slice_ticks = ticks;
    bare_serial("Fenix86: Intel VT-x guest backend active\n");
    return true;
}

bool bare_vmx_s3_ready(PC *pc)
{
    return pc && pc == live_vmx.pc && session.active && !live_vmx.parked &&
           !live_vmx.stopped && !live_vmx.vm.blocked && bare_vmx_host_irq_ready();
}

/* BSP only, between slices. VMCLEAR commits any CPU-cached VMCS fields to
 * the original region. On failure keep VMX active and cancel the request. */
bool bare_vmx_s3_park(PC *pc)
{
    if (!bare_vmx_s3_ready(pc) || vmx_vmclear(&session.vmcs))
        return false;
    live_vmx.vm.launched = false;
    live_vmx.parked = true;
    leave_vmx();
    write_cr4(session.cr4);
    write_cr0(session.cr0);
    session.active = false;
    return true;
}

bool bare_vmx_s3_restore(PC *pc)
{
    if (!pc || pc != live_vmx.pc || !live_vmx.parked || session.active)
        return false;
    const char *error = open_session(NULL, true);
    if (error) {
        bare_serial(error);
        return false;
    }
    const uint32_t ticks = vmx_slice_ticks();
    if (!ticks || !bare_vmx_rebind_host(&live_vmx.vm)) {
        (void)bare_vmx_close();
        return false;
    }
    live_vmx.slice_ticks = ticks;
    live_vmx.parked = false;
    return true;
}

bool bare_vmx_step(PC *pc)
{
#ifdef FENIX86_CLASSIC_VMX
    if (pc && pc==classic_pc) return classic_step(pc);
#endif
    if (!pc || pc != live_vmx.pc)
        return false;
    if (live_vmx.parked || live_vmx.stopped || pc->reset_request)
        return true;
    vm_t *vm = &live_vmx.vm;
    const BareVmxSliceResult result = bare_vmx_run_slice(vm, pc, live_vmx.slice_ticks);
    if (result == BARE_VMX_SLICE_EXIT_PENDING || result == BARE_VMX_SLICE_FAILED) {
        live_vmx.stopped = true;
        bare_serial("Fenix86: Intel VT-x guest stopped, exit ");
        bare_serial_hex(vm->exit_reason);
        bare_serial(" qualification ");
        bare_serial_hex(vm->exit_qual);
        bare_serial("\n");
    }
    return true;
}

bool bare_vmx_reset_pc(PC *pc)
{
#ifdef FENIX86_CLASSIC_VMX
    if (pc && pc==classic_pc) return true;
#endif
    if (!pc || pc != live_vmx.pc)
        return false;
    live_vmx.stopped = !bare_vmx_reset_guest(&live_vmx.vm);
    if (live_vmx.stopped)
        bare_serial("Fenix86: Intel VT-x guest reset failed\n");
    return true;
}
