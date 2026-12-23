# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the self-contained GP107 checks without a GPU or firmware bundle."""
from pathlib import Path
import argparse
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

# The separate firmware table parser test needs a locally assembled GR bundle.
CASES = ('audio', 'clear', 'draw', 'queue', 'region', 'shader', 'texture', 'transfer', 'vertex')


def run(*, pascal=False):
    cases = CASES
    if pascal:
        if not (ROOT / 'efi/platform/igt/gen4_render.h').is_file():
            raise SystemExit('--pascal requires a prepared local build tree with IGT headers')
        cases += ('pascal_class',)
    with tempfile.TemporaryDirectory() as temp:
        for arch, (machine, *flags) in b.ARCHES.items():
            for case in cases:
                name = 'test_pascal_class' if case == 'pascal_class' else 'test_gp107_' + case
                source = ROOT / 'native/tests' / (name + '.c')
                base = Path(temp) / (arch + '_' + name)
                options = (*flags, '-O2',
                           '-ffreestanding', '-nostdlibinc', '-Iefi/libc/include',
                           '-Inative', '-Inative/gpu_universal', '-Iefi/include',
                           '-Ipc', '-Iefi/platform', '-DFENIX86_BUILD=1',
                           '-ffunction-sections', '-fno-builtin')
                if case in ('vertex', 'pascal_class'):
                    options += ('-flto',)
                objects = [b.compile(source, base.with_suffix('.obj'), *options)]
                if case in ('vertex', 'pascal_class'):
                    objects.append(b.compile(ROOT / 'native/gpu_universal/gpu_3d_pipeline.c',
                                             base.with_suffix('.pipeline.obj'), *options))
                    if case == 'pascal_class':
                        for unit in ('classify', 'intel_blt', 'amd_pm4', 'nvidia_fifo', 'shaders'):
                            source = ROOT / 'native/gpu_universal' / f'gpu_{unit}.c'
                            objects.append(b.compile(source, base.with_suffix(f'.{unit}.obj'), *options))
                    if arch == 'ia32':
                        objects.append(b.compile(ROOT / 'native/arith.c',
                                                 base.with_suffix('.arith.obj'), *options))
                exe = base.with_suffix('.exe')
                b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
                      '-subsystem:console', '-opt:ref', '-out:' + str(exe), *objects,
                      b.SDK / machine / 'kernel32.lib')
                subprocess.run([exe], check=True, timeout=10)
                print(arch, case, 'PASS', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pascal', action='store_true',
                        help='also verify SET_OBJECT on six Pascal IDs from a prepared build tree')
    run(pascal=parser.parse_args().pascal)
