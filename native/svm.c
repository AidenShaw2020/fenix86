/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "boot.h"
#include "cpu_profile.h"
#include "i8254.h"
#include "i8259.h"
#include "misc.h"
#include "svm.h"
#include "scalar_io.h"
#include "x86.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum {
    MSR_EFER = 0xc0000080u, MSR_VM_CR = 0xc0010114u, MSR_VM_HSAVE_PA = 0xc0010117u,
    EFER_SVME = 1u << 12, VM_CR_SVMDIS = 1u << 4,
    SVM_CPUID = 1u << 2, SVM_NPT = 1u,

    /* AMD APM volume 2, VMCB control area and state-save area. */
    VMCB_EXCEPTIONS = 0x08, VMCB_INTERCEPT = 0x0c,
    VMCB_IOPM = 0x40, VMCB_MSRPM = 0x48, VMCB_ASID = 0x58, VMCB_TLB = 0x5c, VMCB_INT_CTL = 0x60,
    VMCB_EXIT = 0x70, VMCB_INFO1 = 0x78, VMCB_INFO2 = 0x80,
    VMCB_INT_STATE = 0x68, VMCB_EXIT_INT_INFO = 0x88,
    VMCB_NP = 0x90, VMCB_EVENT_INJ = 0xa8, VMCB_NCR3 = 0xb0,
    VMCB_ES = 0x400, VMCB_CS = 0x410, VMCB_SS = 0x420, VMCB_FS = 0x440, VMCB_GS = 0x450,
    VMCB_GDTR = 0x460, VMCB_LDTR = 0x470, VMCB_IDTR = 0x480, VMCB_TR = 0x490,
    VMCB_CPL = 0x4cb, VMCB_EFER = 0x4d0, VMCB_CR4 = 0x548, VMCB_CR3 = 0x550, VMCB_CR0 = 0x558, VMCB_DR7 = 0x560, VMCB_DR6 = 0x568, VMCB_CR2 = 0x640,
    VMCB_RFLAGS = 0x570, VMCB_RIP = 0x578, VMCB_RSP = 0x5d8, VMCB_RAX = 0x5f8,
    VMCB_STAR = 0x600, VMCB_LSTAR = 0x608, VMCB_CSTAR = 0x610, VMCB_SFMASK = 0x618,
    VMCB_KERNEL_GS = 0x620, VMCB_SYSENTER_CS = 0x628, VMCB_SYSENTER_ESP = 0x630,
    VMCB_SYSENTER_EIP = 0x638, VMCB_GPAT = 0x668,

    SVM_INTERCEPT_INTR = 1u << 0, SVM_INTERCEPT_NMI = 1u << 1,
    SVM_INTERCEPT_IRET = 1u << 20, SVM_INTERCEPT_SWINT = 1u << 21, SVM_INTERCEPT_HLT = 1u << 24, SVM_INTERCEPT_IO = 1u << 27,
    SVM_INTERCEPT_MSR = 1u << 28, SVM_INTERCEPT_SHUTDOWN = 1u << 31,
    SVM_INTERCEPT_VINTR = 1u << 4, SVM_EXIT_VINTR = 0x64,
    SVM_V_IRQ = 1u << 8, SVM_V_IGN_TPR = 1u << 20,
    SVM_V_INTR_MASKING = 1u << 24, SVM_EXIT_INTR = 0x60,
    SVM_EXIT_IRET = 0x74, SVM_EXIT_HLT = 0x78, SVM_EXIT_IO = 0x7b, SVM_EXIT_MSR = 0x7c, SVM_EXIT_NPF = 0x400,
    SVM_RFLAGS_IF = 1u << 9, SVM_INT_SHADOW = 1u,
    SVM_IO_IN = 1u, SVM_IO_STRING = 1u << 2, SVM_IO_REP = 1u << 3,
    PAGE_BYTES = 4096, PAGE_PRESENT_WRITE_USER = 7,
    TEST_CODE = 0x7000, TEST_UNMAPPED = 0x8000, TEST_PORT = 0xf4
};

static _Alignas(PAGE_BYTES) uint64_t host_save[PAGE_BYTES / 8];
static _Alignas(PAGE_BYTES) uint64_t host_aux[PAGE_BYTES / 8];
static _Alignas(PAGE_BYTES) uint64_t vmcb[PAGE_BYTES / 8];
static _Alignas(PAGE_BYTES) uint8_t io_permission[3 * PAGE_BYTES];
static _Alignas(PAGE_BYTES) uint8_t msr_permission[2 * PAGE_BYTES];
static _Alignas(PAGE_BYTES) uint64_t npt[4][PAGE_BYTES / 8];
static _Alignas(PAGE_BYTES) uint64_t npt_reset_alias[2][PAGE_BYTES / 8];
#if UINTPTR_MAX > UINT32_MAX
static _Alignas(PAGE_BYTES) uint8_t guest_page[PAGE_BYTES];
static _Alignas(PAGE_BYTES) uint64_t guest_long_tables[3][PAGE_BYTES / 8];

#endif

static void vmcb_write32(unsigned offset, uint32_t value)
{
    memcpy((uint8_t *)vmcb + offset, &value, sizeof(value));
}

static void vmcb_set_segment(unsigned offset, uint16_t attributes, uint32_t limit)
{
    vmcb[offset / 8] = (uint64_t)limit << 32 | (uint32_t)attributes << 16;
}

/* Memory layout follows the register order in svm_entry.S. */
enum SvmGpr {
    SVM_RCX, SVM_RDX, SVM_RBX, SVM_RBP, SVM_RSI, SVM_RDI,
    SVM_R8, SVM_R9, SVM_R10, SVM_R11, SVM_R12, SVM_R13, SVM_R14, SVM_R15,
    SVM_GPR_COUNT
};
typedef struct {
    uint64_t gpr[SVM_GPR_COUNT];
    _Alignas(16) uint8_t fx[512];
} SvmRegisters;
_Static_assert(offsetof(SvmRegisters, fx) == 112, "FXSAVE offset in svm_entry.S");

/* Entry and return both require physical interrupts disabled in the host.
 * host_if selects whether they can cause a VM exit while the guest runs. */
void bare_svm_enter(uintptr_t vmcb_address, SvmRegisters *regs, bool host_if,
                    uintptr_t host_aux_address);

#if UINTPTR_MAX > UINT32_MAX
static void svm_run_probe(SvmRegisters *regs)
{
    bare_svm_enter((uintptr_t)vmcb, regs, false, (uintptr_t)host_aux);
}

#endif

enum {
    APIC_BASE_MSR = 0x1b, APIC_X2 = 1u << 10, APIC_ENABLE = 1u << 11,
    X2APIC_MSR = 0x800, LEGACY_PIC_MASTER_MASK = 0x21, LEGACY_PIC_SLAVE_MASK = 0xa1,
    APIC_EOI = 0xb0, APIC_SVR = 0xf0, APIC_ISR_HIGH = 0x170,
    APIC_IRR_HIGH = 0x270, APIC_LVT_TIMER = 0x320, APIC_INITIAL_COUNT = 0x380,
    APIC_CURRENT_COUNT = 0x390, APIC_TIMER_DIVIDE = 0x3e0,
    APIC_TIMER_MASK = 1u << 16, APIC_TIMER_DEADLINE = 1u << 18,
    APIC_SOFTWARE_ENABLE = 1u << 8,
    TIMER_VECTOR = 0xf1, SPURIOUS_VECTOR = 0xff,
    TIMER_PENDING = 1u << (TIMER_VECTOR & 31),
    TIMER_DIVIDE_16 = 3
};

#define APIC_BASE UINT32_C(0xfee00000)

volatile uint8_t bare_svm_timer_fired;
void bare_svm_timer_irq(void);
void bare_svm_spurious_irq(void);

static uint32_t lapic_read(bool x2, unsigned reg)
{
    if (x2)
        return (uint32_t)rdmsr(X2APIC_MSR + reg / 16);
    return *(volatile uint32_t *)(uintptr_t)(APIC_BASE + reg);
}

static void lapic_write(bool x2, unsigned reg, uint32_t value)
{
    if (x2)
        wrmsr(X2APIC_MSR + reg / 16, value);
    else
        *(volatile uint32_t *)(uintptr_t)(APIC_BASE + reg) = value;
}

typedef struct {
    bool x2;
    uint32_t lvt, initial, svr, divide, ticks;
    uintptr_t priority;
    uint8_t master_mask, slave_mask;
} SvmDeadline;

static void svm_deadline_close(const SvmDeadline *d)
{
    lapic_write(d->x2, APIC_TIMER_DIVIDE, d->divide);
    lapic_write(d->x2, APIC_LVT_TIMER, d->lvt);
    lapic_write(d->x2, APIC_INITIAL_COUNT, d->initial);
    lapic_write(d->x2, APIC_SVR, d->svr);
    bare_set_interrupt_gate(TIMER_VECTOR, bare_fault);
    bare_set_interrupt_gate(SPURIOUS_VECTOR, bare_fault);
#if UINTPTR_MAX > UINT32_MAX
    __asm__ volatile("mov %0, %%cr8" :: "r"(d->priority) : "memory");
#else
    lapic_write(d->x2, 0x80, d->priority);
#endif
    out8(LEGACY_PIC_SLAVE_MASK, d->slave_mask);
    out8(LEGACY_PIC_MASTER_MASK, d->master_mask);
}

static const char *svm_deadline_open(SvmDeadline *d)
{
    uint32_t cpu[4];
    cpuid(1, 0, cpu);
    if (!(cpu[3] & (1u << 9)))
        return "host timer unavailable: no local APIC";
    uint64_t apic = rdmsr(APIC_BASE_MSR);
    bool x2 = (apic & APIC_X2) != 0;
    if (!(apic & APIC_ENABLE) || (!x2 && (apic & ~UINT64_C(0xfff)) != APIC_BASE))
        return "host timer unavailable: local APIC disabled or unmapped";

    uint32_t lvt = lapic_read(x2, APIC_LVT_TIMER);
    /*
     * Firmware can leave a periodic countdown running with its interrupt
     * masked. Preserve that configuration without relying on its phase.
     */
    if (!(lvt & APIC_TIMER_MASK) || (lvt & APIC_TIMER_DEADLINE) ||
        lapic_read(x2, APIC_ISR_HIGH) || lapic_read(x2, APIC_IRR_HIGH))
        return "host timer unavailable: local APIC timer or priority busy";

    *d = (SvmDeadline){
        .x2 = x2, .lvt = lvt, .initial = lapic_read(x2, APIC_INITIAL_COUNT),
        .svr = lapic_read(x2, APIC_SVR), .divide = lapic_read(x2, APIC_TIMER_DIVIDE),
        .master_mask = in8(LEGACY_PIC_MASTER_MASK), .slave_mask = in8(LEGACY_PIC_SLAVE_MASK)
    };
#if UINTPTR_MAX > UINT32_MAX
    __asm__ volatile("mov %%cr8, %0" : "=r"(d->priority));
#else
    d->priority = lapic_read(x2, 0x80);
#endif
    out8(LEGACY_PIC_MASTER_MASK, 0xff);
    out8(LEGACY_PIC_SLAVE_MASK, 0xff);
#if UINTPTR_MAX > UINT32_MAX
    __asm__ volatile("mov %0, %%cr8" :: "r"((uintptr_t)14) : "memory");
#else
    lapic_write(x2, 0x80, 0xe0);
#endif
    bare_set_interrupt_gate(TIMER_VECTOR, bare_svm_timer_irq);
    bare_set_interrupt_gate(SPURIOUS_VECTOR, bare_svm_spurious_irq);
    lapic_write(x2, APIC_SVR, (d->svr & ~0xffu) | APIC_SOFTWARE_ENABLE | SPURIOUS_VECTOR);
    lapic_write(x2, APIC_LVT_TIMER, APIC_TIMER_MASK | TIMER_VECTOR);
    lapic_write(x2, APIC_TIMER_DIVIDE, TIMER_DIVIDE_16);
    lapic_write(x2, APIC_INITIAL_COUNT, UINT32_MAX);

    uint64_t start = bare_time_us();
    for (unsigned i = 0; i < 65536 && bare_time_us() - start < 1000; ++i)
        cpu_pause();
    d->ticks = UINT32_MAX - lapic_read(x2, APIC_CURRENT_COUNT);
    lapic_write(x2, APIC_INITIAL_COUNT, 0);
    if (!d->ticks || d->ticks >= UINT32_MAX / 8) {
        svm_deadline_close(d);
        return "host timer calibration failed";
    }
    return NULL;
}

static void svm_deadline_arm(const SvmDeadline *d, unsigned periods)
{
    bare_svm_timer_fired = 0;
    lapic_write(d->x2, APIC_LVT_TIMER, TIMER_VECTOR);
    lapic_write(d->x2, APIC_INITIAL_COUNT, d->ticks * periods);
}

static bool svm_deadline_finish(const SvmDeadline *d)
{
    lapic_write(d->x2, APIC_INITIAL_COUNT, 0);
    lapic_write(d->x2, APIC_LVT_TIMER, APIC_TIMER_MASK | TIMER_VECTOR);
    if (lapic_read(d->x2, APIC_IRR_HIGH) & TIMER_PENDING) {
        __asm__ volatile("sti; nop; cli" ::: "memory");
        if (bare_svm_timer_fired)
            lapic_write(d->x2, APIC_EOI, 0);
    }
    return bare_svm_timer_fired;
}

#ifdef FENIX86_CLASSIC_VMX
/* The two CPU backends are mutually exclusive. Share the BSP timer,
 * including its calibration, interrupt gates and restoration. */
static SvmDeadline classic_deadline;
bool bare_classic_timer_open(void)
{
    if (svm_deadline_open(&classic_deadline)) return false;
    classic_deadline.ticks = classic_deadline.ticks / 4 + 1;
    return true;
}
void bare_classic_timer_arm(void) { svm_deadline_arm(&classic_deadline,1); }
bool bare_classic_timer_finish(void) { return svm_deadline_finish(&classic_deadline); }
void bare_classic_timer_close(void) { svm_deadline_close(&classic_deadline); }
#endif

#if UINTPTR_MAX > UINT32_MAX
static bool svm_run_bounded(const SvmDeadline *d, SvmRegisters *regs, unsigned periods)
{
    svm_deadline_arm(d, periods);
    /* Host IF controls physical interrupts in V_INTR_MASKING mode. */
    bare_svm_enter((uintptr_t)vmcb, regs, true, (uintptr_t)host_aux);
    return svm_deadline_finish(d);
}

