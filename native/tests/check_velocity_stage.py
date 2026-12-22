# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare Velocity9x on-screen TL staging with the original list builder."""
from pathlib import Path
import tempfile
import zipfile
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

DRIVER = ROOT / 'drivers/windows9x/velocity9x'
src = (DRIVER / 'fenix86-f86gcu.patch').read_text()
start = src.index('+static int v9x_d3d_stage_visible')
end = src.index('\n+}', start) + 3
code = '\n'.join(line[1:] for line in src[start:end].splitlines())
test = r'''

#include "r3d_clip.c"
#define V9X_R3D_CULL_NONE 1ul
void __stdcall ExitProcess(unsigned);
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x))                                                                                  \
            ExitProcess(__LINE__);                                                                 \
    } while (0)
int _fltused;
void *memcpy(void *dst, const void *src, __SIZE_TYPE__ n)
{
    for (unsigned i = 0; i < n; ++i)
        ((unsigned char *)dst)[i] = ((const unsigned char *)src)[i];
    return dst;
}
''' + code + r'''

static V9X_R3D_VERTEX in[96], out[96], copy[96];
static unsigned nn;
static int batch(void *p, const V9X_R3D_VERTEX *v, v9x_u32 n)
{
    (void)p;
    CHECK(n <= 32);
    nn = n;
    memcpy(copy, v, n * 3 * sizeof(*v));
    return 1;
}
static int culled(void *p, const V9X_R3D_VERTEX *v) { return p && (v->color & 63) == 0; }
static unsigned seed = 827;
static unsigned rnd(void)
{
    seed = seed * 1664525u + 1013904223u;
    return seed;
}
int reference_clip(const V9X_R3D_VERTEX *, float, float, float, V9X_R3D_VERTEX *);

static void check_clipping(void)
{
    V9X_R3D_VERTEX triangle[3], actual[16], expected[16];
    for (unsigned k = 0; k < 20000; ++k) {
        unsigned color = rnd();
        for (unsigned j = 0; j < 3; ++j) {
            triangle[j] = (V9X_R3D_VERTEX){
                (float)(rnd() % 14336) / 16 - 128, (float)(rnd() % 12288) / 16 - 128,
                .75f, (float)(1 + rnd() % 8), k & 1 ? rnd() : color, k & 2 ? rnd() : 0, .5f, .25f};
        }
        if (k % 5 == 0) triangle[0].sx = 640;
        if (k % 7 == 0) triangle[1].sy = 480;
        if (k % 11 == 0) triangle[2].sx = -20000;
        int n = v9x_r3d_clip_triangle(triangle, 2048, 640, 480, actual);
        CHECK(n == reference_clip(triangle, 2048, 640, 480, expected));
        if (n > 0)
            for (unsigned i = 0; i < n * sizeof(triangle[0]); ++i)
                CHECK(((unsigned char *)actual)[i] == ((unsigned char *)expected)[i]);
    }
}

void start(void)
{
    V9X_R3D_LIST list = {.guard_limit = 2048,
                         .width = 640,
                         .height = 480,
                         .clip_in_core = 1,
                         .pixel_offset = .5f,
                         .staging = out,
                         .staging_triangles = 32,
                         .batch = batch,
                         .culled = culled};
    unsigned hits = 0, miss = 0;
    for (unsigned k = 0; k < 2000; ++k) {
        unsigned n = k % 32 + 1;
        list.user = k % 2 ? &list : 0;
        for (unsigned j = 0; j < n * 3; ++j)
            in[j] = (V9X_R3D_VERTEX){(float)(rnd() % 10232) / 16,
                                     (float)(rnd() % 7672) / 16,
                                     .75f,
                                     1,
                                     rnd(),
                                     rnd(),
                                     .5f,
                                     .25f};
        if (k % 5 == 0)
            in[n * 3 - 1].sx = 641;
        if (k % 7 == 0)
            in[n * 3 - 1].sy = -1;
        if (k % 11 == 0)
            in[0].sx = 639.5f;
        if (k % 5 == 0 || k % 7 == 0) {
            CHECK(!v9x_d3d_stage_visible(&list, in, n, V9X_R3D_CULL_NONE));
        }
        if (!v9x_d3d_stage_visible(&list, in, n,
                                   list.user ? V9X_R3D_CULL_NONE + 1 : V9X_R3D_CULL_NONE)) {
            CHECK(!nn);
            miss++;
            continue;
        }
        hits++;
        CHECK(!nn && n <= 32);
        static V9X_R3D_VERTEX ref[96];
        list.staging = ref;
        CHECK(v9x_r3d_draw_list(&list, in, n) && nn == n);
        for (unsigned i = 0; i < n * 3 * sizeof(in[0]); i++)
            CHECK(((unsigned char *)out)[i] == ((unsigned char *)copy)[i]);
        list.staging = out;
        nn = 0;
    }
    CHECK(miss > 500 && hits > 500);
    CHECK(!v9x_d3d_stage_visible(&list, in, 33, V9X_R3D_CULL_NONE));
    list.user = &list;
    in[0].color = 0;
    CHECK(!v9x_d3d_stage_visible(&list, in, 1, V9X_R3D_CULL_NONE + 1));
    union {
        float f;
        unsigned u;
    } nan = {.u = 0x7fc00100};
    in[0].sx = nan.f;
    CHECK(!v9x_d3d_stage_visible(&list, in, 1, V9X_R3D_CULL_NONE));
    check_clipping();
    ExitProcess(0);
}
'''
with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    with zipfile.ZipFile(DRIVER / 'velocity9x-wysedos-g5k-src.zip') as archive:
        for name in archive.namelist():
            if name.startswith('velocity9x/include/velocity9x/') and name.endswith('.h'):
                sub = directory / 'velocity9x' / Path(name).name
                sub.parent.mkdir(exist_ok=True)
                sub.write_bytes(archive.read(name))
        for name in ['r3d_clip.c', 'r3d.h']:
            (directory / name).write_bytes(archive.read('velocity9x/src/display32/r3d/' + name))
    # Build the unmodified clipper separately for byte-for-byte comparisons.
    original = directory / 'reference.c'
    (directory / 'r3d_clip.c').rename(original)
    target = directory / 'src/display32/r3d/r3d_clip.c'
    target.parent.mkdir(parents=True)
    target.write_bytes(original.read_bytes())
    subprocess.run(['git', 'apply', '--include=src/display32/r3d/r3d_clip.c',
                    str(DRIVER / 'fenix86-f86gcu.patch')], cwd=directory, check=True)
    target.rename(directory / 'r3d_clip.c')
    source = directory / 'test.c'
    source.write_text(test)
    for arch, (machine, *flags) in b.ARCHES.items():
        ref = b.compile(original, directory / f'{arch}-ref.obj', *flags, '-I' + str(directory),
                        '-O2', '-ffreestanding', '-nostdlibinc', '-ffunction-sections', '-fno-builtin',
                        '-Dv9x_r3d_clip_triangle=reference_clip', '-Dv9x_r3d_clip_wide=reference_wide',
                        '-Dv9x_r3d_triangle_on_target=reference_target', '-Dv9x_r3d_draw_list=reference_list')
        obj = b.compile(source, directory / f'{arch}.obj', *flags, '-I' + str(directory),
                        '-O2', '-ffreestanding', '-nostdlibinc', '-ffunction-sections', '-fno-builtin')
        exe = directory / f'{arch}.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, ref, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=8)
        print(arch, 'PASS 20000 clipping cases, 2000 lists, on-screen staging, clipping and culling fallback')
