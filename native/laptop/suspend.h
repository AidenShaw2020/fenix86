/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_SUSPEND_H
#define FENIX86_SUSPEND_H

#include "../boot.h"
#include "../pci_host.h"

const char *bare_host_power_off(const BareBoot *boot);
bool bare_s3_available(const BareBoot *boot, const BareFramebuffer *framebuffer);
bool bare_s3_suspend(const BareBoot *boot, const BareFramebuffer *framebuffer);

bool bare_s3_park_workers(void);
void bare_s3_unpark_workers(void);
bool bare_s3_restart_workers(const BareBoot *boot);
bool bare_s3_park_requested(void);

bool bare_s5_audio_stop(unsigned display_port);
bool bare_s5_audio_restart(void);
bool bare_s3_audio_ready(unsigned display_port);
bool bare_s3_audio_suspend(unsigned display_port);
bool bare_s3_audio_resume(void);
bool bare_s3_ac97_suspend(void);
bool bare_s3_ac97_resume(void);

bool bare_s3_ahci_suspend(void);
bool bare_s3_ahci_resume(void);
bool bare_s3_nvme_suspend(void);
bool bare_s3_nvme_resume(void);
void bare_s3_nvme_abort(void);
bool bare_s3_usb_suspend(bool persistent);
bool bare_s3_usb_resume(void);
bool bare_s3_xhci_suspend(void);
bool bare_s3_xhci_resume(void);
bool bare_s3_xhci_network_ready(void);
bool bare_s3_xhci_network_suspended(void);
void bare_s3_xhci_abort(void);
bool bare_s3_xhci_identity(unsigned target, uint8_t descriptor[18], uint8_t serial[126],
                          unsigned *length, uint32_t *route);

void bare_s3_usb_abort(void);
bool bare_s3_ehci_owns(BarePci device);
bool bare_s3_ehci_suspend(void);
bool bare_s3_ehci_resume(void);
void bare_s3_ehci_abort(void);
bool bare_s3_ehci_identity(unsigned target, uint8_t descriptor[18], uint8_t serial[126],
                          unsigned *length, uint32_t *route);

bool bare_s3_ohci_owns(BarePci device);
bool bare_s3_ohci_suspend(void);
bool bare_s3_ohci_resume(void);
void bare_s3_ohci_abort(void);
bool bare_s3_ohci_identity(unsigned target, uint8_t descriptor[18], uint8_t serial[126],
                          unsigned *length, uint32_t *route);

bool bare_s3_uhci_owns(BarePci device);
bool bare_s3_uhci_suspend(void);
bool bare_s3_uhci_resume(void);
void bare_s3_uhci_abort(void);
bool bare_s3_uhci_identity(unsigned target, uint8_t descriptor[18], uint8_t serial[126],
                          unsigned *length, uint32_t *route);

bool bare_s3_ethernet_ready(void);
bool bare_s3_ethernet_suspend(void);
bool bare_s5_ethernet_suspend(bool *usb_network);
void bare_s3_ethernet_resume(void);

#endif
