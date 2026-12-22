"""Compile and execute ACTIVE native/usb_audio.c behavioral & negative-boundary tests on IA-32 & x64."""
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

    active_sources = [ROOT / "native/usb_audio.c"]
    includes = ["-nostdlibinc", "-I", str(ROOT / "efi/libc/include"), "-I", str(ROOT / "native")]

    results = {}
    with TemporaryDirectory(prefix="usb-audio-", dir=HERE) as folder:
        temp = Path(folder)
        for width, (machine, *arch) in prior.ARCHES.items():
            objs = []
            for src in active_sources:
                out = temp / f"{width}-{src.stem}.obj"
                prior.compile(src, out, *arch, "-O2", "-ffreestanding",
                              "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
                objs.append(out)
            tobj = temp / f"{width}-test.obj"
            prior.compile(HERE / "test_usb_audio.c", tobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            exe = temp / f"usb-audio-{width}.exe"
            opts = ("-safeseh:no",) if machine == "x86" else ()
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{exe}", *objs, tobj,
                      prior.SDK / machine / "kernel32.lib")
            subprocess.run([exe], cwd=temp, check=True, timeout=10)
            results[width] = {"executed": True, "executable_sha256": digest(exe)}

    receipt = HERE / "verified-usb-audio.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": ["native/usb_audio.c"],
        "tests": [
            "uac1_async_descriptor_and_malformed",
            "feedback_rate_q10_14_and_q16_16_bounds",
            "pcm_expand_canary_and_phase_accumulator",
            "uac2_hs_descriptors_clock_and_rates",
        ],
        "targets": results,
    }, indent=2) + "\n", encoding="ascii")
    print(f"PASS USB AUDIO (native/usb_audio.c on IA-32 & x64): {receipt}")


if __name__ == "__main__":
    main()
