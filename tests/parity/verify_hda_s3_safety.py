"""Compile and execute FULL UNMODIFIED native/hda.c S3/BME behavioral tests on IA-32 & x64 (P106)."""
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
        "-DFENIX86_LAPTOP_ACPI=1",
    ]

    results = {}
    with TemporaryDirectory(prefix="hda-s3-", dir=HERE) as folder:
        temp = Path(folder)
        # Copy unmodified native/hda.c into temp so #include "x86.h" resolves to s3-mock-inc/x86.h
        hda_copy = temp / "hda.c"
        hda_copy.write_bytes((ROOT / "native/hda.c").read_bytes())

        # Test-only fixture access in the same translation unit, after the unmodified driver.
        with hda_copy.open("a") as f:
            f.write("""
int mock_can_sense(unsigned id, unsigned node, unsigned caps) {
    HdaController *saved = command;
    static HdaController probe;
    command = &probe;
    probe.codec_ids[0] = id;
    int result = can_sense_analog(node, caps);
    command = saved;
    return result;
}
void mock_dock_sink(void) {
    output->route.link = HDA_DISPLAYPORT;
    output->route.length = 2;
    output->route.path[0].node = 6;
    output->route.path[1].node = 2;
}
int mock_sink_pending(void) {
    return !output && !display.s3_port && display.next_poll && display_muted && !output_handoff;
}
""")

        for width, (machine, *arch) in prior.ARCHES.items():
            o_hda = temp / f"{width}-hda.obj"
            prior.compile(hda_copy, o_hda, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            o_test = temp / f"{width}-test.obj"
            prior.compile(HERE / "test_hda_s3_safety.c", o_test, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            exe = temp / f"hda-s3-{width}.exe"
            opts = ("-safeseh:no",) if machine == "x86" else ()
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{exe}", o_hda, o_test,
                      prior.SDK / machine / "kernel32.lib")
            for mode in ("init_stuck_gctl", "init_no_codecs", "s3_lifecycle", "s5_dock",
                         "ich8_cached", "ich8_locked", "ich8_ready", "jack_reset"):
                subprocess.run([exe, mode], cwd=temp, check=True, timeout=10)
            results[width] = {"executed": True, "executable_sha256": digest(exe)}

    receipt = HERE / "verified-hda-s3-safety.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": ["native/hda.c"],
        "scenarios_tested": [
            "ICH8 No Snoop enabled, locked or already clear before DMA",
            "AD1984 headphone presence and trigger-only pin exclusions",
            "init_stuck_gctl: prepare_controller() fails without enabling PCI Bus Mastering",
            "init_no_codecs: STATESTS==0 fails without enabling PCI Bus Mastering",
            "s5_dock: digital output without saved S3 port stops DMA and rolls back to live sink discovery",
            "s3_lifecycle: AC97 suspend fail skips untouched HDA reset; valid S3 suspend clears BME; failed S3 resume (stuck GCTL) keeps BME==0 and clears output (zero pump MMIO)",
        ],
        "targets": results,
    }, indent=2) + "\n", encoding="ascii")
    print(f"PASS HDA S3 SAFETY (native/hda.c on IA-32 & x64): {receipt}")


if __name__ == "__main__":
    main()
