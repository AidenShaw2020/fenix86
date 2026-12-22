<p align="center">
  <img src="native/assets/fenix86-splash.png" alt="Fenix86" width="300">
</p>

<p align="center">
  <b>Boot DOS, Windows 9x, Windows 2000 or XP on an x86 PC without a host OS.</b><br>
  Fenix86 starts from BIOS or UEFI and gives your guest a virtual PC with VGA, Sound Blaster 16 and more.
</p>

> [!WARNING]
> **Build locally at your own risk.** This software can erase data. Back up your disks first.
> You are responsible for your use of the software, your choice of hardware and compliance with third-party licenses.
> To the extent allowed by law, the authors provide no warranty and accept no liability for loss or damage.
> Read the [full notice](BUILD-NOTICE.md) before starting.

**[Download the Windows x64 builder](https://github.com/AidenShaw2020/fenix86/releases/download/builder-v1.3.1/Fenix86-Builder.exe)** · [Debian amd64](https://github.com/AidenShaw2020/fenix86/releases/download/builder-v1.3.1/fenix86-builder_1.3.1_amd64.deb) · [Build guide and prerequisites](BUILD.md)

Choose **Latest** for current sources, **Previous** to select an earlier commit by date and title, or **Offline** for your last verified copy. The EXE prepares Python and can download portable PowerShell 7 when needed. Both builders compile Windows 9x VBE and NT5 drivers locally without a Microsoft DDK. After a full build, you can write and verify the image on a removable USB drive. Read the [licenses and notices](BUILDER-LICENSES.md) first. Choose **Firmware only** to skip the drivers and installation media.

There are no official prebuilt images or GitHub Actions builds.


<p align="center">
  <a href="#help-test-fenix86"><img src="docs/assets/badge-project.svg" alt="Experimental project"></a>
  <a href="LICENSE"><img src="docs/assets/badge-license.svg" alt="GPL-3.0"></a>
</p>

<p align="center">
  <a href="https://youtu.be/5JRLIPvooRY"><b>Watch the 90-second demo</b></a> &nbsp; &middot; &nbsp;
  <a href="#quick-start"><b>Try it from USB</b></a> &nbsp; &middot; &nbsp;
  <a href="BUILD.md"><b>Build locally</b></a>
</p>

| Prince of Persia | Tomb Raider | Need for Speed III |
|:---:|:---:|:---:|
| https://github.com/user-attachments/assets/667b65e0-c65b-4de5-adea-3bb50033f72e | https://github.com/user-attachments/assets/556fb49c-d6da-4a9c-911f-e130583f6565 | https://github.com/user-attachments/assets/6246caac-19ee-4ee8-842a-495794890017 |
| ASUS Eee PC · DOS · 12 s | Dell Wyse · DOS Glide · 11 s | Dell Wyse · Windows 2000 · 24 s |

[**Tested devices**](docs/tested-devices/) · Hardware configurations, benchmarks and recordings

## Recommended hardware

For Windows 98 and 2000 games, start with a **64-bit Intel PC with four physical cores, VT-x with EPT, and a tested graphics controller**. This is a performance recommendation. Older PCs can still run DOS.

| Component | What to look for |
|---|---|
| CPU | Prefer strong single-core performance and four or more physical cores. Enable Intel Virtualization Technology in BIOS or UEFI. The fast Intel path checks for Extended Page Tables (EPT), Unrestricted Guest and the VMX preemption timer among other controls. |
| Graphics | Intel HD Graphics 520 is a tested choice for Direct3D 5. Install the [guest graphics driver](#how-it-works) for your version of Windows. Check results for the exact GPU and game before choosing a machine. |
| Host memory | Aim for 4 GB or more. Allow extra space if you load a whole disk image into RAM. The guest has its own memory setting. |
| Boot and storage | Prefer x64 UEFI and an AHCI SSD. Use a spare USB drive of at least 2 GB for the installer. Legacy BIOS is also supported. |

Already have a PC? Start with **Hardware test** and **Debug &rarr; Computer Info** on USB.
Compare your CPU and GPU with [tested devices](docs/tested-devices/).
[Classic VT-x without EPT](#hardware-and-testing) typically runs Windows games more slowly.

## Quick start

**Test your PC without installing Fenix86.** This is an
experimental preview. Back up your data and use a spare USB drive of at least 2 GB.

1. [Build the installer](BUILD.md) and locate `work/fenix86-installer-universal.img` in your output folder.
2. Write the IMG to the USB drive with a raw image writer such as Rufus.
   **This erases the selected drive.** Check its model and capacity before writing.
3. Select the USB drive in your PC's boot menu. Choose **Hardware test** in
   Fenix86. Stay out of the installation and formatting menus during the test.

### Try a DOS program without installing to an internal disk

1. [Build the Live USB image](BUILD.md). Write `fenix86-live-usb.img` to a spare USB drive. **Writing the image erases that drive.**
2. If your computer mounts the USB drive's FAT32 partition, copy a bootable 1.44 MB DOS floppy
   image containing your program (for example, `TEST.IMG`) beside the `EFI` folder.
   If prompted to format the drive, cancel.
3. Boot the USB drive. Even if SeaBIOS reports no bootable disk, press **Win+F12**.
   Select **FDD-0** > **Image on USB flash drive...** and choose your IMG file.
4. Choose **Restart once from floppy A:**. The guest boots from your floppy image.
   **Win+F11** opens Settings.

One USB drive is enough for this test. Floppy changes stay in RAM and the temporary
guest hard disk is lost when the host restarts. With multiple USB drives connected,
Fenix86 picks the image source automatically.

No guest OS or games are included. See [installation and updates](native/README.md#installation-from-bios-or-uefi)
when you are ready to use a dedicated disk.

**Updating Fenix86?** Your guest operating systems keep their installed drivers.
[Check guest drivers and game libraries](native/README.md#updating-guest-drivers-and-game-libraries)
after each update, including when you replace the boot USB drive.

## Help test Fenix86

We welcome successful tests as well as bug reports. In the installer, open
[Debug](native/README.md#debug) and select **Computer Info** or **Run all**.
Choose **Export all** to save results in `LOGS` on the USB drive.
Remove personal identifiers before sharing any excerpts.

[Report hardware compatibility](https://github.com/AidenShaw2020/fenix86/issues/new?template=hardware.yml)
or [open a bug report](https://github.com/AidenShaw2020/fenix86/issues/new).
See the [hardware testing guide](docs/hardware-testing.md) for what to check.

## How it works

Fenix86 grew out of [wyseDOS](https://github.com/AidenShaw2020/wysedos).
The original project targets the Dell Wyse 3040. Fenix86 adds native host
drivers and boot paths for a wider range of IA-32 and x86-64 machines.

| Guest system | Graphics path | Driver notes |
|---|---|---|
| **DOS** | VGA, VESA and emulated Voodoo2 | [Voodoo2](docs/voodoo2.md) |
| **Windows 9x** | Velocity9x and F86GCU | [Windows 9x driver](drivers/windows9x/velocity9x/README.md) |
| **Windows 2000 and XP** | NT5 display driver and F86GCU | [NT5 graphics](docs/nt5-support.md) |

## Architecture

Fenix86 starts from the PC firmware. Inside the virtual PC, SeaBIOS boots
the guest OS from a virtual disk or removable media.

[![BIOS or UEFI starts Fenix86. SeaBIOS boots the guest. Fenix86 maps virtual devices and CPU execution to the physical PC.](docs/assets/architecture.svg)](docs/assets/architecture.svg)

Fenix86 selects the CPU backend at startup. Graphics acceleration depends
on the guest driver, the operation and the host GPU.

## Documentation

| Guide | Contents |
|---|---|
| [Documentation index](docs/index.md) | Fenix86 guides and original wyseDOS references |
| [Installation](native/README.md#installation-from-bios-or-uefi) | Boot media, installation and firmware updates |
| [Guest drivers](native/README.md#fenix86-driver-cd) | DOS mouse, USB and Windows display drivers |
| [Tested devices](docs/tested-devices/) | Gameplay videos and measurements on physical PCs |
| [Hardware](native/hardware.md) | Native storage, sound, networking and graphics |
| [Testing](docs/testing.md) | QEMU, hosted tests and firmware requirements |

## Building from source

Follow [the local build guide](BUILD.md). Keep the generated files on your own PC.

## Boot media

Choose a **full build** in the [builder](BUILD.md). You can write either image
to a USB drive in the wizard or find it in the output folder under `work/`.
Firmware-only builds skip these images.

| Image | Purpose |
|---|---|
| `fenix86-installer-universal.img` | Install Fenix86 and a persistent guest disk on one target drive. BIOS supports 512-byte logical sectors (including 512e). UEFI also supports native 4Kn and chooses the layout automatically. |
| `fenix86-live-usb.img` | Run from USB with a blank 16 MiB guest disk in RAM. Its contents are lost when the host restarts. |

Supply your own guest OS. For a quick test, press **Win+F12** to open Disk Manager
and [attach bootable media](#try-a-dos-program-without-installing-to-an-internal-disk).
Generated images and GPU firmware bundles stay outside Git.

<details>
<summary>Advanced: build a Live USB with your own guest disk in RAM</summary>

After a full build, run these two commands from the generated project folder
containing `native/`, `efi/` and `work/`. Replace `path/to/guest.img` with a raw
hard disk image and `path/to/llvm/bin` with the directory containing Clang.
Use `python3` on Debian. Choose unused output names. The image builder refuses
to overwrite an existing image.

```sh
python native/payload.py work/custom.pak --hdd "path/to/guest.img" --audio --usb-audio --display-audio --ethernet --usb-keyboard --usb-mouse --voodoo2 --native-display-mode --experimental-gen8 --wgpu-memory-mib 64 --ram-mib 128
python native/install-image.py work/custom-live.img --payload work/custom.pak --gpu-fw-dir work --llvm "path/to/llvm/bin"
```

This loads the entire guest disk into RAM. Use the standard installer for
persistent storage. See the [payload guide](native/README.md#build) and
[local media recipe](local_images.py) for other profiles.

</details>

## Hardware and testing

The standard firmware includes classic VT-x for older Intel processors
without EPT. Fenix86 tests VM entry and timer interrupts at startup before
using this path. It manages shadow page tables and still emulates some
instructions in software. Expect slower startup and lower frame rates in
3D games than on newer processors with EPT and Unrestricted Guest.

For a comparison build without classic VT-x, run
`FENIX86_CLASSIC_VMX=0 sh native/build.sh all`. Its output goes to
`efi/build/native-laptop-no-classic/`, separate from the standard firmware.

The [unified GPU implementation](native/gpu_universal/) covers Intel, AMD and
NVIDIA devices. Host tests exercise command generation and shader behavior
across 35 GPU architectures. QEMU covers boot, installation and guest operation.

See [Tested devices](docs/tested-devices/) for results by model and boot method.
PXE tests cover specific configurations and do not verify installation from the USB image.

## Repository layout

| Directory | Contents |
|---|---|
| [native](native/) | BIOS and UEFI startup, host drivers, image tools and QEMU fixtures |
| [pc](pc/) | CPU emulation and virtual PC devices |
| [drivers](drivers/) | Guest drivers and build instructions |
| [efi](efi/) | Shared firmware support and the original wyseDOS implementation |
| [tests/parity](tests/parity/) | Hosted verification and firmware media regression tests |
| [tools](tools/) | Build and development utilities |
| [docs](docs/index.md) | Installation, testing and device documentation |

## Acknowledgements and licence

Fenix86 builds on [wyseDOS](https://github.com/AidenShaw2020/wysedos).
The original project has its own repository and release history.
The native build uses [uACPI](LICENSES/uacpi.txt),
[lwIP](LICENSES/lwip.txt) and [NTFS-3G](LICENSES/ntfs-3g.txt).
The [PCI ID Repository](https://pci-ids.ucw.cz/) supplies the offline
device names generated in the build tree for diagnostics under the
[BSD 3-Clause licence](LICENSES/pci.ids.txt).
See the [native guide](native/README.md#ftp-before-guest-boot) for the
optional local FTP service, access controls and build prerequisites.
See the [Realtek firmware notice](native/firmware/REALTEK-NOTICE) and
[firmware licence](native/firmware/LICENCE.rtlwifi_firmware.txt).

The PC emulator traces back to [Tiny386](https://github.com/hchunhui/tiny386)
by Chunhui He. [FRANK 386](https://github.com/rh1tech/frank-386) ported it to the RP2350.
[X86Pi](https://github.com/AidenShaw2020/x86pi) built on that port, and wyseDOS
adapted the CPU and device models for the Dell Wyse 3040. Fenix86 extends this work to other x86 PCs.

The [local build](local-build/inputs.json) fetches selected FRANK 386 files and applies project patches.
See the [Tiny386 BSD licence](LICENSES/Guest/Tiny386%20BSD-3-Clause.txt),
[FRANK 386 notices](LICENSES/frank-386.txt) and [X86Pi licence](pc/LICENSE-X86Pi).

- **[Nuked OPL3](https://github.com/nukeykt/Nuked-OPL3)** by Alexey Khokholov (`Nuke.YKT`) — cycle-accurate Yamaha YMF262 (OPL3) emulator.
- **[TinySoundFont](https://github.com/schellingb/TinySoundFont)** by Bernhard Schelling — SoundFont2 synthesiser.
- **[FatFs](http://elm-chan.org/fsw/ff/)** by ChaN — FAT/exFAT filesystem module.
- **[SeaBIOS / SeaVGABIOS](https://www.seabios.org/)** by Kevin O'Connor,
  Julian Pidancet, the LGPL VGABios developers Team and other contributors —
  the x86 BIOS and VGA BIOS. Complete **LGPLv3 and GPLv3** licence texts and
  notices accompany the ROMs in the installer. See the [licence texts,
  ROM hashes and corresponding-source status](LICENSES/seabios.md).
- **GeneralUser GS** (`disks/386/gm.sf2`) by S. Christian Collins — see [`disks/386/gm.sf2.LICENSE.txt`](disks/386/gm.sf2.LICENSE.txt).
- **[Velocity9x](https://github.com/michaeldale/velocity9x)** — the modified
  Windows 98 DirectDraw/Direct3D, Glide and OpenGL driver, under **GPLv3**.
  The locally generated [fork package](drivers/windows9x/velocity9x/README.md) includes complete
  corresponding modified source and preserves upstream third-party notices.
  See the [license](LICENSES/velocity9x.txt).
- **[WINVBE](https://github.com/ages2001/WINVBE)** — upstream GPLv3 miniport and display-driver code used by the
  Windows 2000/XP preview. The driver bundle includes corresponding
  sources and licence notices. [NT graphics notices](LICENSES/winvbe.md)
- **[86Box](https://github.com/86Box/86Box)** — the pinned Voodoo renderer and
  span recompiler, used under GPLv3 from its GPL-2.0-or-later distribution.
  See [provenance and port changes](pc/voodoo/UPSTREAM.md) and its preserved
  license in the reconstructed pc/voodoo/86box/COPYING.
- **[CuteMouse](https://cutemouse.sourceforge.net/)** by Nagy Daniel, with
  maintenance and contributions by Eric Auer and other contributors — DOS
  mouse driver under **GPL-2.0-or-later**. The upstream archive downloaded during the local build
  includes sources and `COPYING`; the installer also unpacks those sources.
  Included ASMLIB sources by Arkady Belousov retain their **LGPL-2.1-or-later** notices.
- **[DOS USB drivers](https://bretjohnson.us/)** by Bret E. Johnson, with
  Richard Bonner credited for contributions — copyrighted **freeware under
  its own terms**, not the project GPL. The complete redistribution conditions
  are in `USBINTRO.DOC` inside the preserved [upstream package](drivers/dos/usbdos/README.md).
- **Excluded packages:** NUSB by Maximus Decim (FE adaptation credited to
  Q@PassingBy), and Nathan Lineback's SanDisk-based Win95 USB package. Their
  names are recorded for historical acknowledgement only. Their proprietary
  files and download links are not distributed with this project.

See the [GNU General Public License](LICENSE) and [third-party notices](LICENSES/).
Bundled components retain their own licences.

## Media

- **Project demo** [No Dell Wyse 3040? Meet Fenix86 | DOS & Windows on Bare Metal](https://youtu.be/5JRLIPvooRY)
- **Official music video** [Fenix86 – From Ashes We Rise](https://youtu.be/pqIJW1JFKNY)
