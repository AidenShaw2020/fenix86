"""Compile and execute hosted IA-32 & x64 behavioral tests for active native/rtl8125.c."""
import json
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent
LLVM = pathlib.Path(r"C:\Program Files\LLVM\bin")
import host_build as prior  # noqa: E402


def main() -> None:
    includes = [
        "-nostdlibinc",
        "-I", str(ROOT / "efi" / "libc" / "include"),
        "-I", str(ROOT / "pc"),
        "-I", str(ROOT / "native"),
    ]
    results = {}
    with tempfile.TemporaryDirectory(prefix="rtl8125-", dir=HERE) as td:
        temp = pathlib.Path(td)
        for name, arch, machine in [
            ("ia32", ["--target=i686-w64-windows-gnu", "-march=i586", "-mno-sse", "-mno-sse2"], "x86"),
            ("x64",  ["--target=x86_64-w64-windows-gnu", "-mno-red-zone"], "x64"),
        ]:
            obj = temp / f"{name}.obj"
            exe = temp / f"rtl8125-{name}.exe"
            prior.compile(HERE / "test_rtl8125_driver.c", obj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            k32 = pathlib.Path(r"C:\Program Files (x86)\Windows Kits\10\Lib")
            libs = sorted(k32.glob(f"*/um/{machine}/kernel32.lib"))
            if not libs:
                raise RuntimeError(f"kernel32.lib not found for {machine}")
            subprocess.run([
                LLVM / "lld-link.exe", "/subsystem:console", "/nodefaultlib",
                "/entry:start", f"/out:{exe}", str(obj), str(libs[-1]),
            ], cwd=ROOT, check=True, timeout=30)
            subprocess.run([str(exe)], cwd=temp, check=True, timeout=10)
            results[name] = "PASS (27 RTL8125/8126 assertions)"

    out = HERE / "verified-rtl8125-driver.json"
    out.write_text(json.dumps({"status": "PASS", "results": results}, indent=2) + "\n")
    print(f"PASS ACTIVE RTL8125/8126 DRIVER BEHAVIORAL TESTS (IA-32 & x64): {out}")


if __name__ == "__main__":
    main()
