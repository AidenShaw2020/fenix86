"""Build standalone native Windows iga64.exe from official intel/intel-graphics-compiler visa/iga."""
from concurrent.futures import ThreadPoolExecutor, as_completed
import json
import os
from pathlib import Path
import subprocess

CLANGXX = r"C:\Program Files\LLVM\bin\clang++.exe"
SRC_ROOT = Path(__file__).resolve().parents[2] / "work/wysedos-parity/tools/intel-iga-src/visa/iga"
OUT_DIR = Path(__file__).resolve().parents[2] / "work/wysedos-parity/tools/intel-iga"
OBJ_DIR = OUT_DIR / "obj"
BIN_DIR = OUT_DIR / "bin"
GEN_DIR = OUT_DIR / "gen"


def main():
    OBJ_DIR.mkdir(parents=True, exist_ok=True)
    BIN_DIR.mkdir(parents=True, exist_ok=True)
    GEN_DIR.mkdir(parents=True, exist_ok=True)

    commit = subprocess.check_output(
        ["git", "-C", str(SRC_ROOT.parent.parent), "rev-parse", "--short", "HEAD"], text=True
    ).strip()
    (GEN_DIR / "IGAVersionSuffix.h").write_text(
        f'#pragma once\n#define IGA_VERSION_SUFFIX "-{commit}"\n', encoding="ascii"
    )

    ged_root = SRC_ROOT / "GEDLibrary/GED_external"
    iga_lib = SRC_ROOT / "IGALibrary"
    iga_exe = SRC_ROOT / "IGAExe"

    ged_srcs = sorted(
        list((ged_root / "Source/ged/xcoder").glob("*.cpp"))
        + list((ged_root / "Source/common").glob("*.cpp"))
        + list((ged_root / "build/autogen-intel64").glob("*.cpp"))
    )
    iga_lib_srcs = sorted(p for p in iga_lib.rglob("*.cpp"))
    iga_exe_srcs = sorted(p for p in iga_exe.glob("*.cpp"))

    common_flags = [
        CLANGXX, "-std=c++17", "-O2", "-c",
        "-DTARGET_INTEL64", "-DGED_BUILDING_EXECUTABLE", "-DGED_external",
        "-DIGA_BUILDING_DLL=0", "-D_CONSOLE", "-D_LIB", "-D_CRT_SECURE_NO_WARNINGS",
        "-DNOMINMAX", "-DWIN32_LEAN_AND_MEAN",
        "-Wno-everything",
        "-I", str(GEN_DIR),
        "-I", str(ged_root / "build/autogen-intel64"),
        "-I", str(ged_root / "Source/common"),
        "-I", str(ged_root / "Source/ged"),
        "-I", str(ged_root / "Source"),
        "-I", str(SRC_ROOT.parent.parent / "inc"),
        "-I", str(iga_lib),
        "-I", str(iga_lib / "api"),
        "-I", str(iga_exe),
    ]

    all_srcs = ged_srcs + iga_lib_srcs + iga_exe_srcs
    print(f"Compiling {len(all_srcs)} C++ files ({len(ged_srcs)} GED, {len(iga_lib_srcs)} IGALib, {len(iga_exe_srcs)} IGAExe)...")

    objs = []
    tasks = []
    for idx, src in enumerate(all_srcs):
        obj = OBJ_DIR / f"{idx:03d}-{src.stem}.obj"
        objs.append(obj)
        if not obj.exists():
            tasks.append((src, obj))

    def compile_one(pair):
        src, obj = pair
        cmd = [*common_flags, str(src), "-o", str(obj)]
        p = subprocess.run(cmd, capture_output=True, text=True)
        if p.returncode != 0:
            raise RuntimeError(f"Compile failed for {src}:\n{p.stderr[:1200]}")
        return obj

    with ThreadPoolExecutor(max_workers=os.cpu_count() or 8) as ex:
        futs = [ex.submit(compile_one, t) for t in tasks]
        done = 0
        for f in as_completed(futs):
            f.result()
            done += 1
            if done % 25 == 0 or done == len(tasks):
                print(f"  compiled {done}/{len(tasks)}")

    exe = BIN_DIR / "iga64.exe"
    print(f"Linking {exe}...")
    subprocess.run([CLANGXX, "-O2", *[str(o) for o in objs], "-o", str(exe)], check=True)

    ver = subprocess.check_output([str(exe), "-h"], text=True, stderr=subprocess.STDOUT)
    print(ver[:700])
    (OUT_DIR / "provenance.json").write_text(json.dumps({
        "origin": "https://github.com/intel/intel-graphics-compiler.git",
        "commit": commit,
        "built_binary": str(exe),
        "compiler": CLANGXX,
    }, indent=2) + "\n", encoding="ascii")
    print(f"NATIVE WINDOWS INTEL IGA64 BUILT & VERIFIED: {exe}")


if __name__ == "__main__":
    main()
