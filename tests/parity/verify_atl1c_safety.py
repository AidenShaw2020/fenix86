"""Compile and execute FULL UNMODIFIED native/atl1c.c behavioral tests on IA-32 & x64."""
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

    includes = [
        "-nostdlibinc",
        "-I", str(HERE / "s3-mock-inc"),
        "-I", str(ROOT / "efi/libc/include"),
        "-I", str(ROOT / "pc"),
        "-I", str(ROOT / "native"),
    ]

    results = {}
    with TemporaryDirectory(prefix="atl1c-safety-", dir=HERE) as folder:
        temp = Path(folder)
        atl1c_copy = temp / "atl1c.c"
        atl1c_copy.write_bytes((ROOT / "native/atl1c.c").read_bytes())

        for width, (machine, *arch) in prior.ARCHES.items():
            o_nic = temp / f"{width}-atl1c.obj"
            prior.compile(atl1c_copy, o_nic, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            o_test = temp / f"{width}-test.obj"
            prior.compile(HERE / "test_atl1c_safety.c", o_test, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            exe = temp / f"atl1c-safety-{width}.exe"
            opts = ("-safeseh:no",) if machine == "x86" else ("-base:0x10000000", "-dynamicbase:no")
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{exe}", o_nic, o_test,
                      prior.SDK / machine / "kernel32.lib")
            subprocess.run([exe], cwd=temp, check=True, timeout=10)
            results[width] = {"executed": True, "executable_sha256": digest(exe)}

    receipt = HERE / "verified-atl1c-safety.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": ["native/atl1c.c"],
        "scenarios_tested": [
            "invalid MAC fails attach with 0 Bus-Master enables",
            "stuck MASTER reset fails attach with 0 Bus-Master enables",
            "valid attach enables PCI Bus Mastering only after TX/RX rings are programmed",
            "RX wrap, FCS removal, length, error and index checks",
            "valid TX frame accepted + S3 drain/stop/restart restores rings before BME",
        ],
        "targets": results,
    }, indent=2) + "\n", encoding="ascii")
    print(f"PASS ATL1C SAFETY (native/atl1c.c on IA-32 & x64): {receipt}")


if __name__ == "__main__":
    main()
