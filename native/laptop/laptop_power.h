/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_LAPTOP_POWER_H
#define FENIX86_LAPTOP_POWER_H

#include <stdbool.h>
#include <stdint.h>

enum { BARE_LAPTOP_MAX_BATTERIES = 8, BARE_BATTERY_UNKNOWN_PERCENT = UINT8_MAX };

typedef enum {
    BARE_AC_UNKNOWN,
    BARE_AC_OFFLINE,
    BARE_AC_ONLINE,
} BareAcPower;

typedef enum {
    BARE_LID_UNKNOWN,
    BARE_LID_CLOSED,
    BARE_LID_OPEN,
} BareLid;

typedef struct {
    uint8_t percent;
    bool charging;
    bool discharging;
    bool critical;
    bool state_known;
} BareBattery;

typedef struct {
    BareAcPower ac;
    BareLid lid;
    unsigned battery_count;
    bool battery_list_incomplete;
    BareBattery battery[BARE_LAPTOP_MAX_BATTERIES];
} BareLaptopPower;

#ifdef FENIX86_LAPTOP_ACPI
enum {
    BARE_BATTERY_INFO_UNIT = 0,
    BARE_BATTERY_INFO_FULL = 2,
    BARE_BATTERY_INFO_COUNT = 9,
};
struct uacpi_namespace_node;
/* Power unit and the following eight numeric _BIF fields, or UINT32_MAX. */
void bare_laptop_battery_static(struct uacpi_namespace_node *node, uint32_t info[BARE_BATTERY_INFO_COUNT]);

/* Copy the last event-driven snapshot. Only the BSP service runs AML. */
void bare_laptop_power_read(BareLaptopPower *power);
BareLid bare_laptop_lid_read(void);
BareAcPower bare_laptop_ac_read(void);
#endif

#endif
