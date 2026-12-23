/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include "../gpu_universal/gpu_fw_loader.h"
#include "../gpu_universal/gpu_arch.h"

static unsigned seen;
static bool accept(BareGpuFwKind kind, const uint8_t *p, size_t n)
{
    BareGpuFwParsed parsed;
    if (kind < BARE_GPU_FW_NV_GR_NONCTX || kind > BARE_GPU_FW_NV_GR_METHOD_INIT ||
        !bare_gpu_fw_parse_nvidia(kind, p, n, &parsed) ||
        bare_gpu_fw_parse_nvidia(kind, p, n - 1, &parsed))
        return false;
    seen |= 1u << (kind - BARE_GPU_FW_NV_GR_NONCTX);
    return true;
}

/* Pass a four-entry GP107-only GR test bundle produced by gpufw-pack.py. */
int main(int argc, char **argv)
{
    static uint8_t buf[32768];
    if (argc != 2) return 1;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (n == sizeof(buf) || bare_gpu_fw_load_bundle_for_chip(buf, n, BARE_GPU_NV_PASCAL,
            BARE_GPU_FW_CHIP_NV_GP107, accept) != 4 || seen != 15) return 3;
    seen = 0;
    if (bare_gpu_fw_load_bundle_for_chip(buf, n, BARE_GPU_NV_PASCAL, BARE_GPU_FW_CHIP_NV_GP100, accept) || seen) return 4;
    for (unsigned i = 0; i < 4; ++i) {
        BareGpuFwBundleEntry e;
        size_t pos = sizeof(BareGpuFwBundleHeader) + i * sizeof(e);
        for (size_t j = 0; j < sizeof(e); ++j) ((uint8_t *)&e)[j] = buf[pos+j];
        if (e.offset >= n || e.size > n - e.offset) return 5;
        BareGpuFwParsed parsed;
        buf[e.offset] ^= 1;
        if (bare_gpu_fw_parse_nvidia(e.kind, buf + e.offset, e.size, &parsed) ||
            bare_gpu_fw_load_bundle_for_chip(buf, n, BARE_GPU_NV_PASCAL, BARE_GPU_FW_CHIP_NV_GP107, accept) || seen)
            return 6;
        buf[e.offset] ^= 1;
    }
    puts("PASS GP107 GR tables, chip isolation, truncation and mutations");
    return 0;
}
