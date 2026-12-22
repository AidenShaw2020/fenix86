/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_VOLUME_H
#define FENIX86_VOLUME_H
#include <stdbool.h>
#include <stdint.h>

/* MBR partition two holds its own 1 MiB header and the entire guest disk.
 * The tail stays outside both partitions for the BIOS update slots. */
enum { VOLUME_TYPE = 0xda, UPDATE_MIB = 128, MIN_GUEST_MIB = 16 };
typedef struct {
    uint32_t magic, version, id, bytes, start, count, last, check;
} Volume;

static inline uint32_t volume_word(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline bool volume_fits(unsigned bytes, uint32_t start, uint64_t last)
{
    return (bytes == 512 || bytes == 4096) && last <= (bytes == 512 ? UINT32_MAX : 0x1fffffffu) &&
           last >= (uint64_t)start + (UPDATE_MIB + 1 + MIN_GUEST_MIB) * (1048576u / bytes);
}

static inline uint32_t volume_seal(const Volume *v)
{
    return ~(v->magic ^ v->version ^ v->id ^ v->bytes ^ v->start ^ v->count ^ v->last);
}

static inline bool volume_layout(const uint8_t *m, unsigned bytes, uint64_t last, uint32_t id, Volume *v)
{
    uint32_t esp = volume_word(m + 454), size = volume_word(m + 458);
    uint32_t start = volume_word(m + 470), count = volume_word(m + 474);
    if (!id || id != volume_word(m + 440) || m[510] != 85 || m[511] != 170 ||
        m[450] != 0xef || m[466] != VOLUME_TYPE || m[462] || m[482] || m[498] ||
        !volume_fits(bytes, start, last) ||
        esp < 1048576u / bytes || !size || (uint64_t)esp + size != start ||
        (uint64_t)start + count + UPDATE_MIB * (1048576u / bytes) != last)
        return false;
    *v = (Volume){0x56363842, 1, id, bytes, start, count, (uint32_t)last, 0};
    v->check = volume_seal(v);
    return true;
}
#endif