static const char *svm_probe_timer(SvmRegisters *regs)
{
    enum { LOOP_IP = 0x7180, LOOP_COUNT = 0x08000000 };
    static const uint8_t loop_code[] = {
        0xb8, 0, 0, 0, 8, /* mov eax, 0x08000000 */
        0x48,             /* dec eax */
        0x75, 0xfd,       /* jnz back to dec */
        0xf4              /* finite fallback if no interrupt arrives */
    };
    SvmDeadline deadline;
    const char *result = svm_deadline_open(&deadline);
    if (result)
        return result;

    memcpy(guest_page + LOOP_IP - TEST_CODE, loop_code, sizeof(loop_code));
    vmcb_write32(VMCB_INT_CTL, SVM_V_INTR_MASKING);
    uint64_t saved_gpr[SVM_GPR_COUNT];
    memcpy(saved_gpr, regs->gpr, sizeof(saved_gpr));
    result = "host timer did not preempt the guest loop";
    for (unsigned periods = 2; periods <= 8; periods *= 2) {
        vmcb[VMCB_RIP / 8] = LOOP_IP;
        vmcb[VMCB_RAX / 8] = 0;
        bool fired = svm_run_bounded(&deadline, regs, periods);
        uint64_t ip = vmcb[VMCB_RIP / 8];
        uint64_t count = vmcb[VMCB_RAX / 8];
        if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_INTR || !fired ||
            (vmcb[VMCB_RFLAGS / 8] & (1u << 9)) ||
            memcmp(saved_gpr, regs->gpr, sizeof(saved_gpr))) {
            bare_serial("timer exit ");
            bare_serial_hex(vmcb[VMCB_EXIT / 8]);
            bare_serial(fired ? " (acknowledged); " : " (not acknowledged); ");
            break;
        }
        if ((ip == LOOP_IP + 5 || ip == LOOP_IP + 6) && count > 0 && count < LOOP_COUNT) {
            result = NULL;
            break;
        }
        /* A preempted outer VM may see the physical interrupt at entry. */
    }
    svm_deadline_close(&deadline);
    return result;
}

#endif

/* Called only after completing the I/O operation reported by SVM. */
static void svm_retire_io(void)
{
    vmcb[VMCB_RIP / 8] = vmcb[VMCB_INFO2 / 8];
    vmcb[VMCB_INT_STATE / 8] &= ~(uint64_t)SVM_INT_SHADOW;
}

static bool svm_scalar_io(const CPU_CB *bus)
{
    uint64_t info = vmcb[VMCB_INFO1 / 8];
    uint64_t next = vmcb[VMCB_INFO2 / 8];
    uint64_t length = next - vmcb[VMCB_RIP / 8];
    if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_IO ||
        (info & (SVM_IO_STRING | SVM_IO_REP)) || !length || length > 15)
        return false;

    uint64_t value = vmcb[VMCB_RAX / 8];
    unsigned port = (uint16_t)(info >> 16);
    bool input = (info & SVM_IO_IN) != 0;
    if (!bare_scalar_io(bus, (uint16_t)port, (info >> 4) & 7, input, &value))
        return false;
    vmcb[VMCB_RAX / 8] = value;
    svm_retire_io();
    return true;
}

#if UINTPTR_MAX > UINT32_MAX
static bool svm_probe_pc_io(const CPU_CB *bus, SvmRegisters *regs)
{
    enum { IO_CODE = 0x7100, PCI_ADDRESS = 0xcf8 };
    static const uint8_t code[] = {
        0x66, 0xba, 0xf8, 0x0c,       /* mov dx, 0xcf8 */
        0xb8, 0, 0, 0, 0x80,        /* mov eax, 0x80000000 */
        0xef,                         /* out dx, eax */
        0x66, 0xba, 0xfc, 0x0c,       /* mov dx, 0xcfc */
        0xed,                         /* in eax, dx */
        0xb8, 0x00, 0x56, 0x34, 0x12, /* mov eax, 0x12345600 */
        0xec,                         /* in al, dx */
        0x66, 0xba, 0xfe, 0x0c,       /* mov dx, 0xcfe */
        0x66, 0xed,                   /* in ax, dx */
        0xf4                          /* hlt */
    };
    static const uint32_t expected[] = {
        0x80000000, 0x12378086, 0x12345686, 0x12341237
    };

    memcpy(guest_page + IO_CODE - TEST_CODE, code, sizeof(code));
    vmcb[VMCB_RIP / 8] = IO_CODE;
    uint32_t saved_address = bus->io_read32(bus->io, PCI_ADDRESS);
    bool passed = true;
    for (unsigned i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        svm_run_probe(regs);
        if (!svm_scalar_io(bus) || vmcb[VMCB_RAX / 8] != expected[i]) {
            passed = false;
            break;
        }
    }
    bus->io_write32(bus->io, PCI_ADDRESS, saved_address);
    if (!passed)
        return false;

    svm_run_probe(regs);
    return vmcb[VMCB_EXIT / 8] == SVM_EXIT_HLT &&
           vmcb[VMCB_RIP / 8] == IO_CODE + sizeof(code) - 1;
}

#endif

#define SVM_EVENT_VALID (UINT64_C(1) << 31)

static bool svm_inject_pic(const CPU_CB *bus)
{
    if (!(vmcb[VMCB_RFLAGS / 8] & SVM_RFLAGS_IF) ||
        (vmcb[VMCB_INT_STATE / 8] & SVM_INT_SHADOW) ||
        ((vmcb[VMCB_EVENT_INJ / 8] | vmcb[VMCB_EXIT_INT_INFO / 8]) & SVM_EVENT_VALID) ||
        !i8259_irq_pending(bus->pic))
        return false;

    int vector = bus->pic_read_irq(bus->pic);
    if (vector < 0)
        return false;
    vmcb[VMCB_EVENT_INJ / 8] = SVM_EVENT_VALID | (uint8_t)vector;
    return true;
}

#if UINTPTR_MAX > UINT32_MAX
static void fixture_pic_raise(void *opaque, PicState2 *pic)
{
    (void)opaque;
    (void)pic;
}

static void fixture_pit_irq(void *opaque, int irq, int level)
{
    i8259_set_irq(opaque, irq, level);
}

static const char *svm_check_pic_delivery(const CPU_CB *bus, SvmRegisters *regs)
{
    enum {
        IRQ_CODE = 0x71c0, IRQ_IDT = 0x7200, IRQ_HANDLER = 0x7400,
        IRQ_COUNT = 0x7480, IRQ_STACK = 0x7f00, IRQ_VECTOR = 0x20,
        PIC_IRR0 = 1u << 8, PIC_ISR0 = 1u << 24, PIC_CMD = 0x20
    };
    static const uint8_t code[] = {
        0xfb,            /* sti */
        0xe6, TEST_PORT, /* trapped instruction in the STI shadow */
        0xf4             /* hlt, after the IRQ handler returns */
    };
    static const uint8_t handler[] = {
        0x43,                         /* inc ebx */
        0x50,                         /* push eax */
        0xff, 0x05, 0x80, 0x74, 0, 0, /* inc dword [0x7480] */
        0xb0, 0x20,                   /* mov al, 0x20 */
        0xe6, PIC_CMD,                 /* out PIC command, al */
        0x58,                         /* pop eax */
        0xcf                          /* iretd */
    };
    const uint64_t gate = IRQ_HANDLER | (UINT64_C(0x8e000008) << 16);
    memcpy(guest_page + IRQ_IDT + IRQ_VECTOR * 8 - TEST_CODE, &gate, sizeof(gate));
    memcpy(guest_page + IRQ_CODE - TEST_CODE, code, sizeof(code));
    memcpy(guest_page + IRQ_HANDLER - TEST_CODE, handler, sizeof(handler));
    memset(guest_page + IRQ_COUNT - TEST_CODE, 0, sizeof(uint32_t));

    vmcb_set_segment(VMCB_SS, 0xc93, UINT32_MAX);
    vmcb[VMCB_SS / 8] |= 0x10;
    vmcb_set_segment(VMCB_IDTR, 0, (IRQ_VECTOR + 1) * 8 - 1);
    vmcb[(VMCB_IDTR + 8) / 8] = IRQ_IDT;
    vmcb[VMCB_RSP / 8] = IRQ_STACK;
    vmcb[VMCB_RIP / 8] = IRQ_CODE;
    vmcb[VMCB_RAX / 8] = 0x1255;
    regs->gpr[SVM_RBX] = 0x2468ace0;
    vmcb[VMCB_RFLAGS / 8] = 2;
    vmcb_write32(VMCB_INT_CTL, SVM_V_INTR_MASKING);

    PicState2 *pic = bus->pic;
    if (!i8259_irq_pending(pic) || svm_inject_pic(bus) ||
        (i8259_debug_master(pic) & (PIC_IRR0 | PIC_ISR0)) != PIC_IRR0)
        return "virtual PIT IRQ was not retained with guest IF clear";

    svm_run_probe(regs);
    if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_IO ||
        (vmcb[VMCB_INFO1 / 8] >> 16) != TEST_PORT ||
        vmcb[VMCB_RIP / 8] != IRQ_CODE + 1 || vmcb[VMCB_INFO2 / 8] != IRQ_CODE + 3 ||
        !(vmcb[VMCB_RFLAGS / 8] & SVM_RFLAGS_IF) ||
        !(vmcb[VMCB_INT_STATE / 8] & SVM_INT_SHADOW) || svm_inject_pic(bus) ||
        (i8259_debug_master(pic) & (PIC_IRR0 | PIC_ISR0)) != PIC_IRR0)
        return "virtual PIT IRQ was not retained through the STI shadow";

    /* Retire the intercepted marker instruction, which ends the STI shadow. */
    svm_retire_io();
    if (!svm_inject_pic(bus) || vmcb[VMCB_EVENT_INJ / 8] != (SVM_EVENT_VALID | IRQ_VECTOR) ||
        (i8259_debug_master(pic) & (PIC_IRR0 | PIC_ISR0)) != PIC_ISR0)
        return "virtual PIC acknowledge failed";

    svm_run_probe(regs);
    uint32_t count;
    memcpy(&count, guest_page + IRQ_COUNT - TEST_CODE, sizeof(count));
    if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_IO ||
        (vmcb[VMCB_INFO1 / 8] & UINT64_C(0xffff007d)) != ((PIC_CMD << 16) | (1u << 4)) ||
        (uint8_t)vmcb[VMCB_RAX / 8] != 0x20 || count != 1 ||
        (vmcb[VMCB_EXIT_INT_INFO / 8] & SVM_EVENT_VALID) ||
        (i8259_debug_master(pic) & (PIC_IRR0 | PIC_ISR0)) != PIC_ISR0)
        return "virtual PIT guest interrupt handler failed";

    i8259_ioport_write(pic, PIC_CMD, (uint8_t)vmcb[VMCB_RAX / 8]);
    vmcb[VMCB_EVENT_INJ / 8] = 0;
    svm_retire_io();
    svm_run_probe(regs);
    if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_HLT || vmcb[VMCB_RIP / 8] != IRQ_CODE + 3 ||
        vmcb[VMCB_RSP / 8] != IRQ_STACK || vmcb[VMCB_RAX / 8] != 0x1255 ||
        regs->gpr[SVM_RBX] != 0x2468ace1 ||
        !(vmcb[VMCB_RFLAGS / 8] & SVM_RFLAGS_IF) || i8259_irq_pending(pic) ||
        (i8259_debug_master(pic) & (PIC_IRR0 | PIC_ISR0)))
        return "virtual PIT IRQ return or EOI verification failed";

    vmcb[VMCB_RFLAGS / 8] = 2; /* The following host timer fixture needs guest IF clear. */
    return NULL;
}

static const char *svm_probe_pic_delivery(const CPU_CB *bus, SvmRegisters *regs)
{
    CPU_CB fixture_bus = *bus;
    PicState2 *pic = i8259_init(fixture_pic_raise, NULL);
    PITState *pit = i8254_init(0, pic, fixture_pit_irq);
    fixture_bus.pic = pic;
    i8259_ioport_write(pic, 0x20, 0x11);
    i8259_ioport_write(pic, 0x21, 0x20);
    i8259_ioport_write(pic, 0x21, 0x04);
    i8259_ioport_write(pic, 0x21, 0x01);
    i8259_ioport_write(pic, 0x21, 0xfe);
    i8254_ioport_write(pit, 0x43, 0x30); /* Channel 0, low/high, one-shot. */
    i8254_ioport_write(pit, 0x40, 1);
    i8254_ioport_write(pit, 0x40, 0);
    for (unsigned i = 0; i < 4096 && !i8259_irq_pending(pic); ++i)
        i8254_update_irq(pit);

    const char *result = svm_check_pic_delivery(&fixture_bus, regs);
    free(pit);
    free(pic);
    return result;
}

static bool svm_probe_gprs(SvmRegisters *regs)
{
    enum {
        CODE = 0x7500, STACK = 0x7e00, ROOT = 0x9000,
        LONG_MODE_ENABLE = 1u << 8, LONG_MODE_ACTIVE = 1u << 10,
        PAE = 1u << 5, OSFXSR = 1u << 9
    };
    /* REX.W + INC r/m64, including the REX.B encodings for R8 through R15. */
    static const uint8_t increments[] = {
        0x48, 0xff, 0xc0, 0x48, 0xff, 0xc1, 0x48, 0xff, 0xc2, 0x48, 0xff, 0xc3,
        0x48, 0xff, 0xc4, 0x48, 0xff, 0xc5, 0x48, 0xff, 0xc6, 0x48, 0xff, 0xc7,
        0x49, 0xff, 0xc0, 0x49, 0xff, 0xc1, 0x49, 0xff, 0xc2, 0x49, 0xff, 0xc3,
        0x49, 0xff, 0xc4, 0x49, 0xff, 0xc5, 0x49, 0xff, 0xc6, 0x49, 0xff, 0xc7
    };
    uint8_t *code = guest_page + CODE - TEST_CODE;
    memcpy(code, increments, sizeof(increments));
    code[sizeof(increments)] = 0xe6;
    code[sizeof(increments) + 1] = TEST_PORT; /* OUT between the two increments. */
    memcpy(code + sizeof(increments) + 2, increments, sizeof(increments));
    code[sizeof(increments) * 2 + 2] = 0xf4;

    /*
     * Guest paging maps the first 2 MiB. Nested paging exposes only the
     * existing test pages and these three guest-owned page-table pages.
     */
    memset(guest_long_tables, 0, sizeof(guest_long_tables));
    for (unsigned i = 0; i < 3; ++i)
        npt[3][ROOT / PAGE_BYTES + i] = (uintptr_t)guest_long_tables[i] | PAGE_PRESENT_WRITE_USER;
    guest_long_tables[0][0] = (ROOT + PAGE_BYTES) | 3;
    guest_long_tables[1][0] = (ROOT + 2 * PAGE_BYTES) | 3;
    guest_long_tables[2][0] = 0x83; /* Present, writable 2 MiB page. */

    vmcb_set_segment(VMCB_CS, 0xa9b, UINT32_MAX);
    vmcb[VMCB_CS / 8] |= 8;
    vmcb_set_segment(VMCB_SS, 0xc93, UINT32_MAX);
    vmcb[VMCB_SS / 8] |= 0x10;
    vmcb[VMCB_CR0 / 8] = UINT64_C(0x80000011);
    vmcb[VMCB_CR3 / 8] = ROOT;
    vmcb[VMCB_CR4 / 8] = PAE | OSFXSR;
    vmcb[VMCB_EFER / 8] = EFER_SVME | LONG_MODE_ENABLE | LONG_MODE_ACTIVE;
    vmcb[VMCB_RFLAGS / 8] = 2;
    vmcb[VMCB_RIP / 8] = CODE;
    vmcb[VMCB_RSP / 8] = STACK;

    const uint64_t seed = UINT64_C(0x12345678abc00000);
    vmcb[VMCB_RAX / 8] = seed;
    for (unsigned i = 0; i < SVM_GPR_COUNT; ++i)
        regs->gpr[i] = seed + (i + 1) * 16;

    for (unsigned pass = 1; pass <= 2; ++pass) {
        svm_run_probe(regs);
        if (vmcb[VMCB_RAX / 8] != seed + pass || vmcb[VMCB_RSP / 8] != STACK + pass)
            return false;
        for (unsigned i = 0; i < SVM_GPR_COUNT; ++i) {
            if (regs->gpr[i] != seed + (i + 1) * 16 + pass)
                return false;
        }
        if (pass == 1) {
            if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_IO ||
                (uint16_t)(vmcb[VMCB_INFO1 / 8] >> 16) != TEST_PORT ||
                vmcb[VMCB_INFO2 / 8] != CODE + sizeof(increments) + 2)
                return false;
            svm_retire_io();
        }
    }
    return vmcb[VMCB_EXIT / 8] == SVM_EXIT_HLT &&
           vmcb[VMCB_RIP / 8] == CODE + sizeof(increments) * 2 + 2;
}

