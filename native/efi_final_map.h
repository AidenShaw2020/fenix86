/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_EFI_FINAL_MAP_H
#define FENIX86_EFI_FINAL_MAP_H

#include "boot.h"

typedef struct {
    const void *descriptors;
    size_t bytes, stride;
    uint32_t version;
    BareSpan reservation;
} BareEfiFinalMap;

/* Accessor is available to both runtime images. Only a successful UEFI
   handoff may supply a view. Keep the reservation until firmware ownership
   consumers are done; it is not part of BareBoot.memory. */
bool bare_efi_final_map(const BareBoot *, BareEfiFinalMap *);

#endif
