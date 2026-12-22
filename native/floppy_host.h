/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_FLOPPY_HOST_H
#define FENIX86_FLOPPY_HOST_H

#include "boot.h"

unsigned bare_fdc_open(void);
bool bare_fdc_ready(void);
bool bare_fdc_read(unsigned lba, unsigned count, uint8_t *output);
typedef enum {
    BARE_FDC_WRITE_OK,
    BARE_FDC_WRITE_PROTECTED,
    BARE_FDC_WRITE_ERROR,
} BareFdcWrite;

BareFdcWrite bare_fdc_write(unsigned lba, const uint8_t input[512]);
void bare_fdc_poll(void);
void bare_fdc_close(void);
void bare_fdc_s3_suspend(void);
void bare_fdc_s3_cancel(void);
void bare_fdc_s3_resume(void);

#endif
