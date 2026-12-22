/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_ATA_H
#define FENIX86_ATA_H

#include "boot.h"
#include "upgrade-hash.h"

typedef struct {
    uint16_t io;
    uint16_t control;
    uint8_t device;
    uint8_t packet_words;
    uint64_t sectors;
    uint8_t identity[32];
    char model[41];
} BareAta;

bool bare_ata_open(BareAta *ata, unsigned slot);
bool bare_ata_next_native(BareAta *ata, unsigned *cursor);
bool bare_ata_open_primary_master(BareAta *ata);
bool bare_ata_read_run(const BareAta *ata, uint32_t lba, unsigned sectors, uint8_t *bytes);
bool bare_ata_read(const BareAta *ata, uint32_t lba, uint8_t *bytes);
bool bare_ata_write(const BareAta *ata, uint32_t lba, const uint8_t *bytes);
bool bare_ata_s3_save(const BareAta *ata, bool writable, uint8_t digest[32]);
bool bare_ata_s3_restore(BareAta *ata, const uint8_t digest[32]);
typedef bool (*BareAtapiPacket)(const void *context, const uint8_t command[16], uint8_t *data, unsigned length);
typedef bool (*BareAtapiReceive)(const void *context, const uint8_t command[16],
                                 uint8_t *data, unsigned length, unsigned *actual);
uint32_t bare_atapi_capacity(const void *context, BareAtapiPacket packet);
bool bare_atapi_media_event_unchanged(const void *context, BareAtapiReceive receive);
bool bare_atapi_s3_fingerprint(const void *context, BareAtapiReceive receive,
                              uint64_t expected_sectors, UpgradeHash *hash);
bool bare_atapi_read_sector(const void *context, BareAtapiPacket packet, uint32_t lba, uint8_t *bytes);
bool bare_atapi_open(BareAta *ata);
bool bare_atapi_s3_probe(BareAta *ata, uint64_t expected_sectors, uint8_t digest[32]);
bool bare_atapi_read(const BareAta *ata, uint32_t lba, uint8_t *bytes);

#endif
