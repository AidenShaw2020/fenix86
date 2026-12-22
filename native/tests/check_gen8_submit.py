# SPDX-License-Identifier: GPL-3.0-or-later
"""Build Gen8 host batches against simulated ring submission and completion."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

code = (ROOT / 'efi/platform/gpu3d.c').read_text()
# Keep the real state and command builders. Stop at the ring boundary.
code = code[:code.index('/* ---- the ring ---- */')] + '\n#endif\n'
code = (code[:code.index('} g;') + 4] + '\n' +
        code[code.index('typedef struct {'):code.index('uint32_t gpu3d_read(')] +
        code[code.index('static bool draw_pending;'):])
code += r'''
bool gpu3d_is_open(void) { return g.open && !g.broken; }
void gpu3d_flush_cpu(const void *p, uint32_t bytes) { (void)p; (void)bytes; }
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
int _fltused;
static uint32_t arena[BATCH_PAGES * 1024 + 8], markers[16];
static unsigned submitted, waited, serial;
static bool corrupt;
static unsigned rebased, decoded;
static void check_bindings(void) {
    unsigned base=0, tables=0;
    for (unsigned i=0; i<STATE_OFFSET/4; ++i) {
        if (arena[i]==(0x0au << 23)) {
            CHECK(tables);
            decoded+=tables;
            return;
        }
        if (arena[i]==(GEN4_STATE_BASE_ADDRESS | (16 - 2))) {
            CHECK(i+6<STATE_OFFSET/4 && arena[i+6]==(g.batch_gpu|1));
            base=(arena[i+4]&~1u)-g.batch_gpu;
            CHECK(base>=STATE_OFFSET && base<BATCH_PAGES*4096 && !(base&65535));
            if (base>STATE_OFFSET) ++rebased;
        }
        if (arena[i]!=GEN7_3DSTATE_BINDING_TABLE_POINTERS_PS) continue;
        CHECK(base && i+1<STATE_OFFSET/4);
        unsigned offset=arena[i+1];
        CHECK(offset<65536 && !(offset&31));
        unsigned table=base+offset;
        CHECK(table<=BATCH_PAGES*4096-8);
        for (unsigned j=0;j<2;j++) {
            unsigned off=arena[table/4+j];
            if (j && !submitted) { CHECK(!off); continue; }
            CHECK(off>offset && !(off&63) && off<=BATCH_PAGES*4096-base-64);
            CHECK(arena[(base+off)/4+8]==(j?0x400000:0x200000));
        }
        ++tables;
        base=0;
    }
    CHECK(0);
}
static bool queue_batch(uint32_t address, uint32_t timeout, uint32_t *fence, uint32_t *epoch) {
    CHECK(address == g.batch_gpu && timeout && !draw_pending && !lists);
    CHECK(submitted == waited);
    check_bindings();
    for (unsigned i=BATCH_PAGES*1024; i<BATCH_PAGES*1024+8; i++) CHECK(arena[i]==0xbadf00d);
    *fence = ++submitted;
    *epoch = 9;
    serial = last_marker;
    return true;
}
static bool wait_batch(uint32_t fence, uint32_t epoch, uint32_t timeout) {
    CHECK(draw_pending && epoch==9 && timeout && fence==submitted && waited+1==submitted);
    markers[0] = corrupt ? ~serial : serial;
    waited++;
    return true;
}
void *memset(void *d,int c,size_t n) {
    volatile unsigned char *p=d;
    while(n--) *p++=c;
    return d;
}
static G3dVertex verts[72];
void start(void) {
    g.open=true;
    g.batch=arena;
    g.batch_gpu=0x100000;
    g.status=markers;
    for (unsigned i=BATCH_PAGES*1024; i<BATCH_PAGES*1024+8; i++) arena[i]=0xbadf00d;
    G3dTarget t={.width=640,.height=480,.pitch=1280,.color=0x200000};
    CHECK(!gpu3d_draw_private(&t,verts,73) && !gpu3d_draw_private(&t,verts,2));
    for (unsigned i=0;i<95;i++) CHECK(gpu3d_draw_private(&t,verts,3));
    CHECK(!submitted && lists==95);
    CHECK(gpu3d_draw_private(&t,verts,3) && submitted==1 && waited==0);
    t.depth=0x300000; t.depth_pitch=1280; t.depth_rows=480; t.depth_write=true;
    t.texture=0x400000; t.tex_pitch=512; t.tex_width=128; t.tex_height=128;
    t.projective_texture=true;
    for (unsigned i=0;i<194;i++) CHECK(gpu3d_draw_private(&t,verts,72));
    CHECK(gpu3d_finish_draw() && submitted==waited && markers[0]==g.seqno);
    CHECK(!draw_pending && !lists && rebased && decoded==290);
    CHECK(gpu3d_draw_private(&t,verts,3));
    CHECK(gpu3d_draw(&t,verts,3) && submitted==waited && !lists && !draw_pending);
    CHECK(gpu3d_draw_private(&t,verts,3));
    corrupt=true;
    CHECK(!gpu3d_finish_draw());
    ExitProcess(0);
}
'''
with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'gen8_submit.c'
    source.write_text(code)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / 'submit.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Inative', '-Ipc', '-Iefi/platform',
                        '-DFENIX86_BUILD=1', '-ffunction-sections', '-fno-builtin')
        exe = directory / 'submit.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: 96-list grouping, rebased binding tables, full vertex payloads, flush and stale marker rejection')
