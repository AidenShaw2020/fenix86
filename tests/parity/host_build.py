"""LLVM build helpers for the Windows hosted tests."""
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LLVM = Path('C:/Program Files/LLVM/bin')
SDK = Path('C:/Program Files (x86)/Windows Kits/10/Lib/10.0.19041.0/um')
# Keep the original SDK when installed. Newer Windows build hosts may
# provide only a newer kit. Both link targets need the same SDK.
if not SDK.is_dir():
    candidates = [version / 'um' for version in SDK.parents[1].glob('10.0.*')
                  if all((version / 'um' / arch / 'kernel32.lib').is_file()
                         for arch in ('x86', 'x64'))]
    if candidates:
        SDK = max(candidates, key=lambda um: tuple(map(int, um.parent.name.split('.'))))

ARCHES = {
    'ia32': ('x86', '--target=i686-w64-windows-gnu', '-march=i586', '-mno-sse', '-mno-sse2'),
    'x64': ('x64', '--target=x86_64-unknown-windows', '-mno-red-zone'),
}


def run(tool, *args, timeout=30):
    subprocess.run([LLVM / tool, *args], cwd=ROOT, check=True, timeout=timeout)


def compile(source, output, *flags):
    run('clang.exe', *flags, '-Wall', '-Wextra', '-Werror', '-c', source, '-o', output)
    return output
