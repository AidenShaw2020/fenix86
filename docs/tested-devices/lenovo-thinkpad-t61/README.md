# Lenovo ThinkPad T61

**Source commit** &middot; Legacy build. The exact revision is unavailable.

[Tested devices](../) · [Hardware test guide](../../hardware-testing.md) · [Documentation](../../index.md)

> [!WARNING]
> **Windows 2000 is unstable on this ThinkPad.** Two network-booted development builds stalled at “Booting from Hard Disk” in SeaBIOS. An earlier build reached the desktop, then froze after sign-in on a repeat run. The cause remains open. Use a disposable guest disk and keep a backup.

DOS games ran on this machine. Windows 98 booted, but both tested 3D renderers were too slow for racing. These observations come from physical tests during development. The packaged alpha.5 images have not been retested on this unit.

| Component | Observed on this machine |
|---|---|
| CPU | Intel Core 2 Duo T8100, 2.10 GHz, VT-x without EPT |
| Firmware and memory | BIOS 2.29, 4 GB RAM, network boot |
| GPU | Intel GMA X3100 (GM965) |
| Display | Internal LCD and analog VGA. Mirroring and switching worked. Unplugging VGA in external-only mode restored the LCD. Reconnecting VGA turned the LCD backlight off again. |
| Lid | Closing the lid in LCD-only mode moved the picture to VGA. Opening it restored the LCD at its previous brightness. |
| Audio | Doom music and effects played through the headphone jack. Unplugging the cable restored the speakers and reconnecting it muted them. |
| Battery | No battery fitted. |

## DOS benchmarks

| Game | Build | Measurement |
|---|---|---|
| Doom demo3 | T135, x64 | **68.93 FPS** with analog audio at 1.97 times normal speed. Normal playback was also tested on T41 (IA-32). |
| Quake 1.06, timedemo demo1 | T43 and T73, IA-32 | **76.6 and 75.2 FPS** over 969 frames each, 8 MB, sound effects on, CD audio off. |
| Tomb Raider, Caves | T136, x64 | **13.35 swaps/s** over 20 seconds while stationary, using software Voodoo2. See T316 below. |

## Development measurements

The display tests included IA-32. The measurements in the table used x64 with classic VT-x. Hardware acceleration was partial. For example, the Windows 98 Direct3D run accepted 20,891 of 21,628 batches on the GPU. The DOS Glide test used software rendering.

For Windows 98 Glide, install the [Velocity9x drivers](../../../drivers/windows9x/velocity9x/README.md) and follow the instructions for replacing the game-local Glide library. The test used the copy in the game directory.

These are separate BIOS x64 VT-x test builds. Swap and flip counters measure work inside Fenix86. The capture device sampled the Windows tests at 5 Hz. For the two races we counted changes above 0.4 mean absolute luma difference. The menu animation is subtler. A threshold of 0.2 detected 32 changes in a minute there, while 0.4 detected only four. Compare each capture with its own internal counter.

| System and scene | Measurement | Interpretation |
|---|---|---|
| DOS, Doom demo3 | 1,091 game ticks in 554 real ticks | 68.93 timedemo FPS with audio. |
| DOS, Tomb Raider, Caves (T316) | 439 swaps in 20 s stationary, 309 in 20 s including movement | 21.95 and 15.45 swaps/s using software Voodoo2 rendering. The CD image remained on USB. |
| Windows 98, NFS III, Hometown, Direct3D 5 | 60 flips in 20 s (3.00/s), 57 visible changes | 640 x 480, 16-bit. The game clock advanced only 7.50 seconds. |
| Windows 98, NFS III, Hometown, Glide | 79 flips in 20 s (3.95/s), 72 visible changes | 640 x 480, 16-bit. The game clock advanced only 9.88 seconds. This test used the replacement library in the game directory. |
| Windows 2000, NFS III, Direct3D 5 | 33 flips in 60 s (0.55/s), 32 visible changes | Game Setup menu only, 640 x 480, 16-bit. No race result. |

Windows used a guest image on the internal drive with temporary writes kept in RAM. Starting Fenix86 itself from the internal drive remains unverified by these measurements.
