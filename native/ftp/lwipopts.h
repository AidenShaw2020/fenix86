/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BARE_LWIPOPTS_H
#define BARE_LWIPOPTS_H
#define NO_SYS 1
#define SYS_LIGHTWEIGHT_PROT 0
#define LWIP_SOCKET 0
#define LWIP_NETCONN 0
#define LWIP_DHCP 1
#define LWIP_IPV6 0
#define LWIP_NETIF_HOSTNAME 0
#define LWIP_STATS 0
#define LWIP_NOASSERT 1
#define LWIP_PROVIDE_ERRNO 1
#define LWIP_RAND() bare_net_rand()
#define MEM_ALIGNMENT 8
#define MEM_SIZE (160 * 1024)
#define TCP_MSS 1460
#define TCP_WND (16 * TCP_MSS)
#define TCP_SND_BUF (16 * TCP_MSS)
#define MEMP_NUM_TCP_SEG 64
#define PBUF_POOL_SIZE 48
#define MEMP_NUM_TCP_PCB 12
#define SO_REUSE 1
#endif
