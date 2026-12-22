# First boot on physical hardware

The first hardware pass starts from Live USB. Keep personal disks, existing
installations and guest images backed up. Use a disposable test disk for an
installation and remove unrelated writable drives where practical.

## Identify the tested build

Copy the full Fenix86 source commit from the Builder log after `Using verified sources at`.
For a source checkout, run `git rev-parse HEAD` and note any local changes.
The Builder version identifies the wizard only. Record the SHA-256 of the
uncompressed image separately when available.

On each device page and in the index, link the first 12 characters to the full
commit on GitHub. For tests from several builds, use **Multiple** in the index
and link each measurement to its own commit. Mark unknown commits explicitly.

## Test checklist

1. Open **Debug > Computer Info**. Copy **Host processor** and every **Host GPU** model into the device page and the Tested devices index. Record cores and threads when available. Record the active renderer separately for each test. Keep results for different CPUs or GPUs separate, even when the PC model is identical. If the CPU is unknown, say so.
   Record the machine model, RAM, firmware mode and version, storage
   controller, GPU PCI vendor and device IDs, and the image SHA-256.
2. Start Live USB. Check display output, keyboard input, the boot log and the
   reported host devices. Confirm the selected graphics path and any fallback.
3. Start a guest from a test disk. Check video modes, mouse, audio playback,
   network connectivity and disk reads before testing writes.
4. Test desktop drawing and a repeatable 3D scene. Record the renderer, output
   resolution and visible artifacts. A working desktop alone does not establish
   that the GPU rendered the scene.
5. Where supported, suspend and resume. Repeat the input, audio and graphics
   checks and record any changes.
6. For installation, verify the target by model, size and logical sector size
   before confirming. Remove the installer and boot the target by itself.

Keep raw logs and machine-specific findings outside Git. For a reproducible
issue, share the commit, boot mode, relevant hardware IDs, steps, expected
result and observed result after removing private identifiers.

## Reading the installer Hardware Test

Choose **3D graphics**. Confirm the motion of the solid Voodoo2 triangle
and then the textured Windows 3D triangle. Each preview uses pixels sampled
from the rendered surface. You can skip either scene. The menu then shows
separate results for both paths.

- **HW** requires a completed GPU draw. **SW** means CPU rasterization.
  **Mixed** indicates a change of renderer and **Virtual** a virtual GPU.
  **PASS** describes the test result independently of the renderer.
- **Windows 3D** exercises a textured RGB565 command shared by Direct3D and
  Windows Glide. Check the installed driver and each game's renderer in
  Windows separately.
- **VGA graphics / 2D** draws a CPU test pattern. **CPU speed** reports
  the active execution mode (VT-x, AMD-V or SW) alongside throughput.

## Experimental host sleep

The normal build keeps VT-x host sleep disabled. Developers testing S3 can
build with `FENIX86_EXPERIMENTAL_S3=1` in the environment of `native/build.sh`.
These binaries and their object cache go to `efi/build/native-laptop-s3`.
The experimental flag does not override firmware exclusions. When resume
is unavailable, both manual suspend and sleep on lid close stay hidden.
Display switching on lid events and full shutdown remain independent.

Use a disposable session with no unsaved work. Resume may require a forced
power-off. Start with one active display and leave the dock and power connected.

Open **Settings > Power > Laptop power**. If **Suspend host** is available,
start with a manual sleep. Record sleep entry and resume separately. Confirm
that the same guest continues, a running clock advances, and keyboard, mouse,
display, audio and storage work. Repeat before testing lid-triggered sleep.
A power LED or spinning fans alone do not establish a successful resume.
