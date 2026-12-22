"""Compile and execute ACTIVE native/efi_final_map.c behavioral & negative tests on IA-32 & x64."""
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

    includes = ["-nostdlibinc", "-I", str(ROOT / "efi/libc/include"), "-I", str(ROOT / "native"), "-I", str(ROOT / "efi/include")]

    results = {}
    with TemporaryDirectory(prefix="efi-map-", dir=HERE) as folder:
        temp = Path(folder)
        for width, (machine, *arch) in prior.ARCHES.items():
            eobj = temp / f"{width}-efi_final_map.obj"
            prior.compile(ROOT / "native/efi_final_map.c", eobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            tobj = temp / f"{width}-test.obj"
            prior.compile(HERE / "test_efi_final_map.c", tobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            exe = temp / f"efi-map-{width}.exe"
            opts = ("-safeseh:no",) if machine == "x86" else ()
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{exe}", eobj, tobj,
                      prior.SDK / machine / "kernel32.lib")
            subprocess.run([exe], cwd=temp, check=True, timeout=10)
            results[width] = {"executed": True, "executable_sha256": digest(exe)}

    receipt = HERE / "verified-efi-final-map.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": ["native/efi_final_map.c"],
        "tests": [
            "efi_final_map_null_guards",
            "exit_boot_services_retry_and_fnv1a_tamper_detect",
            "runtime_attribute_and_page_overflow_reject",
        ],
        "targets": results,
    }, indent=2) + "\n", encoding="ascii")
    print(f"PASS EFI FINAL MAP (native/efi_final_map.c on IA-32 & x64): {receipt}")


if __name__ == "__main__":
    main()
