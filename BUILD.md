# Build Fenix86 on your own PC

Local build only. This experimental software is provided as is, without warranty to the extent permitted by law. Building, installing or running it can cause data loss or damage. Back up your data first.

You assume the risks of your own actions. You are responsible for checking that you have permission to obtain, build, use and redistribute each component. Third-party terms still apply. The build downloads code and firmware and runs build scripts on your computer. Review the sources, patches and licenses before continuing. No permission to redistribute the resulting image is implied.

To the fullest extent allowed by applicable law, the authors and contributors disclaim liability for loss or damage arising from use of this project. Nothing here excludes mandatory rights or liability that cannot lawfully be excluded, or alters any applicable license.

## Start with the Windows wizard

[Download the Windows x64 builder](https://github.com/AidenShaw2020/fenix86/releases/download/builder-v1.1.0/Fenix86-Builder.exe). The EXE contains the wizard, branding and build guide. It does not contain a source snapshot. On first run it asks to download a private Python 3.13.17 environment with Tcl/Tk from [Python.org](https://www.python.org/ftp/python/3.13.17/amd64/) and Pillow, pefile and pycdlib from [PyPI](https://pypi.org/). It verifies SHA-256 before extraction and leaves the system Python and PATH unchanged. See [the pinned files](Builder.cs). Both builders reuse `%LOCALAPPDATA%\LocalBuildTools\py31317-v1`. To remove the private environment, close both wizards and remove that folder.

Use Windows x64 with .NET Framework 4.8, Git for Windows including Git Bash, curl, a recent Windows tar with Zstandard support, PowerShell 7 and the Windows SDK with MSVC linker support. The EXE is unsigned. Check its SHA-256 against the release notes. Do not disable system security checks.

### Choose a version

- **Latest** checks the public main branch at startup. The confirmation page shows the exact commit. After you select Build, Git fetches that commit if needed, verifies its objects and prepares an archive with a local SHA-256 checksum. A later change to main does not change your selection. Review the selected revision before running it. Development commits may be untested.
- **Offline** reuses the last verified project download in `%LOCALAPPDATA%\LocalBuildTools\fenix86`. It checks the archive again. It requires the private runtime, installed or cached tools and all inputs for your chosen build type. Use the same download cache as your previous online build. A firmware-only run does not populate the complete driver cache. If anything is missing, choose Latest while connected.
- The wizard checks for updates on launch even if you later choose Offline. No network connection is required to use an already prepared offline environment. The source command line below builds the local checkout directly and supports `--offline` without a startup check.

### Running from source instead

Skip the following Python installation steps when using the EXE.

For `Build.cmd` or the command line, install Python 3.13 with Tcl/Tk and the py launcher. Install the Python packages in your local environment.

```powershell
py -3 -m pip install Pillow==12.3.0 pycdlib==1.14.0 pefile==2024.8.26
```

## Tools for both launch methods

The wizard can fetch [LLVM 23.1.4](https://github.com/llvm/llvm-project/releases/tag/llvmorg-23.1.4), [Open Watcom v2](https://github.com/open-watcom/open-watcom-v2/releases/tag/2026-08-01-Build) and [MinGW-w64 UCRT64 headers](https://packages.msys2.org/packages/mingw-w64-ucrt-x86_64-headers). It checks SHA-256 before extraction and reuses portable tools under your private cache. Review [versions, URLs and hashes](build_tools.py). Use a short path on a drive with at least 12 GB free plus space for tools. Do not share a writable cache with untrusted users.

**Complete package** requires a licensed local Windows 98 DDK for Velocity9x. Select the root containing `bin/win98/ml.exe`, `bin/link.exe`, `inc/win98/vmm.inc` and `lib/win98/dibeng.lib`. **Firmware only** skips drivers and installation media and needs only LLVM of the three portable tools.

### Optional Windows EXE

From a Git checkout with the .NET Framework 4.x C# compiler, run `py -3 package_builder.py D:/LocalBuilders` to create a private wizard EXE. It includes only the wizard, branding and guide. The EXE prepares its own Python environment. Regenerate it when the wizard itself changes. Keep the executable local.

## Build

1. If using the EXE, skip source extraction. Otherwise download the source ZIP from **Code** or clone the main branch. Extract it locally. Read [the build notice](BUILD-NOTICE.md), [dependency lock](local-build/inputs.json), licenses and patches. Only proceed if the components and the intended use are permitted.
2. Open **Build.cmd** or your local wizard EXE. Choose **Latest** or **Offline**. Choose a build type and separate output and cache folders outside the project. Use a new or empty output folder. Review detected tools and select your DDK for the complete package. To override a path, choose **Choose tool folders manually**. Automatic setup applies to the wizard only.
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