/* Run in the paged 64-bit state established by svm_probe_gprs. */
static bool svm_probe_fx(SvmRegisters *regs)
{
    enum { CODE = 0x7600, FX_ST0 = 32, FX_XMM6 = 256, FX_XMM7 = 272 };
    static const uint8_t code[] = {
        0xd9, 0xe8,             /* fld1 */
        0x66, 0x0f, 0xd4, 0xf7, /* paddq xmm6, xmm7 */
        0xe6, TEST_PORT,         /* out marker, al */
        0xd8, 0xc0,             /* fadd st(0), st(0) */
        0x66, 0x0f, 0xd4, 0xf7, /* paddq xmm6, xmm7 */
        0xf4
    };
    const uint64_t seed[2] = {UINT64_C(0x123456789abcdef0), 0x9876};
    const uint64_t delta[2] = {0x10, UINT64_C(0x1234567800000000)};
    memcpy(guest_page + CODE - TEST_CODE, code, sizeof(code));
    memcpy(regs->fx + FX_XMM6, seed, sizeof(seed));
    memcpy(regs->fx + FX_XMM7, delta, sizeof(delta));
    vmcb[VMCB_RIP / 8] = CODE;

    for (unsigned pass = 1; pass <= 2; ++pass) {
        uint64_t host_before[2], host_after[2];
        __asm__ volatile("movdqu %%xmm6, %0" : "=m"(host_before));
        svm_run_probe(regs);
        __asm__ volatile("movdqu %%xmm6, %0" : "=m"(host_after));
        uint64_t significand, lanes[2];
        uint16_t exponent;
        memcpy(&significand, regs->fx + FX_ST0, sizeof(significand));
        memcpy(&exponent, regs->fx + FX_ST0 + 8, sizeof(exponent));
        memcpy(lanes, regs->fx + FX_XMM6, sizeof(lanes));
        if (memcmp(host_before, host_after, sizeof(host_before)) ||
            significand != (UINT64_C(1) << 63) || exponent != (uint16_t)(0x3ffe + pass) ||
            lanes[0] != seed[0] + pass * delta[0] || lanes[1] != seed[1] + pass * delta[1])
            return false;
        if (pass == 1) {
            if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_IO ||
                (uint16_t)(vmcb[VMCB_INFO1 / 8] >> 16) != TEST_PORT ||
                vmcb[VMCB_INFO2 / 8] != CODE + 8)
                return false;
            svm_retire_io();
        }
    }
    return vmcb[VMCB_EXIT / 8] == SVM_EXIT_HLT && vmcb[VMCB_RIP / 8] == CODE + sizeof(code) - 1;
}

extern const uint8_t bare_svm_sys_code[], bare_svm_sys_resume[];
extern const uint8_t bare_svm_sys_blocked[], bare_svm_sys_end[];

static const struct {
    uint32_t msr;
    unsigned offset;
    uint64_t initial;
} system_probe_msrs[] = {
    {0xc0000100u, VMCB_FS + 8, 0x7900},
    {0xc0000101u, VMCB_GS + 8, 0x7910},
    {0xc0000102u, VMCB_KERNEL_GS, 0x7940},
    {0xc0000081u, VMCB_STAR, UINT64_C(0x0010000800000000)},
    {0xc0000082u, VMCB_LSTAR, 0x7840},
    {0xc0000083u, VMCB_CSTAR, 0x7850},
    {0xc0000084u, VMCB_SFMASK, 1u << 9},
    {0x174u, VMCB_SYSENTER_CS, 0x10},
    {0x175u, VMCB_SYSENTER_ESP, 0x7d00},
    {0x176u, VMCB_SYSENTER_EIP, 0x7880}
};

#endif

static void svm_allow_fixture_msr(uint32_t msr)
{
    /* The fixture uses only the first and second architectural bitmap regions. */
    unsigned index = msr < 0x2000u ? msr : 0x2000u + (msr - 0xc0000000u);
    msr_permission[index / 4] &= (uint8_t)~(3u << ((index % 4) * 2));
}

#if UINTPTR_MAX > UINT32_MAX
static bool svm_probe_system(SvmRegisters *regs)
{
    enum { CODE = 0x7700, GDT = 0x7800, VALUES = 0x7900 };
    const uintptr_t start = (uintptr_t)bare_svm_sys_code;
    const size_t bytes = (uintptr_t)bare_svm_sys_end - start;
    const uint64_t resume = CODE + (uintptr_t)bare_svm_sys_resume - start;
    const uint64_t blocked = CODE + (uintptr_t)bare_svm_sys_blocked - start;
    if (bytes > GDT - CODE || resume <= CODE || blocked <= resume || blocked >= CODE + bytes)
        return false;
    memcpy(guest_page + CODE - TEST_CODE, bare_svm_sys_code, bytes);
    static const uint64_t gdt[] = {
        0, UINT64_C(0x00af9b000000ffff), UINT64_C(0x00cf93000000ffff),
        UINT64_C(0x00008b007b000067), 0, UINT64_C(0x000082007c00000f), 0
    };
    static const uint64_t values[][2] = {
        {UINT64_C(0x0123456789abcdef), 0},
        {UINT64_C(0xfedcba9876543210), 0},
        {UINT64_C(0x1111222233334444), 0},
        {UINT64_C(0x5555666677778888), 0},
        {UINT64_C(0x9999aaaabbbbcccc), 0}
    };
    memcpy(guest_page + GDT - TEST_CODE, gdt, sizeof(gdt));
    memcpy(guest_page + VALUES - TEST_CODE, values, sizeof(values));

    vmcb_set_segment(VMCB_GDTR, 0, sizeof(gdt) - 1);
    vmcb[(VMCB_GDTR + 8) / 8] = GDT;
    vmcb_set_segment(VMCB_LDTR, 0x82, 0xf);
    vmcb[VMCB_LDTR / 8] |= 0x28;
    vmcb[(VMCB_LDTR + 8) / 8] = 0x7c00;
    vmcb_set_segment(VMCB_TR, 0x8b, 0x67);
    vmcb[VMCB_TR / 8] |= 0x18;
    vmcb[(VMCB_TR + 8) / 8] = 0x7b00;
    vmcb_set_segment(VMCB_FS, 0xc93, UINT32_MAX);
    vmcb[VMCB_FS / 8] |= 0x10;
    vmcb_set_segment(VMCB_GS, 0xc93, UINT32_MAX);
    vmcb[VMCB_GS / 8] |= 0x10;
    vmcb[VMCB_RIP / 8] = CODE;

    uint64_t host_msrs[sizeof(system_probe_msrs) / sizeof(system_probe_msrs[0])];
    uint16_t host_tr, host_ldtr, host_fs, host_gs;
    __asm__ volatile("str %0; sldt %1; mov %%fs, %2; mov %%gs, %3"
                     : "=r"(host_tr), "=r"(host_ldtr), "=r"(host_fs), "=r"(host_gs));
    for (unsigned i = 0; i < sizeof(host_msrs) / sizeof(host_msrs[0]); ++i) {
        host_msrs[i] = rdmsr(system_probe_msrs[i].msr);
        vmcb[system_probe_msrs[i].offset / 8] = system_probe_msrs[i].initial;
        svm_allow_fixture_msr(system_probe_msrs[i].msr);
    }

    for (unsigned pass = 0; pass < 2; ++pass) {
        svm_run_probe(regs);
        uint16_t tr, ldtr, fs, gs;
        __asm__ volatile("str %0; sldt %1; mov %%fs, %2; mov %%gs, %3"
                         : "=r"(tr), "=r"(ldtr), "=r"(fs), "=r"(gs));
        if (tr != host_tr || ldtr != host_ldtr || fs != host_fs || gs != host_gs)
            return false;
        for (unsigned i = 0; i < sizeof(host_msrs) / sizeof(host_msrs[0]); ++i) {
            if (rdmsr(system_probe_msrs[i].msr) != host_msrs[i])
                return false;
        }
        if (regs->gpr[SVM_R8] != values[2 * pass][0] ||
            regs->gpr[SVM_R9] != values[2 * pass + 1][0] ||
            vmcb[(VMCB_FS + 8) / 8] != 0x7920 || vmcb[(VMCB_GS + 8) / 8] != 0x7930 ||
            vmcb[VMCB_LSTAR / 8] != 0x7860 || vmcb[VMCB_SYSENTER_EIP / 8] != 0x7870)
            return false;
        if (pass == 0) {
            if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_IO ||
                (uint16_t)(vmcb[VMCB_INFO1 / 8] >> 16) != TEST_PORT ||
                vmcb[VMCB_INFO2 / 8] != resume)
                return false;
            svm_retire_io();
        }
    }

    return vmcb[VMCB_EXIT / 8] == SVM_EXIT_MSR && vmcb[VMCB_INFO1 / 8] == 0 &&
           vmcb[VMCB_RIP / 8] == blocked && regs->gpr[SVM_RCX] == 0x1b &&
           regs->gpr[SVM_R10] == 0x7860 && regs->gpr[SVM_R11] == values[4][0] &&
           regs->gpr[SVM_R13] == 0x7870 && regs->gpr[SVM_R14] == 0x18 &&
           regs->gpr[SVM_R15] == 0x28;
}

/* Use one page of the real virtual PC allocation. Borrow it for the probe
 * before the guest BIOS loads, and restore its contents on every exit. */
static bool svm_probe_pc_ram(SvmRegisters *regs, uint8_t *ram, size_t ram_bytes)
{
    enum { CODE = 0x7680, RAM_PAGE = 0x4000, VGA_APERTURE = 0xa0000, VGA_READ_IP = CODE + 16 };
    static const uint8_t code[] = {
        0x8b, 0x04, 0x25, 0x00, 0x40, 0x00, 0x00, /* mov eax, [0x4000] */
        0xff, 0xc0,                               /* inc eax */
        0x89, 0x04, 0x25, 0x00, 0x40, 0x00, 0x00, /* mov [0x4000], eax */
        0x8b, 0x04, 0x25, 0x00, 0x00, 0x0a, 0x00, /* mov eax, [0xa0000] */
        0xf4
    };
    if (!ram || ((uintptr_t)ram & (PAGE_BYTES - 1)) || ram_bytes < RAM_PAGE + PAGE_BYTES)
        return false;

    uint32_t previous;
    const uint32_t seed = 0x12345678;
    memcpy(&previous, ram + RAM_PAGE, sizeof(previous));
    memcpy(ram + RAM_PAGE, &seed, sizeof(seed));
    memcpy(guest_page + CODE - TEST_CODE, code, sizeof(code));

    npt[3][RAM_PAGE / PAGE_BYTES] = (uintptr_t)(ram + RAM_PAGE) | PAGE_PRESENT_WRITE_USER;
    vmcb[VMCB_RIP / 8] = CODE;
    svm_run_probe(regs);
    uint32_t stored;
    memcpy(&stored, ram + RAM_PAGE, sizeof(stored));
    memcpy(ram + RAM_PAGE, &previous, sizeof(previous));
    npt[3][RAM_PAGE / PAGE_BYTES] = 0;
    return vmcb[VMCB_EXIT / 8] == SVM_EXIT_NPF &&
           vmcb[VMCB_INFO2 / 8] == VGA_APERTURE && vmcb[VMCB_RIP / 8] == VGA_READ_IP &&
           vmcb[VMCB_RAX / 8] == seed + 1 && stored == seed + 1;
}

enum { BOOT_PAM_FIRST = 0x59, BOOT_PAM_LIMIT = 0x60, BOOT_SHADOW_BASE = 0xc0000,
       BOOT_BIOS_BASE = 0xf0000, BOOT_LOW_LIMIT = 0x100000 };

typedef struct {
    CMOS *cmos;
    const CPU_CB *bus;
    const uint8_t *rom;
    uint8_t *ram;
    uint32_t pci_address;
    unsigned pci_reads, pam_writes;
    uint8_t pam[BOOT_PAM_LIMIT - BOOT_PAM_FIRST];
    uint8_t port92;
} SvmBootIo;

static uint32_t svm_boot_pci_read(const CPU_CB *bus, uint32_t address,
                                  uint16_t port, unsigned width)
{
    uint32_t previous = bus->io_read32(bus->io, 0xcf8);
    bus->io_write32(bus->io, 0xcf8, address);
    uint32_t value;
    if (width == 1)
        value = bus->io_read8(bus->io, port);
    else if (width == 2)
        value = bus->io_read16(bus->io, port);
    else
        value = bus->io_read32(bus->io, port);
    bus->io_write32(bus->io, 0xcf8, previous);
    return value;
}

static void svm_boot_map_shadow(const SvmBootIo *state)
{
    for (unsigned page = BOOT_SHADOW_BASE; page < BOOT_LOW_LIMIT; page += PAGE_BYTES) {
        unsigned block = (page - BOOT_SHADOW_BASE) >> 14;
        unsigned index = page >= BOOT_BIOS_BASE ? 0 : 1 + block / 2;
        unsigned shift = page >= BOOT_BIOS_BASE ? 4 : (block & 1) * 4;
        unsigned mode = (state->pam[index] >> shift) & 3;
        const uint8_t *base = mode & 1 ? state->ram : state->rom;
        npt[3][page / PAGE_BYTES] = (uintptr_t)(base + page) |
            (mode == 3 ? PAGE_PRESENT_WRITE_USER : 5u);
    }
}

static bool svm_boot_pci_data(SvmBootIo *state, uint16_t port, unsigned width, bool input)
{
    unsigned reg = (state->pci_address & 0xfc) + (port - 0xcfc);
    bool host_bridge = (state->pci_address & 0xffffff00u) == 0x80000000u;
    bool pam = host_bridge && reg < BOOT_PAM_LIMIT && reg + width > BOOT_PAM_FIRST;
    if (!input && !pam)
        return false;

    uint32_t value = svm_boot_pci_read(state->bus, state->pci_address, port, width);
    uint8_t updated[sizeof(state->pam)];
    memcpy(updated, state->pam, sizeof(updated));
    uint64_t rax = vmcb[VMCB_RAX / 8];
    if (pam) {
        for (unsigned i = 0; i < width; ++i) {
            unsigned pos = reg + i, shift = 8 * i;
            if (pos < BOOT_PAM_FIRST || pos >= BOOT_PAM_LIMIT) {
                if (!input && (uint8_t)(value >> shift) != (uint8_t)(rax >> shift))
                    return false;
                continue;
            }
            unsigned index = pos - BOOT_PAM_FIRST;
            if (input) {
                value = (value & ~(UINT32_C(0xff) << shift)) | ((uint32_t)updated[index] << shift);
            } else {
                uint8_t byte = (uint8_t)(rax >> shift) & (index ? 0x33 : 0x30);
                /* NPT cannot map reads and writes to different backing.
                 * Stop rather than accept PAM's write-only shadow mode. */
                if ((byte & 0x30) == 0x20 || (byte & 3) == 2)
                    return false;
                updated[index] = byte;
            }
        }
    }
    if (input) {
        uint64_t mask = (UINT64_C(1) << (8 * width)) - 1;
        vmcb[VMCB_RAX / 8] = width == 4 ? value : (rax & ~mask) | value;
        ++state->pci_reads;
    } else {
        memcpy(state->pam, updated, sizeof(updated));
        svm_boot_map_shadow(state);
        ++state->pam_writes;
    }
    return true;
}

