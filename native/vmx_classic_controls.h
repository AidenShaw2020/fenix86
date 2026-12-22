/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_CLASSIC_CONTROLS_H
#define FENIX86_CLASSIC_CONTROLS_H
#include "../efi/src/vmx_controls.h"

/* Handle only the unprefixed 32-bit RDTSC in the normal execution state.
 * Let the interpreter deal with TSD, single-step, RF and interrupt shadows. */
static inline bool classic_clock_exit(uint32_t cr4, unsigned length, uint32_t blocking, uint32_t flags)
{
    return !(cr4 & 4u) && length == 2 && !blocking && !(flags & 0x10100u);
}

/* Do not read the secondary or EPT MSRs on first generation processors.
 * Never grant direct access to hardware I/O or MSRs. */
static inline bool bare_classic_controls(uint64_t basic, uint64_t (*caps)(uint32_t), BareVmxControls *out)
{
    bool t = (basic >> 55) & 1;
    BareVmxControls c = {0};
    uint32_t host = sizeof(uintptr_t) == 8 ? EXIT_HOST_64BIT : 0;
    uint32_t required = PROC_HLT_EXIT | PROC_UNCOND_IO_EXIT | PROC_MOV_DR_EXIT | PROC_CR3_LOAD_EXIT |
                        PROC_CR3_STORE_EXIT | PROC_RDTSC_EXIT | PROC_INVLPG_EXIT | PROC_RDPMC_EXIT |
                        PROC_MWAIT_EXIT | PROC_MONITOR_EXIT;
    if (!vmx_control_word(caps(t ? 0x48d : 0x481), PIN_EXT_INTR_EXIT | PIN_NMI_EXIT, 0, &c.pin) ||
        !vmx_control_word(caps(t ? 0x48e : 0x482), required, 0, &c.primary) ||
        !vmx_control_word(caps(t ? 0x48f : 0x483), host, 0, &c.exit) ||
        !vmx_control_word(caps(t ? 0x490 : 0x484), 0, 0, &c.entry) ||
        (c.primary & (PROC_USE_IO_BITMAPS | PROC_USE_MSR_BITMAPS | PROC_SECONDARY | PROC_INTR_WINDOW_EXIT |
                      PROC_NMI_WINDOW_EXIT)) ||
        (c.entry & ENTRY_IA32E_GUEST) || (c.exit & EXIT_HOST_64BIT) != host)
        return false;
    /* Leave EPT-capable machines to the regular backend. */
    if (caps(t ? 0x48e : 0x482) & ((uint64_t)PROC_SECONDARY << 32)) {
        uint64_t secondary = caps(0x48b);
        if ((secondary >> 32) & PROC2_EPT)
            return false;
        if (!(uint32_t)secondary && ((secondary >> 32) & PROC2_WBINVD_EXIT)) {
            c.primary |= PROC_SECONDARY;
            c.secondary = PROC2_WBINVD_EXIT;
        }
    }
    if (c.exit & EXIT_ACK_INTR)
        return false;
    *out = c;
    return true;
}
#endif
