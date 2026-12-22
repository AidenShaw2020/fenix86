# SPDX-License-Identifier: GPL-3.0-or-later
"""Test virtual optical DMA in guest-only memory without a physical drive."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
with tempfile.TemporaryDirectory() as folder:
    exe = Path(folder) / "atapi_dma.exe"
    compiler = os.environ.get("CC", "clang")
    flags = ["-std=gnu11", "-O2", "-Iefi/platform", "-Ipc"]
    # The unrelated legacy filename adapter in ide.c passes FIL to a BlockDev API.
    # Keep its diagnostic visible when compiling the whole translation unit.
    if "clang" in Path(compiler).name.lower():
        flags.append("-Wno-error=incompatible-pointer-types")
    subprocess.run([compiler, *flags, "native/tests/atapi_dma.c", "-o", str(exe)],
                   cwd=root, check=True)
    subprocess.run([str(exe)], check=True, timeout=15)
