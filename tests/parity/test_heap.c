/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hosted behavioral & negative-boundary verification of ACTIVE native/heap.c */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "boot.h"
#include "upgrade-hash.h"

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);

void *memset(void *dst, int c, size_t n) { uint8_t *p = dst; for (size_t i = 0; i < n; ++i) p[i] = (uint8_t)c; return dst; }
void *wyse_pool_alloc(size_t size);
void wyse_pool_free(void *address);
void *pcmalloc(long size);

static void check(bool cond, unsigned code) { if (!cond) ExitProcess(code); }

static _Alignas(16) uint8_t g_pool[4096];

void start(void)
{
    /* Negative: alloc/free before init */
    check(wyse_pool_alloc(32) == NULL, 10);
    wyse_pool_free(NULL);
    wyse_pool_free(g_pool + 64);

    /* Negative: unaligned base, zero size, too-small size */
    check(!bare_heap_init((BareSpan){0u, sizeof(g_pool)}), 11);
    check(!bare_heap_init((BareSpan){(uintptr_t)g_pool + 1u, sizeof(g_pool) - 1u}), 12);
    check(!bare_heap_init((BareSpan){(uintptr_t)g_pool, 16u}), 13);

    /* Positive init + split + coalesce + pcmalloc zeroing */
    check(bare_heap_init((BareSpan){(uintptr_t)g_pool, sizeof(g_pool)}), 14);
    void *a = wyse_pool_alloc(512);
    void *b = wyse_pool_alloc(512);
    void *c = wyse_pool_alloc(512);
    check(a && b && c, 15);
    check(((uintptr_t)a & 15u) == 0u && ((uintptr_t)b & 15u) == 0u && ((uintptr_t)c & 15u) == 0u, 16);

    /* Negative: forged pointer & double-free MUST NOT corrupt heap or crash */
    uint8_t stack_canary[64];
    for (unsigned i = 0; i < 64u; ++i) stack_canary[i] = 0xCCu;
    wyse_pool_free(stack_canary + 32);
    for (unsigned i = 0; i < 64u; ++i) check(stack_canary[i] == 0xCCu, 17);

    wyse_pool_free(b);
    wyse_pool_free(b); /* double-free */
    wyse_pool_free(a);
    wyse_pool_free(c);

    /* After coalescing all 3 blocks, a 3500-byte allocation MUST succeed! */
    uint8_t *big = (uint8_t *)pcmalloc(3500);
    check(big != NULL, 18);
    for (unsigned i = 0; i < 3500u; ++i) check(big[i] == 0u, 19);
    wyse_pool_free(big);

    /* Negative: size overflow & negative pcmalloc */
    check(wyse_pool_alloc(SIZE_MAX) == NULL, 20);
    check(pcmalloc(0) == NULL && pcmalloc(-16) == NULL, 21);

    /* P181: NIST FIPS 180-4 SHA-256 vectors + NULL safety on active native/upgrade-hash.c */
    upgrade_hash_init(NULL);
    upgrade_hash_add(NULL, g_pool, 4);
    upgrade_hash_finish(NULL, g_pool);
    UpgradeHash h;
    uint8_t d[32];
    /* Vector 1: "" -> e3b0c442 98fc1c14 9afbf4c8 996fb924 27ae41e4 649b934c a495991b 7852b855 */
    upgrade_hash_init(&h);
    upgrade_hash_add(&h, NULL, 0);
    upgrade_hash_finish(&h, d);
    static const uint8_t exp_empty[32] = {
        0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
        0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
    };
    for (unsigned i = 0; i < 32u; ++i) check(d[i] == exp_empty[i], 22);
    /* Vector 2: "abc" -> ba7816bf 8f01cfea 414140de 5dae2223 b00361a3 96177a9c b410ff61 f20015ad */
    static const uint8_t abc[3] = {'a', 'b', 'c'};
    upgrade_hash_init(&h);
    upgrade_hash_add(&h, abc, 1);
    upgrade_hash_add(&h, abc + 1, 2);
    upgrade_hash_finish(&h, d);
    static const uint8_t exp_abc[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    for (unsigned i = 0; i < 32u; ++i) check(d[i] == exp_abc[i], 23);
    /* Vector 3: 448-bit (56-byte) boundary -> triggers extra padding block (offset > 56)!
       "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq" -> 248d6a61 ... */
    static const uint8_t v56[57] = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    upgrade_hash_init(&h);
    upgrade_hash_add(&h, v56, 56);
    upgrade_hash_finish(&h, d);
    static const uint8_t exp_56[32] = {
        0x24,0x8d,0x6a,0x61,0xd2,0x06,0x38,0xb8,0xe5,0xc0,0x26,0x93,0x0c,0x3e,0x60,0x39,
        0xa3,0x3c,0xe4,0x59,0x64,0xff,0x21,0x67,0xf6,0xec,0xed,0xd4,0x19,0xdb,0x06,0xc1
    };
    for (unsigned i = 0; i < 32u; ++i) check(d[i] == exp_56[i], 24);

    ExitProcess(0);
}
