#ifndef WYSE_ACPI_H
#define WYSE_ACPI_H
#include <stdbool.h>
#include <stdint.h>
#include "pc.h"
void acpi_reset(PC *pc);
#ifdef FENIX86_LAPTOP_ACPI
/* Select the guest ACPI tables before the guest BIOS reads fw_cfg. */
void acpi_select_laptop_profile(bool enabled);
/* Before the first guest instruction, an initially present lid is already
 * discoverable via _STA. A later addition or change still generates its GPE. */
bool acpi_guest_controls_power(void);
void acpi_power_button(void);
void acpi_set_lid_state(PC *pc, bool open, bool before_guest_start);
void acpi_set_power(PC *pc, const AcpiPower *power);
#endif
void acpi_step(void);
uint32_t acpi_timer_delay_us(void);
bool acpi_io_read(uint16_t port,unsigned size,uint32_t *value);
bool acpi_io_write(uint16_t port,unsigned size,uint32_t value);
void acpi_report(void);
#endif
