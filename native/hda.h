/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_HDA_H
#define FENIX86_HDA_H

#include "pci_host.h"

#define BARE_HDA_MMIO_BYTES (16u * 1024u)

uint32_t bare_hda_codec_id(BarePci device, unsigned address);
uintptr_t bare_hda_base(BarePci device, bool high_mmio);

#endif
