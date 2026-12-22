"""Compile and execute ACTIVE native/svm.c NULL-deref & unstarted-state safety tests on x64."""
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

    includes = ["-DFENIX86_BUILD", "-nostdlibinc", "-I", str(ROOT / "efi/libc/include"),
                "-I", str(ROOT / "native"), "-I", str(ROOT / "pc"), "-I", str(ROOT / "pc/i386")]
    machine, *arch = prior.ARCHES["x64"]

    with TemporaryDirectory(prefix="svm-null-", dir=HERE) as folder:
        temp = Path(folder)
        sobj = temp / "x64-svm.obj"
        prior.compile(ROOT / "native/svm.c", sobj, *arch, "-O2", "-ffreestanding",
                      "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
        tobj = temp / "x64-test.obj"
        prior.compile(HERE / "test_svm_null.c", tobj, *arch, "-O2", "-ffreestanding",
                      "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
        exe = temp / "svm-null-x64.exe"
        prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                  "-nodefaultlib", f"-out:{exe}", sobj, tobj,
                  prior.SDK / machine / "kernel32.lib")
        subprocess.run([exe], cwd=temp, check=True, timeout=10)
        sha = digest(exe)

    receipt = HERE / "verified-svm-null.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": ["native/svm.c"],
        "tests": ["svm_step_reset_start_null_deref_and_unstarted_guard"],
        "targets": {"x64": {"executed": True, "executable_sha256": sha}},
    }, indent=2) + "\n", encoding="ascii")
    print(f"PASS SVM NULL-DEREF GUARD (x64): {receipt}")


if __name__ == "__main__":
    main()
