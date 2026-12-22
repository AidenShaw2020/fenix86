/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_IOMMU_VTD_H
#define FENIX86_IOMMU_VTD_H

#include <stdbool.h>
#include <stdint.h>
#include "boot.h"
#include "render_universal.h"

typedef enum {
    BARE_VTD_MODE_NONE = 0,         /* No dedicated unclaimed VT-d DRHD (or shared DRHD with TES=0 left untouched) */
    BARE_VTD_MODE_OWNED,            /* Fenix86 owns a dedicated single-endpoint GPU DRHD (INCLUDE_PCI_ALL=0, TES 0->1) */
    BARE_VTD_MODE_BLOCKED,          /* Active foreign VT-d (TES=1, even with RMRR), timeout, unsupported SAGAW, or AMD-Vi IVRS */
} BareIommuVtdMode;

/* Optional MMIO hook for hosted verification of real VT-d register programming (NULL = direct MMIO). */
void bare_iommu_vtd_set_mmio_hooks(const BareGpuMmioHooks *hooks);
bool bare_iommu_vtd_using_hooks(void);

/* Inspect ACPI DMAR/IVRS for PCI device (bus/dev/func in pci_address) per Intel VT-d 4.0 Spec.
 * Security invariants:
 *   1. Foreign active VT-d (GSTS.TES == 1) ALWAYS fails closed (returns false, BARE_VTD_MODE_BLOCKED).
 *      ACPI RMRR does NOT prove current foreign page-table validity or R/W permissions.
 *   2. Shared DRHD (INCLUDE_PCI_ALL == 1, >1 device scope, or PCI-PCI bridge scope) is NEVER taken over
 *      (taking it over with a GPU-only Context Table would block DMA for AHCI/NVMe/USB/NIC).
 *   3. Only a dedicated single-endpoint DRHD (INCLUDE_PCI_ALL == 0, 1 direct PCI Endpoint matching GPU BDF)
 *      with GSTS.TES == 0 is safely claimed (BARE_VTD_MODE_OWNED), preserving GSTS.IRE/QIE bits in GCMD.
 *   4. AMD-Vi (ACPI IVRS) always fails closed until a verified AMD-Vi manager exists. */
bool bare_iommu_vtd_attach(const BareBoot *boot, uint32_t pci_address, const BareGpuDmaOps **out_ops);

/* Detach device: clear Context/Root entries (Present=0), invalidate Context+IOTLB,
 * free dynamically allocated page tables (never disables GCMD.TE!). */
void bare_iommu_vtd_detach(void);

BareIommuVtdMode bare_iommu_vtd_mode(void);

#endif /* FENIX86_IOMMU_VTD_H */
