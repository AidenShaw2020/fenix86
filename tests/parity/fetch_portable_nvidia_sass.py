"""Download, SHA-256 verify, and extract official portable NVIDIA CUDA 12.8.1 ptxas + cuobjdump + nvdisasm."""
from hashlib import sha256
import io
import json
from pathlib import Path
import subprocess
import urllib.request
import zipfile

BASE = "https://developer.download.nvidia.com/compute/cuda/redist/"
DEST_BIN = Path(__file__).resolve().parents[2] / "work/wysedos-parity/tools/nvidia-sass/bin"
RECEIPT  = Path(__file__).resolve().parents[2] / "work/wysedos-parity/tools/nvidia-sass/provenance.json"

ARCHIVES = [
    ("cuda_cuobjdump/windows-x86_64/cuda_cuobjdump-windows-x86_64-12.8.90-archive.zip",
     "af6c4b7678cd9f3f3b8eeff7cc44f9d732bfacf70b1bdd03abccc25fec6c1ac1",
     ("cuobjdump.exe", "nvdisasm.exe")),
    ("cuda_nvcc/windows-x86_64/cuda_nvcc-windows-x86_64-12.8.93-archive.zip",
     "9fdc70b4271ed9aad4d64cd7076a7d96ec36512d074b9995fe638de669197391",
     ("ptxas.exe",)),
]


def main():
    DEST_BIN.mkdir(parents=True, exist_ok=True)
    verified = []
    for rel, expected_sha, wanted in ARCHIVES:
        url = BASE + rel
        print(f"Fetching {rel} ...")
        req = urllib.request.Request(url, headers={"User-Agent": "Fenix86-Portable-Fetch/1.0"})
        data = urllib.request.urlopen(req, timeout=240).read()
        got = sha256(data).hexdigest()
        if got != expected_sha:
            raise RuntimeError(f"SHA-256 mismatch for {rel}: got {got}, expected {expected_sha}")
        extracted = []
        with zipfile.ZipFile(io.BytesIO(data)) as zf:
            for name in zf.namelist():
                base = Path(name).name
                if base in wanted:
                    (DEST_BIN / base).write_bytes(zf.read(name))
                    extracted.append(base)
        verified.append({"archive": rel, "url": url, "sha256": got, "extracted": extracted})
        print(f"  OK sha256={got[:16]}... extracted={extracted}")

    ptxas_ver = subprocess.check_output([str(DEST_BIN / "ptxas.exe"), "--version"], text=True, timeout=15)
    cuobj_ver = subprocess.check_output([str(DEST_BIN / "cuobjdump.exe"), "--version"], text=True, timeout=15)
    print(ptxas_ver.strip())
    print(cuobj_ver.strip())
    RECEIPT.write_text(json.dumps({
        "origin": BASE + "redistrib_12.8.1.json",
        "archives": verified,
        "ptxas_version": ptxas_ver.strip().splitlines(),
        "cuobjdump_version": cuobj_ver.strip().splitlines(),
    }, indent=2) + "\n", encoding="ascii")
    print(f"PORTABLE NVIDIA PTXAS + CUOBJDUMP READY: {RECEIPT}")


if __name__ == "__main__":
    main()
