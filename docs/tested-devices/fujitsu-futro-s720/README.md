# Fujitsu Futro S720

**Source commit** &middot; Legacy build. The exact revision is unavailable.

[Tested devices](../) · [Hardware test guide](../../hardware-testing.md) · [Documentation](../../index.md)

This thin client ran DOS, Windows 98 and Windows 2000 over BIOS PXE. Doom and Quake ran well in DOS. Need for Speed III used the Radeon GPU, but the picture still stuttered, especially in Windows 2000.

| Component | Observed on this machine |
|---|---|
| CPU | AMD G-Series GX-222GC |
| Host | AMD-V active, x64 Fenix86 in RAM |
| GPU | AMD Radeon R5E, PCI ID `1002:9837`. Hardware Test confirmed both GPU paths before the comparison. The default now uses CPU rendering for Voodoo2 and GPU rendering for the Windows 3D driver. |
| Display | DisplayPort through an HDMI adapter. DVI remains untested because a cable was unavailable. |
| Audio | Digital playback and analog output together. Both front and rear jacks played Doom music and effects cleanly after moving audio service to the second core. |
| Storage | Full read of the internal 8 GB SATA module matched the backup. The tests used RAM and removable media. |
| Power | Confirmed physical shutdown from DOS, Windows 98 and Windows 2000. |

## DOS games

Doom and Quake timedemos ran without sound and measure engine throughput.

| Game | Scene and measurement |
|---|---|
| Doom | Demo 3, 320 × 200. **52.67 FPS** from 1,091 game ticks in 725 real ticks. |
| Quake 1.06 | Demo 1, 320 × 200. **136.2 and 132.1 FPS** over 969 frames per timedemo. |
| Duke Nukem 3D | Hollywood Holocaust, rooftop, 320 × 200. The in-game counter varies with the view. |
| Tyrian 2000 | Episode 1 on Normal with music and effects. No timedemo score. |

### Tomb Raider

The first level of Tomb Raider in DOS Glide uses the CPU renderer for Voodoo2 on this Radeon (1002:9837). At 640 × 480 we measured **10.05 visible changes per second** (191 in 19 seconds). In the earlier renderer comparison, the CPU sample showed **11.58 visible changes per second** (220 changes), compared with **3.53** (67) with GPU submission. The same movement inputs cover different distances at these speeds. In a separate stationary comparison at the same spot, the game swapped buffers 284 times on CPU and 99 times on GPU in about 28 seconds each. The Windows 3D driver still uses the GPU.

Both runs used PIO for the virtual CD drive (`DEVICE=C:\UDVD2.SYS /UX /D:WYSECD`). With DMA enabled the intro or the transition into a new game sometimes stalled. This workaround is specific to the DOS CD driver.

## Need for Speed III

Hometown ran at 640 × 480 in 16-bit color with simultaneous digital and analog audio. Windows 98 ran a two-lap race and Windows 2000 ran the four-lap tournament. The Windows 98 runs used different Velocity9x builds and driving lines.

| System and renderer | Visible changes in 18 seconds | Changes per second |
|---|---:|---:|
| Windows 98 · Direct3D 5 | 232 | **12.89** |
| Windows 98 · Glide 3 | 82 | **4.56** |
| Windows 2000 · Direct3D 5 | 79 | **4.39** |

We sampled the capture at 30 Hz. We counted a change when the mean absolute difference between consecutive 240 × 135 RGB samples exceeded 1 on a 0–255 scale. This estimates visible motion. It does not measure the game's internal frame rate.

All three runs showed completed GPU submissions and no GPU resets during measurement. Windows 2000 restarted unexpectedly once after login, before driver installation. The next login succeeded. An earlier run showed missing textures at 1024 × 768 in 32-bit color. Music synchronization in the slower runs remains unverified.

## Renderer comparison

The Windows 3D driver still defaults to the GPU. These earlier checks count buffer flips over about 25.5 seconds. The CPU runs disabled 3D acceleration for the race. Display output and 2D operations could still use the GPU.

| Race | GPU flips | CPU flips | Race clock, GPU / CPU |
|---|---:|---:|---:|
| Windows 98 Direct3D 5 | 249 | 139 | 25.44 / 17.38 s |
| Windows 98 Glide 3 | 119 | 113 | 14.75 / 14.13 s |
| Windows 2000 Direct3D 5 | 91 | 15 | 11.37 / 1.62 s |

Treat the small Glide difference as inconclusive. The cars took different lines and one hit the fence. Neither run kept up with real time. The Windows 2000 pair used an earlier timer configuration and the CPU sample included the end of the countdown. The 18-second sample uses the newer timer. Crackling was reported during the Windows 98 Direct3D software test.
