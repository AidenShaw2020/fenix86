# Architecture

> **wyseDOS reference.** This page describes the original Dell Wyse 3040 project. See the [Fenix86 guides](index.md) for the current host and installation instructions.

## Render engine power ownership

The Windows F86GCU channel may keep its ring and GGTT allocations across a
return to DOS. That does not require holding render/media forcewake forever.
In CPU-rendered DOS modes, the monitor suspends the idle ring and releases its
forcewake requests under the producer lock. Both the completion sequence and
the hardware ring head must reach the last submitted work before suspension.
Pending work keeps the engine active. Ring contents, positions, fence values,
mappings and render allocations are preserved; this is not a reset.

A later F86GCU status request or submission reacquires and acknowledges both
domains and restores the saved ring control before accessing the engine.
A failed acknowledgement or ring-control readback prevents submission.
The optional DOS Voodoo2 GPU
backend is excluded from this idle DOS policy. This lifecycle is separate
from guest CPU speed selection and changes no Windows driver ABI.

[Documentation index](index.md)

## CPU and firmware boundary

UEFI loads the x86-64 monitor, which constructs a legacy PC and boots its
SeaBIOS guest. Normal CPU execution uses VT-x with unrestricted guest support
and EPT. I/O and selected memory/system operations exit to PC device models.
Interpreter helpers handle operations requiring software treatment. CPU
identities and instruction-rate limits approximate older PCs, not their cycles.

The native limiter also budgets actual guest core cycles to bound short loops.
Supported VM-entry/exit controls enable the fixed instruction and cycle
counters only in the guest; monitor/device work is not charged to its budget.
Cycle credit is capped at 50 microseconds of the selected rate. This prevents
accumulated I/O/idle credit from letting a short calibration loop run at the
Atom's full speed, but does not provide historical cycle-accurate execution.

The current monitor **keeps UEFI Boot Services active** for firmware USB I/O,
block access, networking and timer/event services alongside direct hardware
access. There is no Linux or Windows host, but firmware drivers remain runtime
dependencies. The monitor does not call `ExitBootServices`. `usbhid.c` is not
an independent physical xHCI host-controller driver.

## CPU cores

| Core | Main work |
|---|---|
| 0 | Guest execution, PC devices, firmware calls, input/storage polling |
| 1 | OPL synthesis, audio mixing and display-audio pumping |
| 2 | VGA snapshots, rendering and framebuffer output |
| 3 | Analog FIFO feeding and General MIDI synthesis, or the DOS Voodoo2 renderer with FIFO service between render batches; hang monitoring |

`mp.c` discovers processor identities with firmware MP Services, then starts
helpers through INIT/SIPI. Helpers must not call UEFI. Device state shared
across cores needs explicit ownership; [SB DMA](sound-dma.md) illustrates why.
With the Voodoo2 worker enabled, core 1 retains mixing and General MIDI work
and also offers analog FIFO service. Core 3 services the FIFO even while the
board is idle. A nonblocking guard serializes the two feeders, preserving
stereo ordering without making either core wait for synthesis or rendering.

## Graphics

The guest sees VGA/EGA and a Bochs-compatible VBE PCI device (`1234:1111`).
DOS accesses VGA directly; Windows uses Velocity9x. Guest drivers never
control the physical Intel display hardware.

Suitable modes use Cherry Trail's legacy VGA aperture/registers. Ordinary
16-color planar graphics use the software VGA window by default, preserving
native CPU execution and avoiding costly physical read/latch-copy transitions.
Native text uses byte-safe accesses. Simple chain-4 modes map to linear
memory. Mode X uses the physical aperture and applies a targeted workaround
when it finds the DOS HMA video-copy routine. Its word stores crossing an
eight-byte boundary are split into byte stores. VBE uses software memory.
The display core renders the guest image into the UEFI GOP framebuffer.
GOP selects either physical output independently of the guest resolution.
For mirroring, the Cherryview display pipes scan the same framebuffer.

Automatic planar fallback accounts for both visible width and virtual pitch.
Double-buffer requests latch start address and fine pan atomically. See
[VGA page flips](vga-page-flips.md) for hardware limits and snapshot timing.
This is not cycle-accurate CRT beam emulation.

VBE enable/fixup/clear holds the display core. A clearing mode change must not
fetch the previous physical VGA contents back over the new frame from either
the CPU handoff or renderer; `NOCLEARMEM` still preserves the existing pixels.

## Audio and input

Sound Blaster PCM/DMA, OPL, MIDI, PC speaker, Tandy and parallel-port sound
feed the mixer. `lpe.c` drives display audio using actual scanout timing.
`analog.c` directly programs the RT5672/I2S path on the qualified unit; this
is not a generic PC HDA backend. See [audio clocks](audio-clock.md).

Physical HID uses firmware `EFI_USB_IO_PROTOCOL`. Parsed reports become
guest i8042/PS/2 keyboard and mouse data. DOS and Windows can therefore use
conventional input drivers. Hotplug cleans up ownership and held keys/buttons;
firmware enumeration can still pause delivery.

Guest USB storage uses a virtual PIIX3 UHCI controller and BOT/SCSI mass-storage
device backed by firmware-accessible physical disks. The physical controller
is not passed directly to Windows. [Storage ownership](storage.md) prevents
guest and monitor filesystems from writing the same external disk concurrently.

## Source map

| Source | Responsibility |
|---|---|
| `efi/src/main.c` | UEFI entry and startup |
| `efi/platform/wyse.c`, `cpuvmx.c` | Main loop, GOP output, VMX/EPT |
| `efi/platform/hwvga.c` | Physical legacy VGA |
| `efi/platform/usbhid.c`, `firmware_events.c` | HID, firmware events/timer |
| `efi/platform/bio.c`, `hostblk.c`, `blkcache.c` | Firmware block access, discovery and caching |
| `efi/platform/native_disk.c`, `image_media.c`, `installer.c` | Guest disk bounds, image ownership, eMMC preparation |
| `efi/platform/audio.c`, `analog.c`, `lpe.c` | Mixer and physical audio |
| `pc/` | Legacy PC devices, CPU helpers, settings and disk menus |
| `efi/fatfs/` | Monitor-side FAT filesystem |
