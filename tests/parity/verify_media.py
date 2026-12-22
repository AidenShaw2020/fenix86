"""Compile and execute ACTIVE native/media.c behavioral & negative-boundary tests on IA-32 & x64."""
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

    includes = ["-nostdlibinc", "-I", str(ROOT / "efi/libc/include"), "-I", str(ROOT / "native"), "-I", str(ROOT / "pc"), "-I", str(ROOT / "efi/platform")]

    results = {}
    with TemporaryDirectory(prefix="media-", dir=HERE) as folder:
        temp = Path(folder)
        for width, (machine, *arch) in prior.ARCHES.items():
            mobj = temp / f"{width}-media.obj"
            prior.compile(ROOT / "native/media.c", mobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            tobj = temp / f"{width}-test.obj"
            prior.compile(HERE / "test_media.c", tobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            exe = temp / f"media-{width}.exe"
            opts = ("-safeseh:no",) if machine == "x86" else ()
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{exe}", mobj, tobj,
                      prior.SDK / machine / "kernel32.lib")
            subprocess.run([exe], cwd=temp, check=True, timeout=10)
            results[width] = {"executed": True, "executable_sha256": digest(exe)}

    receipt = HERE / "verified-media.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": ["native/media.c"],
        "tests": [
            "persistent_identity_512_4k_and_tail_reject",
            "media_init_overlay_mib_overflow_reject",
            "emmc_volatile_overlay_and_persistent_mode_conflict",
            "emmc_persistent_partial_sector_eof_and_io_error",
            "fatfs_ram_disk_rw_and_null_guards",
            "storage_read_page_4kn_cache_and_oob",
        ],
        "targets": results,
    }, indent=2) + "\n", encoding="ascii")
    print(f"PASS MEDIA (native/media.c on IA-32 & x64): {receipt}")


if __name__ == "__main__":
    main()
