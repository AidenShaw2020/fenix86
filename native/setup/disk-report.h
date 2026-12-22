/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_DISK_REPORT_H
#define FENIX86_DISK_REPORT_H
#include <stdint.h>
/* Reserved conventional memory of the bundled diagnostics floppy only. */
enum { REPORT_ADDR = 0x50000, REPORT_REQUEST = 0x4449534b, REPORT_READY = 0x52454144,
       REPORT_FLOPPY = 0x46444431, REPORT_CD = 0x43445231, DISK_RESULTS = 128 };
typedef struct {
    char drive[17], reason[52];
    uint32_t mib, sector, reads, installed;
} DiskResult;
typedef struct {
    uint32_t state, count, failed, installed;
    DiskResult results[DISK_RESULTS];
} DiskReport;
_Static_assert(sizeof(DiskReport) <= 0x4000, "diagnostic report too big");
#endif
