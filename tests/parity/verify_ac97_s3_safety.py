"""Compile and execute ACTIVE native/ac97.c S3/BME behavioral tests on IA-32 & x64 (P105)."""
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

    active_sources = [ROOT / "native/ac97.c"]
    includes = [
        "-nostdlibinc",
        "-I", str(HERE / "s3-mock-inc"),
        "-I", str(ROOT / "efi/libc/include"),
        "-I", str(ROOT / "pc"),
        "-I", str(ROOT / "native"),
    ]

    results = {}
    with TemporaryDirectory(prefix="ac97-s3-", dir=HERE) as folder:
        temp = Path(folder)
        # Copy unmodified native/ac97.c into temp so #include "x86.h" resolves to s3-mock-inc/x86.h
        ac97_copy = temp / "ac97.c"
        ac97_copy.write_bytes((ROOT / "native/ac97.c").read_bytes())
        for width, (machine, *arch) in prior.ARCHES.items():
            objs = []
            for src in [ac97_copy]:
                out = temp / f"{width}-{src.stem}.obj"
                prior.compile(src, out, *arch, "-O2", "-ffreestanding",
                              "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
                objs.append(out)
            tobj = temp / f"{width}-test.obj"
            prior.compile(HERE / "test_ac97_s3_safety.c", tobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            exe = temp / f"ac97-s3-{width}.exe"
            opts = ("-safeseh:no",) if machine == "x86" else ("-base:0x10000000", "-dynamicbase:no")
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{exe}", *objs, tobj,
                      prior.SDK / machine / "kernel32.lib")
            subprocess.run([exe], cwd=temp, check=True, timeout=10)
            results[width] = {"executed": True, "executable_sha256": digest(exe)}

    receipt = HERE / "verified-ac97-s3-safety.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": [str(p.relative_to(ROOT)).replace("\\", "/") for p in active_sources],
        "scenarios_tested": [
            "init codec-ready timeout clears PCI Bus Mastering",
            "init PCM_OUT reset timeout clears PCI Bus Mastering",
            "S3 suspend BME-clear failure restores CONTROL=1 and keeps stopped=false",
            "S3 suspend -> S3 resume -> audio pump succeeds",
            "S3 resume codec timeout disables BME and clears output=0 (zero I/O ops on pump)",
            "S3 resume PCI ID mismatch clears output=0 (zero I/O ops on pump)",
        ],
        "targets": results,
    }, indent=2) + "\n", encoding="ascii")
    print(f"PASS AC97 S3 SAFETY (native/ac97.c on IA-32 & x64): {receipt}")


if __name__ == "__main__":
    main()