static bool svm_reset_scalar_io(SvmBootIo *state)
{
    uint64_t io = vmcb[VMCB_INFO1 / 8];
    uint64_t length = vmcb[VMCB_INFO2 / 8] - vmcb[VMCB_RIP / 8];
    if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_IO || (io & (SVM_IO_REP | SVM_IO_STRING)) ||
        !length || length > 15)
        return false;
    unsigned width = (unsigned)(io >> 4) & 7;
    uint16_t port = (uint16_t)(io >> 16);
    bool input = (io & SVM_IO_IN) != 0;
    uint64_t rax = vmcb[VMCB_RAX / 8];

    if (port == 0xcf8 && width == 4) {
        if (input)
            vmcb[VMCB_RAX / 8] = state->pci_address;
        else
            state->pci_address = (uint32_t)rax;
    } else if (port >= 0xcfc && port <= 0xcff &&
               (width == 1 || width == 2 || width == 4) &&
               !(port & (width - 1)) && port + width <= 0xd00) {
        if (!svm_boot_pci_data(state, port, width, input))
            return false;
    } else if (width != 1) {
        return false;
    } else if (input) {
        uint64_t value;
        if (port == 0x92)
            value = state->port92;
        else if (port == 0x70 || port == 0x71)
            value = cmos_ioport_read(state->cmos, port);
        else
            return false;
        vmcb[VMCB_RAX / 8] = (rax & ~UINT64_C(0xff)) | value;
    } else if (port == 0x70 || port == 0x71) {
        cmos_ioport_write(state->cmos, port, (uint8_t)rax);
    } else if (port == 0x92) {
        uint8_t value = (uint8_t)rax;
        /* The reset mapping already has A20 enabled. Decline writes that
         * reset the machine or would require a different A20 mapping. */
        if ((value & 3) != 2)
            return false;
        state->port92 = value;
    } else if (port != 0x80 && port != 0xed && port != 0x402) {
        return false;
    }
    svm_retire_io();
    return true;
}

static void svm_reset_cmos_irq(void *opaque, int irq, int level)
{
    (void)opaque;
    (void)irq;
    (void)level;
}

/* Run the same reset vector as a conventional x86 CPU, using a private
 * copy of the PC's loaded low RAM and ROM and an isolated CMOS. Port exits
 * that require a live device stop the diagnostic. */
static bool svm_probe_boot_rom(const CPU_CB *bus, const uint8_t *ram, size_t ram_bytes)
{
    enum {
        VGA_START = 0xa0000, VGA_LIMIT = 0xc0000, ROM_START = 0xf0000,
        LOW_BYTES = 0x100000, RESET_IP = 0xfff0
    };
    if (ram_bytes < LOW_BYTES)
        return false;
    void *raw = malloc(LOW_BYTES + PAGE_BYTES - 1);
    if (!raw)
        return false;
    uint8_t *boot_ram = (uint8_t *)(((uintptr_t)raw + PAGE_BYTES - 1) & ~(uintptr_t)(PAGE_BYTES - 1));
    memcpy(boot_ram, ram, LOW_BYTES);

    memset(npt, 0, sizeof(npt));
    memset(npt_reset_alias, 0, sizeof(npt_reset_alias));
    for (unsigned i = 0; i < 3; ++i)
        npt[i][0] = (uintptr_t)npt[i + 1] | PAGE_PRESENT_WRITE_USER;
    for (unsigned page = 0; page < LOW_BYTES; page += PAGE_BYTES) {
        if (page < VGA_START || page >= VGA_LIMIT)
            npt[3][page / PAGE_BYTES] = (uintptr_t)(boot_ram + page) |
                (page < ROM_START ? PAGE_PRESENT_WRITE_USER : 5u);
    }
    /* Architectural reset fetch is at FFFFFFF0h, in the high ROM alias. */
    npt[1][3] = (uintptr_t)npt_reset_alias[0] | PAGE_PRESENT_WRITE_USER;
    npt_reset_alias[0][511] = (uintptr_t)npt_reset_alias[1] | PAGE_PRESENT_WRITE_USER;
    for (unsigned i = 0; i < (LOW_BYTES - ROM_START) / PAGE_BYTES; ++i)
        npt_reset_alias[1][496 + i] = (uintptr_t)(ram + ROM_START + i * PAGE_BYTES) | 5u;

    memset((uint8_t *)vmcb + VMCB_ES, 0, PAGE_BYTES - VMCB_ES);
    memset(msr_permission, 0xff, sizeof(msr_permission));
    vmcb[VMCB_EVENT_INJ / 8] = 0;
    vmcb[VMCB_EXIT_INT_INFO / 8] = 0;
    vmcb[VMCB_INT_STATE / 8] = 0;
    vmcb_write32(VMCB_INT_CTL, SVM_V_INTR_MASKING);
    /* Do not let reset code issue cache or extended-state operations on
     * the host. These are handled at the same boundary as other exits. */
    vmcb_write32(VMCB_INTERCEPT, SVM_INTERCEPT_INTR | SVM_INTERCEPT_NMI |
                 SVM_INTERCEPT_HLT | SVM_INTERCEPT_IO | SVM_INTERCEPT_MSR |
                 SVM_INTERCEPT_SHUTDOWN | (1u << 19) | (1u << 22));
    vmcb_write32(VMCB_INTERCEPT + 4, 0x3e7f);
    for (unsigned i = 0; i < 6; ++i)
        vmcb_set_segment(VMCB_ES + i * 16, 0x93, 0xffff);
    vmcb_set_segment(VMCB_CS, 0x9b, 0xffff);
    vmcb[VMCB_CS / 8] |= 0xf000u;
    vmcb[(VMCB_CS + 8) / 8] = UINT64_C(0xffff0000);
    vmcb_set_segment(VMCB_GDTR, 0, 0xffff);
    vmcb_set_segment(VMCB_IDTR, 0, 0x3ff);
    vmcb[VMCB_EFER / 8] = EFER_SVME;
    vmcb[VMCB_CR0 / 8] = 0x10;
    vmcb[VMCB_DR7 / 8] = 0x400;
    vmcb[VMCB_DR6 / 8] = 0xffff0ff0u;
    vmcb[VMCB_RFLAGS / 8] = 2;
    vmcb[VMCB_RIP / 8] = RESET_IP;
    vmcb[VMCB_GPAT / 8] = UINT64_C(0x0007040600070406);

    SvmRegisters regs = {.fx = {[0] = 0x7f, [1] = 0x03, [24] = 0x80, [25] = 0x1f}};
    SvmDeadline deadline;
    const char *error = svm_deadline_open(&deadline);
    bool passed = false;
    if (!error) {
        SvmBootIo io = {
            .cmos = cmos_init((long)ram_bytes, 8, NULL, svm_reset_cmos_irq),
            .bus = bus, .rom = ram, .ram = boot_ram
        };
        for (unsigned pos = BOOT_PAM_FIRST; pos < BOOT_PAM_LIMIT; ++pos)
            io.pam[pos - BOOT_PAM_FIRST] = (uint8_t)svm_boot_pci_read(
                bus, 0x80000000u | (pos & ~3u), 0xcfc + (pos & 3), 1);
        svm_boot_map_shadow(&io);
        unsigned retired = 0;
        unsigned timed = 0;
        uint16_t first_port = 0;
        uint64_t first_address = 0;
        uint64_t started = bare_time_us();
        const char *stop = "budget";
        svm_deadline_arm(&deadline, 4);
        for (unsigned attempt = 0; attempt < 2048 && bare_time_us() - started < 150000; ++attempt) {
            bare_svm_enter((uintptr_t)vmcb, &regs, true, (uintptr_t)host_aux);
            if (vmcb[VMCB_EXIT / 8] == SVM_EXIT_INTR) {
                if (!svm_deadline_finish(&deadline)) {
                    stop = "unexpected interrupt";
                    break;
                }
                if (++timed == 8) {
                    stop = "timer budget";
                    break;
                }
                svm_deadline_arm(&deadline, 4);
                continue;
            }
            if (vmcb[VMCB_EXIT / 8] == SVM_EXIT_IO && !retired) {
                first_port = (uint16_t)(vmcb[VMCB_INFO1 / 8] >> 16);
                first_address = vmcb[(VMCB_CS + 8) / 8] + vmcb[VMCB_RIP / 8];
            }
            if (!svm_reset_scalar_io(&io)) {
                stop = "unhandled exit";
                break;
            }
            ++retired;
        }
        (void)svm_deadline_finish(&deadline);
        svm_deadline_close(&deadline);
        free(io.cmos);
        bool protected_mode = (vmcb[VMCB_CR0 / 8] & 1) != 0 &&
                              (uint16_t)vmcb[VMCB_CS / 8] == 8;
        passed = retired >= 4 && first_port == 0x70 && first_address < LOW_BYTES &&
                 protected_mode && io.pci_reads != 0 && io.pam_writes != 0;
        bare_serial("guest ROM stopped: ");
        bare_serial(stop);
        bare_serial("; first I/O ");
        bare_serial_hex(first_port);
        bare_serial(" at ");
        bare_serial_hex(first_address);
        bare_serial(" retired ");
        bare_serial_hex(retired);
        bare_serial(" PCI reads ");
        bare_serial_hex(io.pci_reads);
        bare_serial(" PAM writes ");
        bare_serial_hex(io.pam_writes);
        bare_serial(protected_mode ? " protected-mode exit " : " real-mode exit ");
        bare_serial_hex(vmcb[VMCB_EXIT / 8]);
        bare_serial(" at ");
        bare_serial_hex(vmcb[(VMCB_CS + 8) / 8] + vmcb[VMCB_RIP / 8]);
        if (vmcb[VMCB_EXIT / 8] == SVM_EXIT_NPF) {
            bare_serial(" GPA ");
            bare_serial_hex(vmcb[VMCB_INFO2 / 8]);
        }
        if (vmcb[VMCB_EXIT / 8] == SVM_EXIT_IO) {
            bare_serial(" port ");
            bare_serial_hex((uint16_t)(vmcb[VMCB_INFO1 / 8] >> 16));
            bare_serial(" PCI address ");
            bare_serial_hex(io.pci_address);
            bare_serial(" value ");
            bare_serial_hex(vmcb[VMCB_RAX / 8]);
        }
        bare_serial("; ");
    } else {
        bare_serial(error);
        bare_serial("; ");
    }
    memset(npt, 0, sizeof(npt));
    memset(npt_reset_alias, 0, sizeof(npt_reset_alias));
    free(raw);
    return passed;
}

