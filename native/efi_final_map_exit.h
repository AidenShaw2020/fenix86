/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_EFI_FINAL_MAP_EXIT_H
#define FENIX86_EFI_FINAL_MAP_EXIT_H

#include "efi.h"
#include "efi_final_map.h"

/* The boot loader may provide dedicated, already covered identity storage
   and its exact physical allocation, or a zero span for temporary storage.
   The callback performs the existing loader-only, firmware-call-free work. */
EFI_STATUS bare_efi_exit_with_memory_map(EFI_BOOT_SERVICES *, EFI_HANDLE, BareBoot *, void *,
                                         size_t capacity, BareSpan reservation,
                                         void (*before_exit)(void *), void *context,
                                         bool *exit_attempted);

#endif
