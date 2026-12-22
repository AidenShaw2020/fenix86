> Start with the [local build guide](../BUILD.md). Paths to generated files and dependencies below refer to the reconstructed output folder. Do not upload these files.

# Native Fenix86

Fenix86 supplies native UEFI and legacy BIOS entry points for x86-64 and IA-32. Both use the shared PC device model and select a CPU backend at startup. The UEFI entry loads its assets before `ExitBootServices`. The BIOS entry loads the same assets through INT 13h. The runtime uses its own interrupt table, a host PIT clock and software VGA.

The host runtime owns the physical devices and presents a stable virtual PC
to DOS and Windows. The guest's legacy device drivers keep using the virtual
PC interfaces, including ATA, VGA and NE2000, while Fenix86 selects the host
drivers for the actual controllers.

IA-32 and x86-64 automatically try Intel VT-x/EPT or AMD-V/NPT when
available and permitted by firmware. The IA-32 path also checks PAE and
long-mode capability before enabling host paging. A failed startup probe
falls back to the software CPU. The payload options --guest-hardware and
--guest-svm remain accepted for compatibility. Hardware execution is
experimental. An unsupported exit after VM entry can stop the guest.
The Intel backend maps simple chain-4 VGA and two independent PCI RAM
windows. These cover the virtual VGA framebuffer and private F86GCU storage.
All three views use guest memory with execution disabled. BAR changes and
reset retire stale views. Conflicts with RAM, EDID, Voodoo2, device registers
or existing translations keep accesses on the PC bus. GPU command registers
remain trapped. The host display aperture stays private.
Aligned 32-bit MOV accesses to F86GCU registers can use a short VT-x
instruction handler. Register access still goes through the PCI device
callbacks and the same descriptor validation for every graphics backend.
Byte accesses to the PIC and PIT and reads of VGA status still use the
device model. They skip redundant checks for changes to video mappings.
Run `python native/tests/check_video_windows.py` to check mapping and teardown
with simulated page tables on IA-32 and x64.

The Intel backend can group up to 64 iterations of a 16-bit real-mode
VGA checksum loop. The interpreter still executes each load, addition,
decrement and branch. Grouping stops before the counter or segment wraps,
the read leaves the VGA plane, or another instruction would be reached.
The monitor checks interrupts and deadlines between groups.

For planar VGA the Intel backend recognizes short 32-bit transfer loops.
It writes a single unbanked plane directly for simple mode-zero transfers
and uses the device model in other modes. It checks instructions, segment
limits, page permissions and destination before changing any registers or
pixels. Other patterns use the existing instruction decoder.
`python native/tests/check_planar.py` compares these loops with Unicorn
on a Windows x64 development host with the project's LLVM tools.

Protected-mode Glide clients can
also submit aligned MOV and x87 store instructions to an emulated Voodoo2
BAR. This path handles transfers to the virtual card. Hardware rendering
requires an independently qualified GPU backend.

To exercise AMD-V with nested paging under QEMU, run
`python native/tests/check.py x86_strings bios ia32 work/check-svm --svm-test`.

The software backend supports both x86-64 and IA-32 hosts. Virtual 8086 mode
can assist 16-bit real-mode workloads under an IA-32 host. It cannot run
a protected-mode Windows kernel and is unavailable while the host is in
64-bit mode.

The guest SeaBIOS receives ACPI 1.0 tables through the shared PC model. Guest ACPI, including its PM timer and SCI, is independent of the firmware used to start Fenix86.

By default the display worker uses a separate physical core when one is
available. If audio takes the only other physical core, the display
worker can use an online SMT sibling of the guest CPU. On x64 UEFI,
the loader reserves a low page for the top-level page table if its image
is above 4 GiB so secondary CPUs can load CR3 during 32-bit startup.
For a system with one core and SMT, pass `--smt-display` to
`payload.py` to allow the display worker on the guest CPU's sibling thread.
Use this option to compare performance on shared-core systems.

Local installations, eMMC guests, inline disk images and hardware diagnostics enable
guarded host timing by default outside the FTP setup path. Other profiles can request it through
`payload.py --fast-host-timing`. The ACPI PM timer provides the calibration
interval. PS/2 polling is limited to once every 4 ms with the fast clock. Fenix86 re-anchors the TSC after a long sampling interval
when the independent ACPI PM timer confirms it within the bounded recovery
window. Fenix86 checks the two clocks during normal use and
falls back to the qualified PM timer if TSC becomes unreliable. A stalled
PM timer falls back to PIT. If the initial calibration
succeeds and the guard rejects TSC during startup, Fenix86 retries calibration
once before releasing host workers. Systems without a usable ACPI I/O PM
timer use PIT. Before releasing audio or display workers, Fenix86
checks that the participating logical processors report invariant TSC and
that their timestamps agree within the configured skew limit. Each worker
needs two matching samples from eight probes. A timed-out probe is omitted,
and an out-of-bounds timestamp fails qualification immediately. If
qualification fails, all workers use the qualified PM timer or PIT. For the NT5 guest profile with fast host timing,
a halted guest CPU advances at the host clock rate. Active Sound Blaster PCM
also uses that rate while DMA is supplying an active audio output. A 100 ms
grace period spans short gaps between refills.

The serial log records why TSC calibration, runtime checks, or cross-core
qualification failed. For runtime disagreements it includes the TSC and
ACPI PM intervals in hexadecimal microseconds.

The software backend automatically executes selected short register-only
sequences on the host. A MOV followed by a supported shift can start a
cached block. The dispatcher checks the instruction bytes on reuse. Eligible
RAM MOV and INC/DEC operations have fast paths. The shared decoder checks
access permissions and handles page crossings, device memory and exceptions.
Use `native/tests/check.py x86_native` to check the automatic path.

The interpreter specializes the 16-bit stack load `MOV ES,[BP+disp8]`.
It checks the stack operand and reloads the selector even when its value
has not changed. For a descriptor fully inside a single ordinary RAM page,
one address translation covers both halves. A split descriptor or device
access still uses the general memory path. The `x86_segments` test changes a
descriptor through an alias and checks both selector and descriptor reads
across noncontiguous pages.

The optional `--x86-translate` flag expands the set of block entry points
for performance experiments.

Use `--x86-translate-profile` to log five-second instruction counts, a
sample of the most frequent first opcode bytes, and counts by operation
and operand type for opcode FF and x87 opcodes D8, D9 and DD. D9 register
forms are reported by exact ModR/M byte. With generated blocks active, each window
also reports dispatch outcomes, compiler scans and re-scans, ready block
evictions, reused executions, and occupied positive and negative slots.
The profiling option also works with the interpreter alone. For isolated
comparisons, repeat the option `--x86-experiment` with the values `blocks`,
`mov` or `rmw` to activate individual paths. The existing `--x86-translate`
option enables all three.

## Build

Run these commands from the Fenix86 checkout in Git Bash. Set `LLVM` to the directory containing Clang, lld-link and ld.lld when they are installed outside `C:/Program Files/LLVM/bin`.

```sh
git clone --branch 7.0.0 --depth 1 https://github.com/uACPI/uACPI.git work/uacpi-7.0.0
git clone --branch STABLE-2_2_1_RELEASE --depth 1 https://github.com/lwip-tcpip/lwip.git work/lwip-2.2.1
git clone --branch 2022.10.3 --depth 1 https://github.com/tuxera/ntfs-3g.git work/ntfs-3g
./native/build.sh all
```

The build pins uACPI 7.0.0. Set `FENIX86_UACPI_DIR` if you keep its clean checkout elsewhere. Outputs go to `efi/build/native-laptop/`. The BIOS and UEFI image packagers, installer and firmware updaters all use these same runtimes. For UEFI, stage the architecture-matched `BOOTX64.EFI` or `BOOTIA32.EFI` under `EFI/BOOT/` on a FAT image. The build produces unsigned EFI applications. Place a guest payload named `FENIX86.PAK` at the root of that image. For BIOS, create a raw test disk image with `native/bios-image.py`, passing the target architecture and the same payload.

```sh
python native/payload.py efi/build/native-laptop/dos.pak --disk path/to/guest.img
python native/bios-image.py ia32 efi/build/native-laptop/bios32.img --payload efi/build/native-laptop/dos.pak
```

The payload builder uses the ROMs in `disks/386` by default. `--ram-mib` sets the amount of RAM offered to the guest PC, from 4 to 256 MiB. An inline disk is loaded fully into RAM. For larger disks, build with `--ide-companions` and supply virtual IDE images on primary slave and optional secondary master. The companion backend reads ATA sectors and keeps guest writes in RAM until shutdown.

### UEFI eMMC guest disk

