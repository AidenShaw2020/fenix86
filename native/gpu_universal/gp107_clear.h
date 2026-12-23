/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX_GP107_CLEAR_H
#define FENIX_GP107_CLEAR_H

/* Internal C197 bring-up check. The caller owns a dedicated 8 KiB linear
 * surface and a separate report word, both mapped into this GPU context.
 * x1/y1 are exclusive. Component values are binary32 bit patterns. */
enum { GP107_CLEAR_WORDS = 36 };
static bool gp107_encode_clear(uint32_t *out, size_t capacity,
                               uint32_t surface, uint32_t report, uint32_t sequence,
                               unsigned x0, unsigned y0, unsigned x1, unsigned y1,
                               uint32_t red, uint32_t green, uint32_t blue)
{
    if (!out || capacity < GP107_CLEAR_WORDS || !sequence ||
        !surface || (surface & 255) || surface > 0xffffe000u ||
        !report || (report & 3) || report - surface < 8192u ||
        x0 >= x1 || x1 > 64 || y0 >= y1 || y1 > 32)
        return false;
    const uint32_t push[] = {
        0x20010000, 0xc197,                           /* Pascal B */
        0x20090200, 0, surface, 256, 32, 0xcf,        /* A8R8G8B8 */
        0x1000, 1, 0, 0,                              /* pitch layout */
        0x20010487, 1, 0x200203fd, 64u << 16, 32u << 16,
        0x2002035b, (x1 << 16) | x0, (y1 << 16) | y0,
        0x2001043e, 0x10,
        0x20040360, red, green, blue, 0x3f800000,
        0x20010674, 0x3c, 0x20010044, 0,              /* clear RGBA, wait */
        0x200406c0, 0, report, sequence, 0x1000f000   /* all stages, flush */
    };
    _Static_assert(sizeof(push) == GP107_CLEAR_WORDS * sizeof(uint32_t), "packet length");
    for (unsigned i = 0; i < GP107_CLEAR_WORDS; ++i)
        out[i] = push[i];
    return true;
}
#endif
