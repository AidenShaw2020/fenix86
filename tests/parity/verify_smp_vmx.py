"""Compile and execute ACTIVE native/smp.c (IA-32 & x64) and native/vmx.c (x64) behavioral tests."""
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

    includes = ["-DFENIX86_BUILD", "-nostdlibinc", "-I", str(ROOT / "efi/libc/include"), "-I", str(ROOT / "native"), "-I", str(ROOT / "pc"), "-I", str(ROOT / "pc/i386")]

    results = {}
    with TemporaryDirectory(prefix="smp-vmx-", dir=HERE) as folder:
        temp = Path(folder)
        for width, (machine, *arch) in prior.ARCHES.items():
            sources = [ROOT / "native/smp.c"]
            if width == "x64":
                sources.append(ROOT / "native/vmx.c")
            objs = []
            for src in sources:
                out = temp / f"{width}-{src.stem}.obj"
                prior.compile(src, out, *arch, "-O2", "-ffreestanding",
                              "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
                objs.append(out)
            tobj = temp / f"{width}-test.obj"
            prior.compile(HERE / "test_smp_vmx.c", tobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            exe = temp / f"smp-vmx-{width}.exe"
            opts = ("-safeseh:no",) if machine == "x86" else ()
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{exe}", *objs, tobj,
                      prior.SDK / machine / "kernel32.lib")
            subprocess.run([exe], cwd=temp, check=True, timeout=10)
            results[width] = {"executed": True, "executable_sha256": digest(exe)}

    receipt = HERE / "verified-smp-vmx.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": ["native/smp.c", "native/vmx.c"],
        "tests": [
            "acpi_rsdp_rsdt_madt_lookup_checksum_and_mmio_reject",
            "trampoline_and_late_audio_null_guards",
            "vmx_step_reset_start_null_deref_guard",
        ],
        "targets": results,
    }, indent=2) + "\n", encoding="ascii")
    print(f"PASS SMP + VMX (IA-32 & x64): {receipt}")


if __name__ == "__main__":
    main()
