"""Verify active native/ohci.c bare_ohci_read() pipelined BOT on both IA-32 and x64."""
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CLANG = Path("C:/Program Files/LLVM/bin/clang.exe")
SRC = ROOT / "tests/parity/test_ohci_pipelined_read.c"
OUT_JSON = ROOT / "tests/parity/verified-ohci-pipelined-read.json"


def main():
    results = {}
    with tempfile.TemporaryDirectory(prefix="ohci-pipe-") as td:
        td = Path(td)
        for arch, target, extra in (
            ("ia32", "i686-pc-windows-msvc", []),
            ("x64", "x86_64-pc-windows-msvc", ["-Wl,/BASE:0x10000000,/DYNAMICBASE:NO,/HIGHENTROPYVA:NO"]),
        ):
            exe = td / f"test_ohci_{arch}.exe"
            cmd = [
                str(CLANG), "-target", target, "-O2", "-std=gnu11", "-Wall", "-Wextra",
                "-Wno-unused-function", "-I", str(ROOT / "native"),
                str(SRC), "-o", str(exe), *extra,
            ]
            subprocess.run(cmd, check=True)
            out = subprocess.check_output([str(exe)], text=True, timeout=15).strip()
            assert "PASS OHCI PIPELINED BOT READ" in out, out
            results[arch] = out
    receipt = {
        "ohci_c_sha256": hashlib.file_digest((ROOT / "native/ohci.c").open("rb"), "sha256").hexdigest(),
        "results": results,
    }
    OUT_JSON.write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(f"PASS OHCI PIPELINED BOT READ (IA-32 & x64): {OUT_JSON}", flush=True)


if __name__ == "__main__":
    main()
