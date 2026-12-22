"""Compile & run behavioral S3 suspend/rollback tests against actual native/laptop/suspend.c (IA-32 & x64)."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
UACPI = Path(os.environ.get("FENIX86_UACPI_DIR", ROOT / "work/uacpi-7.0.0"))
CLANG = Path("C:/Program Files/LLVM/bin/clang.exe")
OUT = ROOT / "tests/parity/verified-s3-suspend-rollback.json"


def run_arch(arch: str, target: str) -> str:
    with tempfile.TemporaryDirectory(prefix=f"s3-rollback-{arch}-", dir=str(ROOT / "tests/parity")) as tmp:
        exe = Path(tmp) / f"s3-rollback-{arch}.exe"
        cmd = [
            str(CLANG), f"--target={target}",
            "-O2", "-Wall", "-Wextra", "-Werror",
            f"-I{ROOT / 'tests/parity/s3-mock-inc'}",
            f"-I{ROOT / 'native'}",
            f"-I{UACPI / 'include'}",
            f"-I{ROOT / 'pc'}",
            str(ROOT / "native/laptop/suspend.c"),
            str(ROOT / "tests/parity/test_s3_suspend_rollback.c"),
            "-o", str(exe),
        ]
        subprocess.check_call(cmd)
        out = subprocess.check_output([str(exe)], text=True, timeout=15).strip()
        assert "PASS S3 SUSPEND/ROLLBACK BEHAVIORAL SUITE (10/10" in out, out
        return out


def main():
    results = {}
    for arch, target in (("ia32", "i686-pc-windows-msvc"), ("x64", "x86_64-pc-windows-msvc")):
        results[arch] = run_arch(arch, target)
    OUT.write_text(json.dumps({"passed": True, "architectures": results}, indent=2) + "\n", encoding="ascii")
    print(f"PASS ACTIVE S3 SUSPEND/ROLLBACK (10/10 scenarios on IA-32 & x64): {OUT}")


if __name__ == "__main__":
    main()
