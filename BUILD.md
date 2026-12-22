# Build Fenix86 on your own PC

Local build only. This experimental software is provided as is, without warranty to the extent permitted by law. Building, installing or running it can cause data loss or damage. Back up your data first.

You assume the risks of your own actions. You are responsible for checking that you have permission to obtain, build, use and redistribute each component. Third-party terms still apply. The build downloads code and firmware and runs build scripts on your computer. Review the sources, patches and licenses before continuing. No permission to redistribute the resulting image is implied.

To the fullest extent allowed by applicable law, the authors and contributors disclaim liability for loss or damage arising from use of this project. Nothing here excludes mandatory rights or liability that cannot lawfully be excluded, or alters any applicable license.

## Prerequisites

Use 64-bit Windows with Git for Windows (including Git Bash), curl, PowerShell 7 (`pwsh` on PATH), Python 3.13 with Tcl/Tk, LLVM 23.1.4 and the Windows SDK with MSVC linker support. Install the Python packages in your local environment.

```powershell
py -3 -m pip install Pillow==12.3.0 pycdlib==1.14.0
```

For the drivers, provide an authorized local Windows 98 DDK, Open Watcom v2 (tested with the August 1 snapshot) and MinGW-w64 headers (MSYS2 UCRT64 including the ddk folder). Check the licenses before obtaining these tools. The builder does not supply Microsoft development kits, operating systems or games. Use a standard user account and a short local output path. Allow at least 12 GB free.

## Build

1. Download the source ZIP from **Code** or clone the main branch. Extract it locally. Read [the build notice](BUILD-NOTICE.md), [dependency lock](local-build/inputs.json), licenses and patches. Only proceed if the components and the intended use are permitted.
2. Open **Build.cmd**. Set a new empty output folder outside this checkout, a separate cache and the installed tool directories. The LLVM path must contain clang.exe. Choose the DDK root and the MinGW include directory containing windows.h.
3. Confirm the notice and choose **Build**. The local process downloads dependencies, validates pinned hashes or revisions, applies source changes and runs the toolchains. It does not flash a drive. If a check fails, keep the log and retry in a new empty folder. Never ignore a checksum error.
4. After success, look for work/fenix86-installer-universal.img, work/fenix86-live-usb.img and work/fenix86-drivers.iso. Keep the output private. The original source checkout remains separate from the reconstructed source tree and binaries.

### Command line

After reading the notice, adjust the paths for your machine.

```powershell
py -3 build_local.py D:/LocalBuild/fenix86 --cache D:/LocalCache/fenix86 --llvm C:/LLVM/bin --watcom C:/WATCOM --ddk C:/98DDK --headers C:/msys64/ucrt64/include --accept-local-risks
```

Use `--prepare-only` for the initial source reconstruction or `--firmware-only` to stop before the driver and media stages. External source archives may contain third-party binaries. The builder checks downloaded bytes against the dependency lock. These checks do not grant rights to the files.

## Source and redistribution

The project distributes source and changes. Source additions are under local-build/additions. Text patches under local-build/patches use one-based inclusive source line ranges and literal inserted text. The builder checks the resulting files by SHA-256. Driver-specific patches are under drivers. Consult the license and attribution files in this repository and in the original upstream distributions. Never commit your cache, DDK, generated tree or media. Independently review all distribution rights and corresponding source obligations before sharing any output.

GPU firmware comes from the kernel.org linux-firmware archive and Nouveau sources. Consult [the GPU input list](gpu-inputs.json). Review the AMD microcode and NVIDIA firmware terms in particular. Local generation does not establish that any particular use or redistribution is authorized.
