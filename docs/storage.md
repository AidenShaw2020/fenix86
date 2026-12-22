# Storage and removable media

> **wyseDOS reference.** This page describes the original Dell Wyse 3040 project. See the [Fenix86 guides](index.md) for the current host and installation instructions.

[Documentation index](index.md)

## Native internal C:

`hda=host:emmc` exposes a bounded region of internal eMMC as the primary IDE
disk. A fresh installation presents the full available guest capacity as
unallocated space. The selected operating system creates its own partitions
and filesystems, for example FAT for DOS/Windows 9x or NTFS for Windows NT.
The firmware partition and physical partition table are outside the guest's
address range. The guest has its own disk layout within this region, so a
guest MBR write cannot reach the firmware partition through this backend.
This protects monitor boot files, not C: from guest FORMAT/FDISK or deletion.

`386/config.ini` configures the monitor. DOS/Windows 9x startup files and the
Windows NT boot loader live on their respective guest installations.

The installer offers a firmware-only Upgrade for an existing supported layout.
It preserves this guest region, its operating system and files, plus the current
monitor configuration. See [upgrade instructions](installation.md#upgrade-an-existing-installation).

From an eMMC boot, the Win+F12 Disk Manager offers the bundled `drivers.iso`
on an available IDE slot. The guest reads it as a virtual CD-ROM. See
[mounting the driver CD](installation.md#mount-the-driver-cd).

## External disk ownership

| Use | Filesystem owner | Guest view |
|---|---|---|
| Ordinary USB storage | Guest DOS/Windows driver | USB mass-storage disk |
| Source of floppy/CD/HDD images | Monitor FatFs | Virtual floppy or IDE/ATAPI media |

With `usb_storage=1`, unassigned USB disks attach automatically to the guest
USB controller. They do not need manual ATA mounting. A guest driver is needed.

For image use, place `.img`/`.ima` floppy or `.iso` CD media in directories on
external FAT12/16/32 storage. Open Win+F12, browse the source and select the
image for the appropriate drive. Guest C:/eMMC is deliberately not browsable.
These instructions do not qualify NTFS/exFAT external image sources.

Before takeover, close files and use Windows' Stop/Eject Hardware dialog.
Confirm ownership in Disk Manager. The **entire physical source disk** then
disappears from guest USB while any image from it remains mounted. Multiple
images retain ownership until the last is ejected. A successful flush/release
returns the disk to guest USB. Do not disconnect a source with active images.

Image writes persist in the source file. Failed sync must not release ownership
as though it succeeded. Media identity checks prevent pending writes from
being redirected to a replacement disk. External image selections are temporary
and must be made again after a monitor restart.

## DOS and physical drives

- `USBON.BAT` from the bundled driver CD loads USBUHCIL and USBDRIVE from
  `C:\DRIVERS\USBDOS` after those files have been copied there. It uses the supplied
  low-memory options. Read their bundled documentation for prerequisites.
- Use USBOFF before starting Windows USB drivers, avoiding competing stacks.
- Public releases do not supply Windows USB storage driver packages.
- Physical USB floppy and USB CD-ROM handling is separate from ordinary flash
  exposure. A physical 1.44 MB floppy was qualified for boot/read/write.
  A physical USB CD-ROM drive with a real disc is also supported and tested.
- DOS live reconnect and abrupt removal are less qualified than orderly
  Windows Stop/Eject. Do not infer hotplug support solely from boot-time access.

## Physical USB CD-ROM

Connect the USB CD drive and insert the disc. The monitor exposes the physical
optical drive through the guest ATAPI CD-ROM model; converting the disc to an
ISO is not required. Disk Manager offers it as **USB CD-ROM drive 1**
(`usb:ucd1`). It is automatically assigned to the secondary IDE master when
that slot has no configured media; use Win+F12 to select it otherwise.

The configuration form is `[pc] cdc=usb:ucd1`. DOS requires its normal
IDE/ATAPI CD driver plus MSCDEX or a compatible replacement. Windows uses its
normal ATAPI CD-ROM support; this path does not require the guest USB flash
storage driver. Reading a real disc and mounting an ISO file are separate
supported ways to provide CD media.

See [USB validation](usb-validation.md) for exact conditions, tests and limits.
