# Intel render headers from IGT GPU Tools

`gen4_render.h`, `gen6_render.h`, `gen7_render.h`, `gen8_render.h` and
`surfaceformat.h` are copied unchanged from IGT GPU Tools
(https://gitlab.freedesktop.org/drm/igt-gpu-tools, `lib/`, revision
`b91fe3bd6c3d9b11746fa2cda7aaa0cd37bc2546`). They describe the Gen4-Gen8 3D
command opcodes and state structures. IGT is MIT licensed; its `COPYING` file is
kept here.

`efi/platform/intel_gpu.c` (`gpu copy`) follows the command sequence and the
pixel-shader kernel of IGT's `lib/rendercopy_gen8.c` (`gen8_render_copyfunc`,
kernel from `lib/i915/shaders/ps/blit.g7a`), adapted to submit through a legacy
ring buffer with absolute GGTT addresses instead of i915 relocations.

The GM965 private-page qualification in `native/gpu_universal/intel_965_render.h`
uses the Gen4 setup and affine pixel programs from IGT
[`lib/rendercopy_gen4.c`](https://chromium.googlesource.com/chromiumos/third_party/igt-gpu-tools/+/refs/heads/factory-14162.B/lib/rendercopy_gen4.c)
(blob `8536d6b632c55a9d903237aa15184182d1b66108`, MIT, see COPYING).
It uses a direct render ring and one page for state, vertices and texture.

The projective interpolation instructions in intel_965_batch.h come from
[X.Org xf86-video-intel 2.99.917](https://www.x.org/releases/individual/driver/xf86-video-intel-2.99.917.tar.bz2),
src/render_program/exa_wm_src_projective.g4b. The MIT notice from the
corresponding assembly source is included alongside the instructions.
