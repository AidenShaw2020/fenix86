/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BARE_FTP_VOLUMES_H
#define BARE_FTP_VOLUMES_H
#include <stdbool.h>
#include <stdint.h>
enum { FTP_PORTS = 8 };
void bare_ftp_scan(bool high);
void bare_ahci_ftp_scan(void);
void bare_nvme_ftp_scan(bool high);
uint64_t bare_ahci_ftp_size(unsigned i, unsigned *bytes);
uint64_t bare_nvme_ftp_size(unsigned i, unsigned *bytes);
bool bare_ahci_ftp_io(unsigned i, uint32_t lba, uint8_t *sector, bool write);
bool bare_nvme_ftp_io(unsigned i, uint32_t lba, uint8_t *sector, bool write);
unsigned bare_ftp_sector_size(unsigned drive);
bool bare_ftp_writable(unsigned drive);
bool bare_ftp_io(unsigned drive, uint32_t lba, unsigned n, uint8_t *data, bool write);
#endif
