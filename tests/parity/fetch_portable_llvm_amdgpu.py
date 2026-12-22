"""Download, SHA-256 verify, and extract isolated portable LLVM 23.1.7 (AMDGPU/R600) from official MSYS2 ucrt64."""
from hashlib import sha256
import io
import json
from pathlib import Path
import subprocess
import tarfile
import urllib.request

BASE_URL = "https://repo.msys2.org/mingw/ucrt64/"
DEST_BIN = Path(__file__).resolve().parents[2] / "work/wysedos-parity/tools/llvm-amdgpu/bin"
RECEIPT  = Path(__file__).resolve().parents[2] / "work/wysedos-parity/tools/llvm-amdgpu/provenance.json"
ZSTD     = r"C:\msys64\usr\bin\zstd.exe"

PACKAGES = [
    ("mingw-w64-ucrt-x86_64-llvm-tools-23.1.7-1-any.pkg.tar.zst",
     "fc647fcc8edf7dd443747c842be3f4170edf91802ff28734cb0732fc881eb519",
     ("ucrt64/bin/llvm-mc.exe", "ucrt64/bin/llvm-objdump.exe")),
    ("mingw-w64-ucrt-x86_64-llvm-libs-23.1.7-1-any.pkg.tar.zst",
     "0ab6cab05285a0f45def5f555a2e7566d19730a2503515c0eaa999d729c46ada",
     (".dll",)),
    ("mingw-w64-ucrt-x86_64-gcc-libs-16.2.0-7-any.pkg.tar.zst",
     "6bbbd0cf94d8dbfae242d87f540d6a69623208cb1c63183cace0e9e1bb702786",
     (".dll",)),
    ("mingw-w64-ucrt-x86_64-libwinpthread-14.0.0.r777.g38da246f8-2-any.pkg.tar.zst",
     "521ff237e112e56378d0a29457e88dabdccc1d8d1718d26cd813ab22e25ea875",
     (".dll",)),
    ("mingw-w64-ucrt-x86_64-zstd-1.6.0-1-any.pkg.tar.zst",
     "d3595d9ea9f2f8dc40c497c7386a4a666479833d9b46cc3a4ea8b70cf524e0e5",
     (".dll",)),
    ("mingw-w64-ucrt-x86_64-zlib-1.4-2-any.pkg.tar.zst",
     "172541cf5e2391a402f092104988699b0163129d22be1d6b4b201bfb84af6fcf",
     (".dll",)),
    ("mingw-w64-ucrt-x86_64-libffi-3.8.3-1-any.pkg.tar.zst",
     "b34142533d04a900377450afd19f634a520cb2bd22d44ab42bdd6de4c35191f5",
     (".dll",)),
    ("mingw-w64-ucrt-x86_64-libxml2-2.15.4-3-any.pkg.tar.zst",
     "e774c85139c004ce9b4085474d6b3450526c718d2e8c555a87e47adc11f376b1",
     (".dll",)),
    ("mingw-w64-ucrt-x86_64-libiconv-1.19.1-1-any.pkg.tar.zst",
     "8a45dc317a285a036bddd79e01505d67b79e44ff49fc3f6e7177a5ea98d098cf",
     (".dll",)),
    ("mingw-w64-ucrt-x86_64-xz-5.8.5-1-any.pkg.tar.zst",
     "7e4c5483916e2e8419c0804a570ddc1cf1e437f4ec88e245d8c4ebad8e30102d",
     (".dll",)),
]


def main():
    DEST_BIN.mkdir(parents=True, exist_ok=True)
    verified = []
    for fname, expected_sha, wanted in PACKAGES:
        url = BASE_URL + fname
        print(f"Fetching {fname} ...")
        req = urllib.request.Request(url, headers={"User-Agent": "Fenix86-Portable-Fetch/1.0"})
        data = urllib.request.urlopen(req, timeout=120).read()
        got_sha = sha256(data).hexdigest()
        if got_sha != expected_sha:
            raise RuntimeError(f"SHA-256 mismatch for {fname}: got {got_sha}, expected {expected_sha}")
        raw_tar = subprocess.check_output([ZSTD, "-d", "-c"], input=data)
        tf = tarfile.open(fileobj=io.BytesIO(raw_tar), mode="r:")
        extracted = []
        for m in tf.getmembers():
            if not m.isfile() or not m.name.startswith("ucrt64/bin/"):
                continue
            if any(m.name == w or m.name.endswith(w) for w in wanted):
                out_path = DEST_BIN / Path(m.name).name
                out_path.write_bytes(tf.extractfile(m).read())
                extracted.append(out_path.name)
        verified.append({"package": fname, "url": url, "sha256": got_sha, "extracted": extracted})
        print(f"  OK sha256={got_sha[:16]}... extracted={extracted}")

    llvm_mc = DEST_BIN / "llvm-mc.exe"
    ver = subprocess.check_output([str(llvm_mc), "--version"], text=True, timeout=15)
    print(ver)
    if "amdgcn" not in ver:
        raise RuntimeError("llvm-mc.exe does not list amdgcn target!")
    RECEIPT.write_text(json.dumps({
        "origin": BASE_URL,
        "packages": verified,
        "llvm_mc_version": ver.strip().splitlines(),
    }, indent=2) + "\n", encoding="ascii")
    print(f"PORTABLE LLVM-AMDGPU READY & VERIFIED: {RECEIPT}")


if __name__ == "__main__":
    main()
