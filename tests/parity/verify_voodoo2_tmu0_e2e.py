"""Compile and run end-to-end Voodoo2 TMU0 textured triangle pixel verification (P82)."""
from hashlib import sha256
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
CLANG = r"C:\Program Files\LLVM\bin\clang.exe"


def main():
    voodoo_srcs = sorted(str(p) for p in (ROOT / "pc/voodoo/86box").glob("*.c"))
    srcs = [
        str(HERE / "test_voodoo2_tmu0_e2e.c"),
        str(ROOT / "pc/voodoo2.c"),
        str(ROOT / "pc/voodoo2_virgl.c"),
        str(ROOT / "native/render.c"),
        *voodoo_srcs,
    ]
    includes = [
        "-I", str(ROOT / "pc"),
        "-I", str(ROOT / "pc/voodoo/86box"),
        "-I", str(ROOT / "native"),
        "-I", str(ROOT / "native/gpu_universal"),
    ]
    with TemporaryDirectory(prefix="voodoo2-tmu0-e2e-", dir=HERE) as td:
        exe = Path(td) / "voodoo2-tmu0-e2e.exe"
        cmd = [
            CLANG, "-O2", "-std=gnu11", "-Wno-everything",
            "-DVOODOO_PORT_NO_JIT=1", "-DFENIX86_BUILD=1",
            *includes, *srcs, "-o", str(exe),
        ]
        subprocess.run(cmd, check=True)
        out = subprocess.check_output([str(exe)], text=True, timeout=15)
        print(out.strip(), flush=True)
        receipt = HERE / "verified-voodoo2-tmu0-e2e.json"
        receipt.write_text(json.dumps({
            "passed": True,
            "executable_sha256": sha256(exe.read_bytes()).hexdigest(),
            "output": out.strip(),
        }, indent=2) + "\n", encoding="ascii")
        print(f"VERIFIED: {receipt}", flush=True)


if __name__ == "__main__":
    main()