static const char *svm_probe_guest(const CPU_CB *bus, uint8_t *ram, size_t ram_bytes)
{
    static const uint8_t code[] = {
        0xb8, 0xfe, 0xca, /* mov ax, 0xcafe */
        0xa3, 0x20, 0x70, /* mov [0x7020], ax */
        0xe6, TEST_PORT,  /* out 0xf4, al */
        0xa0, 0x00, 0x80, /* mov al, [0x8000] */
        0xf4              /* hlt */
    };
    enum { AFTER_OUT = TEST_CODE + 8, HLT_IP = TEST_CODE + 11 };

    memset(vmcb, 0, sizeof(vmcb));
    memset(npt, 0, sizeof(npt));
    memset(io_permission, 0xff, sizeof(io_permission));
    memset(msr_permission, 0xff, sizeof(msr_permission));
    memcpy(guest_page, code, sizeof(code));
    guest_page[0x20] = guest_page[0x21] = 0;
    for (unsigned i = 0; i < 3; ++i)
        npt[i][0] = (uintptr_t)npt[i + 1] | PAGE_PRESENT_WRITE_USER;
    npt[3][TEST_CODE / PAGE_BYTES] = (uintptr_t)guest_page | PAGE_PRESENT_WRITE_USER;

    vmcb_write32(VMCB_EXCEPTIONS, UINT32_MAX);
    vmcb_write32(VMCB_INTERCEPT, SVM_INTERCEPT_INTR | SVM_INTERCEPT_NMI |
                 SVM_INTERCEPT_HLT | SVM_INTERCEPT_IO | SVM_INTERCEPT_MSR | SVM_INTERCEPT_SHUTDOWN);
    vmcb_write32(VMCB_INTERCEPT + 4, 0x7f); /* Intercept VMRUN through SKINIT. */
    vmcb[VMCB_IOPM / 8] = (uintptr_t)io_permission;
    vmcb[VMCB_MSRPM / 8] = (uintptr_t)msr_permission;
    vmcb_write32(VMCB_ASID, 1);
    vmcb_write32(VMCB_TLB, 1); /* Flush on every entry for the test and remap. */
    vmcb[VMCB_NP / 8] = 1;
    vmcb[VMCB_NCR3 / 8] = (uintptr_t)npt[0];

    for (unsigned i = 0; i < 6; ++i)
        vmcb_set_segment(VMCB_ES + 16 * i, 0x93, 0xffff);
    vmcb_set_segment(VMCB_CS, 0x9b, 0xffff);
    vmcb_set_segment(VMCB_GDTR, 0, 0xffff);
    vmcb_set_segment(VMCB_IDTR, 0, 0x3ff);
    vmcb[VMCB_EFER / 8] = EFER_SVME;
    vmcb[VMCB_CR0 / 8] = 0x10;
    vmcb[VMCB_DR7 / 8] = 0x400;
    vmcb[VMCB_DR6 / 8] = 0xffff0ff0u;
    vmcb[VMCB_RFLAGS / 8] = 2;
    vmcb[VMCB_RIP / 8] = TEST_CODE;
    vmcb[VMCB_GPAT / 8] = UINT64_C(0x0007040600070406);

    /* Reset defaults: x87 control word 037f, empty stack and MXCSR 1f80. */
    SvmRegisters regs = {.fx = {[0] = 0x7f, [1] = 0x03, [24] = 0x80, [25] = 0x1f}};
    svm_run_probe(&regs);
    uint64_t io = vmcb[VMCB_INFO1 / 8];
    const uint64_t io_mask = UINT64_C(0xffff007d);
    const uint64_t expected_io = (uint32_t)TEST_PORT << 16 | (1u << 4);
    if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_IO || (io & io_mask) != expected_io ||
        vmcb[VMCB_INFO2 / 8] != AFTER_OUT || (uint16_t)vmcb[VMCB_RAX / 8] != 0xcafe ||
        guest_page[0x20] != 0xfe || guest_page[0x21] != 0xca)
        return "real-mode port exit verification failed";

    vmcb[VMCB_RIP / 8] = AFTER_OUT;
    svm_run_probe(&regs);
    if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_NPF || vmcb[VMCB_INFO2 / 8] != TEST_UNMAPPED ||
        vmcb[VMCB_RIP / 8] != AFTER_OUT)
        return "unmapped guest page verification failed";

    npt[3][TEST_UNMAPPED / PAGE_BYTES] = (uintptr_t)guest_page | PAGE_PRESENT_WRITE_USER;
    svm_run_probe(&regs);
    if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_HLT || vmcb[VMCB_RIP / 8] != HLT_IP ||
        (uint8_t)vmcb[VMCB_RAX / 8] != code[0])
        return "resume after guest page mapping failed";
    /*
     * Enter 32-bit protected mode inside the guest, then verify that
     * both a dword RAM store and the emulated I/O boundary still work.
     */
    enum { SWITCH_IP = 0x7030, PROTECTED_IP = 0x7042 };
    static const uint8_t switch_code[] = {
        0x0f, 0x01, 0x16, 0x60, 0x70, /* lgdt [0x7060] */
        0x0f, 0x20, 0xc0,             /* mov eax, cr0 */
        0x0c, 0x01,                   /* or al, 1 */
        0x0f, 0x22, 0xc0,             /* mov cr0, eax */
        0xea, PROTECTED_IP & 0xff, PROTECTED_IP >> 8, 0x08, 0x00, /* jmp 08:7042 */
        0x66, 0xb8, 0x10, 0x00,       /* mov ax, 0x10 */
        0x8e, 0xd8,                   /* mov ds, ax */
        0xb8, 0xef, 0xbe, 0xad, 0xde, /* mov eax, 0xdeadbeef */
        0xa3, 0x88, 0x70, 0x00, 0x00, /* mov [0x7088], eax */
        0xe6, TEST_PORT,              /* out 0xf4, al */
        0xf4                          /* hlt */
    };
    static const uint8_t gdtr[] = { 23, 0, 0x68, 0x70, 0, 0 };
    static const uint64_t gdt[] = {
        0, UINT64_C(0x00cf9b000000ffff), UINT64_C(0x00cf93000000ffff)
    };
    enum { PROTECTED_HLT = SWITCH_IP + sizeof(switch_code) - 1 };
    memcpy(guest_page + (SWITCH_IP - TEST_CODE), switch_code, sizeof(switch_code));
    memcpy(guest_page + 0x60, gdtr, sizeof(gdtr));
    memcpy(guest_page + 0x68, gdt, sizeof(gdt));
    memset(guest_page + 0x88, 0, sizeof(uint32_t));

    vmcb[VMCB_RIP / 8] = SWITCH_IP;
    svm_run_probe(&regs);
    uint32_t stored;
    memcpy(&stored, guest_page + 0x88, sizeof(stored));
    if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_IO ||
        (vmcb[VMCB_INFO1 / 8] & io_mask) != expected_io ||
        vmcb[VMCB_INFO2 / 8] != PROTECTED_HLT ||
        !(vmcb[VMCB_CR0 / 8] & 1) || (uint16_t)vmcb[VMCB_CS / 8] != 8 ||
        (uint32_t)vmcb[VMCB_RAX / 8] != 0xdeadbeefu || stored != 0xdeadbeefu)
        return "protected-mode transition or I/O verification failed";

    vmcb[VMCB_RIP / 8] = PROTECTED_HLT;
    svm_run_probe(&regs);
    if (vmcb[VMCB_EXIT / 8] != SVM_EXIT_HLT || vmcb[VMCB_RIP / 8] != PROTECTED_HLT)
        return "protected-mode resume verification failed";
    if (!bus)
        return "real-mode I/O, nested page fault and resume verified; 32-bit protected-mode I/O and resume verified";
    if (!svm_probe_pc_io(bus, &regs))
        return "virtual PC port dispatch verification failed";
    const char *irq = svm_probe_pic_delivery(bus, &regs);
    if (irq)
        return irq;
    const char *timer = svm_probe_timer(&regs);
    if (timer) {
        bare_serial("32-bit protected-mode I/O and resume verified; virtual PC PCI port dispatch verified; virtual PIT IRQ delivery verified; ");
        return timer;
    }
    if (!svm_probe_gprs(&regs)) {
        bare_serial("64-bit GPR test exit ");
        bare_serial_hex(vmcb[VMCB_EXIT / 8]);
        bare_serial(" at RIP ");
        bare_serial_hex(vmcb[VMCB_RIP / 8]);
        bare_serial("; ");
        return "64-bit guest register transfer failed";
    }
    if (!svm_probe_fx(&regs))
        return "guest x87/SSE transfer verification failed";
    if (!svm_probe_pc_ram(&regs, ram, ram_bytes))
        return "virtual PC RAM or VGA aperture isolation verification failed";
    if (!svm_probe_system(&regs)) {
        bare_serial("system state fixture exit ");
        bare_serial_hex(vmcb[VMCB_EXIT / 8]);
        bare_serial(" at RIP ");
        bare_serial_hex(vmcb[VMCB_RIP / 8]);
        bare_serial("; ");
        return "guest system state transfer verification failed";
    }
    if (!svm_probe_boot_rom(bus, ram, ram_bytes))
        return "loaded guest ROM reset probe failed";
    return "real-mode I/O, nested page fault and resume verified; 32-bit protected-mode I/O and resume verified; virtual PC PCI port dispatch verified; virtual PIT IRQ delivery verified; host timer preemption verified; all guest GPRs verified; guest x87/SSE transfer verified; virtual PC RAM and VGA aperture isolation verified; guest auxiliary system state verified; loaded guest ROM PCI and PAM verified";
}

#endif

static const char *svm_available(uint64_t *host_efer)
{
    uint32_t cpu[4];
    cpuid(0x80000000, 0, cpu);
    if (cpu[0] < 0x8000000a)
        return "not exposed by CPU";
    cpuid(0x80000001, 0, cpu);
    if (!(cpu[2] & SVM_CPUID))
        return "not exposed by CPU";
    cpuid(0x8000000a, 0, cpu);
    if (cpu[1] < 2 || !(cpu[3] & SVM_NPT))
        return "no ASID or nested paging";
    if (rdmsr(MSR_VM_CR) & VM_CR_SVMDIS)
        return "disabled by firmware";
    uintptr_t cr0, cr4;
    __asm__ volatile("mov %%cr0, %0; mov %%cr4, %1" : "=r"(cr0), "=r"(cr4));
    if ((cr0 & 0x0c) || !(cr4 & (1u << 9)))
        return "host FXSAVE state unavailable";
    *host_efer = rdmsr(MSR_EFER);
    return (*host_efer & EFER_SVME) ? "SVME already set" : NULL;
}

#if UINTPTR_MAX > UINT32_MAX
static const char *probe_svm(const CPU_CB *bus, void *ram, size_t ram_bytes)
{
    uint64_t efer;
    const char *error = svm_available(&efer);
    if (error)
        return error;
    uint64_t previous_save = rdmsr(MSR_VM_HSAVE_PA);
    wrmsr(MSR_EFER, efer | EFER_SVME);
    wrmsr(MSR_VM_HSAVE_PA, (uintptr_t)host_save);
    const char *result = svm_probe_guest(bus, ram, ram_bytes);
    wrmsr(MSR_VM_HSAVE_PA, previous_save);
    wrmsr(MSR_EFER, efer);
    return result;
}

void bare_svm_probe(const CPU_CB *bus, void *ram, size_t ram_bytes)
{
    bare_serial("Fenix86: AMD-V probe: ");
    bare_serial(probe_svm(bus, ram, ram_bytes));
    bare_serial("\n");
}

#endif

/* The nested walk follows host mode. PAE uses a four-entry PDPT
 * with the R/W and U/S bits reserved, not a PML4. */
#if UINTPTR_MAX == UINT32_MAX
#define NPT_ROOT 1
#define NPT_DIRECTORY 1u
#else
#define NPT_ROOT 0
#define NPT_DIRECTORY PAGE_PRESENT_WRITE_USER
#endif

/* The live backend owns one virtual PC on the bootstrap processor. */
static struct {
    PC *pc;
    uint64_t (*tables)[PAGE_BYTES / 8];
    SvmDeadline deadline;
    SvmRegisters regs;
    unsigned exits, slices, interrupts, npf, vga, io, emulated, vga_burst_insns, pic, halted_polls;
    unsigned vga_ports, ide_ports, ide_burst_insns, vga_copy_bytes;
    uint64_t next_report;
    bool a20, halted, stopped, vga_fast_reported;
} live_svm;

enum { VGA_NPT_MAX_TABLES = 9 };
static _Alignas(PAGE_BYTES) uint64_t vga_npt_directory[512];
static _Alignas(PAGE_BYTES) uint64_t vga_npt_pages[VGA_NPT_MAX_TABLES][512];
static uint32_t vga_npt_base, vga_npt_size, vga_request_base, vga_request_size;
static uint64_t vga_request_generation;

static uint64_t *svm_vga_directory(uint32_t address)
{
    return address >> 30 == 3 ? npt_reset_alias[0] : vga_npt_directory;
}

/* Private packet RAM only. No register pages, DMA mappings or physical
 * GPU memory. Revalidate on PCI changes and before restoring A20. */
static uint64_t (*packet_tables)[512];
static unsigned packet_first, packet_count;
static bool packet_a20;

static void svm_unmap_packets(void)
{
    if (!packet_count) return;
    for (unsigned i = 0; i < packet_count; ++i)
        npt_reset_alias[0][packet_first + i] = 0;
    packet_count = 0;
    vmcb_write32(VMCB_TLB, 1);
}

static void svm_map_packets(PC *pc)
{
    uint32_t base, bytes;
    uint8_t *ram;
    if (!live_svm.a20 || !pc->wgpu ||
        !wgpu_private_bar(pc->wgpu, pc->pcibus, &base, &bytes, &ram) ||
        !ram || ((uintptr_t)ram & (PAGE_BYTES - 1u)) ||
        base < 0xc0000000u || !bytes || bytes > (128u << 20) ||
        ((base | bytes) & 0x1fffffu) || (uint64_t)base + bytes > 0xfec00000ull)
        return;
    const unsigned first = (base >> 21) & 511u, count = bytes >> 21;
    for (unsigned i = 0; i < count; ++i)
        if (npt_reset_alias[0][first + i]) return;
    if (!packet_tables) packet_tables = aligned_alloc(PAGE_BYTES, 64u * PAGE_BYTES);
    if (!packet_tables) return;
    for (unsigned i = 0; i < count; ++i) {
        for (unsigned j = 0; j < 512; ++j)
            packet_tables[i][j] = (uintptr_t)(ram + (i * 512u + j) * PAGE_BYTES) |
                                  PAGE_PRESENT_WRITE_USER;
        npt_reset_alias[0][first + i] = (uintptr_t)packet_tables[i] | PAGE_PRESENT_WRITE_USER;
    }
    packet_first = first;
    packet_count = count;
    vmcb_write32(VMCB_TLB, 1);
}

static void svm_update_vga(PC *pc, uint32_t base, uint32_t size)
{
    const uint64_t end = (uint64_t)base + size;
    const uintptr_t backing = (uintptr_t)pc->vga_mem;
    const bool valid = base >= 0x40000000u && size && size <= 16u * 1024 * 1024 &&
        !((base | size | backing) & (PAGE_BYTES - 1)) && backing &&
        end <= 0xffe00000u && base >> 30 == (end - 1) >> 30 &&
        bare_pci_vga_bar_is_exclusive(pc->pcibus, pc->pci_vga, base, size);
    if (valid && base == vga_npt_base && size == vga_npt_size)
        return;

    if (vga_npt_size) {
        uint64_t *directory = svm_vga_directory(vga_npt_base);
        const unsigned first = (vga_npt_base >> 21) & 511u;
        const unsigned last = ((vga_npt_base + vga_npt_size - 1) >> 21) & 511u;
        for (unsigned index = first; index <= last; ++index)
            directory[index] = 0;
        if (vga_npt_base >> 30 != 3)
            npt[1][vga_npt_base >> 30] = 0;
        vga_npt_size = 0;
        __atomic_store_n(&pc->vga->direct_vram, false, __ATOMIC_RELEASE);
        vmcb_write32(VMCB_TLB, 1);
    }
    if (!valid)
        return;

    const unsigned first = (base >> 21) & 511u;
    const unsigned last = ((end - 1) >> 21) & 511u;
    uint64_t *directory = svm_vga_directory(base);
    if (base >> 30 != 3)
        npt[1][base >> 30] = (uintptr_t)directory | NPT_DIRECTORY;
    for (unsigned index = first; index <= last; ++index) {
        uint64_t *table = vga_npt_pages[index - first];
        memset(table, 0, PAGE_BYTES);
        directory[index] = (uintptr_t)table | PAGE_PRESENT_WRITE_USER;
    }
    for (uint32_t offset = 0; offset < size; offset += PAGE_BYTES) {
        const uint32_t address = base + offset;
        unsigned table = ((address >> 21) & 511u) - first;
        vga_npt_pages[table][(address >> 12) & 511u] = (backing + offset) | PAGE_PRESENT_WRITE_USER;
    }
    vga_npt_base = base;
    vga_npt_size = size;
    __atomic_store_n(&pc->vga->direct_vram, true, __ATOMIC_RELEASE);
    vmcb_write32(VMCB_TLB, 1);
    bare_serial("Fenix86: AMD-V linear VGA mapped\n");
}

static void svm_sync_vga(PC *pc)
{
    const uint32_t base = live_svm.a20 ? pc->pci_vga_ram_addr : 0;
    const uint32_t size = pc->vga_mem_size;
    const uint64_t generation = bare_pci_mapping_generation(pc->pcibus);
    if (packet_a20 == live_svm.a20 && generation == vga_request_generation && base == vga_request_base && size == vga_request_size)
        return;
    vga_request_base = base;
    vga_request_size = size;
    vga_request_generation = generation;

    packet_a20 = live_svm.a20;
    svm_unmap_packets();
    svm_update_vga(pc, base, size);
    svm_map_packets(pc);
}

static void svm_map_live_ram(PC *pc)
{
    size_t pages = (size_t)pc->phys_mem_size / PAGE_BYTES;
    uintptr_t ram = (uintptr_t)pc->phys_mem;
    bool a20 = cpu_get_a20(pc->cpu);
    uint32_t mask = a20 ? UINT32_MAX : UINT32_C(0xffefffff);
    for (size_t index = 0; index < pages; ++index) {
        uint32_t address = (uint32_t)(index * PAGE_BYTES) & mask;
        /* Let native reads and execution continue. Writes to a page occupied
         * by VGA ROM use the existing device-instruction fallback, which
         * applies live PAM permissions and handles partial pages. */
        const bool rom_page = address - 0xc0000u < pc->cpu->vga_rom_size ||
                              address - 0xf0000u < 0x10000u;
        const uint64_t permissions = rom_page ? PAGE_PRESENT_WRITE_USER & ~UINT64_C(2) :
                                                    PAGE_PRESENT_WRITE_USER;
        live_svm.tables[index / 512][index % 512] =
            address >= 0xa0000 && address < 0xc0000 ? 0 :
            (ram + address) | permissions;
    }
    live_svm.a20 = a20;
    vmcb_write32(VMCB_TLB, 1);
}

