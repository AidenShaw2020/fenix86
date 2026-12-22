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

## Doom in DOS

**Start with the left clip for normal game speed.** Both recordings show demo3 with analog audio. The right clip runs the benchmark as fast as the machine allows. Its 1,091 game ticks took 554 real ticks, about **1.97× normal speed**. Both videos preserve the original capture timing.

| Normal playback · 32-bit (IA-32) · T41 | Timedemo · x64 · T135 · 68.93 FPS |
| :---: | :---: |
| https://github.com/user-attachments/assets/58c7fe4d-a5e7-4930-bd5b-7e16e9d24e50 | https://github.com/user-attachments/assets/fd465aa7-d9b9-40ce-9cfb-b0e68c415c11 |
| 13 s | 13 s |

## Quake 1.06 in DOS

Both **32-bit (IA-32)** builds ran `timedemo demo1` with 8 MB assigned to Quake, sound effects enabled and CD audio disabled. Each clip ends with the game's result for 969 frames. The videos are encoded at 60 fps.

| T43 · 76.6 FPS | T73 · 75.2 FPS |
| :---: | :---: |
| https://github.com/user-attachments/assets/571b9fb2-a1d1-4277-a2dd-f9d40fbcb1a7 | https://github.com/user-attachments/assets/5d79c5eb-31b0-46e8-b8b4-b447e491ca8f |
| 15 s | 15 s |

## Tomb Raider in DOS

This **x64** clip shows Caves on the earlier T136 build with software Voodoo2 rendering. A separate stationary test on T136 counted 267 swaps in 20 seconds (13.35/s). The table below reports the later T316 results.

https://github.com/user-attachments/assets/b5ede3cc-1183-4838-833f-c4e06bb909fd

11 s

## Development measurements

The display tests included IA-32. The measurements in the table used x64 with classic VT-x. Hardware acceleration was partial. For example, the Windows 98 Direct3D run accepted 20,891 of 21,628 batches on the GPU. The DOS Glide test used software rendering.

For Windows 98 Glide, install the [Velocity9x drivers](../../../drivers/windows9x/velocity9x/README.md) and follow the instructions for replacing the game-local Glide library. The test used the copy in the game directory.

These are separate BIOS x64 VT-x test builds. Swap and flip counters measure work inside Fenix86. The capture device sampled the Windows tests at 5 Hz. For the two races we counted changes above 0.4 mean absolute luma difference. The menu animation is subtler. A threshold of 0.2 detected 32 changes in a minute there, while 0.4 detected only four. Compare each capture with its own internal counter.

| System and scene | Measurement | Interpretation |
|---|---|---|
| DOS, Doom demo3 | 1,091 game ticks in 554 real ticks | 68.93 timedemo FPS with audio. |
| DOS, Tomb Raider, Caves (T316) | 439 swaps in 20 s stationary, 309 in 20 s including movement | 21.95 and 15.45 swaps/s using software Voodoo2 rendering. The CD image remained on USB. |
| Windows 98, NFS III, Hometown, Direct3D 5 | 60 flips in 20 s, 57 visible changes | 640 x 480, 16-bit. The game clock advanced only 7.50 seconds. |
| Windows 98, NFS III, Hometown, Glide | 79 flips in 20 s, 72 visible changes | 640 x 480, 16-bit. The game clock advanced only 9.88 seconds. This test used the replacement library in the game directory. |
| Windows 2000, NFS III, Direct3D 5 | 33 flips in 60 s, 32 visible changes | Game Setup menu only, 640 x 480, 16-bit. No race result. |

Windows used a guest image on the internal drive with temporary writes kept in RAM. Starting Fenix86 itself from the internal drive remains unverified by these measurements.
