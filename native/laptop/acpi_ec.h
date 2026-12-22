/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_ACPI_EC_H
#define FENIX86_ACPI_EC_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint8_t (*read)(void *context, uintptr_t address);
    void (*write)(void *context, uintptr_t address, uint8_t value);
    uint64_t (*time_us)(void *context);
    void *context;
    uintptr_t status_command, data;
    bool interrupted;
} BareAcpiEc;

/* The caller serializes EC accesses and acquires the firmware global lock
 * when required by the device. Register addresses come from ACPI resources. */
bool bare_ec_query(BareAcpiEc *ec, uint8_t *code);
bool bare_ec_read(BareAcpiEc *ec, uint8_t address, uint8_t *value);
bool bare_ec_write(BareAcpiEc *ec, uint8_t address, uint8_t value);

#endif
