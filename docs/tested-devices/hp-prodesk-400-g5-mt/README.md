# HP ProDesk 400 G5 MT

[Tested devices](../) &middot; [Hardware test guide](../../hardware-testing.md) &middot; [Documentation](../../index.md)

**USB boot passed.** The Fenix86 installer started from a 16 GB SanDisk Cruzer Blade in UEFI x64 mode. Both internal drives were tested read-only. Installation to either drive was not tested.

**Network boot.** DOS, Windows 98 and Windows 2000 started over UEFI IPv4 PXE. Both Windows systems used USB-backed images with temporary writes in RAM. Windows 2000 powered off the PC with Intel graphics active. With the GTX active, choosing **Settings > Power > Power off computer** from DOS also powered off the PC.

| Component | Tested configuration |
|---|---|
| CPU | Intel Core i7-8700, 3.20 GHz base, 6 cores / 12 threads, VT-x active |
| RAM | 32 GiB |
| Firmware | HP Q03 02.30.00, UEFI x64 |
| Integrated graphics | Intel UHD Graphics 630 (`8086:3e92`) |
| Discrete graphics | ASUS GeForce GTX 1050 Ti (`10de:1c82`) |
| Storage | SATA HDD and NVMe SSD. Read-only checks passed at the beginning, middle and end of each drive. |

Debug passed CPU speed, RAM performance and host timer checks. The initial Hardware Test displayed the VGA pattern and both moving triangles correctly. VGA used the CPU. Voodoo2 and the Windows 3D backend both used software rendering. These tests do not measure performance in Windows games.

## Graphics and audio

The experimental GTX 1050 Ti path completed 3D commands in both Windows versions. Processing triangle batches on four CPU cores gave the fastest results on this configuration. The GTX still drives the display when the CPU renders the triangles.

A separate GTX 1050 Ti test used the driver published in [3139039](https://github.com/AidenShaw2020/fenix86/commit/3139039f7371239efb23759c3f269aedefc27b48). The driver completed three draws (RGB565, XRGB8888 and a textured triangle with depth testing), passed pixel checks and released the GPU without a reset. This checks the driver independently of the games below.

### DOS games

| Game | Result with the GTX driving the display |
|---|---|
| Doom | 206.41 FPS in the sound-off demo3 timedemo (1,091 game ticks in 185 real ticks). Normal play with audio showed about 34 changes per second across most sampled screen regions. |
| Quake | Demo1 at 320 x 200 with Sound Blaster effects showed 57 to 59 changes per second in sampled regions. |
| Duke Nukem 3D | E1L1 at skill 2 showed 55 to 58 changes per second in sampled regions. |
| Tyrian 2000 | Normal difficulty, 28 to 30 changes per second in sampled regions. Parts of the image refreshed on alternating frames. |
| Tomb Raider | DOS Glide in Caves used CPU rendering by default. It completed 672 swaps in 22.4 seconds. Earlier stationary tests measured about 29.5 swaps per second on the CPU and 11.4 with mixed rendering. |

The timedemo measures throughput. Regional changes reflect the capture device and can include partial redraws. A buffer swap does not guarantee a distinct displayed frame.

### Need for Speed III

Hometown, Chevrolet Corvette, 640 x 480 in 16-bit colour with the rear-view mirror enabled. Car detail, rear-view detail and view distance are Medium. Special effects and horizon are Low. These are visible changes of the race clock per second over a 16-second excerpt from a moving race. They measure captured output and can differ from internal frame counts. The two columns compare the same accelerated guest CPU with different rendering paths.

| Guest and API | CPU batches | Mixed GTX and CPU |
|---|---:|---:|
| Windows 98, Direct3D 5 | 59.13 to 59.81 | 42.75 to 42.94 |
| Windows 98, Glide 3 | 21.88 | 18.50 |
| Windows 2000, Direct3D 5 | 59.69 to 59.94 | 46.44 to 47.38 |

In the Windows 98 Direct3D 5 test, the automatic setting reached 60 visible clock changes per second while 16 seconds elapsed both in the race and on the capture device. In Windows 2000, the central image changed 55.38 to 55.63 times per second on the CPU and 45.31 to 46.13 times per second with mixed rendering. Over 16 seconds of wall time, the race clock advanced 15.94 to 15.99 seconds on the CPU and only 12.05 to 12.28 seconds with mixed rendering. The table excludes the earlier High/Full runs. Identical driving inputs therefore took the car different distances.

### Connections

| Connection | Result |
|---|---|
| GTX 1050 Ti HDMI | Video and digital game audio worked. |
| GTX 1050 Ti DisplayPort via HDMI adapter | Video and digital audio worked after a cold start. Unplugging the adapter for five seconds and reconnecting it to the same port restored the Settings screen. Switching from HDMI to DisplayPort while running did not restore the picture. Native DisplayPort remains untested. |
| Front and rear analog jacks | Both worked individually alongside digital audio. The internal speaker played with the headphones detached. |
| Intel UHD Graphics 630, motherboard DisplayPort via HDMI adapter | Selecting Intel as the primary VGA device in UEFI enabled video. Digital audio reached the capture device with the combined audio setting. Native DisplayPort and simultaneous analog playback on this build remain unverified. |

### Intel UHD Graphics 630

With the GTX still installed, the motherboard connector initially had no signal. The following measurements used the Intel output and the same HDMI adapter throughout.

- **DOS**. Doom, Quake, Duke Nukem 3D and Tyrian 2000 ran with digital game audio. In Tomb Raider (Glide, Caves), both CPU rendering and mixed GPU/CPU rendering completed 672 buffer swaps in 22.4 seconds and 492 in 16.4 seconds while turning. The mixed path completed hardware submissions without a GPU reset.
- **Windows 98**. In Need for Speed III (Direct3D 5, 640 x 480, 16-bit), rendering all triangles on the CPU gave 55.1 to 57.1 visible changes per second in the central image. The race clock changed 59.4 to 60.0 times per second. Sending individual triangles to the GPU between CPU batches caused intermittent dark bands across the road at about 70 km/h. The bands disappeared in both CPU runs. The GPU still handled 2D operations. In an earlier test, moving batches to the GPU slowed the race to 9.67 to 9.90 seconds per 16 seconds of wall time. Glide 3 showed about 21 changes per second and kept real time.
- **Windows 2000**. Two Direct3D 5 runs with the same Medium/Low settings and CPU triangle rendering showed 55.44 and 55.69 central image changes per second. The race clock updated 59.75 and 59.94 times per second over the two 16-second captures. GPU acceleration remained active for 2D operations.

Visible changes in the central image, race clock updates and completed buffer swaps measure different things.
