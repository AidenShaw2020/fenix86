/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_EMMC_H
#define FENIX86_EMMC_H
#include "boot.h"

/* Firmware leaves the eMMC selected. The native driver reads only the
 * user area. Only an explicit persistent profile enables verified writes. */
uintptr_t bare_emmc_controller(void);
uint64_t bare_emmc_open(uintptr_t mapped, bool persistent);
bool bare_emmc_read(uint32_t lba, unsigned count, uint8_t *data);
bool bare_emmc_write(uint32_t lba, const uint8_t *data);
const char *bare_emmc_error(void);
#endif
