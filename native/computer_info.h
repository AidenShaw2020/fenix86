/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_COMPUTER_INFO_H
#define FENIX86_COMPUTER_INFO_H
#include "boot.h"
#include "setup/info-report.h"
void bare_board_ssp_mapped(void);
bool bare_board_ssp_ready(void);
void bare_info_capture(const BareBoot *, uintptr_t, uintptr_t, unsigned);
void bare_info_report(const BareBoot *, const char *, InfoReport *, const DiskResult *, const char (*)[41], unsigned);
#endif
