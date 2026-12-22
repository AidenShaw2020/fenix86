> Start with the [local build guide](../BUILD.md). Paths to generated files and dependencies below refer to the reconstructed output folder. Do not upload these files.

# Building and testing

> **wyseDOS reference.** This page describes the original Dell Wyse 3040 project. See the [Fenix86 guides](index.md) for the current host and installation instructions.

[Documentation index](index.md)

## Toolchain and builds

The checked scripts target Windows LLVM and a POSIX shell such as Git Bash.
Install Clang/lld-link, Python 3 and shell utilities (`find`, `sed`, `grep`,
`cp`). `LLVM` defaults to `/c/Program Files/LLVM/bin`; override for your setup.
The installer uses `${PYTHON:-python}`. A native Linux end-to-end installer
build is not qualified: the builder produces and runs `mkusb.exe`.

From the repository root in Git Bash:

```sh
./efi/build.sh
./tools/installer/build.sh out/wysedos-installer.img /absolute/path/to/wysedos-nt5-driver-package.iso
```

Outputs: `efi/build/bootx64.efi` and
`tools/installer/out/wysedos-installer.img`. The EFI build also stages a copy
under `tools/pxe/netboot/`; this does not create a working PXE server. The
installer rebuilds its runtime tree and the shared driver CD. Install
`pycdlib` for the CD step. The NT5 package ISO is a release asset.
Its manifest must match the NT binaries, INFs and corresponding-source
archive. Set `NT_DRIVER_ISO` to its absolute path to omit the second argument.

The 3D installer uses checked-in `tools/installer/runtime.ini`, not the local
development machine's mounted-media configuration. Runtime assets use an
explicit allowlist so diagnostic images, configuration backups and old EFI
copies do not enter the release image. Defaults are 128 MB guest RAM,
Pentium/133 and independent DOS/Windows 3D boost switches.

The Velocity import includes a driver archive and corresponding source
archive under `drivers/windows9x/velocity9x`. Maintainers generate them with
`tools/installer/package_velocity.py` after running the fork's build gates
and native checks. Open Watcom and the Microsoft DDK are separate build
dependencies and are not redistributed. Installer package hashes are pinned
in `prepare_drivers.py`; regenerate manifests whenever a bundled file changes.

To rebuild the x86 NT5 package, extract the pinned Velocity9x source ZIP and
check out the WINVBE revision in the licence notice. Use Windows LLVM,
the MinGW-w64 headers (including `ddk`), Open Watcom, Python 3, `pefile`
and `pycdlib`. From PowerShell run the following with local paths.

```powershell
python tools/installer/build_nt5_drivers.py --winvbe path/to/WINVBE --velocity path/to/velocity9x --headers path/to/mingw/include --output work/nt5-drivers
./tools/installer/build_nt5_opengl.ps1 -Watcom path/to/watcom -OutputDir work/nt5-opengl
python tools/installer/make_nt5_package.py work/nt5-drivers work/nt5-opengl/WGGLNT.DLL path/to/WINVBE work/wysedos-nt5-driver-package.iso
```

Use `--w2k-system32` to check imports against a locally supplied Windows
2000 SP4 system directory. [NT graphics licence and sources](../LICENSES/winvbe.md)

Outputs, captures, OS images and rig state are ignored by Git. Incremental
builds use source timestamps and a shared-header stamp. After restoring old
source with old timestamps, remove the repository's generated `efi/build`
directory before rebuilding, so experimental objects cannot remain newer.

## Local regression tests

Tests use actual device code with mocked clocks/media/firmware where needed.
Commands and required defines appear in file headers or engineering reports;
they do not all take identical flags. Local tests do not replace hardware runs.

PowerShell examples with Clang on PATH:

```powershell
New-Item -ItemType Directory -Force work | Out-Null
clang -O2 tools/tests/lpe_clock.c -o work/lpe_clock_test.exe
./work/lpe_clock_test.exe
clang -Ipc tools/tests/native_bounds.c -o work/native_bounds.exe
./work/native_bounds.exe
clang -O1 -Ipc tools/tests/usb_storage.c -o work/usb_storage.exe
./work/usb_storage.exe
clang -O2 -ffunction-sections -DBPP=32 -DWYSE_BUILD=1 tools/tests/vga_page_flip.c '-Wl,/opt:ref' -o work/vga_page_flip.exe
./work/vga_page_flip.exe
```

