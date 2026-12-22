/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hosted userspace shadow for native/x86.h used strictly by test_s3_suspend_rollback.c. */
#ifndef FENIX86_X86_H
#define FENIX86_X86_H

#include <stdint.h>

uint8_t  mock_in8(uint16_t port);
void     mock_out8(uint16_t port, uint8_t val);
uint16_t mock_in16(uint16_t port);
void     mock_out16(uint16_t port, uint16_t val);
uint32_t mock_in32(uint16_t port);
void     mock_out32(uint16_t port, uint32_t val);

static inline uint8_t  in8(uint16_t p)              { return mock_in8(p); }
static inline void     out8(uint16_t p, uint8_t v)  { mock_out8(p, v); }
static inline uint16_t in16(uint16_t p)             { return mock_in16(p); }
static inline void     out16(uint16_t p, uint16_t v){ mock_out16(p, v); }
static inline uint32_t in32(uint16_t p)             { return mock_in32(p); }
static inline void     out32(uint16_t p, uint32_t v){ mock_out32(p, v); }
static inline void     cpu_pause(void)              {}

#endif
