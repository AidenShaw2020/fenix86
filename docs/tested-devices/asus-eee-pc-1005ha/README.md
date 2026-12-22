# ASUS Eee PC 1005HA

**Source commit** &middot; Legacy build. The exact revision is unavailable.

[Tested devices](../) · [Hardware test guide](../../hardware-testing.md) · [Documentation](../../index.md)

**Verdict.** Fenix86 boots and runs DOS on this single-core Atom. With
software CPU emulation, Doom was too slow for practical play. Tyrian also showed
uneven scrolling.

| Component | Test configuration |
|---|---|
| Host | ASUS Eee PC 1005HA-BLK078X |
| CPU | Intel Atom N270 at 1.60 GHz |
| GPU | Intel GMA 950 (945GSE) |
| Sound | Realtek ALC269 |
| Boot | Legacy BIOS · IA-32 Fenix86 loaded over PXE |
| Guest | MS-DOS 6.22 on a RAM disk · software x86 emulation · 128 MiB RAM |
| Virtual devices | 8 MiB VGA · 12 MiB Voodoo2 · Sound Blaster 16 and OPL3 |
| Capture | VGA to HDMI · 1280 × 720 at 60 fps · AAC at 48 kHz |

## DOS videos


Use the embedded players below.
Each recording runs at the speed
observed on the device. The grabber captures 60 frames per second, including
repeated frames when the game renders more slowly.

| Doom 1.2 | Tyrian 2000 |
|:---:|:---:|
| https://github.com/user-attachments/assets/6eab3273-6ba7-4727-9949-f710744f1a9a | https://github.com/user-attachments/assets/5e0e8d55-5b98-48e6-954e-61c88165b0ce |
| Doom · 22 s | Tyrian · 16 s |

| Prince of Persia | Jill of the Jungle |
|:---:|:---:|
| https://github.com/user-attachments/assets/667b65e0-c65b-4de5-adea-3bb50033f72e | https://github.com/user-attachments/assets/47f8bc28-3aee-4895-a370-bc5d8930f609 |
| Prince of Persia · 12 s | Jill of the Jungle · 16 s |

| Prehistorik | Summer Challenge |
|:---:|:---:|
| https://github.com/user-attachments/assets/231d3e71-3b5f-483a-84f1-103d964430dd | https://github.com/user-attachments/assets/474f05ba-9927-468f-b158-d14a1e38c554 |
| Prehistorik · 16 s | Summer Challenge intro · 39 s |

## Measurements

**Doom 1.2** ran at 320 × 200 with high detail. The separate sound-disabled
`demo3` timedemo reported 1,091 game ticks in 20,034 real ticks at 35 Hz,
or **1.91 FPS**. In the 22-second recording of the same demo with sound,
we counted 32 visible changes in the playfield, about **1.45 per second**.

**Tyrian 2000** shows the opening level on Normal difficulty at 320 × 200,
with FM music and digital effects. The recording shows **4.19 visible
updates per second**. We counted 67 changes of the scrolling playfield
in 16 seconds, ignoring duplicate frames and combining partial refreshes.
The top, middle and bottom of the scene gave the same count. A second
16-second run with the in-game counter enabled showed 63 updates. The
counter reported about 42 FPS, which did not match the video output.

**Prince of Persia**, **Jill of the Jungle** and **Prehistorik** show their
first levels. **Summer Challenge** shows the opening sequence. We did not
measure frame rates for these four clips.

These samples cover the scenes shown. The test image loaded a copy of the
DOS disk into RAM. The timings do not measure storage performance on the
internal disk. Game files and bootable DOS media are excluded.
