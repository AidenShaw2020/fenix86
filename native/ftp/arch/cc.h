/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BARE_LWIP_CC_H
#define BARE_LWIP_CC_H
#include <stdint.h>
uint32_t bare_net_rand(void);
#define LWIP_PLATFORM_DIAG(x) ((void)0)
#define LWIP_PLATFORM_ASSERT(x) ((void)0)
#define LWIP_NO_CTYPE_H 1
#define LWIP_NO_LIMITS_H 1
#define LWIP_NO_INTTYPES_H 1
#define LWIP_NO_STDINT_H 0
#define LWIP_NO_UNISTD_H 1
#define LWIP_NO_STDDEF_H 0
#define LWIP_TIMEVAL_PRIVATE 1
#define BYTE_ORDER 1234
#endif