void bare_svm_reset(PC *pc)
{
    if (!pc || pc != live_svm.pc || !live_svm.tables)
        return;
    memset(vmcb, 0, sizeof(vmcb));
    memset(npt, 0, sizeof(npt));
    memset(npt_reset_alias, 0, sizeof(npt_reset_alias));
    memset(io_permission, 0xff, sizeof(io_permission));
    memset(msr_permission, 0xff, sizeof(msr_permission));
    memset(vga_npt_directory, 0, sizeof(vga_npt_directory));
    vga_npt_size = 0;
    vga_request_generation = UINT64_MAX;
    packet_count = 0;
    __atomic_store_n(&pc->vga->direct_vram, false, __ATOMIC_RELEASE);
    live_svm.regs = (SvmRegisters){.fx = {[0] = 0x7f, [1] = 0x03, [24] = 0x80, [25] = 0x1f}};
    live_svm.halted = live_svm.stopped = false;
    live_svm.exits = live_svm.slices = live_svm.interrupts = live_svm.npf = 0;
    live_svm.vga = live_svm.io = live_svm.emulated = live_svm.pic = live_svm.halted_polls = 0;
    live_svm.vga_burst_insns = live_svm.vga_ports = live_svm.ide_ports = live_svm.ide_burst_insns = 0;
    live_svm.vga_copy_bytes = 0;
    live_svm.next_report = bare_time_us() + 3000000;
    live_svm.vga_fast_reported = false;

    npt[0][0] = (uintptr_t)npt[1] | PAGE_PRESENT_WRITE_USER;
    npt[1][0] = (uintptr_t)npt[2] | NPT_DIRECTORY;
    size_t tables = ((size_t)pc->phys_mem_size + 0x1fffff) >> 21;
    for (size_t i = 0; i < tables; ++i)
        npt[2][i] = (uintptr_t)live_svm.tables[i] | PAGE_PRESENT_WRITE_USER;
    npt[1][3] = (uintptr_t)npt_reset_alias[0] | NPT_DIRECTORY;
    npt_reset_alias[0][511] = (uintptr_t)npt_reset_alias[1] | PAGE_PRESENT_WRITE_USER;
    for (unsigned i = 0; i < 16; ++i)
        npt_reset_alias[1][496 + i] = ((uintptr_t)pc->phys_mem + 0xf0000 + i * PAGE_BYTES) | 5u;

    svm_map_live_ram(pc);
    vmcb[VMCB_IOPM / 8] = (uintptr_t)io_permission;
    vmcb[VMCB_MSRPM / 8] = (uintptr_t)msr_permission;
    vmcb_write32(VMCB_ASID, 1);
    vmcb[VMCB_NP / 8] = 1;
    vmcb[VMCB_NCR3 / 8] = (uintptr_t)npt[NPT_ROOT];
    vmcb_write32(VMCB_INT_CTL, SVM_V_INTR_MASKING);
    vmcb_write32(VMCB_INTERCEPT, SVM_INTERCEPT_INTR | SVM_INTERCEPT_NMI |
                 SVM_INTERCEPT_HLT | SVM_INTERCEPT_IO | SVM_INTERCEPT_MSR |
                 SVM_INTERCEPT_SHUTDOWN | SVM_INTERCEPT_SWINT | (1u << 18) | (1u << 19) | (1u << 22) | (1u << 26));
    /* Trap guest SVM, WBINVD, MONITOR/MWAIT and XSETBV. */
    vmcb_write32(VMCB_INTERCEPT + 4, 0x3e7f);
    for (unsigned i = 0; i < 6; ++i)
        vmcb_set_segment(VMCB_ES + i * 16, 0x93, 0xffff);
    vmcb_set_segment(VMCB_CS, 0x9b, 0xffff);
    vmcb[VMCB_CS / 8] |= 0xf000u;
    vmcb[(VMCB_CS + 8) / 8] = UINT64_C(0xffff0000);
    vmcb_set_segment(VMCB_GDTR, 0, 0xffff);
    vmcb_set_segment(VMCB_IDTR, 0, 0x3ff);
    vmcb[VMCB_EFER / 8] = EFER_SVME;
    vmcb[VMCB_CR0 / 8] = 0x10;
    vmcb[VMCB_DR7 / 8] = 0x400;
    vmcb[VMCB_DR6 / 8] = 0xffff0ff0u;
    vmcb[VMCB_RFLAGS / 8] = 2;
    vmcb[VMCB_RIP / 8] = 0xfff0;
    vmcb[VMCB_GPAT / 8] = UINT64_C(0x0007040600070406);
    /* SYSENTER state is autoloaded and saved by the VM entry wrapper. */
    for (uint32_t msr = 0x174; msr <= 0x176; ++msr)
        svm_allow_fixture_msr(msr);
}

/* A BIOS can leave IRQ7 at vector 0x0f. A pending 8259 request can
 * become spurious when we mask the PIC, then arrive in the first STI
 * window used to drain the local APIC timer. Keep exception gates intact.
 * Only the live BIOS backend owns the masked PIC for the session. Use
 * the same vector layout as the SCI route and leave all IRQs masked. */
void bare_svm_prepare_bios_pic(void)
{
    if (in8(LEGACY_PIC_MASTER_MASK) != 0xff || in8(LEGACY_PIC_SLAVE_MASK) != 0xff)
        return;
    bare_set_interrupt_gate(0x57, bare_svm_spurious_irq);
    bare_set_interrupt_gate(0x5f, bare_svm_spurious_irq);
    out8(0x20, 0x11); out8(0xa0, 0x11);
    out8(0x21, 0x50); out8(0xa1, 0x58);
    out8(0x21, 4); out8(0xa1, 2);
    out8(0x21, 1); out8(0xa1, 1);
    out8(0x21, 0xff); out8(0xa1, 0xff);
}

bool bare_svm_start(PC *pc)
{
    if (!pc || !pc->phys_mem || !pc->vga || !pc->cpu)
        return false;
    uint64_t host_efer;
    const char *error = svm_available(&host_efer);
    size_t table_bytes = (((size_t)pc->phys_mem_size + 0x1fffff) >> 21) * PAGE_BYTES;
    void *storage = NULL;
    if (!error && (pc->phys_mem_size < 0x100000 || pc->phys_mem_size > 256 * 1024 * 1024 ||
                   ((uintptr_t)pc->phys_mem | (size_t)pc->phys_mem_size) & (PAGE_BYTES - 1)))
        error = "invalid guest RAM";
    if (!error) {
        storage = malloc(table_bytes + PAGE_BYTES - 1);
        if (!storage)
            error = "cannot allocate guest NPT";
    }
    if (!error)
        error = svm_deadline_open(&live_svm.deadline);
    if (error) {
        free(storage);
        bare_serial("Fenix86: AMD-V guest unavailable: ");
        bare_serial(error);
        bare_serial("\n");
        return false;
    }

    live_svm.tables = (void *)(((uintptr_t)storage + PAGE_BYTES - 1) & ~(uintptr_t)(PAGE_BYTES - 1));
    live_svm.pc = pc;
    bare_svm_reset(pc);
    wrmsr(MSR_EFER, host_efer | EFER_SVME);
    wrmsr(MSR_VM_HSAVE_PA, (uintptr_t)host_save);
    bare_serial("Fenix86: AMD-V guest backend active\n");
    return true;
}

static void svm_advance(unsigned bytes)
{
    vmcb[VMCB_RIP / 8] += bytes;
    vmcb[VMCB_INT_STATE / 8] &= ~(uint64_t)SVM_INT_SHADOW;
}

static void svm_guest_cpuid(PC *pc)
{
    uint32_t a, b, c, d;
    const uint32_t leaf = (uint32_t)vmcb[VMCB_RAX / 8];
    pc_cpu_native_cpuid(pc->cpu->gen, leaf, &a, &b, &c, &d);
    vmcb[VMCB_RAX / 8] = a;
    live_svm.regs.gpr[SVM_RBX] = b;
    live_svm.regs.gpr[SVM_RCX] = c;
    live_svm.regs.gpr[SVM_RDX] = d;
    svm_advance(2);
}

/* Walk ordinary flat, non-PAE guest paging. Only ordinary guest RAM
 * backs the walk itself, never a virtual device. */
typedef struct {
    uint32_t physical;
    uint32_t *directory_entry, *table_entry;
} SvmFlatPage;

static bool svm_ram_page(uint32_t page, uint32_t size)
{
    return page <= size - PAGE_BYTES && (page < 0xa0000 || page >= 0xc0000);
}

static bool svm_flat_page(PC *pc, uint32_t linear, bool write, SvmFlatPage *page)
{
    uint8_t *ram = (uint8_t *)pc->phys_mem;
    uint32_t size = (uint32_t)pc->phys_mem_size;
    const uint32_t mask = UINT32_C(0xfffff000);
    uint32_t directory = (uint32_t)vmcb[VMCB_CR3 / 8] & mask;
    if (!svm_ram_page(directory, size))
        return false;
    uint32_t *pde = (uint32_t *)(ram + directory) + (linear >> 22);
    if (!(*pde & 1) || (*pde & (1u << 7)) || !svm_ram_page(*pde & mask, size))
        return false;
    uint32_t *pte = (uint32_t *)(ram + (*pde & mask)) + ((linear >> 12) & 1023u);
    if (!(*pte & 1) || (write && (vmcb[VMCB_CR0 / 8] & (1u << 16)) && !(*pde & *pte & 2u)))
        return false;
    *page = (SvmFlatPage){(*pte & mask) | (linear & 4095u), pde, pte};
    return true;
}

static const uint8_t *svm_flat_code(PC *pc, uint32_t linear, unsigned length)
{
    SvmFlatPage page;
    const uint32_t offset = linear & 4095u;
    if (offset + length > PAGE_BYTES || !svm_flat_page(pc, linear, false, &page) ||
        !svm_ram_page(page.physical & ~4095u, (uint32_t)pc->phys_mem_size))
        return NULL;
    return (const uint8_t *)pc->phys_mem + page.physical;
}

static bool svm_flat_vga_store(void)
{
    const uint64_t gpa = vmcb[VMCB_INFO2 / 8];
    const uint64_t flags = vmcb[VMCB_RFLAGS / 8];
    const uint64_t gpa_write = (UINT64_C(1) << 32) | 2u;
    const uint64_t fault_type = gpa_write | (UINT64_C(1) << 33) | (1u << 4);
    return gpa >= 0xa0000 && gpa < 0xc0000 &&
        (vmcb[VMCB_INFO1 / 8] & fault_type) == gpa_write &&
        !(vmcb[VMCB_EVENT_INJ / 8] & SVM_EVENT_VALID) &&
        !(vmcb[VMCB_DR7 / 8] & 0xff) && !(flags & ((1u << 8) | (1u << 17))) &&
        live_svm.a20 && !((const uint8_t *)vmcb)[VMCB_CPL] &&
        !(vmcb[VMCB_CR4 / 8] & (1u << 5)) && !(vmcb[VMCB_EFER / 8] & (1u << 10)) &&
        (vmcb[VMCB_CR0 / 8] & (1u << 31)) && (vmcb[VMCB_CS / 8] & (1u << 26)) &&
        !vmcb[(VMCB_CS + 8) / 8] && vmcb[VMCB_RIP / 8] < (vmcb[VMCB_CS / 8] >> 32);
}

static bool svm_flat_data_segment(unsigned offset)
{
    uint64_t segment = vmcb[offset / 8];
    /* Present, writable, ordinary expand-up data. */
    return (segment & (UINT64_C(0x9e) << 16)) == (UINT64_C(0x92) << 16) &&
           (segment >> 32) == UINT32_MAX && !vmcb[(offset + 8) / 8];
}

/* mov cl,[ebp+ebx-124]; mov [edi],cl; inc edi; inc ebx; dec eax; jnz loop.
 * The guest has already loaded CL when the first VGA store faults. Finish
 * only iterations within the current source and destination pages. */
static bool svm_vga_copy(PC *pc)
{
    static const uint8_t copy_loop[] = {
        0x8a, 0x4c, 0x1d, 0x84, 0x88, 0x0f, 0x47, 0x43, 0x48, 0x75, 0xf5
    };
    uint32_t rip = (uint32_t)vmcb[VMCB_RIP / 8];
    uint32_t cs_limit = (uint32_t)(vmcb[VMCB_CS / 8] >> 32);
    if (rip < 4 || cs_limit - rip < sizeof(copy_loop) - 5 ||
        !svm_flat_data_segment(VMCB_ES + 48) || !svm_flat_data_segment(VMCB_SS))
        return false;
    const uint8_t *code = svm_flat_code(pc, rip - 4, sizeof(copy_loop));
    if (!code || memcmp(code, copy_loop, sizeof(copy_loop)))
        return false;

    uint32_t counter = (uint32_t)vmcb[VMCB_RAX / 8];
    uint32_t edi = (uint32_t)live_svm.regs.gpr[SVM_RDI];
    uint32_t ebx = (uint32_t)live_svm.regs.gpr[SVM_RBX];
    uint32_t source = (uint32_t)live_svm.regs.gpr[SVM_RBP] + ebx - 124;
    SvmFlatPage src, dst;
    if (!svm_flat_page(pc, source, false, &src) ||
        !svm_ram_page(src.physical & ~4095u, (uint32_t)pc->phys_mem_size) ||
        !svm_flat_page(pc, edi, true, &dst) || dst.physical != vmcb[VMCB_INFO2 / 8])
        return false;
    const uint8_t *data = (const uint8_t *)pc->phys_mem + src.physical;
    if (data[0] != (uint8_t)live_svm.regs.gpr[SVM_RCX])
        return false;
    unsigned count = PAGE_BYTES - (source & 4095u);
    unsigned remaining = PAGE_BYTES - (edi & 4095u);
    if (count > remaining)
        count = remaining;
    if (count > 256)
        count = 256;
    if (count > counter)
        count = counter;
    if (count < 2)
        return false;

    const uint32_t *entries[] = {src.directory_entry, src.table_entry, dst.directory_entry, dst.table_entry};
    for (unsigned i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        uintptr_t entry = (uintptr_t)entries[i];
        if (entry < (uintptr_t)data + count && entry + sizeof(*entries[i]) > (uintptr_t)data)
            return false;
    }

    *src.directory_entry |= 1u << 5;
    *src.table_entry |= 1u << 5;
    *dst.directory_entry |= 1u << 5;
    *dst.table_entry |= (1u << 5) | (1u << 6);
    const CPU_CB *bus = &pc->cpu->cb;
    for (unsigned i = 0; i < count; ++i)
        bus->iomem_write8(bus->iomem, dst.physical + i, data[i]);

    uint32_t result = counter - count;
    vmcb[VMCB_RAX / 8] = result;
    live_svm.regs.gpr[SVM_RDI] = edi + count;
    live_svm.regs.gpr[SVM_RBX] = ebx + count;
    live_svm.regs.gpr[SVM_RCX] = (live_svm.regs.gpr[SVM_RCX] & ~UINT64_C(0xff)) | data[count - 1];
    /* DEC supplies the final status flags and, like INC, leaves CF alone. */
    uint32_t status = (!__builtin_parity(result & 255u) ? 4u : 0) |
        ((result & 15u) == 15u ? 16u : 0) | (!result ? 64u : 0) |
        ((result >> 31) << 7) | (result == INT32_MAX ? 2048u : 0);
    vmcb[VMCB_RFLAGS / 8] = (vmcb[VMCB_RFLAGS / 8] & ~UINT64_C(0x108d4)) | status;
    vmcb[VMCB_RIP / 8] = result ? rip - 4 : rip + sizeof(copy_loop) - 4;
    vmcb[VMCB_INT_STATE / 8] &= ~(uint64_t)SVM_INT_SHADOW;
    if (!live_svm.vga_copy_bytes)
        bare_serial("Fenix86: AMD-V VGA copy loop batched\n");
    live_svm.vga_copy_bytes += count;
    return true;
}

