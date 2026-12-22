/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_INFO_REPORT_H
#define FENIX86_INFO_REPORT_H
#include "disk-report.h"

/* The setup guest brackets only its Voodoo triangle, excluding the
 * separately drawn CPU wireframe and any earlier GPU qualification. */
enum { REPORT_DRAW_BEGIN = 0x44525731, REPORT_DRAW_END = 0x44525732, REPORT_WIN3D = 0x44525733, REPORT_CPU_ENGINE = 0x44525734 };
enum { DRAW_UNKNOWN, DRAW_SW, DRAW_HW, DRAW_MIXED, DRAW_VIRTUAL, DRAW_ERROR, DRAW_ABSENT };
/* The preview is sampled from the rendered RGB565 target, not redrawn
 * from the command. Frame selects only a bounded horizontal translation. */
enum { DRAW_COLS = 48, DRAW_ROWS = 36 };
typedef struct {
    uint32_t state, count, frame;
    uint8_t sample[DRAW_ROWS][DRAW_COLS];
} DrawReport;
_Static_assert(sizeof(DrawReport) <= sizeof(DiskReport), "preview fits mailbox");
enum { REPORT_INFO = 0x494e464f, INFO_LINES = 156 };
typedef struct { char key[17], value[51]; } InfoLine;
typedef struct { uint32_t state, count; InfoLine line[INFO_LINES]; } InfoReport;
_Static_assert(sizeof(InfoReport) <= sizeof(DiskReport), "shared diagnostic mailbox");
#endif
