/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host ACPI, bootstrap CPU only. The guest PIC is a separate device.
 * The IRQ stub only sets a byte. Dispatch on the main thread with IF clear,
 * outside AML, EC transactions, audio callbacks and the guest interpreter. */
#include "events.h"
#include "acpi_platform.h"
#include "x86.h"
#include <uacpi/acpi.h>
#include <uacpi/namespace.h>
#include <uacpi/notify.h>
#include <uacpi/tables.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

enum { SCI_VECTOR = 0x59, BUTTON = 1u << 8 };
extern void bare_sci_irq(void);
extern void bare_sci_spurious(void);
volatile uint8_t bare_sci_pending;
static uint8_t changes;
static bool active, ec_only;
#ifdef FENIX86_CLASSIC_VMX
extern bool bare_vmx_classic_active(void);
static bool classic_irq;
#endif
static DebugEvents counters;
unsigned bare_last_query;

void bare_events_snapshot(DebugEvents *out)
{
    *out = counters;
    out->active = active;
    out->ec_code = bare_last_query;
}
static uint16_t status_port, control_port, gpe_port;
static unsigned width;
/* FADT GPE0 contains equal status and enable halves. Keep GPE numbers
 * absolute for AML and use a byte-local mask even for banks above GPE31. */
static uint8_t ec_mask[ACPI_GPE_BYTES], edge_mask[ACPI_GPE_BYTES], enabled[ACPI_GPE_BYTES];
static unsigned bursts;
static uint64_t window;

static uacpi_status notify(uacpi_handle context, uacpi_namespace_node *node, uacpi_u64 value)
{
    (void)node;
    ++counters.notifications;
    /* Do not reenter AML from a Notify callback. Coalesce duplicate events. */
    if (value == 0x80 || value == 0x81 || value <= 1) {
        const uint8_t event = (uint8_t)(uintptr_t)context;
        changes |= event;
        /* Battery 0x80 only changes status. Information or bus changes
         * invalidate the pack metadata even if a status event follows. */
        if (event == EVENT_BATTERY && value != 0x80)
            changes |= EVENT_BATTERY_INFO;
    }
    return UACPI_STATUS_OK;
}

/* Discover devices once in the fixed host namespace. Keep empty battery
 * bays subscribed so inserting a pack does not require a periodic scan. */
typedef struct {
    const char *ids[2];
    unsigned change;
    uacpi_namespace_node *nodes[EVENT_DEVICE_LIMIT];
    unsigned count;
} Devices;

static Devices sources[] = {
    {.ids = {"PNP0C0D", NULL}, .change = EVENT_LID},
    {.ids = {"ACPI0003", NULL}, .change = EVENT_AC},
    {.ids = {"PNP0C0A", NULL}, .change = EVENT_BATTERY},
    {.ids = {"PNP0C0C", NULL}, .change = EVENT_BUTTON},
};