#define FENIX86_PLANAR_CORE_ONLY
#include "../efi/src/planar.h"
#undef FENIX86_PLANAR_CORE_ONLY

#include "../efi/src/v2_access.h"
#include "../efi/src/x87_store.h"
#include "../pc/voodoo2.h"

/* DOS Glide writes floating-point vertices directly to the Voodoo BAR.
 * Only handle a final data fault. The BAR stays trapped, and guest code
 * is fetched solely from RAM via conventional 4 KiB translations. */
static bool svm_voodoo_access(PC *pc)
{
    const uint64_t addr = vmcb[VMCB_INFO2 / 8], info = vmcb[VMCB_INFO1 / 8];
    const uint64_t cs = vmcb[VMCB_CS / 8];
    const uint32_t cr0 = vmcb[VMCB_CR0 / 8], ip = vmcb[VMCB_RIP / 8];
    uint32_t offset;
    if (!pc->voodoo2 || !live_svm.a20 || addr > UINT32_MAX || pc->phys_mem_size <= 0 || addr < (uint64_t)pc->phys_mem_size ||
        (info & ((UINT64_C(3) << 32) | 0x18u)) != (UINT64_C(1) << 32) ||
        !(cr0 & 1u) || !(cs & (1u << 26)) ||
        (vmcb[VMCB_EFER / 8] & (1u << 10)) || (vmcb[VMCB_CR4 / 8] & 0x300030u) ||
        (vmcb[VMCB_RFLAGS / 8] & ((1u << 17) | (1u << 8))) ||
        (vmcb[VMCB_DR7 / 8] & 255u) || (vmcb[VMCB_INT_STATE / 8] & SVM_INT_SHADOW) ||
        ((vmcb[VMCB_EVENT_INJ / 8] | vmcb[VMCB_EXIT_INT_INFO / 8]) & SVM_EVENT_VALID) ||
        !voodoo2_decode(pc->voodoo2, (uint32_t)addr, 1, &offset))
        return false;

    const uint32_t linear = (uint32_t)vmcb[(VMCB_CS + 8) / 8] + ip;
    PlanarState state = {.ram = (uint8_t *)pc->phys_mem, .ram_size = pc->phys_mem_size};
    PlanarWalk walk = {&state, UINT32_MAX, UINT32_MAX,
                       ((uint8_t *)vmcb)[VMCB_CPL] == 3 ? 4u : 0u};
    if (cr0 & (1u << 31)) {
        walk.directory = vmcb[VMCB_CR3 / 8] & ~4095u;
        if ((uint64_t)walk.directory + 4096 > state.ram_size ||
            (walk.directory >= 0xa0000 && walk.directory < 0x100000)) return false;
    }
    uint8_t bytes[15];
    unsigned n = 4096 - (linear & 4095u);
    if (n > sizeof(bytes)) n = sizeof(bytes);
    uint8_t *source = planar_bytes(&walk, linear, n, false);
    if (!source) return false;
    memcpy(bytes, source, n);
    V2Access a;
    if (!v2_decode_access(bytes, n, &a)) {
        if (n == sizeof(bytes) || linear > UINT32_MAX - n) return false;
        source = planar_bytes(&walk, linear + n, sizeof(bytes) - n, false);
        if (!source) return false;
        memcpy(bytes + n, source, sizeof(bytes) - n);
        if (!v2_decode_access(bytes, sizeof(bytes), &a)) return false;
    }
    if ((addr & (a.width - 1)) || !!(info & 2u) != (a.kind != V2_LOAD) ||
        (uint64_t)ip + a.length - 1 > (cs >> 32) ||
        !voodoo2_decode(pc->voodoo2, (uint32_t)addr, a.width, &offset)) return false;

    uint64_t *r = live_svm.regs.gpr;
    uint64_t *regs[] = {&vmcb[VMCB_RAX / 8], &r[SVM_RCX], &r[SVM_RDX], &r[SVM_RBX],
                        &vmcb[VMCB_RSP / 8], &r[SVM_RBP], &r[SVM_RSI], &r[SVM_RDI]};
    uint64_t *reg = regs[a.reg];
    if (a.kind == V2_FST || a.kind == V2_FSTP) {
        WyseFxState guest, next;
        uint64_t bits;
        memcpy(&guest, live_svm.regs.fx, sizeof(guest));
        if ((cr0 & 12u) || !wyse_x87_store(&guest, &next, &bits, false, a.kind == V2_FSTP) ||
            !voodoo2_write(pc->voodoo2, addr, 4, (uint32_t)bits)) return false;
        next.ip = linear;
        next.dp = guest.dp; /* The NPF reports a physical, not a linear address. */
        memcpy(live_svm.regs.fx, &next, sizeof(next));
    } else if (a.kind == V2_LOAD) {
        uint32_t value;
        if (!voodoo2_read(pc->voodoo2, addr, a.width, &value)) return false;
        *reg = a.width == 2 ? (*reg & ~UINT64_C(65535)) | (value & 65535u) : value;
    } else {
        uint32_t value = a.kind == V2_IMM ? a.value : (uint32_t)*reg;
        if (!voodoo2_write(pc->voodoo2, addr, a.width, a.width == 2 ? value & 65535u : value))
            return false;
    }
    vmcb[VMCB_RFLAGS / 8] &= ~(UINT64_C(1) << 16);
    svm_advance(a.length);
    return true;
}

/* Only final guest writes, never nested faults on page-table walks. */
static bool svm_planar(PC *pc)
{
    uint64_t addr = vmcb[VMCB_INFO2 / 8], info = vmcb[VMCB_INFO1 / 8];
    uint64_t cs = vmcb[VMCB_CS / 8], ds = vmcb[(VMCB_ES + 48) / 8];
    uint32_t flags = vmcb[VMCB_RFLAGS / 8], cr0 = vmcb[VMCB_CR0 / 8];
    if (addr < 0xa0000 || addr >= 0xb0000 || !live_svm.a20 ||
        (info & ((UINT64_C(3) << 32) | 0x1au)) != ((UINT64_C(1) << 32) | 2u) ||
        !pc->vga || vga_vbe_on(pc->vga) || !(cr0 & 1u) ||
        (vmcb[VMCB_EFER / 8] & (1u << 10)) || (vmcb[VMCB_CR4 / 8] & 0x300030u) ||
        (flags & ((1u << 17) | (1u << 8))) || (vmcb[VMCB_DR7 / 8] & 255u) ||
        (vmcb[VMCB_INT_STATE / 8] & SVM_INT_SHADOW) ||
        ((vmcb[VMCB_EVENT_INJ / 8] | vmcb[VMCB_EXIT_INT_INFO / 8]) & SVM_EVENT_VALID) ||
        !(cs & (1u << 26)) || ((ds >> 16) & 0x9eu) != 0x92u || (ds >> 32) != UINT32_MAX)
        return false;
    uint64_t *r = live_svm.regs.gpr;
    PlanarState state = {(uint8_t *)pc->phys_mem, pc->phys_mem_size, addr,
        vmcb[(VMCB_CS + 8) / 8], cs >> 32, vmcb[VMCB_RIP / 8], flags,
        {vmcb[VMCB_RAX / 8], r[SVM_RBX], r[SVM_RCX], r[SVM_RDX],
         r[SVM_RSI], r[SVM_RDI], r[SVM_RBP]}};
    if (!planar_execute(&state, pc, cr0, vmcb[VMCB_CR3 / 8] & ~4095u,
                        (uint32_t)((const uint8_t *)vmcb)[VMCB_CPL] << 5, vmcb[(VMCB_ES + 56) / 8]))
        return false;
    vmcb[VMCB_RAX / 8] = state.regs.rax;
    r[SVM_RBX] = state.regs.rbx;
    r[SVM_RCX] = state.regs.rcx;
    r[SVM_RDX] = state.regs.rdx;
    r[SVM_RSI] = state.regs.rsi;
    r[SVM_RDI] = state.regs.rdi;
    r[SVM_RBP] = state.regs.rbp;
    vmcb[VMCB_RFLAGS / 8] = state.rflags;
    vmcb[VMCB_RIP / 8] = state.rip;
    return true;
}

static bool svm_vga_byte_store(PC *pc)
{
    if (!svm_flat_vga_store())
        return false;
    uint64_t gpa = vmcb[VMCB_INFO2 / 8];
    const uint8_t *code = svm_flat_code(pc, (uint32_t)vmcb[VMCB_RIP / 8], 2);
    if (!code)
        return false;
    uint16_t instruction = code[0] | (uint16_t)code[1] << 8;
    unsigned modrm = instruction >> 8, rm = modrm & 7;
    if ((uint8_t)instruction != 0x88 || modrm >= 0x40 || rm == 4 || rm == 5)
        return false;
    unsigned reg = (modrm >> 3) & 7;
    const uint64_t values[] = {vmcb[VMCB_RAX / 8], live_svm.regs.gpr[SVM_RCX],
                               live_svm.regs.gpr[SVM_RDX], live_svm.regs.gpr[SVM_RBX]};
    const CPU_CB *bus = &pc->cpu->cb;
    bus->iomem_write8(bus->iomem, (uint32_t)gpa, (uint8_t)(values[reg & 3] >> (reg & 4 ? 8 : 0)));
    vmcb[VMCB_RFLAGS / 8] &= ~(UINT64_C(1) << 16);
    svm_advance(2);
    if (!live_svm.vga_fast_reported) {
        live_svm.vga_fast_reported = true;
        bare_serial("Fenix86: AMD-V VGA byte store dispatched\n");
    }
    return true;
}

/* Run the trapped access through the same VGA/MMIO and string-port
 * handlers as the software backend. Retain the original hardware segment
 * representation for descriptors the instruction did not modify. */
typedef enum { SVM_DEVICE_STEP, SVM_VGA_BURST, SVM_IDE_BURST, SVM_PIC_DELIVERY } SvmDeviceRun;

static bool svm_emulate_device(PC *pc, SvmDeviceRun run)
{
    if ((run != SVM_PIC_DELIVERY && (vmcb[VMCB_EVENT_INJ / 8] & SVM_EVENT_VALID)) ||
        (vmcb[VMCB_DR7 / 8] & 0xff))
        return false;
    if (vmcb[VMCB_EFER / 8] & (1u << 10))
        return false;
    if (run != SVM_PIC_DELIVERY && vmcb[VMCB_EXIT / 8] == SVM_EXIT_NPF &&
        (vmcb[VMCB_INFO1 / 8] & (1u << 4)))
        return false;
    uint64_t *gpr[] = {
        &vmcb[VMCB_RAX / 8], &live_svm.regs.gpr[SVM_RCX], &live_svm.regs.gpr[SVM_RDX],
        &live_svm.regs.gpr[SVM_RBX], &vmcb[VMCB_RSP / 8], &live_svm.regs.gpr[SVM_RBP],
        &live_svm.regs.gpr[SVM_RSI], &live_svm.regs.gpr[SVM_RDI]
    };
    const unsigned segments[] = {
        VMCB_ES, VMCB_CS, VMCB_SS, VMCB_ES + 48, VMCB_FS, VMCB_GS, VMCB_LDTR, VMCB_TR
    };
    WyseCpuState state = {
        .eip = (uint32_t)vmcb[VMCB_RIP / 8], .eflags = (uint32_t)vmcb[VMCB_RFLAGS / 8],
        .cr0 = (uint32_t)vmcb[VMCB_CR0 / 8], .cr2 = (uint32_t)vmcb[VMCB_CR2 / 8],
        .cr3 = (uint32_t)vmcb[VMCB_CR3 / 8],
        .gdt_base = (uint32_t)vmcb[(VMCB_GDTR + 8) / 8],
        .gdt_limit = (uint32_t)(vmcb[VMCB_GDTR / 8] >> 32),
        .idt_base = (uint32_t)vmcb[(VMCB_IDTR + 8) / 8],
        .idt_limit = (uint32_t)(vmcb[VMCB_IDTR / 8] >> 32)
    };
    for (unsigned i = 0; i < 8; ++i) {
        state.gpr[i] = (uint32_t)*gpr[i];
        unsigned word = segments[i] / 8;
        uint32_t rights = (uint32_t)(vmcb[word] >> 16) & 0xfff;
        state.seg[i].sel = (uint16_t)vmcb[word];
        state.seg[i].limit = (uint32_t)(vmcb[word] >> 32);
        state.seg[i].base = (uint32_t)vmcb[word + 1];
        state.seg[i].ar = (rights & 0xff) | ((rights & 0xf00) << 4);
        if (!(rights & 0x80))
            state.seg[i].ar |= 0x10000;
    }
    CPUI386 *cpu = pc->cpu;
    /* A restarted access has already passed the hardware instruction
     * breakpoint check. The monitor rejects active breakpoints above. */
    const uint64_t exit_reason = vmcb[VMCB_EXIT / 8];
    if (run != SVM_PIC_DELIVERY &&
        (exit_reason == SVM_EXIT_NPF || exit_reason == SVM_EXIT_IO || exit_reason == SVM_EXIT_IRET))
        state.eflags &= ~(1u << 16);
    cpui386_import_state(cpu, &state);
    WyseCpuState before = {0};
    cpui386_export_state(cpu, &before);
    unsigned instructions = run == SVM_PIC_DELIVERY
        ? cpui386_deliver(cpu, (uint8_t)vmcb[VMCB_EVENT_INJ / 8], false, 0, 1)
        : cpui386_step_device(cpu, run != SVM_DEVICE_STEP, 0);
    if (!instructions)
        return false;
    if (run == SVM_VGA_BURST) {
        if (!live_svm.vga_burst_insns)
            bare_serial("Fenix86: AMD-V VGA instruction burst executed\n");
        live_svm.vga_burst_insns += instructions;
    } else if (run == SVM_IDE_BURST) {
        if (!live_svm.ide_burst_insns)
            bare_serial("Fenix86: AMD-V IDE instruction burst executed\n");
        live_svm.ide_burst_insns += instructions;
    }
    cpui386_export_state(cpu, &state);
    for (unsigned i = 0; i < 8; ++i) {
        if (state.gpr[i] != before.gpr[i])
            *gpr[i] = state.gpr[i];
        if (state.seg[i].sel != before.seg[i].sel || state.seg[i].ar != before.seg[i].ar ||
            state.seg[i].base != before.seg[i].base || state.seg[i].limit != before.seg[i].limit) {
            unsigned word = segments[i] / 8;
            unsigned rights = state.seg[i].ar & 0x10000 ? 0 :
                (state.seg[i].ar & 0xff) | ((state.seg[i].ar >> 4) & 0xf00);
            vmcb[word] = (uint64_t)state.seg[i].limit << 32 | rights << 16 | state.seg[i].sel;
            vmcb[word + 1] = state.seg[i].base;
        }
    }
    vmcb[VMCB_RIP / 8] = state.eip;
    vmcb[VMCB_RFLAGS / 8] = state.eflags;
    vmcb[VMCB_CR0 / 8] = state.cr0;
    vmcb[VMCB_CR2 / 8] = state.cr2;
    vmcb[VMCB_CR3 / 8] = state.cr3;
    if (state.cr3 != before.cr3)
        vmcb_write32(VMCB_TLB, 1);
    vmcb[VMCB_GDTR / 8] = (uint64_t)state.gdt_limit << 32;
    vmcb[(VMCB_GDTR + 8) / 8] = state.gdt_base;
    vmcb[VMCB_IDTR / 8] = (uint64_t)state.idt_limit << 32;
    vmcb[(VMCB_IDTR + 8) / 8] = state.idt_base;
    ((uint8_t *)vmcb)[VMCB_CPL] = cpu->cpl;
    vmcb[VMCB_INT_STATE / 8] &= ~(uint64_t)SVM_INT_SHADOW;
    return true;
}

