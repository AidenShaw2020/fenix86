/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_SVM_H
#define FENIX86_SVM_H

#include "i386.h"
#include "pc.h"
#include <stddef.h>

bool bare_svm_start(PC *pc);
void bare_svm_prepare_bios_pic(void);
bool bare_svm_step(PC *pc);
void bare_svm_reset(PC *pc);
void bare_svm_probe(const CPU_CB *bus, void *ram, size_t ram_bytes);

#endif
