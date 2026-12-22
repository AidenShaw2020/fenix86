> Start with the [local build guide](../../../BUILD.md). Paths to generated files and dependencies below refer to the reconstructed output folder. Do not upload these files.

# Velocity9x for Fenix86

The Windows 98 driver applies the Fenix86 patch to the **Velocity9x 0.44.0**
wyseDOS fork, wysedos-g5k. It uses the virtual F86GCU render channel.
The display remains the emulated VGA/VBE adapter.

- Upstream: <https://github.com/michaeldale/velocity9x>
- Base commit: `d70d0424828806882019e2c89d2366934c21ff28`
- License: GNU GPL version 3; retain the included third-party `NOTICES.TXT`.
- This fork is independently packaged and is not an official upstream release.

The driver ZIP contains the complete unpacked Windows package, license,
provenance and `SRC.ZIP` with corresponding modified sources. A separate
source ZIP is also provided. `SHA256SUMS.txt` records archive hashes; each
driver package has its own `SHA256.TXT` manifest.

The source archive includes source, headers, tools, tests, build scripts and
documentation text and required upstream test reference fixtures. Other
historical captures and upstream release binaries are omitted. It contains no Microsoft DDK, Windows files, game assets or private
rig evidence. Building requires Open Watcom v2 and a separately obtained
Windows 98 DDK; see the archive's `docs/BUILDING.md`.

Read [INSTALL.TXT](INSTALL.TXT) for installation and recovery. The firmware
installer supplies this package under `C:\DRIVERS\VELOCITY`; installing
Windows and choosing its display driver remain separate steps.

Direct3D, Windows Glide and OpenGL share F86GCU. DOS Glide continues to use the
virtual Voodoo2 path. Native pixel/regression tests and particular games have
been checked; universal API compatibility and a sustained 30 FPS are not
claimed. Benchmark recordings document their actual settings and measurement
method separately from capture frame rate.

## Fenix86 portable F86GCU development build

Set `WATCOM` to an Open Watcom v2 snapshot directory and run
`build-fenix86-f86gcu.ps1 -WorkDir <new directory>` with PowerShell and Git.
The script applies `fenix86-f86gcu.patch` to the supplied source archive,
uses Fenix86's F86GCU wire header and builds `velocity9x/build/ddraw-hal/v9xhal.dll`
inside the chosen directory. This is the 32-bit DirectDraw HAL component.
Test it with the matching existing driver components in a disposable Windows
98 image with Fenix86's `--render-rectangles` payload option. The renderer
uses the capabilities reported by the selected backend. Unsupported draws
use the existing software rasterizer.

The portable Direct3D path advertises perspective-correct textures. It
normalizes reciprocal W per triangle for both batched and individual draws.
Applications can disable correction with `D3DRENDERSTATE_TEXTUREPERSPECTIVE`.
Run `python native/tests/check_velocity_lists.py` from the repository root
to compare the two packet paths on IA-32 and x64. On hardware, check a
receding grid while moving the camera across it. The lines should stay
straight across triangle boundaries.

When the backend advertises direct resident presentation, the HAL can
present an exclusive RGB565 flip chain from the GPU. Fenix86 offers this mode only after preparing the OSD and software scanout
resources. If setup fails, the driver continues to use firmware scanout.

The HAL negotiates synchronous completion on private RAM backends. It
caches the capabilities only for the current control and aperture mappings.
One register write submits the packet. The HAL checks the tagged result
and the completion fence in memory. An invalid result clears the cache.
Older runtimes continue to use separate fence and submission registers.

## DirectDraw rectangles

When the native F86GCU device advertises coherent rectangle commands, the
HAL submits validated 16- and 32-bit color fills, linear 16-bit depth fills,
and same-format 16- or 32-bit SRCCOPY as synchronous rectangles. Both copy
surfaces must be in video memory and have equal source and destination
rectangle sizes. The native renderer checks both complete VRAM spans
before it writes and publishes the completion fence. Overlapping spans,
other pixel formats, and rejected commands use the existing CPU fallback.
The F86GCU rectangle path runs on the host CPU and also works when triangle
draws use a GPU backend.
For a list of transformed vertices wholly inside the viewport, the HAL
applies the pixel-centre adjustment directly in the existing staging
buffer. A clipped or culled triangle sends the entire list through the
original builder before any geometry is submitted.

