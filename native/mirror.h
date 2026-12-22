/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_MIRROR_H
#define FENIX86_MIRROR_H
#include "boot.h"
#include "settings.h"

bool bare_pair_candidate(uintptr_t base, bool external);
bool bare_pair_capture(uintptr_t base);
void bare_pair_panel_ready(uintptr_t base);
void bare_pair_bind(const BareFramebuffer *fb);
bool chv_mirror_capture(void);
bool chv_mirror_enable(void);
void chv_mirror_disable(void);
bool chv_mirror_active(void);
/* Shared scanout. The backend keeps the LCD visible on link failure. */
void bare_mirror_shared(const BareFramebuffer *primary, bool (*route)(int), bool (*connected)(void));
void bare_mirror_panel(unsigned index);
void bare_mirror_register(const BareFramebuffer *primary, const BareFramebuffer *other, bool trained);
const BareFramebuffer *bare_mirror_target(const BareFramebuffer *primary);
#endif
