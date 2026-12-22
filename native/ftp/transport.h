/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BARE_FTP_TRANSPORT_H
#define BARE_FTP_TRANSPORT_H
#include "extras.h"
#include <stdio.h>
#include <string.h>
#include "../boot.h"
#include "../../efi/fatfs/rename.h"
#include "../../efi/fatfs/ff.h"

typedef int EFI_STATUS;
#define EFI_ERR(x) (-(x))
#define EFI_ERROR(x) ((x) < 0)
#define wyse_ticks_us bare_time_us
typedef struct { int status; } Completion;
typedef struct {
    struct tcp_pcb *tcp, *pending;
    struct pbuf *input;
    bool listener, fin, failed;
    uint16_t offset;
    struct { Completion done; } tx, rx, close;
    struct { unsigned len; void *dst; } rx_packet;
} ExtrasSocket;
void bare_net_poll(void);
void bare_ftp_access(bool write);
bool bare_ftp_guest(void);
bool bare_ftp_system(void);


bool extras_net_begin(void);
void extras_net_end(void);
void extras_net_end_dhcp(void);
bool extras_net_dhcp(void);
bool extras_net_pxe_lease(ExtrasConfig *out);
int extras_net_lease(ExtrasConfig *out);
bool extras_net_listen(ExtrasSocket *s, const ExtrasConfig *config, uint16_t port);
bool extras_net_wait_client(ExtrasSocket *s);
bool extras_net_accept(ExtrasSocket *listener, ExtrasSocket *connection, uint8_t *peer);
void extras_net_drop(ExtrasSocket *s);
EFI_STATUS extras_net_receive(ExtrasSocket *s, void *buffer, unsigned length);
bool extras_net_send(ExtrasSocket *s, void *buffer, unsigned length);
bool extras_net_finish(ExtrasSocket *s);
bool extras_net_done(ExtrasSocket *s, const Completion *token);
#endif
