"""Compile and execute ACTIVE native/media.c, native/ahci.c, native/nvme.c on IA-32 & x64 (P104)."""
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

    active_sources = [ROOT / "native/media.c", ROOT / "native/ahci.c", ROOT / "native/nvme.c"]
    includes = [
        "-nostdlibinc",
        "-I", str(HERE / "s3-mock-inc"),
        "-I", str(ROOT / "efi/libc/include"),
        "-I", str(ROOT / "pc"),
        "-I", str(ROOT / "native"),
        "-I", str(ROOT / "efi/platform"),
    ]

    results = {}
    with TemporaryDirectory(prefix="storage-safety-", dir=HERE) as folder:
        temp = Path(folder)
        for width, (machine, *arch) in prior.ARCHES.items():
            objs = []
            for src in active_sources:
                out = temp / f"{width}-{src.stem}.obj"
                prior.compile(src, out, *arch, "-O2", "-ffreestanding",
                              "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
                objs.append(out)
            tobj = temp / f"{width}-test.obj"
            prior.compile(HERE / "test_storage_safety.c", tobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            exe = temp / f"storage-safety-{width}.exe"
            opts = ("-safeseh:no",) if machine == "x86" else ()
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{exe}", *objs, tobj,
                      prior.SDK / machine / "kernel32.lib")
            subprocess.run([exe], cwd=temp, check=True, timeout=10)
            results[width] = {"executed": True, "executable_sha256": digest(exe)}

    receipt = HERE / "verified-storage-safety.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": [str(p.relative_to(ROOT)).replace("\\", "/") for p in active_sources],
        "scenarios_tested": [
            "bare_storage_read_page NULL/OOB/overflow/non-4KiB-aligned-boundary/4KiB-cache/mid-read-error",
            "AHCI native test: delayed FR and BSY, short IDENTIFY once/twice, link change, no LBA48, stuck BSY, Slumber/Partial wake and timeout",
            "native/ahci.c read/write/settings/optical NULL+OOB zero-MMIO + post-S3-failure removed==true fail-closed",
            "native/nvme.c 4-ctrl scan + 4KiB read/write/settings NULL+OOB zero-sub + post-CFS failed==true fail-closed",
        ],
        "targets": results,
    }, indent=2) + "\n", encoding="ascii")
    print(f"PASS STORAGE SAFETY (media, ahci, nvme on IA-32 & x64): {receipt}")


if __name__ == "__main__":
    main()
