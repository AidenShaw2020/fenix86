"""Compile and execute ACTIVE native/settings.c, native/ac97.c & native/rtl8168.c tests on IA-32 & x64."""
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

    active_sources = [
        ROOT / "native/settings.c",
        ROOT / "native/ac97.c",
        ROOT / "native/rtl8168.c",
    ]
    includes = ["-nostdlibinc", "-I", str(ROOT / "efi/libc/include"), "-I", str(ROOT / "native"), "-I", str(ROOT / "pc")]

    results = {}
    with TemporaryDirectory(prefix="set-ac97-rtl-", dir=HERE) as folder:
        temp = Path(folder)
        for width, (machine, *arch) in prior.ARCHES.items():
            objs = []
            for src in active_sources:
                out = temp / f"{width}-{src.stem}.obj"
                prior.compile(src, out, *arch, "-O2", "-ffreestanding",
                              "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
                objs.append(out)
            tobj = temp / f"{width}-test.obj"
            prior.compile(HERE / "test_settings_ac97_rtl8168.c", tobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            exe = temp / f"set-ac97-rtl-{width}.exe"
            opts = ("-safeseh:no",) if machine == "x86" else ()
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{exe}", *objs, tobj,
                      prior.SDK / machine / "kernel32.lib")
            subprocess.run([exe], cwd=temp, check=True, timeout=10)
            results[width] = {"executed": True, "executable_sha256": digest(exe)}

    receipt = HERE / "verified-settings-ac97-rtl8168.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": ["native/settings.c", "native/ac97.c", "native/rtl8168.c"],
        "tests": [
            "settings_identity_dual_slot_crc_fallback_and_readback_abort",
            "ac97_null_guards_and_unattached_s3",
            "rtl8168_null_card_and_failed_init_pci_command_restore",
        ],
        "targets": results,
    }, indent=2) + "\n", encoding="ascii")
    print(f"PASS SETTINGS + AC97 + RTL8168 (IA-32 & x64): {receipt}")


if __name__ == "__main__":
    main()
