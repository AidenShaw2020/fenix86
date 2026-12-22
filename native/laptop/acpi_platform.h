/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_ACPI_PLATFORM_H
#define FENIX86_ACPI_PLATFORM_H

#include "../boot.h"
#include <uacpi/status.h>

/* Load the host AML namespace on the bootstrap CPU before installing handlers. */
bool bare_laptop_early_ec_mode(void);
bool bare_laptop_acpi_load(const BareBoot *boot);
bool bare_laptop_has_maio_lid(void);
bool bare_laptop_s3_blocked(void);
void bare_laptop_lid_sample(bool start);
void bare_laptop_power_sample(bool start);
void bare_s5_pci_begin(void);
void bare_s5_pci_end(void);
void bare_s5_pci_cancel(void);
enum { ACPI_GPE_BYTES = 16 };
void bare_laptop_ec_events(uint8_t *mask, unsigned width);
bool bare_laptop_ec_dispatch(unsigned gpe);
unsigned bare_laptop_acpi_register_ec(const BareBoot *boot);

/* Dim the firmware-described internal LCD and restore its previous brightness. */
bool bare_laptop_acpi_lid_backlight(bool closed);

void bare_laptop_acpi_prepare_global_lock(const BareBoot *boot);
bool bare_laptop_acpi_has_global_lock(void);
uacpi_status bare_laptop_acpi_lock_ec(void);
void bare_laptop_acpi_unlock_ec(void);

#endif