static uint64_t svm_guest_address(void)
{
    return vmcb[(VMCB_CS + 8) / 8] + vmcb[VMCB_RIP / 8];
}

/* Mirror the synthetic P6 platform and microcode registers used by
 * CPUI386. All other MSRs remain trapped. */
static bool svm_guest_msr(void)
{
    if (((const uint8_t *)vmcb)[VMCB_CPL] != 0)
        return false;
    const uint32_t msr = (uint32_t)live_svm.regs.gpr[SVM_RCX];
    const bool write = (vmcb[VMCB_INFO1 / 8] & 1) != 0;
    uint64_t value = ((uint64_t)(uint32_t)live_svm.regs.gpr[SVM_RDX] << 32) |
                     (uint32_t)vmcb[VMCB_RAX / 8];
    if (!pc_cpu_native_platform_msr(msr, write, &value))
        return false;
    if (!write) {
        vmcb[VMCB_RAX / 8] = (uint32_t)value;
        live_svm.regs.gpr[SVM_RDX] = (uint32_t)(value >> 32);
    }
    svm_advance(2);
    return true;
}

static void svm_stop_live(void)
{
    live_svm.stopped = true;
    bare_serial("Fenix86: AMD-V guest stopped, exit ");
    bare_serial_hex(vmcb[VMCB_EXIT / 8]);
    bare_serial(" address ");
    bare_serial_hex(svm_guest_address());
    bare_serial(" info ");
    bare_serial_hex(vmcb[VMCB_INFO1 / 8]);
    bare_serial(" ");
    bare_serial_hex(vmcb[VMCB_INFO2 / 8]);
    if (vmcb[VMCB_EXIT / 8] == SVM_EXIT_NPF || vmcb[VMCB_EXIT / 8] == SVM_EXIT_IO) {
        bare_serial(" flags ");
        bare_serial_hex(vmcb[VMCB_RFLAGS / 8]);
        bare_serial(" CR3 ");
        bare_serial_hex(vmcb[VMCB_CR3 / 8]);
        bare_serial(" CR4 ");
        bare_serial_hex(vmcb[VMCB_CR4 / 8]);
        bare_serial(" event ");
        bare_serial_hex(vmcb[VMCB_EVENT_INJ / 8]);
    }
    if (vmcb[VMCB_EXIT / 8] == SVM_EXIT_MSR) {
        bare_serial(" MSR ");
        bare_serial_hex((uint32_t)live_svm.regs.gpr[SVM_RCX]);
        bare_serial(" value ");
        bare_serial_hex((uint64_t)(uint32_t)live_svm.regs.gpr[SVM_RDX] << 32 |
                        (uint32_t)vmcb[VMCB_RAX / 8]);
    }
    bare_serial("\n");
}

static void svm_report_live(void)
{
    if ((++live_svm.slices & 511u) != 0)
        return;
    const uint64_t now = bare_time_us();
    if (now < live_svm.next_report)
        return;
    live_svm.next_report = now + 3000000;
    bare_serial("Fenix86: SVM progress ip=");
    bare_serial_hex(svm_guest_address());
    bare_serial(" exit=");
    bare_serial_hex(vmcb[VMCB_EXIT / 8]);
    bare_serial(" cr0=");
    bare_serial_hex(vmcb[VMCB_CR0 / 8]);
    bare_serial(" exits=");
    bare_serial_hex(live_svm.exits);
    bare_serial(" hostIRQ=");
    bare_serial_hex(live_svm.interrupts);
    bare_serial(" IO=");
    bare_serial_hex(live_svm.io);
    bare_serial(" VGAp=");
    bare_serial_hex(live_svm.vga_ports);
    bare_serial(" IDEp=");
    bare_serial_hex(live_svm.ide_ports);
    bare_serial(" NPF=");
    bare_serial_hex(live_svm.npf);
    bare_serial(" copyBytes=");
    bare_serial_hex(live_svm.vga_copy_bytes);
    bare_serial(" VGA=");
    bare_serial_hex(live_svm.vga);
    bare_serial(" emulated=");
    bare_serial_hex(live_svm.emulated);
    bare_serial(" burstInsns=");
    bare_serial_hex(live_svm.vga_burst_insns);
    bare_serial(" ideBurstInsns=");
    bare_serial_hex(live_svm.ide_burst_insns);
    bare_serial(" PIC=");
    bare_serial_hex(live_svm.pic);
    bare_serial(" halted=");
    bare_serial_hex(live_svm.halted_polls);
    bare_serial("\n");
}

static bool svm_paged_ring0(void)
{
    return (vmcb[VMCB_CR0 / 8] & (1u << 31)) && !(vmcb[VMCB_CR4 / 8] & (1u << 5)) &&
        !((const uint8_t *)vmcb)[VMCB_CPL];
}

/* DOS/4GW uses protected-mode INT before enabling paging. Let SVM
 * perform the IDT and privilege checks in both cases. */
static bool svm_native_swint_mode(void)
{
    return (vmcb[VMCB_CR0 / 8] & 1u) &&
           !(vmcb[VMCB_RFLAGS / 8] & (UINT64_C(1) << 17));
}


static bool svm_needs_irq_window(const CPU_CB *bus)
{
    return (!(vmcb[VMCB_RFLAGS / 8] & SVM_RFLAGS_IF) ||
            (vmcb[VMCB_INT_STATE / 8] & SVM_INT_SHADOW)) &&
           !(vmcb[VMCB_EVENT_INJ / 8] & SVM_EVENT_VALID) &&
           i8259_irq_pending(bus->pic);
}

static bool svm_inject_live_pic(PC *pc)
{
    if (!svm_inject_pic(&pc->cpu->cb))
        return false;
    const uint64_t cr0 = vmcb[VMCB_CR0 / 8];
    const bool real_mode = !(cr0 & 1);
    const bool paged_32bit = (cr0 & (UINT64_C(1) << 31)) &&
        !(vmcb[VMCB_CR4 / 8] & 0x30) && !(vmcb[VMCB_RFLAGS / 8] & (1u << 17));
    /* Deliver an acknowledged PIC interrupt before re-entering the guest.
     * The software CPU supports conventional 32-bit paging here. Leave
     * other paging modes and active debug breakpoints to hardware. */
    if ((real_mode || paged_32bit) && !(vmcb[VMCB_EFER / 8] & (1u << 10)) &&
        !(vmcb[VMCB_DR7 / 8] & 0xff)) {
        if (!svm_emulate_device(pc, SVM_PIC_DELIVERY)) {
            bare_serial("Fenix86: AMD-V guest stopped during PIC delivery\n");
            live_svm.stopped = true;
            return false;
        }
        vmcb[VMCB_EVENT_INJ / 8] = 0;
        if (real_mode && !live_svm.pic)
            bare_serial("Fenix86: AMD-V real-mode PIC frame delivered\n");
        static bool reported_protected;
        if (paged_32bit && !reported_protected) {
            reported_protected = true;
            bare_serial("Fenix86: AMD-V protected-mode PIC frame delivered\n");
        }
    }
    return true;
}

bool bare_svm_step(PC *pc)
{
    enum { EXIT_CPUID = 0x72, EXIT_SWINT = 0x75, EXIT_INVD = 0x76, EXIT_WBINVD = 0x89 };
    if (!pc || pc != live_svm.pc)
        return false;
    if (live_svm.stopped)
        return true;

    svm_report_live();
    const CPU_CB *bus = &pc->cpu->cb;
    if (live_svm.halted) {
        if (!svm_inject_live_pic(pc)) {
            ++live_svm.halted_polls;
            return true;
        }
        ++live_svm.pic;
        live_svm.halted = false;
    }
    /* Fast channel 0 reloads need headroom to deliver one edge per
     * device poll even after a slow MMIO operation. Never burst IRQs. */
    SvmDeadline slice = live_svm.deadline;
    if (pc->pit && pit_get_initial_count(pc->pit, 0) <= 2386 && slice.ticks >= 4u)
        slice.ticks /= 4u;
    svm_deadline_arm(&slice, 1);
    for (unsigned i = 0; i < 64 && !pc->reset_request && pc->shutdown_state != 8; ++i) {
        if (svm_inject_live_pic(pc))
            ++live_svm.pic;
        if (live_svm.stopped)
            break;
        const bool native_swint = svm_native_swint_mode();
        uint32_t intercepts = (uint32_t)(vmcb[VMCB_INTERCEPT / 8] >> 32);
        intercepts &= ~(SVM_INTERCEPT_SWINT | SVM_INTERCEPT_IRET);
        if (!(vmcb[VMCB_CR0 / 8] & 1))
            intercepts |= SVM_INTERCEPT_IRET;
        if (!native_swint)
            intercepts |= SVM_INTERCEPT_SWINT;
        /* A guest can briefly enable interrupts between two intercepted
         * port accesses. Ask SVM to exit in that window. Leave INTA to
         * the normal PIC path, which rechecks priority and pending events. */
        const bool window = svm_needs_irq_window(bus);
        intercepts &= ~SVM_INTERCEPT_VINTR;
        if (window)
            intercepts |= SVM_INTERCEPT_VINTR;
        vmcb_write32(VMCB_INT_CTL, SVM_V_INTR_MASKING |
                     (window ? SVM_V_IRQ | SVM_V_IGN_TPR : 0));
        vmcb_write32(VMCB_INTERCEPT, intercepts);
        svm_sync_vga(pc);
        bare_svm_enter((uintptr_t)vmcb, &live_svm.regs, true, (uintptr_t)host_aux);
        vmcb_write32(VMCB_TLB, 0);
        vmcb[VMCB_EVENT_INJ / 8] = vmcb[VMCB_EXIT_INT_INFO / 8] & SVM_EVENT_VALID ?
                                   vmcb[VMCB_EXIT_INT_INFO / 8] : 0;
        vmcb[VMCB_EXIT_INT_INFO / 8] = 0;
        uint64_t reason = vmcb[VMCB_EXIT / 8];
        if (++live_svm.exits == 1) {
            bare_serial("Fenix86: AMD-V entered guest firmware, first exit ");
            bare_serial_hex(reason);
            bare_serial(" at ");
            bare_serial_hex(svm_guest_address());
            bare_serial("\n");
        }
        if (reason == SVM_EXIT_VINTR && window)
            continue;
        if (reason == SVM_EXIT_INTR) {
            ++live_svm.interrupts;
            break;
        }
        if (reason == SVM_EXIT_NPF) {
            ++live_svm.npf;
            if (svm_voodoo_access(pc) || svm_planar(pc) || (svm_flat_vga_store() && svm_vga_copy(pc)))
                continue;
            const uint64_t address = vmcb[VMCB_INFO2 / 8];
            const bool paged_vga = address >= 0xa0000 && address < 0xc0000 &&
                (vmcb[VMCB_INFO1 / 8] & (UINT64_C(3) << 32)) == (UINT64_C(1) << 32) &&
                svm_paged_ring0();
            if (paged_vga && svm_emulate_device(pc, SVM_VGA_BURST)) {
                ++live_svm.emulated;
                if (cpu_get_a20(pc->cpu) != live_svm.a20)
                    svm_map_live_ram(pc);
                continue;
            }
            if (svm_vga_byte_store(pc)) {
                ++live_svm.vga;
                continue;
            }
        }
        if (reason == SVM_EXIT_IO) {
            ++live_svm.io;
            const uint16_t port = (uint16_t)(vmcb[VMCB_INFO1 / 8] >> 16);
            const bool vga_port = port >= 0x3b0 && port <= 0x3df;
            live_svm.vga_ports += vga_port;
            const bool ide_port = (port >= 0x1f0 && port <= 0x1f7) ||
                (port >= 0x170 && port <= 0x177) || port == 0x3f6 || port == 0x376;
            live_svm.ide_ports += ide_port;
            const bool ide_burst = ide_port &&
                (!(vmcb[VMCB_CR0 / 8] & (1u << 31)) || svm_paged_ring0());
            if ((vga_port && svm_paged_ring0() && svm_emulate_device(pc, SVM_VGA_BURST)) ||
                (ide_burst && svm_emulate_device(pc, SVM_IDE_BURST))) {
                ++live_svm.emulated;
                if (cpu_get_a20(pc->cpu) != live_svm.a20)
                    svm_map_live_ram(pc);
                continue;
            }
        }
        /* The guest may have entered protected mode during this entry. Retry the
         * unretired INT with the intercept disabled so hardware performs
         * the IDT and privilege checks on the live guest state. */
        if (reason == EXIT_SWINT && !native_swint && svm_native_swint_mode())
            continue;

        const bool apm_io = reason == SVM_EXIT_IO && (uint16_t)(vmcb[VMCB_INFO1 / 8] >> 16) == 0x8900;
        if (apm_io) pc->apm_exit_ip = vmcb[(VMCB_CS + 8) / 8] + vmcb[VMCB_RIP / 8];
        bool scalar_io = reason == SVM_EXIT_IO && svm_scalar_io(bus);
        if (apm_io) pc->apm_exit_ip = 0;
        bool device = reason == SVM_EXIT_NPF || reason == EXIT_SWINT || reason == SVM_EXIT_IRET ||
            (reason == SVM_EXIT_IO && (vmcb[VMCB_INFO1 / 8] & SVM_IO_STRING));
        if (scalar_io || (device && svm_emulate_device(pc, SVM_DEVICE_STEP))) {
            live_svm.emulated += !scalar_io;
            if (cpu_get_a20(pc->cpu) != live_svm.a20)
                svm_map_live_ram(pc);
        } else if (reason == EXIT_CPUID) {
            svm_guest_cpuid(pc);
        } else if (reason == SVM_EXIT_MSR && svm_guest_msr()) {
            continue;
        } else if (reason == EXIT_INVD || reason == EXIT_WBINVD) {
            svm_advance(2);
        } else if (reason == SVM_EXIT_HLT) {
            svm_advance(1);
            live_svm.halted = true;
            break;
        } else {
            svm_stop_live();
            break;
        }
    }
    svm_deadline_finish(&live_svm.deadline);
    return true;
}
