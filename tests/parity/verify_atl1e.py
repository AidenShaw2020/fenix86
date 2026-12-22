"""Compile and execute ACTIVE native/atl1e.c behavioral & PCI-MMIO safety tests on IA-32 & x64."""
from hashlib import sha256
import importlib.util
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
ROOT = Path(__file__).resolve().parents[2]
BUILDER = ROOT / "tests/parity/host_build.py"


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def main():
    spec = importlib.util.spec_from_file_location("offline_build", BUILDER)
    prior = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(prior)

    includes = ["-nostdlibinc", "-I", str(ROOT / "efi/libc/include"), "-I", str(ROOT / "native"), "-I", str(ROOT / "pc")]

    results = {}
    with TemporaryDirectory(prefix="atl1e-", dir=HERE) as folder:
        temp = Path(folder)
        for width, (machine, *arch) in prior.ARCHES.items():
            aobj = temp / f"{width}-atl1e.obj"
            prior.compile(ROOT / "native/atl1e.c", aobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            tobj = temp / f"{width}-test.obj"
            prior.compile(HERE / "test_atl1e.c", tobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            exe = temp / f"atl1e-{width}.exe"
            opts = ("-safeseh:no",) if machine == "x86" else ("-base:0x10000000", "-dynamicbase:no")
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{exe}", aobj, tobj,
                      prior.SDK / machine / "kernel32.lib")
            subprocess.run([exe], cwd=temp, check=True, timeout=10)
            results[width] = {"executed": True, "executable_sha256": digest(exe)}

    receipt = HERE / "verified-atl1e.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": ["native/atl1e.c"],
        "tests": ["atl1e_pci_mmio_enable_before_read_restore_on_fail_and_null_guards"],
        "targets": results,
    }, indent=2) + "\n", encoding="ascii")
    print(f"PASS ATL1E (native/atl1e.c on IA-32 & x64): {receipt}")


if __name__ == "__main__":
    main()
