/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_UPGRADE_HASH_H
#define FENIX86_UPGRADE_HASH_H
#include <stdint.h>

typedef struct {
    uint32_t words[8];
    uint64_t bytes; /* Both BIOS runtimes and their payloads share one digest. */
    uint8_t block[64];
} UpgradeHash;

void upgrade_hash_init(UpgradeHash *hash);
void upgrade_hash_add(UpgradeHash *hash, const uint8_t *data, unsigned length);
void upgrade_hash_finish(UpgradeHash *hash, uint8_t digest[32]);
#endif
