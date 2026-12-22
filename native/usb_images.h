/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_USB_IMAGES_H
#define FENIX86_USB_IMAGES_H
#include <stdint.h>
#include <stdbool.h>
enum { IMAGE_A, IMAGE_B, IMAGE_IDE1, IMAGE_IDE2, IMAGE_IDE3, IMAGE_SLOTS };
bool bare_export_log(bool high, const uint8_t *marker, const char *text, char result[48]);
bool bare_image_iso(unsigned index);
bool bare_images_scan(bool high, bool floppy, const char *path);
unsigned bare_images_count(void);
const char *bare_image_name(unsigned index);
bool bare_image_folder(unsigned index);
uint32_t bare_image_open(unsigned slot, unsigned index);
bool bare_image_read(unsigned slot, uint32_t offset, void *data, unsigned size);
void bare_image_close(unsigned slot);
#endif
