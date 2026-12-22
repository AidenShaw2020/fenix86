/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_MEDIA_H
#define FENIX86_MEDIA_H

#include "boot.h"

enum { BARE_MEDIA_PRIMARY, BARE_MEDIA_SECONDARY, BARE_MEDIA_OPTICAL, BARE_MEDIA_USB_FLOPPY, BARE_MEDIA_FDC_FLOPPY, BARE_MEDIA_IMAGE_FDD,
       BARE_MEDIA_IMAGE_FDD_B, BARE_MEDIA_IMAGE_IDE1, BARE_MEDIA_IMAGE_IDE2, BARE_MEDIA_IMAGE_IDE3,
       BARE_MEDIA_COUNT };

bool bare_local_config_read(unsigned slot, uint8_t *data);
bool bare_local_config_write(unsigned slot, const uint8_t *data);
const char *bare_media_error(void);
const char *bare_media_drive(bool floppy, bool usb);
const char *bare_media_image(unsigned drive, unsigned index);
void bare_media_release_image(unsigned drive);
bool bare_media_init(const BareBoot *boot);
bool bare_s3_pata_disks_suspend(void);
bool bare_s3_pata_disks_resume(void);
void bare_s3_pata_optical_suspend(void);
void bare_s3_pata_optical_resume(void);
const char *bare_media_name(unsigned slot);
bool bare_media_floppy(void);
const char *bare_media_floppy_name(void);

#endif
