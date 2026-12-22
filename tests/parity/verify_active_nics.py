"""Compile and execute ACTIVE native/igc.c, native/rtl8125.c, native/tg3.c on IA-32 & x64."""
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
        ROOT / "native/igc.c", ROOT / "native/rtl8125.c", ROOT / "native/tg3.c",
        ROOT / "native/usb_rndis.c", ROOT / "native/usb_asix.c", ROOT / "native/usb_ax88179.c",
    ]
    includes = ["-nostdlibinc", "-I", str(ROOT / "efi/libc/include"), "-I", str(ROOT / "pc"), "-I", str(ROOT / "native")]

    results = {}
    with TemporaryDirectory(prefix="active-nics-", dir=HERE) as folder:
        temp = Path(folder)
        for width, (machine, *arch) in prior.ARCHES.items():
            objs = []
            for src in active_sources:
                out = temp / f"{width}-{src.stem}.obj"
                prior.compile(src, out, *arch, "-O2", "-ffreestanding",
                              "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
                objs.append(out)
            tobj = temp / f"{width}-test.obj"
            prior.compile(HERE / "test_active_nics.c", tobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            exe = temp / f"active-nics-{width}.exe"
            opts = ("-safeseh:no",) if machine == "x86" else ()
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{exe}", *objs, tobj,
                      prior.SDK / machine / "kernel32.lib")
            subprocess.run([exe], cwd=temp, check=True, timeout=10)
            results[width] = {"executed": True, "executable_sha256": digest(exe)}

    receipt = HERE / "verified-active-nics.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": [str(p.relative_to(ROOT)).replace("\\", "/") for p in active_sources],
        "families_tested": ["Intel I225/I226 (igc)", "Realtek RTL8125/8125B/8126", "Broadcom NetXtreme BCM57xx (tg3)"],
        "targets": results,
    }, indent=2) + "\n", encoding="ascii")
    print(f"PASS ACTIVE NIC DRIVERS (igc, rtl8125, tg3 on IA-32 & x64): {receipt}")


if __name__ == "__main__":
    main()