static uacpi_iteration_decision subscribe(void *context, uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)depth;
    (void)context;
    for (unsigned i = 0; i < sizeof(sources) / sizeof(sources[0]); ++i) {
        Devices *d = &sources[i];
        if (!uacpi_device_matches_pnp_id(node, d->ids))
            continue;
        if (d->count < EVENT_DEVICE_LIMIT)
            d->nodes[d->count] = node;
        ++d->count;
        if (uacpi_install_notify_handler(node, notify, (void *)(uintptr_t)d->change) != UACPI_STATUS_OK)
            bare_serial("Fenix86: ACPI Notify subscription failed\n");
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

bool bare_events_discover(void)
{
    return uacpi_namespace_for_each_child(uacpi_namespace_root(), subscribe, NULL,
               UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY, NULL) == UACPI_STATUS_OK;
}

uacpi_namespace_node *bare_event_node(unsigned change, unsigned index)
{
    for (unsigned i = 0; i < sizeof(sources) / sizeof(sources[0]); ++i) {
        const Devices *d = &sources[i];
        if (d->change == change && index < d->count && index < EVENT_DEVICE_LIMIT)
            return d->nodes[index];
    }
    return NULL;
}

bool bare_event_overflow(unsigned change)
{
    for (unsigned i = 0; i < sizeof(sources) / sizeof(sources[0]); ++i)
        if (sources[i].change == change)
            return sources[i].count > EVENT_DEVICE_LIMIT;
    return false;
}

static void method(char path[11], bool edge, unsigned n)
{
    static const char digits[] = "0123456789ABCDEF";
    path[7] = edge ? 'E' : 'L';
    path[8] = digits[n >> 4];
    path[9] = digits[n & 15];
}

static bool io_matches(struct acpi_gas gas, uint32_t port, unsigned bytes)
{
    return port >= 0x400 && port <= 65536u - bytes && !(port & 1) &&
           (!gas.address || (gas.address_space_id == UACPI_ADDRESS_SPACE_SYSTEM_IO &&
                             !gas.register_bit_offset && gas.address == port));
}

/* Some UEFI handoffs leave a free-running performance counter with an
 * invalid fixed vector. Keep counting, but mask delivery with a valid vector.
 * Never claim a usable timer, an in-flight interrupt or a deadline timer. */
static bool sci_timer_ready(volatile uint32_t *apic, bool handoff)
{
    const uint32_t timer = apic[0x320/4];
    if (timer & 0x10000)
        return true;
    if (!handoff || timer != 0x20005 || apic[0x380/4] != UINT32_MAX ||
        !(apic[0x370/4] & 0x10000))
        return false;
    for (unsigned i = 0; i < 8; ++i)
        if (apic[0x200/4 + 4*i] || apic[0x100/4 + 4*i])
            return false;
    apic[0x320/4] = 0x30000 | 0xfe;
    return apic[0x320/4] == (0x30000 | 0xfe);
}

static bool legacy_route(void)
{
    /* Only use PC/AT virtual wire mode. Do not steal a live APIC timer,
     * a hypervisor interrupt window, or an IOAPIC-owned SCI. */
    uint32_t cpu[4];
    cpuid(1, 0, cpu);
    if ((cpu[3] & 0x220) != 0x220 ||
        (rdmsr(0x1b) & ~UINT64_C(0x3ff)) != UINT64_C(0xfee00800))
        return false;
    volatile uint32_t *apic = (void *)(uintptr_t)0xfee00000u;
    unsigned priority = 0;
#ifdef FENIX86_CLASSIC_VMX
    /* The classic VMX deadline probe reserves priority E and masks
     * the 8259s. LINT0 uses ExtINT, not fixed-vector APIC delivery.
     * Keep TPR intact and require the timer to be disarmed. */
    if (classic_irq) {
        if (apic[0x320/4] != 0x100f1 || apic[0x380/4] ||
            in8(0x21) != 0xff || in8(0xa1) != 0xff)
            return false;
        priority = 0xe0;
    }
#endif
    return (apic[0xf0/4] & 0x100) && (apic[0x80/4] & 0xff) == priority &&
           (apic[0x350/4] & 0x10700) == 0x700 &&
           in8(0x4d1) != 0xff;
}

static void route_sci(void)
{
    /* Rebase the legacy PIC away from CPU exceptions. The BSP otherwise
     * runs with interrupts disabled. Allow only the slave cascade and IRQ9. */
    bare_set_interrupt_gate(SCI_VECTOR, bare_sci_irq);
    bare_set_interrupt_gate(0x57, bare_sci_spurious);
    bare_set_interrupt_gate(0x5f, bare_sci_spurious);
    out8(0x21, 0xff); out8(0xa1, 0xff);
    out8(0x20, 0x11); out8(0xa0, 0x11);
    out8(0x21, 0x50); out8(0xa1, 0x58);
    out8(0x21, 4); out8(0xa1, 2);
    out8(0x21, 1); out8(0xa1, 1);
    out8(0x4d1, in8(0x4d1) | 2);
    bare_sci_pending = 0;
    out8(0xa1, 0xfd); out8(0x21, 0xfb);
}

static bool select_ec_source(void)
{
    /* The EC namespace resolver has already excluded duplicate and
     * out-of-bank _GPE resources. Require one unambiguous source. */
    unsigned selected = width;
    for (unsigned i = 0; i < width; ++i) {
        const unsigned bits = ec_mask[i];
        if (!bits)
            continue;
        if (selected != width || (bits & (bits - 1)))
            return false;
        selected = i;
    }
    if (selected == width)
        return false;
    for (unsigned i = 0; i < width; ++i)
        enabled[i] = ec_mask[i];
    return true;
}

static void enable_bank(bool on)
{
    for (unsigned i = 0; i < width; ++i)
        out8(gpe_port + width + i, on ? enabled[i] : 0);
}

/* PM1 sleep control also works on desktops and hardware-accelerated
 * guests where the runtime does not own the host SCI or GPE banks. */
static bool switch_mode(struct acpi_fadt *f, uint16_t port, bool enable)
{
    uint16_t pm = in16(port);
    if (pm == UINT16_MAX || (pm & (1u << 13))) return false;
    if (!!(pm & 1) == enable) return true;
    const uint8_t command = enable ? f->acpi_enable : f->acpi_disable;
    if (!f->smi_cmd || f->smi_cmd > UINT16_MAX || !command) return false;
    out8(f->smi_cmd, command);
    uint64_t start = bare_time_us();
    do {
        pm = in16(port);
        if (pm != UINT16_MAX && !!(pm & 1) == enable) return true;
        cpu_pause();
    } while (bare_time_us() - start < 1000000);
    return false;
}

bool bare_events_off_mode(uint16_t port, bool enable)
{
    struct acpi_fadt *f;
    if (uacpi_table_fadt(&f) != UACPI_STATUS_OK || f->pm1a_cnt_blk != port ||
        f->pm1_cnt_len != 2 || !io_matches(f->x_pm1a_cnt_blk, port, 2) ||
        !f->acpi_disable || active)
        return false;
    return switch_mode(f, port, enable);
}

static bool unused_gpe1(const struct acpi_fadt *f)
{
    /* Like ACPICA acpi_ev_gpe_initialize, size the bank from GPE1_BLK_LEN.
     * A stale extended GAS (even with a register width) contributes no
     * registers when this byte count is zero. Never touch that address. */
    if (f->gpe1_blk_len || f->gpe1_blk)
        return false;
    if (!f->x_gpe1_blk.address)
        return true;
    /* Accept only a duplicate of the GPE0 enable half, not an
     * unrelated I/O range. The full GPE0 block is checked separately. */
    unsigned width = f->gpe0_blk_len / 2;
    return width && !(f->gpe0_blk_len & 1) &&
           f->x_gpe1_blk.address_space_id == UACPI_ADDRESS_SPACE_SYSTEM_IO &&
           !f->x_gpe1_blk.register_bit_offset &&
           f->x_gpe1_blk.register_bit_width == width * 8 &&
           f->x_gpe1_blk.address == (uint64_t)f->gpe0_blk + width;
}

static bool supported_route(struct acpi_fadt *f)
{
    if (f->sci_int != 9 ||
        (f->flags & ACPI_HW_REDUCED_ACPI) || !legacy_route() ||
        f->pm1b_evt_blk || f->pm1b_cnt_blk || f->x_pm1b_evt_blk.address ||
        f->x_pm1b_cnt_blk.address || !unused_gpe1(f) ||
        f->pm1_evt_len != 4 || f->pm1_cnt_len != 2 || !f->gpe0_blk_len ||
        f->gpe0_blk_len > 2 * ACPI_GPE_BYTES || (f->gpe0_blk_len & 1) ||
        !io_matches(f->x_pm1a_evt_blk, f->pm1a_evt_blk, 4) ||
        !io_matches(f->x_pm1a_cnt_blk, f->pm1a_cnt_blk, 2) ||
        !io_matches(f->x_gpe0_blk, f->gpe0_blk, f->gpe0_blk_len))
        return false;
    return true;
}

/* CBX3 needs ACPI mode before the EC _REG handler initializes events.
 * Do not change IRQ routing here or adopt a pre-existing SCI. */
static bool early_mode;
void bare_events_prepare_ec(void)
{
    struct acpi_fadt *f;
    if (active || early_mode || !bare_laptop_early_ec_mode() ||
        uacpi_table_fadt(&f) != UACPI_STATUS_OK || !supported_route(f) ||
        !f->acpi_disable || f->pm1a_evt_blk != 0x1800 || f->pm1a_cnt_blk != 0x1804 ||
        f->gpe0_blk != 0x1880 || f->gpe0_blk_len != 32 ||
        (in16(f->pm1a_cnt_blk) & 1) || (in16(f->pm1a_evt_blk + 2) & ~BUTTON))
        return;
    early_mode = switch_mode(f, f->pm1a_cnt_blk, true);
}

void bare_events_cancel_ec(void)
{
    if (!early_mode)
        return;
    if (!bare_events_off_mode(0x1804, false))
        bare_serial("Fenix86: cannot restore firmware ACPI mode\n");
    early_mode = false;
}

static bool setup_route(bool uefi_handoff)
{
    struct acpi_fadt *f;
    if (uacpi_table_fadt(&f) != UACPI_STATUS_OK || !supported_route(f))
        return false;
    status_port = f->pm1a_evt_blk;
    control_port = f->pm1a_cnt_blk;
    gpe_port = f->gpe0_blk;
    width = f->gpe0_blk_len / 2;
    if (in16(control_port) == UINT16_MAX || (in16(status_port + 2) & ~BUTTON))
        return false;
    bare_laptop_ec_events(ec_mask, width);
    /* A fresh firmware handoff may leave legacy wake enables set.
     * Only own the verified EC source in this case. Never take over
     * an existing SCI, or clear unrelated status bits. */
    if (ec_only) {
        bool layout = width == 16 && gpe_port == 0x1880 &&
                      status_port == 0x1800 && control_port == 0x1804;
#ifdef FENIX86_CLASSIC_VMX
        if (classic_irq)
            layout = width == 4 && status_port <= 0xffd8 && !(status_port & 0x3f) &&
                     control_port == status_port + 4 && gpe_port == status_port + 0x28 &&
                     f->acpi_enable && f->acpi_disable;
#endif
        if (!layout || ((in16(control_port) & 1) && !early_mode) || !select_ec_source())
            return false;
    }
    if (!sci_timer_ready((volatile uint32_t *)(uintptr_t)0xfee00000u, ec_only && uefi_handoff))
        return false;
    bool any = ec_only;
    for (unsigned i = 0; !ec_only && i < width; ++i) {
        uint8_t level = 0, edge = 0;
        for (unsigned j = 0; j < 8; ++j) {
            char path[] = "\\_GPE._L00";
            uacpi_namespace_node *node;
            uint8_t bit = 1u << j;
            if (ec_mask[i] & bit)
                continue;
            method(path, false, i * 8 + j);
            if (uacpi_namespace_node_find(uacpi_namespace_root(), path, &node) == UACPI_STATUS_OK)
                level |= bit;
            method(path, true, i * 8 + j);
            if (uacpi_namespace_node_find(uacpi_namespace_root(), path, &node) == UACPI_STATUS_OK)
                edge |= bit;
        }
        edge_mask[i] = edge;
        enabled[i] = (edge ^ level) | ec_mask[i];
        if (in8(gpe_port + width + i) & ~enabled[i])
            return false;
        any |= enabled[i] != 0;
    }
    if (!any || !switch_mode(f, control_port, true))
        return false;
    route_sci();
    if (!(f->flags & ACPI_PWR_BUTTON))
        out16(status_port + 2, in16(status_port + 2) | BUTTON);
    enable_bank(true);
    return true;
}

void bare_events_start(bool hardware_guest, bool vmx_irq_ready, bool uefi_handoff)
{
#ifdef FENIX86_CLASSIC_VMX
    /* The pre-EPT backend is published only after a real external
     * interrupt exit without acknowledgement and a successful deadline. */
    classic_irq = hardware_guest && !uefi_handoff && bare_vmx_classic_active();
    vmx_irq_ready |= classic_irq;
#endif
    ec_only = hardware_guest && vmx_irq_ready;
    active = (!hardware_guest || ec_only) && setup_route(uefi_handoff);
    if (active)
        early_mode = false;
    else
        bare_events_cancel_ec();
    bare_serial(active ? "Fenix86: ACPI SCI events armed\n" :
                         "Fenix86: no supported host SCI route, initial power snapshot only\n");
}

void bare_events_resume(void)
{
    if (active)
        active = setup_route(false);
    changes |= EVENT_LID | EVENT_POWER | EVENT_BATTERY_INFO;
}

void bare_events_prepare_off(void)
{
    if (!active)
        return;
    /* This route owns one PM1a bank and GPE0. Stop runtime events after
     * _PTS so a pending EC notification cannot immediately wake the host. */
    enable_bank(false);
    out16(status_port, (1u << 15) | BUTTON);
    for (unsigned i = 0; i < width; ++i)
        out8(gpe_port + i, in8(gpe_port + i) & (ec_only ? enabled[i] : 0xff));
}

void bare_events_cancel_off(void)
{
    if (!active) return;
    enable_bank(true);
    changes |= EVENT_LID | EVENT_POWER | EVENT_BATTERY_INFO;
}

static void dispatch(void)
{
    if (in16(status_port) & in16(status_port + 2) & BUTTON) {
        out16(status_port, BUTTON);
        changes |= EVENT_BUTTON;
    }
    uint8_t pending[ACPI_GPE_BYTES];
    for (unsigned i = 0; i < width; ++i) {
        pending[i] = in8(gpe_port + i) & enabled[i];
        if (pending[i])
            out8(gpe_port + width + i, enabled[i] & ~pending[i]);
    }
    for (unsigned n = 0; n < width * 8; ++n) {
        unsigned i = n / 8;
        uint8_t mask = 1u << (n % 8);
        if (!(pending[i] & mask))
            continue;
        ++counters.gpes;
        counters.last_gpe = n;
        uint16_t port = gpe_port + i;
        bool edge = ((edge_mask[i] | ec_mask[i]) & mask) != 0;
        if (edge)
            out8(port, mask);
        bool ok;
        if (ec_mask[i] & mask) {
            ok = bare_laptop_ec_dispatch(n);
        } else {
            char path[] = "\\_GPE._L00";
            method(path, edge, n);
            ok = uacpi_eval(NULL, path, NULL, NULL) == UACPI_STATUS_OK;
        }
        if (!edge)
            out8(port, mask);
        if (!ok) {
            enabled[i] &= ~mask;
            bare_serial("Fenix86: failed host GPE masked\n");
        }
    }
    enable_bank(true);
}

unsigned bare_events_take(void)
{
    if (active) {
        /* No I/O in the idle path. An in-service level stays blocked until
         * its source is handled and the two cascaded PICs receive EOIs. */
        __asm__ volatile ("sti; nop; cli" ::: "memory");
        if (bare_sci_pending) {
            uint8_t irq = bare_sci_pending;
            bare_sci_pending = 0;
            uint64_t now = bare_time_us();
            if (now - window >= 1000000) {
                window = now;
                bursts = 0;
            }
            if (++bursts > 128) {
                out8(0xa1, 0xff);
                active = false;
                bare_serial("Fenix86: host SCI storm, IRQ masked\n");
            } else if (irq == 1) {
                ++counters.interrupts;
                dispatch();
            }
            if (irq == 1)
                out8(0xa0, 0x61);
            out8(0x20, 0x62);
        }
    }
    unsigned events = changes;
    if (events) counters.changes = events;
    changes = 0;
    return events;
}