Quote `'-Wl,/opt:ref'` in PowerShell to prevent comma argument splitting.

The focused game-regression runners compile actual source with clock/firmware
stubs; run both optimization levels where changing timing or shared state:

```powershell
./tools/tests/vmx_speed.ps1 -Optimization -O0
./tools/tests/vmx_speed.ps1 -Optimization -O2
./tools/tests/hwvga_transfer.ps1 -Optimization -O0
./tools/tests/hwvga_transfer.ps1 -Optimization -O2
./tools/tests/pcspk_direct.ps1 -Optimization -O0
./tools/tests/pcspk_direct.ps1 -Optimization -O2
python tools/tests/vgabios_bankcall.py disks/386/vgabios.bin
python tools/tests/vgabios_text_clear.py disks/386/vgabios.bin
python tools/tests/vgabios_pm.py disks/386/vgabios.bin
python tools/tests/vgabios_dpms.py disks/386/vgabios.bin
```

The ROM checks require Unicorn. The CPU runner deliberately expects failures
from missing-cycle-limit and host-accounting negative controls. VGA tests also
retain explicitly marked historical counterexamples; these are not enabled
monitor workarounds. Speaker checks cover timed edges, DC decay, mute, PIT
tones, overflow and ring reuse.

| Area | Files under `tools/tests/` |
|---|---|
| VGA/blanking/page lifetime | `vga_planar.c`, `vga_page_flip.c` |
| Audio clocks, DMA, mixer service and headphone routing | `lpe_clock.c`, `sb_dma_ownership.c`, `audio_mix.c`, `analog_feed.c`, `analog_volume.c` |
| USB/bounds/media identity | `usb_storage.c`, `hostblk.c`, `native_bounds.c` |
| Network/offline startup logging | `net_offline_log.c`, `netfs_pipeline.c` |
| Image ownership and IDE lifecycle | `image_media.c`, `ide_media.c` |
| HID/PS2/firmware events | `usbhid_recovery.c`, `ps2_reenable.c`, `firmware_events.c` |
| PnP/ROM protection/EDID | `ne2000_pnp.c`, `pam.c`, `edid.c` |
| Generated media/BIOS | `driver_floppy.py`, `vgabios_dpms.py`, `vgabios_pm.py` (check dependencies) |

## Hardware and releases

Preserve guest data/configuration, test the candidate on hardware, and check
the installer independently: extract EFI, runtime and `386/drivers.iso`, compare hashes and
check excluded packages. Hash the exact release files and verify uploaded
assets. Successful compilation alone is insufficient. ROM source provenance
has a [recorded remaining gap](../LICENSES/seabios.md).

PXE, UDP logs, HDMI capture and PicoHID form the local development rig. Ignored
`tools/rig`, `tools/pxe` and `tools/pico-hid` are not a reproducible public
remote-control toolkit. Ordinary users install with the USB image and local
keyboard/monitor; they should not be told to run missing rig utilities.

Record build hash, guest CPU/RAM, media backend, output, driver versions,
steps and results. Compare capture with direct output where possible: a
grabber's damaged MJPEG frame does not prove guest video-memory corruption.

`python tools/tests/hwvga_access.py` checks the actual compiled byte-safe MMIO
transaction widths with LLVM and Unicorn, including old wide-access controls.

## Installer upgrade checks

Run `clang -O2 -Ipc tools/tests/installer_layout.c -o work/installer_layout.exe`
and `clang -O2 tools/tests/installer_upgrade.c -o work/installer_upgrade.exe`,
then run both programs. The first exercises the real read-only GPT qualifier;
the second runs the transaction core against an instrumented mock filesystem,
checks the fixed write allowlist and preserved configuration/guest sentinels,
and retries at every injected I/O failure and process-interruption point.
These tests model operation boundaries, not torn FAT sectors or controller
power-loss behavior. Hardware qualification must include installer detection,
confirmation, progress and a successful native boot with retained settings.

On 2026-11-05 a Dell Wyse 3040 qualified its existing native eMMC layout,
completed the upgrade and booted DOS/M602 from eMMC afterwards. The existing
32 MB, 486/66 MHz and audio settings remained visible; Windows/game directories
remained available. Hardware execution used the installer path over PXE with
the same firmware payload as the USB build; it did not erase or reinstall C:.
The transaction mock exercised 251 I/O failure points and 77 process cuts.