A runtime with the F86GCU texture batch capability receives up to eight
textured triangles per synchronous submission, in original draw order.
The large-batch capability raises the limit to 24. The HAL keeps pairs on the stack
and reserves a bounded shared buffer for longer lists. A reentrant caller
can use the process heap while the buffer is busy. Allocation failure falls
back to individual draws. Ordinary affine lists convert vertices directly
into packets. Mixed addressing retains the per-triangle conversion.
Both paths use the same coordinate conversion and wrap origin. With WGPU_FEATURE_FLAT_BATCH, untextured
triangles can also share a submission. Their texture fields must be zero.
With WGPU_FEATURE_RESIDENT_FLAT_BATCH, the HAL can also keep untextured
lists in the same offscreen RGB565 window as textured draws. It drains
the window before retrying an unsupported list through ordinary submission.
A rejected list is replayed through the existing single-triangle path.
A runtime without the base batch capability receives single draws.


## Direct3D alpha test

The portable adapter exposes eight alpha comparisons and packed alpha
textures. Draws with supported state submit the comparison and its 8-bit
reference to F86GCU. ARGB1555 and ARGB4444 can supply filtered texel alpha
under MODULATEALPHA. The existing guest rasterizer handles alpha-test
draws when the host device cannot accept the command.

## Standalone Windows 98 package

Run `python native/driver-cd.py drivers.iso --velocity-zip Fenix86-Velocity9x.zip`
from the repository root with Open Watcom configured. The ZIP contains the
same verified VELOCITY directory as the CD, including the Fenix86 HAL,
Glide 3, source archives and licenses. The pinned upstream ZIP is a build input.

## Windows Glide

**Need for Speed III on Windows 98** uses a private Glide library in some installations.
This applies to every host GPU. Updating the display driver alone leaves that file in use.

1. Install the Fenix86 Velocity9x driver and restart Windows. The INF copies
   `GLIDE3X.DLL` to the Windows system directory automatically.
2. Close the game. If `DRIVERS\GLIDE3X\GLIDE3X.DLL` exists inside the game folder,
   back it up outside that folder. Replace it with `VELOCITY\GLIDE3X.DLL` from the
   matching Fenix86 driver CD. Repeat after updating the driver or reinstalling the game.
   If no local DLL exists, use the installed system copy.
3. Keep `VOODOO2A.DLL` unchanged. Select Glide 3 and check the loading screen
   and race. Restore the backup if needed. This step does not apply to
   Direct3D, Windows 2000 or DOS Glide.

The CD rebuilds GLIDE3X.DLL with the page count requested by the game.
Per-triangle cycle profiling is off by default to avoid repeated VT-x exits.
Diagnostic builds can enable it with `FENIX86_GLIDE_PROFILE=1`.
Double-buffered loading screens can update only the progress bar after
drawing the background on both pages. An extra page breaks this rotation.
Glide 2 remains the original packaged library. For a local Glide 3 DLL,
see the replacement instructions in [INSTALL.TXT](INSTALL.TXT).

The HAL can submit single-texture Glide triangles with perspective
correction through F86GCU. On a host advertising
WGPU_FEATURE_RESIDENT_FOG, resident texture batches can carry fog RGB and
per-vertex visibility. The Intel Gen8 shader blends the sampled, modulated
RGB with fog before framebuffer blending. Alpha is unchanged. The HAL
retains the CPU rasterizer for unsupported states and rejected packets.
This extension does not change the NT driver or the DOS Voodoo2 interface.

## Direct3D texture addressing

The portable Direct3D path accepts a wrap mode on one texture axis and
clamp on the other. The driver preserves signed clamp coordinates through
interpolation and uses the matching F86GCU mode when available. The guest CPU
sampler implements the same modes, including the bilinear boundary.

The tested Windows 98 Direct3D runtime reports independent U/V addressing
to the probe with its DDI 6 setting. The existing per-program setting is
`PROGRAM.EXE=6` under `[Velocity9x.Direct3DDdi]` in `SYSTEM.INI`.

