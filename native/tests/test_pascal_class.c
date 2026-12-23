/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "../gpu_universal/gpu_3d.h"

/* Verify the SET_OBJECT payload, including a real GP107 PCI ID. */
static uint32_t state[1024], packet[512];
static BareGpuTriOp triangle = {
    .width = 64, .height = 64, .bpp = 4, .color_pitch = 256,
    .color_gpu = 0x10000, .state_gpu = 0x20000, .state_cpu = state,
    .shader_gpu = 0x30000, .fence_gpu = 0x40000, .fence_value = 1,
    .v = {{.x=16,.y=16}, {.x=512,.y=16}, {.x=16,.y=512}}
};
static int test(void)
{
    static const uint16_t ids[] = {0x15c2, 0x1b00, 0x1b80, 0x1c00, 0x1c82, 0x1d01};
    for (unsigned i = 0; i < sizeof(ids) / sizeof(*ids); ++i) {
        BareGpuProfile profile;
        if (!bare_gpu_classify(0x10de, ids[i], &profile)) return 10 + i;
        if (bare_gpu_encode_triangle(&profile, &triangle, packet, 512) < 2) return 20 + i;
        if (packet[1] != (i == 0 ? 0xc097u : 0xc197u)) return 30 + i;
    }
    return 0;
}
#ifdef _WIN32
void __stdcall ExitProcess(unsigned);
void start(void) { ExitProcess(test()); }
#else
int main(void) { return test(); }
#endif
