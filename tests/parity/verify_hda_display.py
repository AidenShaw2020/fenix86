"""Compile and execute ACTIVE native/hda_display.c ELD/InfoFrame/AMD verb tests on IA-32 & x64."""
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

    includes = ["-nostdlibinc", "-I", str(ROOT / "efi/libc/include"), "-I", str(ROOT / "native")]

    results = {}
    with TemporaryDirectory(prefix="hda-disp-", dir=HERE) as folder:
        temp = Path(folder)
        for width, (machine, *arch) in prior.ARCHES.items():
            hobj = temp / f"{width}-hda_display.obj"
            prior.compile(ROOT / "native/hda_display.c", hobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            tobj = temp / f"{width}-test.obj"
            prior.compile(HERE / "test_hda_display.c", tobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            exe = temp / f"hda-disp-{width}.exe"
            opts = ("-safeseh:no",) if machine == "x86" else ()
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{exe}", hobj, tobj,
                      prior.SDK / machine / "kernel32.lib")
            subprocess.run([exe], cwd=temp, check=True, timeout=10)
            results[width] = {"executed": True, "executable_sha256": digest(exe)}

    receipt = HERE / "verified-hda-display.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": ["native/hda_display.c"],
        "tests": [
            "hda_display_null_verb_guards",
            "eld_rev2_hdmi_dp_parser_and_monitor_id",
            "cea861_hdmi_audio_infoframe_checksum",
            "amd_radeon_vendor_verbs_and_sink_index_restore",
        ],
        "targets": results,
    }, indent=2) + "\n", encoding="ascii")
    print(f"PASS HDA DISPLAY (native/hda_display.c on IA-32 & x64): {receipt}")


if __name__ == "__main__":
    main()
