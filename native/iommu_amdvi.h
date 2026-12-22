/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_IOMMU_AMDVI_H
#define FENIX86_IOMMU_AMDVI_H

#include <stdbool.h>
#include <stdint.h>
#include "boot.h"
#include "render_universal.h"

typedef enum {
    BARE_AMDVI_MODE_NONE = 0,       /* No dedicated unclaimed AMD-Vi IVHD (or shared IVHD with IommuEn=0 left untouched) */
    BARE_AMDVI_MODE_OWNED,          /* Fenix86 owns a dedicated single-endpoint GPU IVHD (IommuEn 0->1, isolated DTE) */
    BARE_AMDVI_MODE_BLOCKED,        /* Foreign active AMD-Vi (IommuEn=1, even with IVMD), malformed IVRS, or cmd timeout */
} BareIommuAmdViMode;

/* Optional MMIO hook for hosted verification of real AMD-Vi register programming (NULL = direct MMIO). */
void bare_iommu_amdvi_set_mmio_hooks(const BareGpuMmioHooks *hooks);
bool bare_iommu_amdvi_using_hooks(void);

/* Inspect ACPI IVRS for PCI device (bus/dev/func in pci_address) per AMD IOMMU Spec Rev 3.09.
 * Security invariants:
 *   1. Foreign active AMD-Vi (Control.IommuEn == 1) ALWAYS fails closed (returns false, BARE_AMDVI_MODE_BLOCKED).
 *      ACPI IVMD does NOT prove current foreign page-table validity or R/W permissions.
 *   2. Shared IVHD (ALL, multi-device range, alias/special, or >1 endpoint) is NEVER taken over
 *      (taking it over with a GPU-only Device Table would block DMA for AHCI/NVMe/USB/NIC).
 *   3. Only a dedicated single-endpoint IVHD matching the GPU PCI BDF with IommuEn == 0 is safely claimed
 *      (BARE_AMDVI_MODE_OWNED), preserving unrelated Control register bits and isolating all other BDFs (V=0). */
bool bare_iommu_amdvi_attach(const BareBoot *boot, uint32_t pci_address, const BareGpuDmaOps **out_ops);

/* Detach device: clear DTE (V=0), submit INVALIDATE_DEVTAB_ENTRY + INVALIDATE_IOMMU_PAGES + COMPLETION_WAIT,
 * free dynamically allocated L1 page tables (never disables Control.IommuEn!). */
void bare_iommu_amdvi_detach(void);

BareIommuAmdViMode bare_iommu_amdvi_mode(void);

#endif /* FENIX86_IOMMU_AMDVI_H */
