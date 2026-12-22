/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_VMX_GUEST_H
#define FENIX86_VMX_GUEST_H

#include "pc.h"

bool bare_vmx_start(PC *pc);
#ifdef FENIX86_CLASSIC_VMX
bool bare_vmx_classic_active(void);
#endif
bool bare_vmx_host_irq_ready(void);
bool bare_vmx_s3_ready(PC *pc);
bool bare_vmx_s3_park(PC *pc);
bool bare_vmx_s3_restore(PC *pc);
bool bare_vmx_step(PC *pc);
bool bare_vmx_reset_pc(PC *pc);

#endif
