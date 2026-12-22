/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BARE_FTP_PANEL_H
#define BARE_FTP_PANEL_H
#include "ne2000.h"
#include <stdbool.h>
void bare_net_card(NE2000State *card);
void bare_ftp_key(unsigned key);
void bare_ftp_open(void);
bool bare_ftp_step(void);
#endif
