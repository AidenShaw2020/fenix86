/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_HOST_EVENTS_H
#define FENIX86_HOST_EVENTS_H
#include <stdbool.h>
#include "../setup/debug-report.h"
void bare_events_snapshot(DebugEvents *out);
enum { EVENT_LID = 1, EVENT_AC = 2, EVENT_BUTTON = 4, EVENT_BATTERY = 8,
       EVENT_BATTERY_INFO = 16, EVENT_POWER = EVENT_AC | EVENT_BATTERY, EVENT_DEVICE_LIMIT = 8 };
struct uacpi_namespace_node;
bool bare_events_discover(void);
struct uacpi_namespace_node *bare_event_node(unsigned change, unsigned index);
bool bare_event_overflow(unsigned change);
void bare_events_prepare_ec(void);
void bare_events_cancel_ec(void);
void bare_events_start(bool hardware_guest, bool vmx_irq_ready, bool uefi_handoff);
void bare_events_resume(void);
bool bare_events_off_mode(uint16_t port, bool enable);
void bare_events_prepare_off(void);
void bare_events_cancel_off(void);
unsigned bare_events_take(void);
#endif