In the Windows 98 QEMU probe, the first DirectDraw session reported legacy
texture address capabilities with DDI 6 configured before boot. After the
probe reopened DirectDraw, both independent address modes reported the
capability, matched pixel readback, and completed their F86GCU commands.

## Resident RGB565 render targets

The Direct3D HAL can retain an exclusive offscreen RGB565 render target on the
F86GCU backend across textured draw descriptors when the backend advertises the
resident-window capability. The HAL checks that it owns the offscreen target,
that the target does not overlap visible or retiring scanout, and that no CPU
lock is outstanding. It synchronizes the window before flip, lock, blit, CPU
fallback, clear, render-target changes, and GDI or exclusive-mode handoffs.

With `WGPU_FEATURE_STABLE_SAMPLERS` the HAL selects immutable texture
sources for the lifetime of this window. A disjoint fill invalidates all
previous texture matches. Older backends receive the original BEGIN.

If supported by the backend, opaque and Gouraud-shaded RGB565 triangles
with optional diffuse alpha can join textured draws in the same resident window.
All pixels become visible when the HAL synchronizes the window.

Backends without the capability and draws outside the supported render state
use the synchronous path. A rejected resident draw can be retried after
synchronization. If synchronization fails, the HAL disables resident transport
for that session and the affected operation reports an error.

With `WGPU_FEATURE_RESIDENT_Z16`, a 16-bit depth-tested triangle can use
the batch path even when it is the only triangle in the draw. The host
validates each list before submission and retains the private tiled depth
surface alongside the color target. A change of depth layout requires a
drain. A linear depth clear during active depth rendering must also wait
for the previous draws.

## Completed presentations

The Fenix86 F86GCU driver publishes a 32-bit completed primary-flip counter at
aperture byte offset `0x095c`. Read it together with the following DWORD
at `0x0960` and require the `VFC1` signature (`0x31434656`). The counter
advances once when the scanout confirms a pending flip or when the driver
knows that the programmed start address takes effect immediately. Timeouts
and loss of scanout leave the counter unchanged. A completed flip can
be superseded before the display worker copies the page. To measure
visible changes, check the video output over the same time interval.

Take two snapshots during the same driver session and divide the unsigned
32-bit counter delta by the elapsed host monotonic seconds. A QEMU test can
read the backing aperture at the start and end of the stable scene without
dumping screenshots. Keep the renderer, mode, workload and CPU topology in
the result. This counter covers primary flips handled by this HAL. A
workload using copies through DirectDraw or another renderer needs its own
presentation measurement.

Use `native/tests/measure_velocity_flips.py` with the exact QEMU name and
the physical address of the RAM backing the F86GCU aperture.

The optional `fenix86-present-probe.patch` adds `/fps` to the bundled
Velocity9x Direct3D diagnostic. Apply it from the extracted `velocity9x`
directory and run `scripts/build-d3d32-probe.ps1` with Open Watcom configured.
Copy the resulting `build/d3d32-probe/V9XD32.EXE` to a read-only test ISO.

Run `V9XD32.EXE /fps` in Windows 98. It draws a moving Gouraud triangle
and clears the back buffer on each 640×480 RGB565 frame. Each counted frame
must pass DirectDraw `Flip` and `GetFlipStatus`. The report in
`C:\V9XDIAG\V9XD32.TXT` records the application count, driver-handled and
declined flips, forced idle completions, and the guest clock interval. Use
the `Presentation` line and require `Result=FPS-PASS`. Divide the completed
frame count minus one by the elapsed guest time in seconds. Mark this as a
guest-clock result and identify the actual renderer.

To measure wall time in QEMU, start `native/tests/measure_present_wall.py`
before launching the probe. Supply the QMP port, exact QEMU name and an
8×8 sample inside the guest viewport near its top-left corner. Add `--enter`
to launch a verified Run dialog through the same QMP connection. Use
`--point 200 152` for a 640×480 guest centered in 1024×768. The probe holds
a magenta baseline, then starts the alternating red/green workload. The
cyan frame marks the last measured presentation. The host tool reports the
time bounds between the two transitions. Divide the frame count minus one
by each bound to obtain the corresponding FPS range.
