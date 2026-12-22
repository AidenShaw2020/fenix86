/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_VMX_SESSION_H
#define FENIX86_VMX_SESSION_H

#include "vmx_controls.h"

/* There is one native VMCS on the bootstrap processor. Call from the BSP
 * before starting a guest, and close on that same processor. */
const char *bare_vmx_open(BareVmxControls *controls);
const char *bare_vmx_close(void);

#endif
