/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_ACPI_POWER_H
#define FENIX86_ACPI_POWER_H

#include <stdint.h>

enum { ACPI_BATTERY_COUNT = 8 };

enum {
    ACPI_BAT_STATUS,
    ACPI_BAT_DESIGN,
    ACPI_BAT_FULL,
    ACPI_BAT_TECH,
    ACPI_BAT_DESIGN_VOLTAGE,
    ACPI_BAT_WARNING,
    ACPI_BAT_LOW,
    ACPI_BAT_GRANULARITY1,
    ACPI_BAT_GRANULARITY2,
    ACPI_BAT_STATE,
    ACPI_BAT_RATE,
    ACPI_BAT_REMAINING,
    ACPI_BAT_VOLTAGE,
    ACPI_BAT_FIELDS,
};

typedef enum {
    ACPI_ADAPTER_UNKNOWN,
    ACPI_ADAPTER_OFFLINE,
    ACPI_ADAPTER_ONLINE,
} AcpiAdapter;

typedef struct {
    uint32_t value[ACPI_BAT_FIELDS];
} AcpiBattery;

typedef struct {
    AcpiBattery battery[ACPI_BATTERY_COUNT];
    AcpiAdapter adapter;
} AcpiPower;

#endif
