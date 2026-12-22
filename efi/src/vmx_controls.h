/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_VMX_CONTROLS_H
#define FENIX86_VMX_CONTROLS_H

#include "vmx.h"

typedef struct {
    uint32_t pin, primary, secondary, exit, entry;
    bool interrupt_window;
} BareVmxControls;

static inline bool vmx_control_word(uint64_t caps, uint32_t required, uint32_t optional, uint32_t *value)
{
    const uint32_t must_set = (uint32_t)caps;
    const uint32_t may_set = (uint32_t)(caps >> 32);
    if ((must_set | required) & ~may_set)
        return false;
    *value = must_set | required | (may_set & optional);
    return true;
}

/* BASIC bit 55 selects true controls. Secondary controls have one MSR
 * in both layouts. The requested controls also apply to real-mode guests. */
static inline bool bare_vmx_controls(uint64_t basic, uint64_t (*read_caps)(uint32_t),
                                     BareVmxControls *result)
{
    const bool true_controls = (basic & (UINT64_C(1) << 55)) != 0;
    const uint32_t requested_primary = PROC_HLT_EXIT | PROC_USE_IO_BITMAPS |
                                       PROC_USE_MSR_BITMAPS | PROC_SECONDARY;
    const uint32_t requested_secondary = PROC2_EPT | PROC2_UNRESTRICTED_GUEST | PROC2_WBINVD_EXIT;
    const uint32_t requested_exit = (sizeof(uintptr_t) == 8 ? EXIT_HOST_64BIT : 0) |
                                    EXIT_SAVE_PAT | EXIT_LOAD_PAT |
                                    EXIT_SAVE_EFER | EXIT_LOAD_EFER;
    const uint64_t primary = read_caps(true_controls ? 0x48e : 0x482);
    BareVmxControls controls;
    if (!vmx_control_word(read_caps(true_controls ? 0x48d : 0x481),
                          PIN_EXT_INTR_EXIT | PIN_NMI_EXIT | PIN_PREEMPTION_TIMER,
                          0, &controls.pin) ||
        !vmx_control_word(primary,
                          requested_primary, 0, &controls.primary) ||
        !vmx_control_word(read_caps(0x48b), requested_secondary, PROC2_RDTSCP, &controls.secondary) ||
        !vmx_control_word(read_caps(true_controls ? 0x48f : 0x483),
                          requested_exit, EXIT_SAVE_PREEMPT, &controls.exit) ||
        !vmx_control_word(read_caps(true_controls ? 0x490 : 0x484),
                          ENTRY_LOAD_PAT | ENTRY_LOAD_EFER, 0, &controls.entry) ||
        (controls.entry & ENTRY_IA32E_GUEST) ||
        (sizeof(uintptr_t) == 4 && (controls.exit & EXIT_HOST_64BIT)))
        return false;
    /* The window must be switchable. A mandatory window would cause
     * an exit loop as soon as the guest enables interrupts. */
    if (controls.primary & PROC_INTR_WINDOW_EXIT)
        return false;
    controls.interrupt_window = ((primary >> 32) & PROC_INTR_WINDOW_EXIT) != 0;
    *result = controls;
    return true;
}

#endif
