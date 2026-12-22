/* SPDX-License-Identifier: GPL-3.0-or-later */
/* In-memory tests for the destructive branch and late image verification. */
#include "../install-copy.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { SIZE = 2 << 20, EXTRA = 4096, TRANSFER = 16384 };
typedef struct {
    unsigned reads, writes, block;
    uint8_t bytes[SIZE + EXTRA];
} Disk;
static Disk source, dest;
static uint8_t header[4096], data[TRANSFER], verify[TRANSFER];

static bool read_disk(void *p, uint64_t lba, unsigned count, void *b)
{
    Disk *d = p;
    assert(lba + count <= sizeof(d->bytes) / d->block);
    memcpy(b, d->bytes + lba * d->block, count * d->block);
    d->reads += count;
    return true;
}

static bool write_disk(void *p, uint64_t lba, unsigned count, const void *b)
{
    Disk *d = p;
    assert(d == &dest && lba + count <= sizeof(d->bytes) / d->block);
    memcpy(d->bytes + lba * d->block, b, count * d->block);
    d->writes += count;
    return true;
}

static void put(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = v >> (i * 8);
}

static void exercise(unsigned block)
{
    memset(&source, 0, sizeof(source));
    memset(&dest, 0, sizeof(dest));
    source.block = dest.block = block;
    InstallIo input = {.context = &source, .read = read_disk};
    InstallIo output = {.context = &dest, .read = read_disk, .write = write_disk};
    InstallImage image = {.sectors = SIZE / block};
    memcpy(image.magic, "BAREINS1", 8);
    if (block == 4096)
        image.magic[7] = '2';
    uint32_t last = sizeof(dest.bytes) / block - 1;
    unsigned chunk = TRANSFER / block;
    uint8_t *m = source.bytes, *fat = m + SIZE/2;
    m[450] = 0xef;
    put(m + 454, image.sectors / 2);
    put(m + 458, image.sectors / 2);
    m[510] = fat[510] = 0x55;
    m[511] = fat[511] = 0xaa;
    fat[12] = block >> 8;
    put(fat + 28, image.sectors / 2);
    put(fat + 32, image.sectors / 2);
    image.crc = ~install_crc_update(UINT32_MAX, m, SIZE);
    assert(install_probe(&input, &image, header, data));
    assert(source.reads <= 2 && !dest.writes);
    memset(dest.bytes, 0x72, sizeof(dest.bytes));
    uint32_t identity;
    assert(install_identity(&output, last, block, verify, &identity));
    assert(!install_copy(&input, &output, &image, last, INSTALL_BLANK, header, data, verify, chunk));
    dest.bytes[block] ^= 1;
    assert(!install_run(&input, &output, &image, last, INSTALL_OCCUPIED, header, data,
                        verify, chunk, true, identity, NULL));
    assert(!dest.writes);
    dest.bytes[block] ^= 1;
    assert(install_run(&input, &output, &image, last, INSTALL_OCCUPIED, header, data,
                       verify, chunk, true, identity, NULL));
    assert(!memcmp(m, dest.bytes, SIZE));
    for (unsigned i = 0; i < block; ++i)
        assert(dest.bytes[last * block + i] == 0);

    memset(dest.bytes, 0, sizeof(dest.bytes));
    m[SIZE - 5] ^= 1;
    assert(install_probe(&input, &image, header, data));
    assert(!install_copy(&input, &output, &image, last, INSTALL_BLANK, header, data, verify, chunk));
    assert(!memcmp(dest.bytes, "BAREWRK1", 8));
    assert(!dest.bytes[510] && !dest.bytes[511] && !source.writes);
    m[510] = 0;
    assert(!install_probe(&input, &image, header, data));
}

static void volume_bounds(unsigned bytes)
{
    uint8_t mbr[512] = {0};
    uint32_t unit = 1048576 / bytes, start = 230 * unit;
    uint32_t id = 0x86aa55, last = start + (UPDATE_MIB + 17) * unit;
    assert(!volume_fits(bytes, start, last-1));
    assert(!volume_fits(bytes, start, (UINT64_C(1) << 41) / bytes));
    assert(volume_fits(bytes, start, last));
    mbr[510] = 85;
    mbr[511] = 170;
    mbr[450] = 0xef;
    mbr[466] = VOLUME_TYPE;
    put(mbr + 440, id);
    put(mbr + 454, unit);
    put(mbr + 458, start-unit);
    put(mbr + 470, start);
    put(mbr + 474, 17*unit);
    Volume v;
    assert(volume_layout(mbr, bytes, last, id, &v));
    assert(v.bytes == bytes && v.check == volume_seal(&v));
    assert(v.count * v.bytes - 1048576 == (16u << 20));
    assert(!volume_layout(mbr, bytes, last+1, id, &v));
    assert(!volume_layout(mbr, bytes, last, id+1, &v));
    const unsigned offsets[] = {440,450,454,458,462,466,470,474,482,498,510,511};
    for (unsigned i = 0; i < sizeof(offsets)/sizeof(offsets[0]); ++i) {
        mbr[offsets[i]] ^= 1;
        assert(!volume_layout(mbr, bytes, last, id, &v));
        mbr[offsets[i]] ^= 1;
    }
}

int main(void)
{
    volume_bounds(512);
    volume_bounds(4096);
    exercise(512);
    exercise(4096);
    puts("PASS 512B and 4Kn metadata, changed disk rejection, format, stale bytes and late CRC failure");
}
