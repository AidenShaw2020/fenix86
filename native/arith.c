/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdint.h>

#ifdef __i386__
static uint64_t divide(uint64_t numerator, uint64_t denominator, uint64_t *remainder)
{
    if (!denominator)
        __builtin_trap();

    uint64_t quotient = 0;
    if (numerator >= denominator) {
        uint64_t bit = 1;
        while (denominator <= (numerator >> 1)) {
            denominator <<= 1;
            bit <<= 1;
        }
        do {
            if (numerator >= denominator) {
                numerator -= denominator;
                quotient |= bit;
            }
            denominator >>= 1;
        } while ((bit >>= 1) != 0);
    }

    if (remainder)
        *remainder = numerator;
    return quotient;
}

uint64_t __udivdi3(uint64_t numerator, uint64_t denominator)
{
    return divide(numerator, denominator, 0);
}

uint64_t __umoddi3(uint64_t numerator, uint64_t denominator)
{
    uint64_t remainder;
    divide(numerator, denominator, &remainder);
    return remainder;
}

static uint64_t magnitude(int64_t value)
{
    return value < 0 ? 0 - (uint64_t)value : (uint64_t)value;
}

int64_t __divdi3(int64_t numerator, int64_t denominator)
{
    uint64_t result = divide(magnitude(numerator), magnitude(denominator), 0);
    return (int64_t)((numerator < 0) != (denominator < 0) ? 0 - result : result);
}

int64_t __moddi3(int64_t numerator, int64_t denominator)
{
    uint64_t remainder;
    divide(magnitude(numerator), magnitude(denominator), &remainder);
    return (int64_t)(numerator < 0 ? 0 - remainder : remainder);
}
#endif
