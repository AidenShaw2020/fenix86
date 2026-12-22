# SPDX-License-Identifier: GPL-3.0-or-later
"""Hosted GM965 tests. No access to physical PCI, MMIO or display outputs."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
TESTS = {
    "intel_965": [],
    "display_gm965": ["pc/edid.c"],
    "intel_965_window": ["native/gpu_universal/gpu_intel_blt.c"],
    "intel_965_submit": ["native/gpu_universal/gpu_intel_blt.c"],
    "intel_965_blt": ["native/gpu_universal/gpu_intel_blt.c"],
}


def main():
    cc = os.environ.get("CC", "clang")
    with tempfile.TemporaryDirectory(prefix="gm965-", dir=Path(__file__).parent) as work:
        programs = []
        for bits in (32, 64):
            for name, sources in TESTS.items():
                exe = Path(work) / f"{name}-{bits}.exe"
                subprocess.run([cc, f"-m{bits}", "-O2", "-Wall", "-Wextra", "-Werror",
                                "-iquote", "pc", f"native/tests/{name}.c", *sources,
                                "-o", str(exe)], cwd=ROOT, check=True, timeout=60)
                programs.append((exe, name, bits))
            # Multi-TU regression check: i965_sync_identity_pages MUST
            # have one canonical external address across translation units.
            tu1 = Path(work) / f"sync_tu1-{bits}.c"
            tu2 = Path(work) / f"sync_tu2-{bits}.c"
            tu1.write_text(
                '#include "native/gpu_universal/intel_965_bind.h"\n'
                'bool (*tu1_get_transfer(void))(void *, const I965Probe *, bool) {\n'
                '    return i965_sync_identity_pages;\n'
                '}\n',
                encoding="utf-8",
            )
            tu2.write_text(
                '#include <assert.h>\n'
                '#include "native/gpu_universal/intel_965_bind.h"\n'
                'extern bool (*tu1_get_transfer(void))(void *, const I965Probe *, bool);\n'
                'int main(void) {\n'
                '    assert(tu1_get_transfer() == i965_sync_identity_pages);\n'
                '    return 0;\n'
                '}\n',
                encoding="utf-8",
            )
            o1 = Path(work) / f"sync_tu1-{bits}.o"
            o2 = Path(work) / f"sync_tu2-{bits}.o"
            ob = Path(work) / f"gpu_intel_blt-{bits}.o"
            for src, obj in ((tu1, o1), (tu2, o2), (ROOT / "native/gpu_universal/gpu_intel_blt.c", ob)):
                subprocess.run([cc, f"-m{bits}", "-O2", "-Wall", "-Wextra", "-Werror",
                                "-iquote", "pc", "-I.", "-c", str(src), "-o", str(obj)],
                               cwd=ROOT, check=True, timeout=60)
            mt_exe = Path(work) / f"sync_multi_tu-{bits}.exe"
            subprocess.run([cc, f"-m{bits}", str(o1), str(o2), str(ob), "-o", str(mt_exe)],
                           cwd=ROOT, check=True, timeout=60)
            programs.append((mt_exe, "sync_multi_tu", bits))
        for exe, name, bits in programs:
            subprocess.run([exe], check=True, timeout=10)
            print(f"PASS {name} ({bits}-bit host)")


if __name__ == "__main__":
    main()