`--emmc-guest` selects the guest container on an existing wyseDOS GPT
disk. The native SDHCI driver currently targets a firmware-initialized
Intel 8086:2294 controller, with the eMMC user area selected and 512-byte
sectors. It checks the header and partition table CRCs, rejects duplicate
and overlapping guest containers, and exposes only the virtual disk inside
that partition. Firmware services are released before guest I/O.
For Windows 98, check the installed graphics driver before testing 3D.
The original wyseDOS HAL uses a different command interface. Use the
[Fenix86 driver CD](#fenix86-driver-cd) for the portable F86GCU HAL.
Keep the original driver with the original system if you use both.
Host S3 sleep is unavailable with this disk because the controller
depends on the card selection and bus timing established by UEFI.

```sh
python native/payload.py work/emmc.pak --emmc-guest --disk-overlay-mib 64 --ram-mib 128
```

By default, guest writes go to a RAM overlay and disappear on host reset.
To keep changes, replace `--disk-overlay-mib 64` with `--persistent-disk`.
This mode modifies the actual guest filesystem. Back up the disk first.
Persistent mode requires matching primary and backup GPT headers and
partition entries and refuses a guest container marked read-only.
Each write waits for completion and checks the sector by reading it back.
If the eMMC write cache is enabled, Fenix86 requests a flush before the
readback. A failed verification blocks further writes for that session.
Never power off the host while the guest is writing.

### SATA, NVMe and USB companion disks

Use `--ahci-companion` or `--nvme-companion` for a single guest disk on the first compatible SATA port or active NVMe namespace. Both native drivers accept 512-byte and 4096-byte logical blocks and present 512-byte ATA sectors to the guest. AHCI batches up to 16 KiB per command and splits a read when the covering host blocks exceed that limit. NVMe groups reads within 4 KiB pages. Native backing currently supports disk images up to 2 TiB. The guest uses 48-bit ATA commands above the 28-bit addressing limit. The native runtime reads the source and retains guest writes in RAM. In QEMU, pass the matching `--storage ahci` or `--storage nvme` along with `--companion`. Use `--ahci-companions` to expose the first two compatible SATA disks in scan order, with the second as guest ATA drive 0x81 when present. A recognized settings disk is skipped. To model the two disks in QEMU, use `--storage ahci --companion` with the system image and `--games` with the second raw image. With `--nvme-companions` the first two compatible namespaces in PCI and namespace order serve those two roles. In QEMU, use `--storage nvme` with both images. Dual AHCI disks and dual NVMe namespaces can use different logical block sizes. The QEMU IDE disk model on AHCI is limited to 512-byte logical blocks. The AHCI 4Kn command geometry has host-fixture coverage and awaits real-controller qualification.

`--usb-companion` provides the same guest disk through USB mass storage over xHCI, with EHCI fallback for directly connected high-speed devices and UHCI or OHCI fallback for full-speed devices. It selects the first ready SCSI Bulk-Only logical unit with 512-byte or 4096-byte blocks. For SuperSpeed disks, xHCI reads each bulk endpoint companion and applies its burst size. Fenix86 groups up to 16 KiB of requested sectors per SCSI read on this path. On xHCI the disk can sit behind USB 2 hubs. UHCI can select a disk behind full-speed hubs, group up to 16 KiB per SCSI read and serve a keyboard on another root port. OHCI accepts direct disks and disks behind full-speed hubs, with up to 8 KiB per read and a keyboard on a different root port. For 512-byte logical sectors, three consecutive requests can trigger read-ahead within the existing 8 KiB buffer and device capacity. For OHCI disks with 512-byte blocks, a bounded 256 KiB backing-sector cache can also serve repeated reads. It caches only completed commands. Before returning cached sectors or a cached page, Fenix86 rechecks the OHCI hub route. A disconnected route fails the read even if a hub interrupt has not arrived. Command failures invalidate the sector cache. A failed read-ahead disables it for the current attachment and falls back to the requested sectors after any needed transport recovery. On the selected hub route, OHCI checks the port after an interrupt status notification or a watchdog timeout. A missing or failed notification endpoint uses regular control polling. After a data-stage stall, xHCI, EHCI, UHCI and OHCI clear Bulk IN and retrieve the status for that command. If the first status attempt stalls, they clear Bulk IN and try to retrieve the same status once more. Invalid status or a second status stall can trigger the full Bulk-Only reset and one retry of the read-only command. A valid short result cannot satisfy a full block read. For full-speed Bulk-Only devices behind a high-speed hub, xHCI also sends Clear TT Buffer to the hub before clearing the halted device endpoint. The translated recovery sequence has a host simulation test. The QEMU hub recovery tests use full-speed hubs without a transaction translator. Use `--storage usb` with `--companion` in QEMU and pass `--ehci-model usb-ehci` to exercise the EHCI path. For UHCI storage, pass `--uhci-model piix3-usb-uhci` and optionally `--uhci-hubs 2`. For OHCI, use `--ohci` and optionally `--ohci-hubs 2`.

Use `--floppy` or `--hdd` to select an explicit inline media type. Use `--atapi-cd` for a read-only ATAPI drive. Fenix86 first tries a PATA drive on the host secondary slave, then looks for a native SATA AHCI optical drive if no PATA optical drive is present. It appears on the guest secondary master. Use `--usb-cd` to expose a read-only USB Bulk-Only optical drive that reports 2048-byte blocks on the same guest ATAPI channel. USB optical can share a payload with an inline, IDE, SATA or NVMe guest disk. With `--usb-cd --usb-companion`, Fenix86 can select disk and optical LUNs on the same USB Bulk-Only interface or on separate controller families. A single xHCI or EHCI controller can service separate Bulk-Only interfaces for the guest disk and optical drive. OHCI can also serve independent storage devices when they use different root ports, including separate hub branches. EHCI supports directly connected high-speed devices and hands low- and full-speed devices to available companions. After reconnecting a USB optical drive, use Disk Manager to eject the old guest disc and insert the new one. The guest boot disk remains tied to its initial attachment. UHCI can serve independent storage devices when they use different root ports, including separate hub branches.

Use `--fdc-floppy` to mount drive 0 on the host's internal PC floppy controller as guest A:. Fenix86 reads requested sectors into RAM and keeps guest writes in RAM until eject. Choose `--fdc-floppy-write` to write directly to an already formatted diskette. Fenix86 checks write protection and reads back each written sector. This route uses 512-byte MFM sectors. Standard tested capacities are 160, 180, 320, 360, 640 and 720 KiB, plus 1.2 MB, 1.44 MB and 2.88 MB. It also accepts extra-sector formats such as 1,680 KiB DMF. The drive and controller must support the diskette's recording density.

Use `--usb-floppy` for a removable USB diskette using UFI or transparent SCSI over Bulk-Only Transport. xHCI, OHCI, UHCI and high-speed EHCI also support UFI over Control/Bulk/Interrupt. The floppy must have 512-byte sectors and a recognized image geometry. Common sizes include 160, 180, 320, 360, 640, 720, 1200, 1440 and 2880 KiB. Linear extended formats already supported by the guest floppy controller, including DMF and 82-track 1722 KiB, are also accepted. Fenix86 mounts it as guest A: and keeps guest writes in a RAM snapshot until eject. Use an explicit `--hdd` for a separate inline hard disk.

Win+F12 opens Disk Manager. On installed systems the guest system disk
ATA0-0 stays hidden. FDD-0 and FDD-1 are A and B. ATA0-1, ATA1-0 and
ATA1-1 accept an optical drive or a hard disk image. Press Enter to select
a source or eject an inserted medium. If a drive is busy, resume the guest
to let it complete the transfer before reopening the menu and ejecting.
The manager supports one physical
floppy and one physical optical drive at a time, internal or USB.

For **Image on USB flash drive**, use FAT16/FAT32 with 512-byte logical
sectors. Connect it before boot. The browser lists up to 256 matching
entries per directory. Standard IMG, IMA and FLP diskettes are copied to
RAM independently. Ejecting discards changes. ISO, raw HDD/IMG/RAW and fixed
VHD images stream from the stick read-only. Files must be smaller than 4 GiB.
Keep the stick connected while any streamed image is in use. Use **Reset
guest** for a newly attached ATA disk or select **Restart once from floppy A:**
or **Restart once from CD-ROM**. Companion profiles retain their configured
media sources.

Win+F11 opens Settings. Tab changes page, arrows adjust values, Enter saves
and Esc closes. Installed systems have CPU, GPU, SOUND, INPUT and POWER tabs.
In **INPUT → Key mapping**, select a function and press Space, then a key
alone or with Win. Esc cancels capture, Delete clears the assignment, and
Enter saves it. Esc before saving discards binding changes. The fixed
Win+F11 and Win+F12 shortcuts stay available. Duplicate assignments are
rejected. Available actions include master and headphone volume, mute
and restore, Settings, Disk manager and Display output. Assign Display
output to cycle through available outputs while the guest runs. If a compatible pair
is unavailable, the key goes to the guest. All extra bindings start empty.
Only keys reported by the host keyboard driver can be assigned.
CPU speed limits interpreted execution approximately. Framebuffer picture
options are 4:3, fill and native pixels. The headphones slider attenuates
HDA headphone pins. POWER controls restart after guest shutdown and lid sleep
where host S3 is available. Model-specific firmware options such as AC loss
recovery and display routing are unavailable. Legacy companion profiles
retain Sound, Input and GPU. RAM, VGA, Voodoo2 and Windows 3D choices depend
on the selected CPU and payload. Restart Fenix86 for boot-time changes.
The single-disk profile stores two
alternating CRC-checked settings records at offsets 4096 and 8192 in the
reserved 1 MiB header of the validated Fenix86 partition. It does not need
a separate settings disk. Both hotkeys pause the guest and can switch
directly between panels.

### FTP before guest boot

Choose **FTP server** in Setup or press **X** during the installed startup
prompt. Press Enter at the prompt to skip the countdown. Both paths use
the same standalone driver stack. The guest stays stopped. Type a temporary
password of 12 to 32 lowercase letters or digits using the US keyboard layout.
Select **Start FTP**. Use passive FTP, the displayed DHCP IPv4 address, port 21,
and username **fenix86**. This is unencrypted FTP. Use an isolated, trusted LAN and
a unique temporary password. No credentials are stored on disk. Stop FTP
before restarting. Esc opens the restart confirmation.

Each installed disk must have a valid partition table and matching Fenix86
volume header. The server scans up to eight IDE, eight AHCI and eight NVMe
devices. Additional disks have a -DiskN suffix. A single client can access
the following folders.

- **Fenix86** contains the installed boot files. Read access is automatic.
  To permit changes, enable **Write to Fenix86** and confirm with Y before
  starting FTP. The permission covers every listed system partition and
  expires on stop. Editing boot files can prevent startup.
- **Guest1** through **Guest4** expose recognized guest primary FAT or NTFS
  partitions, including writes without a separate toggle. Unpartitioned
  FAT and NTFS volumes are also recognized. NTFS writes require a clean,
  non-hibernated volume accepted by NTFS-3G. The server never requests
  journal recovery. Extended partitions, encrypted files and reparse points
  are unsupported. An unformatted guest disk has no folder yet.

The installer USB, outer partition tables, private settings and BIOS update
slots are outside these shares. No FTP listener runs during normal boot.

To test FTP in QEMU, provide a fresh installation from
`native/tests/check_install.py` and two empty filesystem images (32 MiB FAT16
and 48 MiB NTFS). The test writes to a copy, uses a temporary password and
binds the forwarded ports to loopback. Run one FTP test at a time.

```sh
python native/tests/check_ftp.py uefi64 work/nvme/target.img work/test.fat work/test.ntfs work/ftp-boot
python native/tests/check_ftp.py bios work/sata/target.img work/test.fat work/test.ntfs work/ftp-setup --setup work/fenix86-installer-universal.img --multi --system-write
```

Use a 4Kn NVMe installation for uefi64 and 512-byte SATA for uefi32 or BIOS.
The first command checks the default write protection of the system partition.
The second checks explicit write approval and discovery of two installations.
Both check file contents, subdirectories and removal on FAT and NTFS.

### Startup diagnostics

The startup panel below the logo identifies the active initialization step.
A red panel reports a stopped startup. Record the step and error before
restarting. OSD is available once the virtual PC and host input are running.

When an installed disk cannot be opened, the panel reports the furthest
storage check reached. An AHCI message includes the port number and the
controller register address. A boot ID or partition layout mismatch means
the host read sector zero and rejected the disk. Check the boot source
and disconnect other disks before retrying. Do not format to diagnose it.

The AHCI driver preserves the 1 KiB alignment of PCI BAR5 on older
controllers and bounds the port bitmap to the register window. The host
regression test `native/tests/test_ahci_window.c` uses simulated PCI
configuration reads and can run without access to physical hardware.

Pass `--large-disk-overlay` to reserve 32 MiB for changes to external guest
disks. Use `--disk-overlay-mib 64` or `--disk-overlay-mib 128` for installations
with more guest disk activity. These options share capacity across the
attached guest hard disks and reserve additional RAM for bookkeeping.
The default is 8 MiB per disk. For ordinary companion disks, changes are
temporary and the external backing is read-only.

For durable guest writes through PATA, make a new raw copy with the Fenix86
identity sector and enable it in the guest payload:

```sh
python native/persistent-ide-image.py guest.raw work/guest-persistent.img
python native/payload.py work/persistent-ide.pak --ide-companions --persistent-ide
```

In QEMU, attach the prepared copy as the primary slave (IDE index 1) with
snapshot mode disabled for that disk. Fenix86 checks the identity and image
size, exposes the original geometry to the guest, and flushes each written
sector. A missing or malformed identity prevents startup when persistence
is requested. The optional secondary disk still uses its RAM overlay. The
durable mode currently covers PATA with 512-byte sectors and an image of
less than 128 GiB. Keep a separate copy of the prepared disk before using
it with another emulator or accepting guest filesystem changes.

For durable SATA or NVMe guest writes, prepare a copy with the actual logical
block size of the companion drive and use the matching payload source:

```sh
python native/persistent_image.py guest.raw work/guest-sata.img
python native/payload.py work/persistent-sata.pak --ahci-companion --persistent-disk
python native/persistent_image.py guest.raw work/guest-nvme.img --block-size 4096
python native/payload.py work/persistent-nvme.pak --nvme-companion --persistent-disk
```

Attach the prepared copy as the primary companion with snapshot mode disabled
for that disk. The identity occupies a native block beyond the guest's original
capacity. Fenix86 checks its contents, capacity and logical block size before
starting the guest. The guest still sees 512-byte sectors. AHCI flushes the
drive after a write and NVMe requests Force Unit Access. On 4 KiB drives a
512-byte update retains the other bytes in the native block. With two
companions the secondary disk continues to use the RAM overlay.

A USB Bulk-Only guest disk uses the same prepared image and
`payload.py --usb-companion --persistent-disk`. Fenix86 writes through the
selected xHCI, EHCI, UHCI, or OHCI controller. It acknowledges a write only
after the drive completes SYNCHRONIZE CACHE and does not automatically retry
a write whose completion was lost.

A standalone inline hard disk (`--hdd`) also offers the five Settings tabs
and the full Disk Manager. Live changes and key bindings last for the
session. Settings that require a restart are unavailable without a settings
area. This profile starts with **Fill screen**. In the GPU tab, **Picture**
also offers 4:3 and native pixels. Scaling uses the active video rectangle
inside the VGA or Voodoo framebuffer.

**Display output** in the GPU tab offers **primary only** and **mirror**
on compatible pairs. With two independent UEFI framebuffers you can also
select **second only**. Single-output modes blank the other framebuffer.
They leave both physical links active. Both framebuffers must have matching
visible dimensions and separate memory ranges. The second requires a valid
active EDID. Their strides and pixel formats may differ.

On supported Skylake systems the two display engines can scan the same
1920x1080 framebuffer with independent timings. Connect the monitor and
open the lid before boot. This path requires a compatible eDP panel and
four-lane HBR2 DisplayPort sink. In external-only mode the driver blanks
the LCD and switches off its backlight on supported panels, preserving
the brightness setting. Disconnecting the monitor restores the LCD.
The menu keeps the preferred output and reports the temporary route.
On reconnection the driver checks the link before blanking the LCD again.
If training fails, leave the LCD open and reselect the desired output
after the monitor is ready. Some docks keep signalling a connected sink
when the downstream cable is unplugged. This path supports a single
stream and does not configure multiple independent monitors on a hub.

When firmware identifies an internal panel and an external display,
the menu labels them **LCD only** and **external only**. A reported
lid closure temporarily selects the external display. Reopening
the lid restores the selected mode. This requires a working lid event
route and a compatible pair of outputs. The selection is locked if only
one output is usable.

The Cherryview driver also supports a shared scanout for
two HDMI/DVI sinks with the Wyse 3040 port layout and 1080p60 timing.
Connect both before boot. This path does not train native DisplayPort.
BIOS with one VBE surface cannot supply a second independent framebuffer.

On x64 UEFI, the Cherryview scanout can use write combining on the
fully visible pages of a prefetchable graphics aperture. Fenix86 keeps
partial and adjacent pages uncached. It sets the cache policy on each
processor using its own page tables after firmware handoff.

For persistent OSD settings, build the guest payload with `--settings-disk` and create a dedicated image using `python native/settings-image.py work/settings.img`. In QEMU, attach the image as a dedicated NVMe namespace with 512-byte logical blocks, to a SATA AHCI port, or to the IDE secondary slave (index 3) or secondary master (index 2). For a dedicated SATA disk or NVMe namespace with 4096-byte logical blocks, create the settings image with `--block-size 4096`. Each record occupies the first 512 bytes of its own native block. Press Enter to save in Settings. If no settings disk is found or multiple copies are present, changes apply for the current session. The guest and settings disks can use separate AHCI ports or NVMe namespaces.

`--audio` enables the shared PCM mixer on a detected analog HDA or Intel ICH ACĂ˘â‚¬â„˘97 output.

`--display-audio` tries stereo 48 kHz, 16-bit PCM on an already active HDMI
or DisplayPort HDA endpoint with a compatible ELD. If firmware supplied
monitor EDID, the sink manufacturer and product must match it. Pass both
audio options to allow analog fallback. With a settings disk, the SOUND tab in
Win+F11 can select a configured output, disable host audio, or restore automatic
routing. Choices marked with a dot apply when Fenix86 next boots.

On a full machine profile, **Host audio output** offers **digital + analog**
when separate endpoints can consume the same stereo PCM. This includes
a working display endpoint with a USB DAC, and Cherryview display audio
with the Wyse 3040 RT5672 headphone codec. These pairs can switch live.
Automatic mode on that board feeds both outputs. The headphone copy
tracks the codec clock with continuous stereo interpolation and a target
queue of 1,536 frames at 48 kHz. The display samples stay unchanged.
The RT5672 starts at 12/16 unless a headphone level has been saved.
**Volume** applies to both outputs. **Headphones** adjusts the codec
after the split.

On HDA, a display codec and a separate analog codec on the same controller
can listen to one stereo stream. **Host audio output** selects the active
branches. **HDA analog output** selects automatic sensing, speakers,
headphones, line-out or **speaker + phones** when the paths are compatible.
Automatic selection prefers connected headphones, then line-out, then
the speakers. A line-out on a docking station can feed headphones even
when it is labelled line-out. The shared stream uses the master volume.
Automatic host routing prefers a working digital display on these systems.
Use Enter to persist choices when a settings area is present.

Native HDA codec setup uses the
standard CORB and RIRB DMA queues. The immediate interface is used if the queues
cannot be initialized and their DMA has stopped. With no compatible digital
sink or active analog fallback at boot, Fenix86 waits for a compatible sink
on any initialized HDA controller. While playing, it keeps the current pin
until the sink is lost or becomes incompatible. It then mutes the output,
continues servicing Sound Blaster PCM, and tries the original pin, eligible
pins on that controller, then other HDA controllers. Before switching
controllers it prepares independent DMA buffers and waits for the old
stream to stop. An active analog fallback remains selected. A local QEMU
model checks HDMI and DisplayPort packets, stereo slots, stream handoff and
recorded PCM. Physical display-link audio still needs qualification.

`--ethernet` bridges the guest NE2000 to a supported Intel 82540EM, 82544GC,
82545EM, 82574L, 82576, I210/I211 copper or I219-LM/V adapter, an Intel PRO/100 PCI adapter,
an AMD PCnet PCI adapter, or a Realtek RTL8139, RTL8111B/8168B (MAC revision
17), RTL8111CP/8168CP (revisions 18, 23 and 24), RTL8111C/8168C (revisions
19–22), RTL8111D/8168D (revisions 25 and 26), RTL8111E/8168E (revisions
32–34), RTL8111F/8168F (revisions 35 and 36), RTL8111G/8168G (revisions 40
and 42), or RTL8111H/8168H (revision 46). The D profiles apply the bundled
PHY firmware when the ROM signature matches. E, F, G and H use bundled
revision-specific firmware with bounded polling. G and H use OCP.
See `native/firmware/REALTEK-NOTICE` for provenance and redistribution terms.
The Realtek gigabit profiles have QEMU PCI-model coverage. Physical adapters
await qualification.
The Intel I219-LM/V profile supports the Sunrise Point MAC family at
8086:156f/1570/15b7/15b8/15b9/15d7/15d8/15e3/15d6/0d53/0d55. It expects
a firmware-initialized copper PHY. For firmware-managed ultra-low-power
states it requests PHY wake and waits for acknowledgement before touching
the MAC or its DMA rings. It restores the prior request bits on timeout and
leaves an existing management request untouched. Host PHY reset restrictions
still apply. On a software-owned PHY the driver probes for sleep even without
a firmware status indication. It switches back to in-band access, verifies
the PHY reset and fresh NVM configuration indication, and applies the active
bank's supported PHY settings when the board requires software configuration.
The PHY wake page uses indirect writes under a temporary access gate.
The driver restores the gate after a write failure while it owns the PHY.
It declines attachment on unreadable or unsupported required settings.
The local QEMU fixture checks both ownership paths with the 82574L packet
engine. Physical I219 adapters and other MAC families await qualification.
The Atheros L1E path supports AR8121, AR8113 and AR8114 at PCI ID 1969:1026.
The local QEMU L1E register model verifies PHY initialization, both receive
pages, transmit DMA and link recovery on BIOS and UEFI, IA-32 and x86-64.
FreeDOS HTTP and Windows 2000 ICMP pass through the guest NE2000 bridge.
The physical Eee PC 901 adapter still needs validation.
When no supported PCI adapter attaches, the same option can bridge the guest
to a USB CDC ECM, CDC NCM, RNDIS or ASIX AX88772 adapter on xHCI. Connect the USB adapter
before boot. The same adapter can reconnect without changing the guest MAC.
CDC NCM uses NTB16 with CRC disabled. RNDIS uses the classic Ethernet
encapsulation and the adapter's current MAC address. Both can receive multiple
frames in a single USB transfer. Fenix86 uses the first matching configuration
advertised by the adapter. Devices with a supported status endpoint can report
carrier loss and restoration while USB remains connected.
SuperSpeed ECM, NCM and RNDIS use the USB endpoint companion descriptors.
The RTL8152 vendor path supports USB ID 0bda:8152 with chip revision 0x4800
at full and high speed. It reads the adapter MAC and polls negotiated carrier.
RTL8153B revisions 0x6000 and 0x6010 (USB ID 0bda:8153) can also use the vendor
protocol at full, high and SuperSpeed. Standard CDC configurations take precedence.
Revision 0x6010 uses the pinned RTL8153B USB and PLA firmware from linux-firmware,
with the original Realtek licence in the firmware directory. The vendor path
keeps firmware that reports the bundled version or newer.
RTL8153A revisions 0x5c10, 0x5c20 and 0x5c30 select their corresponding
RTL8153A USB, PLA and PHY firmware from the same distribution.

Vendor-mode ASIX AX88179, AX88178A and compatible Cypress, D-Link, Sitecom,
Samsung, Lenovo, Belkin, Toshiba, MCT and Allied Telesis adapters share the
xHCI Ethernet bridge. Their vendor interfaces must advertise ff/ff/00.
It supports USB full-speed, high-speed and SuperSpeed, validates receive batch
metadata and polls the negotiated Ethernet speed and carrier.
When a transmit request arrives while the host link is down, the DP8390
transmitter completes and reports carrier loss in its status register.
Frames reach the wire again once the host link returns. The QEMU link-cycle fixture is
`python native/tests/check.py ethernet bios x64 WORK --ethernet-link-cycle`.
The RTL8139 revision 0x20 can use its C+ DMA descriptors, with legacy mode
for earlier revisions or when the C+ enable bits cannot be set.
For RTL8139C+ in QEMU, add `--nic-model rtl8139`.
For AMD PCnet in QEMU, add `--nic-model pcnet`.
For Intel PRO/100 ARP testing, select i82557b, i82559er, i82562 or i82801.
The QEMU eepro100 model does not update its PHY link bit with set_link.

`--guest-profile nt5` selects the experimental Windows NT 5 profile for the
software CPU. It presents a Pentium III and paces the guest clock at one eighth
of wall time after the paged kernel starts. This gives the interpreter more
instruction time between guest timer events during Windows initialization.
The profile also enables bus-master DMA for the guest virtual PIIX3 ATA hard disks. The guest BIOS and legacy drivers can still use PIO. ATAPI optical uses PIO.

`--usb-keyboard` enables USB HID boot keyboard input. Fenix86 uses xHCI when it initializes successfully and otherwise tries a UHCI controller for keyboard and mouse input. Its key events use the guest PS/2 keyboard and the native menu shortcuts. `--usb-mouse` delivers relative movement and the three boot-protocol buttons through the guest PS/2 mouse. One xHCI controller can serve a keyboard, mouse and disk simultaneously. UHCI scans the two root ports of each initialized PCI controller, up to eight controllers, and follows up to five full-speed hub tiers. It can attach boot input and access the selected USB boot disk through the same hub. The QEMU input tests exercise two hub tiers. A keyboard and a mouse can use separate UHCI controllers, and a connected standby device can take over when the active device of its class is removed. PCI OHCI supports boot keyboards and mice on root ports and up to five full-speed hub tiers. Boot input and the selected USB boot disk can share a hub. The QEMU input tests exercise two hub tiers. A halted input endpoint gets one recovery attempt before another valid report. Fenix86 clears endpoint halt, restarts with DATA0 and releases held keys or buttons. USB boot input can attach and reconnect while the guest runs. xHCI supports USB 2 hub routes up to five downstream tiers, with a twelve-slot controller limit. The same xHCI controller can serve the selected boot disk behind a hub. High-speed Bulk-Only storage on xHCI and EHCI uses SCSI reads up to 4 KiB. The guest disk is selected at startup. On a chipset with companion controllers, an active EHCI storage controller retains the high-speed disk while handing low- and full-speed root-port input to its UHCI companions. xHCI, UHCI and OHCI can negotiate a relative mouse report with a vertical wheel. They fall back to the three-byte boot mouse report for unsupported layouts. The guest sees the wheel through IntelliMouse PS/2. xHCI initializes SuperSpeed hubs at 5 Gb/s, powers their downstream ports, and can reset a port and construct the child's route. Hub interrupt reports identify the changed ports for USB 2 and SuperSpeed. Slow polling checks otherwise idle hubs, and the previous polling cadence resumes if the notification endpoint fails. A local QEMU SuperSpeed hub model with usable downstream ports verifies Bulk-Only reads and RAM-overlay writes at a 5 Gb/s link speed, with 512-byte and 4096-byte logical sectors. BIOS and UEFI pass on IA-32 and x86-64, with up to five hub tiers in the test matrix. Removing the disk or a parent hub rejects subsequent guest reads. MS-DOS file copy and Windows 2000 login also pass behind two SuperSpeed hubs. xHCI reads each port protocol's advertised speed identifiers and separates the controller-specific slot value from the USB transfer speed used to configure endpoints. A local QEMU variant verified 12 Mb/s keyboard reconnection and 5 Gb/s storage with remapped identifiers behind hubs. For hubs that advertise a SuperSpeedPlus BOS capability, xHCI also reads the extended status after port reset to identify the negotiated lane rate and count. It selects a matching controller speed ID or uses the legacy 5 Gb/s ID so the controller can resolve the actual link during addressing. A local QEMU model verifies 10 and 20 Gb/s slot selection and storage reads. Physical link throughput, other downstream device classes, SuperSpeedPlus isochronous endpoints and UAS remain open.

`--usb-audio` prefers compatible xHCI playback devices for the analog route. Fenix86 can discover full-speed USB Audio Class 1 on a root port or along a USB 2 hub route. It plays 48 kHz stereo 16-bit PCM and can select that rate when the endpoint reports a compatible range and supports frequency control.

USB Audio Class 2 playback supports full-speed, high-speed and SuperSpeed Type I stereo PCM with a directly connected Clock Source or a path through Clock Selectors and Clock Multipliers. Fenix86 checks the current input before trying other inputs on a writable selector. It reads each multiplier ratio and works back from the 48 kHz stream to an exact source rate. When the source supports that rate and can be changed, Fenix86 sets the required rate and reads it back. It checks clock validity when the source exposes that control. If activation fails, Fenix86 restores previous settings while the device is still responding. The 16-bit mixer also feeds three- and four-byte PCM subslots with zero-filled low bits. High-speed and SuperSpeed playback support service intervals from 125 µs to 1 ms. On SuperSpeed, xHCI uses the companion descriptor to reserve the maximum payload per interval independently of the maximum packet size.

Asynchronous playback in either class supports a separate explicit feedback endpoint. Full-speed feedback uses three-byte Q10.14 values. High-speed and SuperSpeed feedback use four-byte Q16.16 values per microframe. Fenix86 limits packet lengths to the endpoint capacity. It uses nominal packet lengths before valid feedback and after three seconds without valid feedback. UAC2 implicit feedback uses the sample count from an associated isochronous PCM input in the same audio function, with a matching Terminal clock entity. Fenix86 adjusts the output rate when the two endpoints have different service intervals. A local QEMU SuperSpeed hub model and a synthetic Class 2 DAC verify 48 kHz stereo over two 5 Gb/s hubs, including explicit feedback, reconnect and a boot disk sharing the hub. Windows 2000 Sound Recorder played a 12-second stereo WAV from an ATAPI CD. Captured USB PCM verifies the intended left-only, right-only and stereo passages on BIOS x86-64 and UEFI IA-32. The UEFI test attached the DAC after the login screen responded. SuperSpeedPlus isochronous companions and physical DAC qualification remain open.

Automatic mode tries enabled HDMI/DisplayPort audio first. The analog route also supports HDA and AC97 if no compatible USB output is present at boot. When startup finds no active audio output and analog USB is enabled, the first compatible DAC can start playback after boot. An active USB route resumes playback when a compatible DAC reconnects. Guest SB16 DMA continues silently during the gap. For a Class 1 WAV capture in QEMU use `native/tests/check.py speaker bios x64 WORK --audio-model usb --seconds 12`. The same QEMU fixture accepts `--xhci-hubs` to exercise a hub route.

`--voodoo2` adds a virtual 12 MiB 3dfx Voodoo2, using the portable software
rasterizer. It reserves another 112 MiB of host memory. The virtual card
takes over the same framebuffer when a guest enables its video output.
When the display has a separate physical core, it can render alternating
Voodoo2 scanlines between display refreshes. With a qualified fast host
clock and another physical core available after audio and display, the
software renderer also consumes queued writes on that core. It skips
scanout until the guest selects a valid video mode. With fewer cores,
the guest thread continues to execute the writes directly.

The translator only prepares triangle snapshots for an available
submission path (VirGL, isolated Gen8 or an armed 3D ring). Detecting
a compatible PCI device alone does not enable translation.

A live Cherryview display keeps the low GGTT region reserved. The
generic Gen8 ring would reuse that region for the guest framebuffer.
Fenix86 therefore leaves the ring to the isolated Cherryview renderer.
The isolated renderer requires an ACPI root and declines platforms with
DMAR or IVRS because its private buffers require direct DMA addressing.

With `--experimental-gen8`, the virtual Voodoo2 can also try Intel
Cherryview after its first buffer swap. Before attaching, Fenix86 renders a
flat and a point-textured triangle. It checks RGB565, Z16, pixel counters
and untouched pixels, including two distinct texels from a nonzero mip level.
Color, depth and decoded textures use private GPU buffers. Supported
draws that can reject fragments also report the first failed test to a
separate private buffer. This includes local point-sampled and bilinear
textures with affine coordinates. Fenix86 uses the CPU's mip-level calculation
and evaluates texel coordinates with integer arithmetic in the shader. Startup exercises depth, chroma,
both alpha tests, a textured chroma edge one fixed-point unit before
a texel boundary, and bilinear sampling with a gradient-selected mip. Fenix86 checks returned coverage and counts before
copying back color or depth. Rejecting W-buffer draws use an integer depth
calculation that startup checks at the W = 1 boundary. Local perspective
draws with fragment rejection use exact CPU-prepared coordinates and span
LOD; the GPU performs sampling and fragment tests. Constant W = 1 uses the
integer coordinate planes directly. TMU1 pass-through and combined
texturing use the same exact coordinates and integer texture combiner,
including trilinear mip blending. Startup verifies the odd-mip blend.
Textured RGB and alpha modulation can also run with fragment rejection.
Startup verifies two modulated texels and the alpha-test boundary.
Fragment rejection also supports RGB565 framebuffer blending and the
auxiliary alpha plane. Fog can use a constant, Z, iterated alpha,
the integer W coordinate or a W-indexed table. Startup checks color
and alpha blending with rejected neighbors and both W-based fog modes.
The patterned 8x4 stipple mask can reject fragments before depth tests.
Startup checks the masked RGB565 and auxiliary writes against known pixels.
Rotating stipple follows triangle raster order and persists across draw and
linear-framebuffer commands. Cherryview receives a phase for each covered
scanline and validates its reject results before publishing framebuffer data. Overlapping color and auxiliary ranges, differing
pitches, and oversized sample tables use the CPU for these draws. A failed submission
replays the draw and leaves later draws on the CPU. The adapter has been
checked with a simulated device fault and the CPU fallback in QEMU.
Physical Cherryview validation and throughput measurements remain open.

`--render-rectangles` exposes a portable F86GCU feature for bounded RGB565 and
XRGB8888 fills and copies in guest VGA memory. The guest can discover it
through the F86GCU feature register. The default workspace is 1 MiB.
`--wgpu-memory-mib 64` enables the same 64 MiB workspace capacity as the
WyseDOS default. The supported workspace sizes are 1, 32, 64 and 128 MiB.
The workspace is reserved from host RAM and exposed through a dedicated PCI
BAR. F86GCU uses a separate 8 MiB VGA framebuffer at every workspace size.
Private RAM backends with synchronous command validation may advertise
`WGPU_FEATURE_SYNC_SUBMIT`. The updated Windows 98 HAL on the Fenix86 driver
CD uses this to reduce register traffic. Older drivers retain their original
submission method. Both paths apply the same packet and surface checks.
On supported Intel Gen9 systems, the guest can write packets directly to
a separate, page-aligned CPU allocation. The PCI device still validates
a snapshot of each submission. This mapping excludes control registers,
device memory and the framebuffer. GPU rendering can keep its own surfaces
active independently of the command buffer.
With a settings disk, the GPU tab in Win+F11 can disable F86GCU or choose a
workspace up to the capacity reserved in the boot image. Save with Enter.
This takes effect the next time Fenix86 itself boots.
The native CPU backend publishes each fence after writing pixels. The opt-in
`--wgpu-smp` option can share large draws with an idle display worker on a
separate physical core. With no such core, the bootstrap processor draws
all rows. The display worker does not assist from the bootstrap core's
SMT sibling. Commands use
surface geometry and offsets. The NT5 WinVBE miniport and WDM owner can route
eligible DirectDraw fills and copies through this feature with an uncached
aperture. The device's portable path takes priority. A confirmed refusal
before submission allows the Gen8 path on guests that support its cache
instructions, or WinVBE's software fallback on other guests.

QEMU's secondary `virtio-gpu-gl-pci` adapter can also execute 32-bit color
fills up to 64 by 64 pixels through VirGL. Fenix86 qualifies the queue with a
fenced color and alpha readback before using it. Each successful draw copies
the completed pixels to guest memory before the F86GCU fence is published.
Other rectangle operations and failed qualification use the CPU backend.
VirtIO VGA can provide the BIOS display and the VirGL control queue at
the same time when firmware leaves that queue uninitialized. Fenix86 leaves
queues owned by the active firmware display alone.

The same adapter runs flat RGB565 and XRGB8888 triangles with bounding boxes
up to 64 by 64 pixels. Synchronous opaque flat and affine textured draws
can use a separate target up to 128 by 128 when their shader arithmetic
is exact. The fragment shaders apply F86GCU's pixel-center and top-left
rules and return a coverage mask with the rendered color.
It samples affine and perspective-correct clamped textures with power-of-two
dimensions up to 256 by 256. Point sampling supports both coordinate modes.
Bilinear sampling supports affine coordinates and follows F86GCU rounding.
The source can be RGB565, XRGB8888, ARGB8888, ARGB1555 or ARGB4444.
The GPU samples RGBA, and Fenix86 uses the portable rules for Gouraud
modulation, fragment rejection, blending and Z16 when the draw requires
them. A changed texture is uploaded inline in the same VirGL stream as
its draw. An unchanged expanded texture reuses the existing GPU copy.
Windows resident draws can retain up to eight sampled textures on the GPU.
Fenix86 checks the guest source bytes on each use, including writes to a
texture at the same address. It queues replacement uploads before their
draws and retains the original upload path if host memory is unavailable.
A F86GCU texture batch validates every descriptor before drawing. The base
capability allows eight records and the large-batch capability allows 24.
VirGL places eligible draws that share a texture in separate
viewports of one GPU surface. It stacks their pixel bounds and reads back
only the bounding rectangle of the batch. Draws with a common destination
can share one viewport when they use no depth or blending and any texture
modulation uses constant color. Alpha-tested draws can use the shared
viewport when vertex alpha is constant. The shader discards failing
fragments, preserving the previous GPU color. Fenix86 copies the covered
pixels after readback. Compatible RGB565 source-over batches seed one
shared destination with its existing color. Each draw uses a private GPU
copy of the destination columns the draw may sample, combines texture and
constant diffuse alpha, and quantizes the result to RGB565. The destination is
read only after the last draw. Other batches keep separate viewports for
ordered CPU color and Z16 composition before the shared F86GCU fence.

A guest that negotiates resident color can reserve an RGB565 window with
BEGIN, submit compatible blends with DRAW, and publish its pixels with
END. The VirGL window can cover up to 1024 by 1024 pixels. Large affine
textured draws can remain resident when a common power of two reduces the
edge numerators and area exactly within the shader's integer range. The
coverage bias is applied after reduction. DRAW acknowledges queued work
and leaves the completion fence at its prior value. END waits for the GPU and writes the completed color
and fence. Use END before presenting, reading or writing the window, or
submitting an ordinary F86GCU operation. A rejected DRAW leaves earlier
accepted work intact. If END reports device loss, the guest can replay
the window from its original framebuffer pixels. Velocity9x negotiates
resident color on compatible DirectDraw targets and uses END before
returning the surface to a CPU caller or presenting it through the VGA path.

Run `python native/tests/check.py render_rect bios x64 <work> --virgl`
with a QEMU build that supports SDL/OpenGL to require virtual GPU execution
and check color, depth, rejected pixels, pitch padding and F86GCU fences.
Use `--virgl-vga` to require visible VGA output on the same virtual card. The
primary VirtIO VGA profile passed under BIOS and UEFI on IA-32 and x86-64.

The same payload exposes a separately negotiated F86GCU triangle command. It
draws RGB565 or XRGB8888 triangles with pixel-center coverage. Backends can
advertise Gouraud shading and interpolated Z16 depth independently. Gouraud
commands supply RGB888 at each vertex. For RGB565 surfaces, the backend
interpolates the full colors before quantizing the result. The device validates
surface spans and publishes the fence after color and depth writes complete.
The reference backend runs on the host CPU. The NT5 WinVBE Direct3D HAL
advertises the negotiated features for in-bounds, untextured draws. With depth
control, the driver supports linear Z16 surfaces, depth clears, all eight
compare modes and optional depth writes.

The device can also advertise the textured triangle command. It samples one
RGB565 or XRGB8888 texture using perspective-correct coordinates, nearest
or bilinear filtering and edge clamp. The sample can replace the diffuse
color or modulate it. Textured draws can use Z16 and Gouraud shading. WinVBE
advertises these opaque texture formats when F86GCU negotiates support.
WinVBE advertises repeat addressing when the device supports it. Repeating
draws accept signed coordinates and preserve tile crossings through
perspective interpolation. Both axes must use the same address mode.
The native backend also advertises a separate straight-ARGB8888 texture alpha
feature. It filters alpha alongside RGB and blends the result over RGB565 or
XRGB8888. Separate features enable ARGB1555 and ARGB4444 textures and
repeated UV on both axes, including filtering across the seam. Independently
negotiated fragment blending supports interpolated vertex alpha, optionally
multiplied by texture alpha, and multiplicative destination color for
lightmaps. A separate additive blend feature adds alpha-weighted source
RGB to the destination with saturation. WinVBE supports source-alpha
blending over the destination and source-alpha additive blending when the
device reports those capabilities. WinVBE exposes ARGB8888 textures when
the device reports texture alpha, plus ARGB1555 and ARGB4444 when it
also reports packed texture alpha. The combine mode selects vertex alpha,
texture alpha, or their product before straight-alpha blending. WinVBE
also exposes the negotiated alpha comparison. The alpha test compares
against an 8-bit reference before writing color or depth. It can run
with or without blending.

The optional `--experimental-gen8` payload setting tries the Intel
Cherryview renderer on IA-32 or x86-64. It searches PCI display functions for
Intel 22b0 through 22b3 with enabled memory decoding and bus mastering, a
usable MMIO BAR below 4 GiB, and sufficient GGTT space. On first use of
each surface format, it verifies a private draw including color, uncovered
pixels and row padding. A mismatch keeps that surface format on the CPU.
The renderer handles flat or Gouraud triangles in RGB565 or XRGB8888, with
affine or perspective textures using edge clamp or repeat and nearest or
bilinear filtering. The triangle bounding box and the texture may each be
up to 1024 by 1024 pixels. Private staging uses the actual row width
rounded to 64 bytes. Constant-depth draws can test against a private Z16
surface in Tile-Y layout. All comparison modes and read-only depth are
supported. The adapter copies back color and writable depth after the
GPU completion marker. At first use for each color format, a private 4x4 draw sequence
checks color and depth readback for every comparison and for read-only depth.
A mismatch keeps constant-depth draws in that format on the CPU. With varying
depth, eligible Gouraud and textured draws use Gen8 shading and the
portable renderer's integer depth test. Its coverage rules still apply.
The CPU shades any covered pixel missing from the GPU result. Perspective
texturing interpolates weighted UV and reciprocal W, then divides before
sampling. A private first-use image tests point samples and uncovered pixels.
A mismatch keeps perspective textures on the CPU. For textured or Gouraud
RGB565 draws with constant or disabled depth, the renderer also checks
source-over blending, additive blending and alpha rejection on private
pixels. Compatible triangles can share one texture upload and destination
rectangle. The GPU applies the alpha comparison and blend in order.
For alpha textures the sampler can read ARGB1555 and ARGB4444 directly.
Each format first has to pass point and bilinear readback. A mismatch
retains the expanded BGRA texture path.
For an eligible offscreen RGB565 buffer the renderer can retain a private
copy between BEGIN and END. Compatible affine draws and untextured
triangles share this surface. Each draw must target the same complete
buffer. A Z16 surface may accompany that buffer after the backend passes
both constant and interpolated depth checks. The first depth draw imports
the linear guest rows into a private Y-tiled surface. Further draws must
keep its offset and pitch. The host rejects overlapping texture sources.
A disjoint fill while depth is active requires a drain and retry.
After the RGB565 fill self-test passes,
the GPU can also clear a rectangle inside the retained surface. Fills on
disjoint surfaces complete separately. Velocity9x excludes the displayed
and retiring buffers, even when the flip chain reuses offset zero.
The Cherryview renderer combines up to 96 private lists per submission.
A 768 KiB host allocation holds the commands, state and vertices. Each
pixel shader binding table uses a 64 KiB window into the surface heap.
For the recognized firmware idle configuration the renderer selects a
roughly 50 microsecond render idle timeout. It releases forcewake after
posting the ring tail and waits for completion through a memory fence.
Closing the engine restores the original idle settings. This does not
change processor frequency requests or power limits.
The renderer waits before reusing its batch, replacing a sampled texture
or publishing pixels at END. Draws using shared scratch textures remain
synchronous. END copies back dirty color and depth surfaces, preserving
guest row padding. Failure
or a render engine reset discards the private result. The command aperture and guest framebuffer stay in
CPU-owned memory.

The renderer keeps a validated row for each of four recent solid fills
in private memory after successful GPU readback. Matching fills with the same dimensions,
pixel format and color can repeat that row without changing row padding.

With `--wgpu-smp` a spare physical core can prepare and submit private
Gen8 draws when the fast host clock is available. The main core validates
each group and copies its packets into an eight-slot queue. The worker
uses only the private copies and renderer resources. The GPU still has
at most one private submission in flight. Synchronous draws and texture replacement
wait for queued work. A worker timeout or failed draw disables the renderer
and prevents publication. Without a worker the main core submits directly.

Four optional texture pools hold 128 tiny, 64 small, 16 medium and 8 large images.
The renderer allocates up to 4.5 MiB for source snapshots and the same
amount for sampler data. Normally each reuse requires an exact match
of every source row. A driver that explicitly selects
`WGPU_FLAG_BEGIN_STABLE_SAMPLERS` keeps those rows immutable until END.
The first use in that window still compares the source or uploads a copy.
Later matching draws can use the private copy directly. A changed source
pitch, cache eviction, disjoint fill or new window requires revalidation.
On SSE2 hosts the renderer compares 64 bytes at a time and checks remaining
bytes separately. The Gen8 backend flushes the commands and state separately
to avoid flushing the unused gap in each batch.
A detected change at the same address forces an upload. Row padding is
ignored and sampler state is set on each draw. If the optional allocations
fail, the renderer uses the ordinary upload path. Hardware filtering and
interpolation may differ from the portable renderer near rounding boundaries.

Other operations, including destination multiplication, use
GPU shading with portable coverage, depth and blending. Color, depth and texture
surfaces can share a pitch and occupy disjoint columns of the guest heap.
The CPU renderer also handles missing hardware and GPU failures. Host
fixtures cover submission staging and encoded sampler state. QEMU verifies
the CPU fallback. Pixel equivalence and throughput on physical Cherryview
remain unqualified.

## Installation from BIOS or UEFI

Build both targets and choose a storage profile. For a single system disk,
build a payload with a persistent guest partition and an ATAPI CD drive.

```sh
python native/payload.py work/local.pak --single-disk --atapi-cd --ram-mib 128
python native/install-image.py work/local-installer.img --payload work/local.pak --installer
```

The installer creates the Fenix86 boot area and ESP, then an MBR type 0xDA
partition with 1 MiB reserved for its own metadata. The guest sees only its
512-byte sectors after this header. Fenix86 reserves a further 128 MiB plus
one sector outside the partitions for BIOS updates. The target needs at least
the boot layout size plus 145 MiB and one sector, up to 2 TiB. Use a disk on
a supported IDE, AHCI or NVMe controller. Firmware detection alone does not
guarantee a native driver can access the controller. Boot requires a matching
disk signature, geometry and volume header.

**Back up the disk before formatting.** A new guest needs its own OS. Boot
from a supported bootable guest CD after removing the installer. Formatting
does not migrate the old OS. This quick format clears the guest boot area
and end of the guest disk. Old contents elsewhere may remain readable.
Guest writes are persistent. A separate companion drive is optional in
other profiles. To build media with an existing payload, run the following.

```sh
python native/install-image.py work/fenix86-installer.img --payload efi/build/native-laptop/dos.pak --installer
python native/tests/check_install.py bios ia32 work/fenix86-installer.img work/test-bios-install
```

The default installer starts on BIOS with EDD disk services, UEFI IA-32 or
UEFI x64. With `--installer`, the default `--sector-size auto` packages two
target layouts on a single USB image. The installer selects the layout that
matches the destination's logical sector size. A 512e drive reports 512 bytes.
A native 4Kn drive reports 4096 bytes. The source USB uses 512-byte logical
sectors.

Use the same image to check a 4Kn installation in QEMU.

```sh
python native/tests/check_install.py uefi x64 work/fenix86-installer.img work/test-4kn-install --controller nvme --sector-size 4096
```

Setup draws the startup artwork and a progress strip in BIOS VGA mode 10h
or the active UEFI framebuffer. UEFI can use the firmware console when no
compatible framebuffer is available. The menu reads disk metadata and skips
the initial full-image checksum pass. Check your download before using it.
Corruption in the image body can now be detected **after** writes have begun.

Select **Install Fenix86** with the arrow keys and **Enter**. The disk table
shows up to four drives per page. Check the identifier, capacity in MiB,
logical sector size and status again in the confirmation dialog. UEFI
numbers are local to the current list. Where available, the label includes
the bus, port or namespace, PCI device and function, and EFI partition number.
During an EFI update, capacity and sector size refer to the parent disk.
If firmware cannot identify it, these fields show **--**.

The installer excludes its source disk. Disconnect unrelated storage before
installation. The guest receives all space available after the Fenix86 system,
metadata and update areas. Partition the virtual disk inside the guest OS setup.

- **Blank** means the initial metadata samples were empty. Setup checks the
  firmware region and guest boot and end areas before writing. This is not a scan of all guest sectors.
- **Contains data** opens a confirmation with **Cancel** selected.
  Choosing **Format and install** and pressing **Enter** replaces the disk layout and writes a freshly formatted
  Fenix86 filesystem. Back up the entire disk first. This removes access to all
  existing partitions including any installed operating system. It does not
  import that system as a guest or securely erase all remaining sectors.
  **Esc** cancels before the final confirmation. Once writing starts, keep power on.
- **Interrupted** can resume from the same package if the marker matches
  the disk geometry and all written blocks match the bundle or are zero.
  If a format was interrupted with old data still present, a normal resume
  can fail. The old filesystem cannot be recovered by this option.
- **Update or restore** appears only when Setup detects an installation for the
  current boot mode. Choose the update target again. The BIOS and UEFI
  updaters operate separately. Neither converts another operating system to Fenix86.

Setup checks writes by reading them back and computes a checksum during the copy.
It publishes the boot sector only after the checksum matches. UEFI also flushes
the marker, staged image and final boot sector. Disconnect the installer and boot
the installed disk with **Restart computer**. A companion payload still requires its separate guest drive.

### Debug

Choose **Debug** in the BIOS or UEFI installer for a separate diagnostic
menu. **Computer Info** shows host firmware, CPU and memory, the selected
execution backend, physical disk models and PCI hardware. Use the arrow keys
to focus Previous, Back or Next and Enter to activate the button. A mouse
click also activates it. Page Up and Page Down change pages immediately.
Device names come from the offline [PCI database](../LICENSES/pci.ids.txt).
Unknown devices retain numeric IDs. An HDA codec ID is separate from the
PCI audio controller ID.

**Run all** collects the inventory, CPU speed, five RAM workloads, a
4096-read timer sample and the current ACPI counters. The RAM benchmark
measures CPU, virtual PC device and host time and checks the result.
**ACPI events** displays cached interrupt and firmware notification counts
until you leave the screen. An unavailable SCI route is reported explicitly.

**Export selected** uses the last selected tool. Left and Right on the
export row change the tool. **Export all** writes all available results into
one new text file in `LOGS` on the installer USB. Keep `LOGS/FENIX86.ID` on
the stick. The installer uses a per-image marker to identify the volume.
A second matching clone makes the destination ambiguous. Export requires
one matching USB device with 512-byte sectors. An image copied to another
stick carries the same marker. Keep only the intended copy attached.
No internal disk is used as an export destination. Results in memory are
lost on restart.

### Hardware test

Choose **Hardware test** even if there is no eligible installation target.
On the host screen, use the arrows and Enter to run a CPU CRC32 check, a
16 KiB scratch RAM test, read disk samples, or list PCI controllers.
**Firmware disk read** checks eligible targets through BIOS or UEFI. It
can succeed even when a native storage driver cannot access the disk.

**Virtual PC tests → Native disk test** uses the actual Fenix86 storage
drivers. It checks AHCI identification and samples the first, middle and
last blocks on detected AHCI, NVMe and IDE disks. For a recognized Fenix86
layout it also checks the partition bounds and volume header. The test
issues no disk writes. Read success does not prove that the correct disk
will boot or that the file systems are healthy. Use the arrows to select a
disk and see its failure reason. Enter on **Back** or Esc returns to the
suite. Space skips the test. Run all advances after three seconds. The
first scan is reused until reboot. The table holds at most 128 entries.
The serial log contains every result. On a fatal graphical startup error,
press Enter on **Restart computer** to reboot the host.

Use a fresh QEMU installation to exercise the test and compare disk contents
before and after. Add `--broken-header` to check detection of damage on a
disposable copy. Use `uefi64` for NVMe 4Kn and `bios` or `uefi32` for SATA.

```sh
python native/tests/check_setup.py bios work/fenix86-installer-universal.img work/check-native --source ehci --native-disk work/sata/target.img
```

**Virtual PC tests** launches a temporary 32 MiB guest. No existing guest or
installation target is attached. Use the arrows and Enter to choose one test,
run all or restart. Space skips a running check. Esc returns from the disk table or skips other tests. Select Yes, No or Skip
when asked about the picture or sound. Choose **Restart** and press Enter to confirm a restart.
Remove the installer first to return to the normal boot disk.

| Test | What to check |
| --- | --- |
| VGA graphics | Color bars, gray ramp, checkerboard and pixel readback |
| Voodoo2 | RGB565 triangle and background readback, followed by a CPU-projected rotating cube |
| Sound Blaster | A synthesized launch effect via guest SB16 PCM |
| OPL3 stereo | Night drive uses YMF262 NEW mode. Left melody on bank 0 and right bass on bank 1. |
| Keyboard | Press A, B, C and Enter in order |
| Mouse | Move the pointer and click the left button |
| CPU speed | Integer loop iterations per guest second, measured with the guest PIT |
| Guest RAM | Two patterns over 30 MiB, excluding the lowest and highest MiB |
| IDE disk (RAM) | Write and read back 16 KiB on a temporary 2 MiB RAM disk |
| Native disk test | Read-only host storage snapshot requested through a fixed report in diagnostic RAM |
| Floppy | Read host FDC media or a USB floppy snapshot without writing |
| CD-ROM | Read first, middle and last blocks of host IDE, AHCI and USB data discs |
| Ethernet | N/A without a bound host controller. Otherwise check NE2000 packet RAM without a wire or link test. |

For removable drives, N/A indicates that a drive with readable media was
not available. Insert the disk before starting the check. Open the test
again to rescan. Back returns to the list. A failed read after capacity
detection is reported as FAIL. The sound test uses two independent
two-operator voices and does not check all four-operator algorithms.

A successful graphics test can use software rendering. It does not certify
physical GPU acceleration. Keyboard and mouse input can arrive through USB
or PS/2. Test the desired device directly. No network traffic is generated.

Run these checks against disposable QEMU disks in new output directories.

```sh
python native/tests/check_setup.py bios work/fenix86-installer.img work/qa-bios --source xhci
python native/tests/check_setup.py uefi64 work/fenix86-installer.img work/qa-uefi
python native/tests/check_install.py bios ia32 work/fenix86-installer.img work/qa-format --case format
python native/tests/check_install.py bios ia32 work/fenix86-installer.img work/qa-cancel --case format-cancel --usb-source ehci
```

To compare diagnostic builds, use one disposable directory per image and
run them sequentially with the same QEMU version. This BIOS test selects
the N270 CPU model under TCG. It times the transition from **Virtual PC
tests** to the diagnostic menu at serial milestones, then runs **CPU speed**
three times and reports the median. Compare real machines separately using
the same boot media and peripherals. The score measures guest throughput
and depends on the emulator, host timer and device overhead.

```sh
python native/tests/check_setup.py bios work/fenix86-installer-universal.img work/qa-speed --source ehci --speed
```

The QEMU installer check accepts `--controller nvme` with either UEFI
architecture. It tests the install and boots the target with fresh UEFI
variables and the installer media disconnected.

To check the installed settings area, use a fresh, empty single-disk
installation with the 128 MiB profile. The test only writes a disposable
overlay. Choose bios for IDE, uefi32 for AHCI or uefi64 for 4Kn NVMe.

```sh
python native/tests/check_installed_osd.py bios work/qa-install/target.img work/qa-settings
```

### Updating guest drivers and game libraries

Updating Fenix86 changes the software that starts the virtual PC. Each guest disk
keeps its own drivers and applications. This applies to every host model and to
both BIOS and UEFI, including machines that boot Fenix86 from USB or the network.

1. Back up your guest disk before changing drivers. Check the release notes for
   changes to the drivers and libraries you use.
2. Extract the [driver CD](#fenix86-driver-cd) from the matching release's
   `fenix86-drivers.iso.zip` archive.
   Use **Win+F12** to mount the ISO as a CD and open its `README.TXT` in the guest.
3. Repeat for each guest installation. In DOS, check which files `CONFIG.SYS`
   and `AUTOEXEC.BAT` load. In Windows, follow the instructions for that version
   of Windows to update the affected devices. Restart the guest and verify
   the driver version and operation.
4. Check any game that required a separate compatibility library. A copy in
   the game directory can still take precedence over the updated system copy.
   Keep the original and replace only files identified in the game's instructions.
   See the [Windows Glide instructions](../drivers/windows9x/velocity9x/README.md#windows-glide)
   for an example involving a local copy of `GLIDE3X.DLL`.

For example, if road textures distort as you cross the start line in Need for
Speed III, check the installed graphics driver. An older Windows 98 disk can
still use a Velocity9x `V9XHAL.DLL` that lacks perspective correction.

### Update an existing UEFI installation

Choose **Update or restore** in the universal UEFI installer or create dedicated update media.

```sh
python native/install-image.py work/fenix86-upgrade.img --upgrade
```

Start that image in UEFI and choose the existing Fenix86 EFI partition.
The updater checks its guest payload and both current Fenix86 boot files.
It stages and verifies both replacement files before activating them and
keeps the previous files as B86IA32.BAK and B86X64.BAK. If interrupted after
the previous file was moved aside, start the same upgrade image and choose
the entry marked **resume**. A matching journal permits it to finish the
rename.

To restore the previous pair, boot the same upgrade image and choose the
Fenix86 partition marked **rollback available**. Choose **Restore** and confirm with **Restore**.
The installer verifies and stages both archived files before restoring them.
It preserves the installed guest payload and archives the pair it replaces.
If rollback is interrupted, start the same upgrade image, select **resume**
and confirm **Restore** to finish the rollback. You can apply the update
again with **Update** once rollback is complete.

### Update an existing BIOS installation

Choose **Update or restore** in the universal BIOS installer or create dedicated update media.

```sh
python native/install-image.py work/fenix86-bios-upgrade.img --bios-upgrade
```

Boot the update media in BIOS mode. Select the Fenix86 target disk, choose **Update**
to stage both runtimes supported by that installation and confirm **Update**. The updater requires a 512-byte EDD target and free unpartitioned
space after its last partition. It preserves the original guest payload and
changes the boot sector only after verifying the complete staged slot.

If staging is interrupted, boot the same update media and confirm **Update** again
to resume. The original boot remains active until the new slot is published.
Choose **Restore** and confirm **Restore** to restore the previous verified bootstrap.
Remove the update media before rebooting into Fenix86.

### Update an offline BIOS disk image

Build both architectures and disconnect the disk image from QEMU.

```sh
python native/bios-upgrade.py work/fenix86-test.img
```

The BIOS image updater requires a regular 512-byte-sector Fenix86 MBR image and
free unpartitioned space after its last partition. It preserves the original
partitions and guest payload, and writes the new BIOS runtimes, a copy of the
payload and the previous bootstrap in that free space. The stage-only command
keeps the previous runtime active. Repeat with the same build to resume an
interrupted staging write and activate it after readback. Rollback restores
the preceding bootstrap. Each different update stages a separate copy.
The relocated BIOS loader requires EDD.

## Graphics performance measurements

For GPU comparisons, report completed presentations divided by measured wall
time. Prefer the guest application counter, a completed display-driver flip,
or a Voodoo2 buffer change, as appropriate to the workload. Record the scene,
resolution, renderer that actually ran, core and thread layout, and test
duration. A menu-only run samples the menu with no race launch. Keep load and
menu-transition times as separate results.

If only QEMU screen captures are available, `tests/measure_scanout.py` samples
a guest viewport through QMP. It reports a lower bound for visible frame
changes, including capture cadence. Use the same `--capture-hz` limit in each
comparison and record the achieved cadence. QMP captures can slow
rendering, so collect renderer counters in a separate window without
captures. Identical presentations and frames between samples are invisible
to this method. A CPU fallback in QEMU is a software baseline. Measure
hardware acceleration on a qualified GPU.

For the Windows 98 Direct3D HAL baseline, use the Velocity9x
[/fps probe](../drivers/windows9x/velocity9x/README.md#completed-presentations).
Report completed flips per second using the host monotonic interval in addition
to the guest-clock result. Record the guest video memory, F86GCU workspace size
and whether the payload requested GPU acceleration. A hardware result needs
evidence of completed GPU rendering within the timed workload. Record the
share of draws completed by the GPU and by CPU fallback when the counters
are available.

Use four cores with one thread per core for the routine NFS menu check.
Sample the same stable 640x480 menu before launching a race, with 64 MiB F86GCU
and 8 MiB VGA. Report the visible-change rate and the sample rate when the game
does not expose a completed-presentation counter. Compare the same scene,
settings and measurement window across builds.

## Fenix86 driver CD

On Windows, install Python with pycdlib and Open Watcom v2, and set
`WATCOM` to the Open Watcom directory. PowerShell and Git must be on PATH.
Run from the repository root with a new output filename.

```powershell
python native/driver-cd.py work/fenix86-drivers.iso
```

The CD contains the DOS USB and PS/2 mouse drivers and the Windows 98
Velocity9x display package with the Fenix86 F86GCU HAL. The build verifies
the DOS ISO 9660 and Windows Joliet views. Use `--nt-media` with an
NT5 driver ISO from `tools/installer/make_nt5_package.py` to include
the Windows 2000/XP x86 package and its source.

Attach the ISO to a payload built with `--atapi-cd`. In QEMU, pass the
ISO to `native/smoke.py --cd`. After booting the guest OS, open the CD's
`README.TXT` before installing the relevant driver.

In Windows 98, start with the standard PCI VGA adapter active. In Device
Manager, update the display adapter, choose Have Disk and select the
`VELOCITY` directory on the CD. Select Velocity9x VBE-generic display
for the Fenix86 virtual adapter. Restart Windows, then choose High Color
(16 bit) for Direct3D. The Fenix86 payload must have F86GCU enabled for
acceleration. When testing with a RAM disk overlay, keep Fenix86 running
during the guest restart so Windows can use the installation it just wrote.

For the Windows 2000/XP x86 package, open an Administrator command prompt
in the CD's `NT5` directory. Run `NTINST.EXE --install` for the F86GCU bridge
and `NTINST.EXE --display` for the display driver. Restart Windows after
both installations. The new display driver registers the OpenGL ICD.
`NT5/README.TXT` describes driver selection and VGA recovery.


## QEMU checks

Build a single local image for legacy BIOS and both UEFI architectures with
`install-image.py`. Under BIOS, it selects the x86-64 runtime when the
processor supports long mode and uses the IA-32 runtime otherwise. The EFI
System Partition contains both UEFI loaders. To build with one BIOS runtime
only, pass `--bios-arch ia32` or `--bios-arch x64`. This builds a new file on the
development machine and provides the boot media layout for the installer.

```sh
python native/install-image.py work/fenix86.img --payload efi/build/native-laptop/dos.pak
python native/smoke.py bios ia32 work/check-bios --boot-image work/fenix86.img
python native/smoke.py uefi x64 work/check-uefi --boot-image work/fenix86.img
```

```sh
python native/smoke.py bios ia32 work/bios32 --payload efi/build/native-laptop/dos.pak
python native/smoke.py uefi x64 work/uefi-smt --payload efi/build/native-laptop/dos.pak \
    --cpu max,vendor=GenuineIntel --smp 4,sockets=1,cores=2,threads=2 \
    --expect "Fenix86: display on APIC 2"
```

For a readiness-only check, add `--ready-exit`. The test captures the screen and exits once the required serial messages and any `--expect` markers arrive. `--seconds` is the timeout in this mode. Logs and captures remain in the test directory, and generated media is cleared. Set `FENIX86_KEEP_TEST_IMAGES=1` to retain media for diagnosis.

The IA-32 BIOS check defaults to a Pentium III CPU model. The IA-32 UEFI check uses IA-32 OVMF. The script creates a new working directory with the virtual boot disk, serial log and framebuffer capture. Use `--companion` and `--games` with regular raw image files to exercise the companion path. QEMU opens each as a backing file of a disposable overlay.

Fenix86 detects CPU topology through ACPI and CPUID and starts eligible application processors with INIT/SIPI. An active host audio output gets the first available separate physical core. The display worker gets a different core when available. If HDA starts after boot, it can take a spare physical core while the existing display worker continues. Where all physical cores already have roles, the bootstrap processor handles the new audio output. The bootstrap processor runs the guest, handles input and produces PCM for the output worker. The HDA worker has three staged periods at 48 kHz, providing up to 32 ms of mixed samples while the bootstrap processor is busy. If this queue briefly empties, the worker can wait to refill a retired period within the controller FIFO and period safety margin. The controller's DMA position buffer tells the audio worker when to sample the link-position register. Each refill uses a live link position. The bootstrap processor checks progress and the worker returns to register polling if the position buffer fails to advance. It also runs any role that has no dedicated core. SMT siblings and surplus CPUs stay parked when there is no independent worker for them.

The start screen uses `native/assets/fenix86-splash.png` after firmware handoff on linear framebuffers. Run `python native/assets/convert.py` with Pillow to regenerate the embedded pixel data and pass `--capture-splash` to `smoke.py` to capture the screen.

The native runtime supports linear GOP or VBE video, legacy BIOS VGA text fallback and polled PS/2 input. When firmware supplies monitor EDID through UEFI GOP or BIOS VBE/DDC, Fenix86 validates and exposes it to the guest VGA BIOS. The guest reads the base block and up to one valid extension. The startup output is selected by firmware. See [hardware and guest compatibility](hardware.md) for device coverage and qualification. The host framebuffer supports both 32-bit RGB/BGR and packed RGB565/BGR565. BIOS VBE prefers 1024x768 and 32-bit color when available at that resolution. UEFI GOP accepts matching packed pixel masks.

Use the payload option `--native-display-mode` to try an 800x600 host mode after firmware handoff on QEMU Standard VGA. Use a guest desktop resolution of 800x600 or smaller to fit this host mode. Fenix86 keeps the firmware mode when the backend cannot be selected, and restores it if the programmed mode fails register readback. On mobile Intel 945GM/GME/GSE graphics, this option reports the VGA and LVDS routes recorded by firmware over serial. For exclusive analog VGA on either pipe it can set 800x600 at the VESA 60 Hz nominal timing. It requires the monitor to advertise that mode over DDC and the sole active linear BGRX plane to feed that pipe and match the firmware framebuffer address, pitch and dimensions. Framebuffer compression and the panel fitter must be inactive. It checks the programmed registers and a frame transition before enabling the DAC, and verifies restoration if programming fails. On a verified LVDS-only route it can center an 800x600 image with the panel-native signal. The active pipe must match the EDID or VBT timing and use a full-screen linear BGRX plane B with the panel fitter off. The change is armed and checked at vertical blank, with the original plane window restored if verification fails. Panel clocks, timings and power remain under firmware configuration. The report includes the display pipe, source size, transmitted active area and panel fitter state. Active VGA denotes an enabled signal path. Fenix86 also tries VGA DDC when the monitor bus is idle. If firmware EDID is missing or invalid, a valid VGA EDID can reach the guest when VGA is the sole enabled output and its source geometry matches the firmware framebuffer. A stable powered LVDS panel can provide a preferred detailed timing over the default panel DDC bus. Its EDID can reach the guest for a matching LVDS-only route if firmware EDID is missing. When panel EDID has no usable digital preferred timing, the display probe can compare the current panel timing against a validated firmware Video BIOS Table (VBT). The loaders check the Intel ACPI OpRegion, with a matching legacy video ROM fallback under BIOS. The report compares active area, total timing, sync intervals and the nominal pixel clock. It decodes supported fixed and VBT-described spread-spectrum reference clocks using the selected pipe B divisor and validates sync against the programmed blanking interval. VBT timing stays host-side.

With `--display-audio`, supported Intel Skylake, Kaby Lake, Amber Lake,
Coffee Lake, Whiskey Lake and Comet Lake display controllers can identify
the firmware scanout's current external HDMI, DVI or single-stream
DisplayPort link. Fenix86 matches the live primary plane to the framebuffer.
A laptop panel on an independent pipe can stay active. When the external
link is identified, HDA also checks that the sink's ELD matches its link
type. A supported Intel display codec on the chipset HDA controller routes
DDI B, C and D to their respective codec pins. For these codecs, Fenix86
requests all display pins and converters before scanning the widget tree,
preserving the codec's other settings. Stereo PCM follows the live
connector even when another monitor has the same ELD or the firmware EDID
describes the previously selected monitor. Other codecs and routes use the
ELD-based selection. Digital sound waits while a known link is idle or DisplayPort trains,
and stays muted on DVI. For an external DisplayPort with an unambiguous
VBT AUX mapping, Fenix86 polls the sink's DPCD revision. After a successful
reply, two timeouts or negative replies mute digital sound until the sink
answers again. Fenix86 also compares the sink's configured lane count
with the selected transcoder and, when the DPLL is identified and locked,
checks the port's configured width and rate. It checks clock recovery, equalization,
symbol lock and interlane alignment. Two confirmed lane faults mute
digital sound. A trained status restores it. Busy channels, deferred
replies and incomplete lane reports preserve the current state.
At guest startup, an active external DisplayPort with a verified
AUX channel can supply the guest EDID over I2C-over-AUX. On supported
Intel Core graphics with a Sunrise Point or Cannon Point compatible
chipset, an active external HDMI on DDI B through D can supply EDID over
the south display GPIO bank when the firmware table identifies a unique
DDC bus. Fenix86 skips an active GMBUS transaction and restores the
previous bus selection after a read. Both paths validate
the base block and reads the first extension when advertised. If the
extension cannot be verified, Fenix86 publishes the base block alone.
If the base block cannot be verified or the route changes during the
read, the existing firmware EDID path remains available. Fenix86 reads
the display state and leaves mode programming and DisplayPort training
to firmware.

The DisplayPort training module implements fixed-rate SST recovery with
bounded clock recovery and equalization. A GPU backend must quiesce the
exclusive output and supply source control and bounded AUX transfers.
The receiver revision selects the clock-recovery retry limit. Earlier
receivers can continue past ten attempts while their voltage requests
change, and five failed polls at the same voltage stop either path.
The module verifies normal signalling before resuming the output and
verifies restoration of the saved receiver settings when recovery fails.
The Intel Gen9 source operations handle an already quiesced external
DDI B through D at RBR, HBR or HBR2. They verify the locked clock and use
initialized firmware signal level entries within the saved boost class.
QEMU EFI fixtures exercise these operations with models of the GPU
registers and receiver. With `--native-display-mode`, the runtime tries
recovery once after two confirmed lane faults on a supported direct SST
output. A fresh trained report or a confirmed disconnect rearms it.
Fenix86 checks for a single active primary plane without a cursor,
scaler or framebuffer compression, saves its
configuration, and waits for a frame before stopping the pipe and
transcoder. It restores the configuration after training or rollback.
If restoration cannot be verified, Fenix86 disables further automatic
attempts on that port.

On Radeon Tonga and Fiji (DCE10) and Polaris 10, 11 and 12 (DCE11),
Fenix86 can follow the firmware framebuffer
through the active graphics plane, CRTC and digital encoders to the
selected HDMI or single-stream DisplayPort output. It requires a unique
route with a matching linear surface, pitch, dimensions and byte order.
The existing digital audio path still checks the sink's ELD and now
selects the GPU's sibling PCI audio function on this route. DVI and
DisplayPort MST stay silent. The reader uses firmware-configured scanout.
When the firmware provides an ATOM video BIOS for the selected PCI device,
Fenix86 uses the active encoder's hot-plug line to identify its HDMI or
DisplayPort connector and read the connector's DDC descriptor. Fenix86 checks
UEFI PCI I/O and ACPI VFCT, with a matching PCI subsystem required for the
legacy BIOS shadow ROM. For HDMI, a matching ATOM GPIO-I2C assignment
allows Fenix86 to read EDID over an idle DCE10 DDC pad. It restores the
firmware's GPIO settings after the read. DisplayPort SST uses AUX when the
DDC pad is already in AUX mode and the enabled AUX engine and digital
encoder agree on the hot-plug line. Fenix86 checks the receiver over DPCD
and reads its EDID using I2C over AUX. Both paths use the firmware EDID if
the live read fails. Supported Radeon HDA codecs report the link, monitor
identity and stereo PCM capabilities through AMD codec commands. Fenix86
matches the EDID identity when available and requires a unique eligible
pin on the GPU's audio function. A live HDMI or DisplayPort audio formatter
can identify the exact pin even when monitors report the same identity.
Fenix86 mutes an invalid selector or a pin shared by more than one active
formatter. On mapped Radeon DisplayPort outputs,
Fenix86 also checks source training and the receiver's lane status. A
confirmed link fault mutes audio until the receiver reports aligned lanes.
On a mapped DisplayPort route, Fenix86 can initialize the audio timestamps
and enable stereo transmission through a qualified HDA pin. It uses
firmware audio clocks when available. If DTO1 is unused, Fenix86 can
initialize it on Tonga and Fiji from the ATOM GPU PLL frequency and the live DP reference
divider when spread spectrum is absent and no other output uses the audio
clock. A mapped 8-bit HDMI route uses a qualified DTO0 pixel clock to
set 48 kHz audio clock regeneration and start stereo packets. If DTO0
is unused, Fenix86 can measure the active fixed-timing progressive CRTC
against the host clock over two intervals and initialize the audio
clock. It waits for the measurements to agree and checks the clock
while playback is active. The formatter and clock are released on
mode or ownership changes. Fenix86 restores the settings it owns when
playback stops.

The device fixtures boot disposable guest media in QEMU:

```sh
python native/tests/check.py optical bios ia32 work/test-optical
python native/tests/check.py vbe uefi x64 work/test-vbe
python native/tests/check.py edid bios ia32 work/test-edid
python native/tests/check.py voodoo2 uefi x64 work/test-voodoo2
python native/tests/check.py speaker uefi x64 work/test-speaker
python native/tests/check.py sb16 bios ia32 work/test-sb16 --audio-model ac97
python native/tests/check_hda_display.py x64 work/test-display-audio
python native/tests/check.py ethernet uefi x64 work/test-ethernet
python native/tests/check.py acpi bios ia32 work/test-acpi
python native/tests/check.py acpi_events uefi x64 work/test-acpi-events
python native/tests/check.py acpi_timer bios ia32 work/test-acpi-timer
python native/tests/check.py x86_strings bios ia32 work/test-strings
python native/tests/check.py x86_segments bios ia32 work/test-segments
python native/tests/check.py ata_dma uefi x64 work/test-guest-ata-dma
python native/tests/check.py usb_keyboard uefi x64 work/test-usb-keyboard
python native/tests/check.py usb_mouse bios ia32 work/test-usb-mouse
python native/tests/check.py usb_mouse bios ia32 work/test-usb-mouse-hotplug --mouse-hotplug --xhci-model nec-usb-xhci
python native/tests/check.py usb_mouse bios ia32 work/test-uhci-mouse --mouse-hotplug --uhci-model piix3-usb-uhci
python native/tests/check.py usb_hotplug bios ia32 work/test-uhci-hub-input --uhci-model piix3-usb-uhci --uhci-input-hubs 2
python native/tests/check.py storage uefi x64 work/test-uhci-hub-disk --uhci-model piix4-usb-uhci --uhci-input-hubs 2 --storage-model usb --usb-keyboard-with-storage
python native/tests/check.py usb_mouse uefi x64 work/test-uhci-split --uhci-split --uhci-model piix4-usb-uhci
python native/tests/check.py usb_mouse uefi x64 work/test-mixed-usb --mixed-usb-input uhci-keyboard
python native/tests/check.py usb_hotplug bios ia32 work/test-ohci-keyboard --ohci
python native/tests/check_settings.py bios ia32 work/test-settings --settings-index 3
python native/tests/check_settings.py bios x64 work/test-settings-wgpu --wgpu
python native/tests/check_settings.py bios ia32 work/test-settings-ahci --settings-controller ahci --with-ahci-guest
python native/tests/check.py usb_mouse uefi x64 work/test-ohci-mouse --ohci --mouse-hotplug
python native/tests/check.py usb_hotplug uefi ia32 work/test-xhci-hubs --xhci-hubs 4
python native/tests/check.py storage bios x64 work/test-xhci-hub-disk --storage-model usb --xhci-hubs 2 --usb-keyboard-with-storage
python native/tests/check.py storage bios ia32 work/test-ehci-companion --storage-model usb --ehci-model ich9-usb-ehci1 --ehci-companion
python native/tests/check.py storage bios ia32 work/test-ahci --storage-model ahci
python native/tests/check.py storage uefi x64 work/test-nvme --storage-model nvme --nvme-block-size 4096
python native/tests/check.py storage uefi x64 work/test-usb-disk --storage-model usb --usb-keyboard-with-storage
python native/tests/check.py storage bios ia32 work/test-ehci-disk --storage-model usb --ehci-model usb-ehci
python native/tests/check.py storage bios ia32 work/test-high-lba --storage-model ahci --large-disk
```

## Laptop power

Fenix86 uses the same firmware on desktops and notebooks. It detects battery,
AC adapter and lid facilities in the host ACPI namespace at startup and shows
**Laptop power** in Disk Manager when these facilities are present. An ACPI
guest on a notebook can see battery, power source and lid transitions. Desktop
guests receive the standard ACPI tables. Unavailable readings
are reported as unknown.

The host and the OSD share a power snapshot. At startup the bootstrap CPU
discovers AC adapters, battery bays, lid switches and control-method power
buttons. Firmware Notify events update only the affected readings. Resume
refreshes the snapshot. The guest PM timer runs independently of host device
discovery. Reads sample the current guest clock. Between reads the next
high-bit transition is scheduled to wake a halted guest with timer SCI
enabled. Opening or repainting the panel does not run AML.

The QEMU `acpi_events` fixture supplies a synthetic lid and sends two
power-button events to the outer VM. The nested guest acknowledges each
event through PM1. After the guest disables ACPI, the test checks the
default Cancel action, repeated presses, Escape and a confirmed host
shutdown. QEMU must report the outer machine in the shutdown state.
The separate `acpi_timer` guest waits for two timer
interrupts with HLT and no intervening polling.

Host interrupts require a legacy xAPIC virtual wire with SCI on IRQ 9,
one I/O PM1 bank and one GPE0 block of up to 128 events. Software guests
use firmware GPE methods and EC queries. An experimental VT-x path handles
one EC source on a recognized firmware layout when VM exits leave the
interrupt pending for the host. The bootstrap CPU services pending
interrupts outside the guest. AML runs after interrupt return. EC queries release the firmware
lock before invoking query methods. A failed GPE is masked. Platforms without
a supported route retain the initial snapshot and cannot track changes
automatically.

Fenix86 synchronizes disks and requests host power-off when the guest
writes PM1 S5 or shuts down through the bundled SeaBIOS APM service.
The BIOS uses a legacy port string. Fenix86 recognizes its 16-bit and
32-bit ROM output loops and requires the same sender for all eight bytes.
A raw string from another caller stops only the guest. Installer diagnostics
never request automatic host power-off. Automatic guest restart in POWER
takes priority over an ordinary guest shutdown.

For manual shutdown open **Settings** (Win+F11), select **POWER** and choose
**Power off computer** under **Machine**. The confirmation defaults to **Cancel**.
Save your work first. Manual power-off does not close guest applications.
On supported hardware the host uses ACPI S5 with a single PM1a control bank
in I/O space. If a disk is busy or firmware returns, the power menu shows
the error so the user can retry.

Fenix86 runs the firmware preparation method before releasing the USB
keyboard. It stops a managed PCI network controller before USB and checks
a USB network adapter after its controller stops. An unclaimed Ethernet
controller with bus mastering enabled blocks shutdown.

Run `acpi_s5` for PM1, `apm_off` for SeaBIOS, `legacy_off` for raw port
isolation and Disk Manager confirmation, and
`acpi_events` for the separate physical power-button flow. On hosts using
LPE display audio or an SSP headphone output, shutdown parks the audio
workers and verifies each active stream has stopped. If firmware returns,
Fenix86 restarts the streams. This does not enable S3 sleep on these devices.
The host test `python native/tests/check_s5_audio.py` simulates both outputs,
including a busy controller and a failed stop. Set `CC` to a C11 compiler.

With a supported SCI route, an ACPI guest receives the physical power
button through its virtual PM1 registers. If it shuts down within two
minutes of that request, Fenix86 offers to turn off the host as well.
A guest reset clears the pending request. When guest ACPI is off, as in
DOS, a short press opens **Power off computer**. Cancel is selected
initially. Press Escape to return, or select **Power off** with the right
arrow and press Enter to turn off the whole PC. Save your work first.
Fenix86 checks for pending IDE writes and synchronizes attached writable
disks before requesting S5 using the host firmware's sleep type. A busy
disk, a failed sync or missing firmware support prevents shutdown.
A second press cannot confirm the dialog.

Fenix86 supports port-mapped and firmware-reserved memory-mapped embedded
controllers. For devices marked as shared, Fenix86 uses the firmware global lock
when it can validate the FACS and PM1 registers. Closing the lid can dim an
identified ACPI video panel or the verified Intel mobile 945 LVDS scanout,
and reopening restores the previous brightness.

On a supported host, **Laptop power** also offers **Enter — Suspend host**.
Press **L** in the same panel to toggle sleep on lid close. It defaults to off.
Saving settings also saves this preference. On hosts where suspend is unavailable,
Fenix86 hides both sleep controls and ignores any saved lid sleep preference.
Lid events can still switch displays. To trigger sleep again after resume, open
the lid and close it again.

In standard builds, host S3 requires validated legacy ACPI wake
registers, a reserved wake page, and the software guest CPU. On QEMU Bochs
Standard VGA it restores the active linear framebuffer mode, including native
800x600. With native display enabled, a verified Intel 945 LVDS-only panel can
resume if firmware preserves the graphics aperture mapping, panel power, and
pipe timing. Fenix86 checks the live scanout after firmware wake and restores
the centered 800x600 plane at vertical blank if firmware reverted it to
full-screen. Intel 945 reset and physical-panel qualification remain open.
Host S3 restores supported AHCI,
NVMe, xHCI, direct high-speed EHCI mass storage, OHCI and UHCI Bulk-Only
storage and boot HID, and analog audio I/O. USB qualification includes an
EHCI disk alongside a UHCI companion keyboard and a full-speed disk behind
a hub routed to UHCI. The supported Ethernet path covers Intel 82540EM,
82544GC and 82545EM on PCI, 82574L and 82576 on PCI Express, Realtek
RTL8139 in legacy and C+ modes, and RTL8111/RTL8168 B, G40, G42 and H46.
The guest NE2000 state survives wake while the host
adapter restores its DMA rings. QEMU verifies traffic before and after each
wake and link recovery after a virtual disconnect. Other active DMA paths, hardware guest CPUs,
other native display controllers and graphics acceleration profiles remain outside the current
S3 eligibility checks. Optional guarded TSC timing can run before suspend.
After wake the host clock resumes from its retained time using the PIT. QEMU verifies the menu and
lid policy across BIOS and UEFI. Physical suspend/resume remains unqualified.
