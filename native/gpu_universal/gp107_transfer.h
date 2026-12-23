/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX_GP107_TRANSFER_H
#define FENIX_GP107_TRANSFER_H

/* Pascal C0B5 multiline copy between disjoint GPU mappings. The owner
 * maps one 8-row GOB per block, with PTE kind FE (color) or 01 (Z16).
 * Coordinates and pitches are bytes. Fence is a separate mapped word. */
enum { GP107_COPY_WORDS = 24, GP107_KIND_COLOR = 0xfe, GP107_KIND_Z16 = 1 };

static bool gp107_encode_transfer(uint32_t *out, size_t capacity,
                                  uint32_t tiled, uint32_t linear, uint32_t pitch,
                                  uint32_t row, uint32_t height, bool upload,
                                  uint32_t report, uint32_t sequence)
{
    if (!out || capacity < GP107_COPY_WORDS || !tiled || !linear ||
        !report || !sequence || (report & 3) || (tiled & 4095) ||
        (linear & 3) || (pitch & 3) || !row || row > pitch || (row & 1) ||
        !height || height > 16384 || pitch > 65536)
        return false;
    const uint32_t stride = (row + 63u) & ~63u;
    const uint32_t span = (stride * ((height + 7u) & ~7u) + 4095u) & ~4095u;
    const uint32_t bytes = pitch * height;
    if (tiled > UINT32_MAX - (span - 1) || linear > UINT32_MAX - (bytes - 1) ||
        (linear >= tiled ? linear - tiled < span : tiled - linear < bytes) ||
        report - tiled < span || report - linear < bytes)
        return false;
    const uint32_t packet[] = {
        0x20018000, 0xc0b5,
        0x20038090, 0, report, sequence,
        upload ? 0x200681c3u : 0x200681cau, 0x1000, stride, height, 1, 0, 0,
        0x20088100, 0, upload ? linear : tiled, 0, upload ? tiled : linear,
        upload ? pitch : stride, upload ? stride : pitch, row, height,
        0x200180c0, upload ? 0x28eu : 0x30eu
    };
    _Static_assert(sizeof(packet) == GP107_COPY_WORDS * sizeof(uint32_t), "packet length");
    for (unsigned i = 0; i < GP107_COPY_WORDS; ++i)
        out[i] = packet[i];
    return true;
}
#endif
