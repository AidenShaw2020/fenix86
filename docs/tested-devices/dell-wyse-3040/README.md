# Dell Wyse 3040

**Source commit** &middot; Legacy build. The exact revision is unavailable.

[Tested devices](../) · [Hardware test guide](../../hardware-testing.md) · [Documentation](../../index.md)

Fenix86 booted over the network and ran DOS, Windows 98 and Windows 2000 with VT-x. Quake exceeded the
two earlier wyseDOS measurements on this machine. Performance also depends
on how a game uses VGA memory, so those results apply to Quake alone.

| Component | Test configuration |
|---|---|
| Host | Dell Wyse 3040 |
| CPU | Intel Atom x5-Z8350 |
| GPU | Intel HD Graphics 400 (Cherry Trail) |
| Boot | UEFI x64 · PXE · internal eMMC left unchanged |
| Guest | MS-DOS 6.22, Windows 98 and Windows 2000, each with 128 MiB guest RAM |
| Sound | Sound Blaster effects and FM synthesis · digital audio capture |
| Recording | 1280 × 720 at 60 fps · mono AAC at 48 kHz |

## DOS videos


Use the embedded players below. The capture rate includes duplicate
frames. The game counters below measure a different quantity.

| Doom | Quake 1.06 |
|:---:|:---:|
| https://github.com/user-attachments/assets/84ef9535-065a-46a8-a91a-9353a8528539 | https://github.com/user-attachments/assets/39cbde53-cbea-4117-a31f-3c357cefb9a3 |
| Doom · 22 s | Quake 1.06 · 24 s |

| Duke Nukem 3D | Tyrian 2000 |
|:---:|:---:|
| https://github.com/user-attachments/assets/a5e82c47-c0bd-4b3f-8827-095846626ceb | https://github.com/user-attachments/assets/3557c60b-c691-47a8-a255-72d4fcf76f91 |
| Duke Nukem 3D · 25 s | Tyrian 2000 · 25 s |

## Measurements

| Game and scene | Fenix86 on this Dell | Earlier wyseDOS result |
|---|---:|---:|
| Quake 1.06, demo1, 320 × 200 | **232.4 FPS** | 211.6 FPS |
| Quake 1.06, demo1, 640 × 480 VESA | **21.4 FPS** | 21.1 FPS |
| Duke Nukem 3D 1.3D, E1L1 rooftop, stationary | 548–590 FPS in sampled views | 698 FPS |
| Doom, demo3, high detail 320 × 200 | **84.48 FPS** | 86.78 FPS |

Quake ran the 969-frame timedemo with sound disabled and an 8 MiB heap.
The video uses normal playback with sound in both modes. The small
difference at 640 × 480 comes from a single pair of runs.

Duke's DNRATE display depends on the view. It briefly showed 698 and 768
while turning. We kept those readings separate from the stationary samples.
Duke ran from a RAM disk here and from eMMC in the earlier test.

Tyrian 2000 shows the first level on Normal difficulty with music and
effects. The game counter is hidden in the recording.

Doom completed 1,091 game ticks in 452 real ticks at 35 Hz in both
sound-off timedemo runs. The video plays demo3 with audio at its recorded
speed. The sound-on run took longer than expected on this build.
The timedemo result measures rendering throughput with sound disabled.

## Tomb Raider on DOS Glide

https://github.com/user-attachments/assets/556fb49c-d6da-4a9c-911f-e130583f6565

11-second run through Caves

The CPU rendered the emulated Voodoo2 scene with Sound Blaster audio.
At the stationary starting position, Fenix86 completed 487 buffer swaps
in 20.005 seconds and 487 in 20.001 seconds. That gives **24.34 and
24.35 FPS**, compared with 21.95 FPS in wyseDOS. The video shows
movement through the level. It uses the same settings as the separate
stationary measurements.

## Windows 98

https://github.com/user-attachments/assets/f131aa18-9e40-4b05-bb1a-bbc02d8a25c4

18-second race clip

Need for Speed III ran in Direct3D 5 at 640 × 480 with 16-bit colour
and the rear-view mirror enabled. The display driver completed 579 flips
in 20.002 seconds (**28.95 FPS**). An earlier wyseDOS run measured
28.73 FPS. Small differences between runs can reflect traffic and steering.

The HDMI recording showed about **27.2 visible changes per second**.
The capture device can repeat or omit frames, so that count differs from
the driver's flip count. The video keeps the first row of the leaderboard
and crops the rows below it.

### Need for Speed III with Glide 3

https://github.com/user-attachments/assets/103f935f-22e1-4c3c-9a74-56e38d3eed9a

18-second Glide 3 race clip

Windows 98 loaded the Glide 3 renderer for the Corvette on Hometown at
640 x 480 with the mirror on. The driver counted 688 page flips over
30.002 seconds (**22.93 FPS**). The earlier wyseDOS run measured
**16.09 FPS** over 20.143 seconds. These runs differ in duration and traffic.

The HDMI recording showed 654 scene changes in 30 seconds
(**21.80 visible FPS**) and 654 changes on the race clock.
The video plays at original speed with digital audio. Only the first row
of the leaderboard is visible. The Windows 2000 test used Direct3D 5 only.

The updated Glide wrapper respects the requested number of color buffers.
If the game has its own `DRIVERS\GLIDE3X\GLIDE3X.DLL`, back it up and replace
it with `VELOCITY\GLIDE3X.DLL` from the [Fenix86 driver CD](../../../drivers/windows9x/velocity9x/README.md#windows-glide).
The game loads its local copy before the one installed into Windows.
Keep `VOODOO2A.DLL` unchanged.
Leave `VOODOO2A.DLL` in place.

## Windows 2000

https://github.com/user-attachments/assets/6246caac-19ee-4ee8-842a-495794890017

24-second Direct3D 5 race clip

Need for Speed III ran at 640 x 480 in 16-bit colour with the mirror on.
The VGA counter recorded 877 page flips in 30.021 seconds (**29.21 FPS**).
The earlier wyseDOS run on this device recorded 832 in 30.009 seconds
(**27.73 FPS**). These are single runs with different traffic and steering.

The 60 Hz capture showed 778 scene changes in 30 seconds (**25.93 FPS**).
The race clock changed 779 times in that interval. The clip is an excerpt
from the measurement and includes digital audio at the original speed.
