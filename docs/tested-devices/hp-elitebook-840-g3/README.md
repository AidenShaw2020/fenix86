# HP EliteBook 840 G3

**Source commit** &middot; Legacy build. The exact revision is unavailable.

[Tested devices](../) · [Hardware test guide](../../hardware-testing.md) · [Documentation](../../index.md)

This docked laptop ran DOS, Windows 98 and Windows 2000. Fenix86 started over UEFI PXE.
The Windows disk images loaded from USB into RAM. The internal drive kept its existing operating system.

| Component | Tested configuration |
|---|---|
| CPU | Intel Core i5-6300U ([test configuration](../../portability.md#what-we-learned-on-the-hp-elitebook-840-g3)) |
| GPU | Intel HD Graphics 520 · internal LCD and dock DisplayPort |
| Display modes | LCD only, external only, mirror and automatic fallback to the LCD on disconnect |
| Input | Built-in keyboard, touchpad, pointing stick and USB input |
| Audio | Speakers, headphone jacks on the notebook and dock, digital display audio |
| Capture | 1280 × 720 at 60 Hz with digital game audio |

Both dock DisplayPort connectors worked in separate tests. Closing and reopening the lid restored
the mirrored image. Disconnecting the external display in external-only mode restored the LCD.
The laptop's own DisplayPort did not report a connected display while docked.
Choosing Shut Down in Windows 2000 powered off the entire docked notebook.
Undocked operation, VGA and battery runtime remain unverified.

## DOS games

The timedemos measure engine throughput. Visible changes were measured separately.

| Game | Measurement |
|---|---|
| Doom | 1,091 game ticks in 172 real ticks, **222.0 FPS** in demo3 without sound. Normal gameplay runs at 35 Hz. |
| Quake 1.06 | Separate demo1 runs at 320 × 200 measured **727.4** and **725.5 FPS**. |
| Duke Nukem 3D | DNRATE showed **768–960 FPS** while stationary on the E1L1 rooftop. |
| Tyrian 2000 | Episode 1 on Normal with FM music and Sound Blaster effects. |
| Tomb Raider | DOS Glide in Caves. Two 20-second measurements at the start gave **30 FPS** while stationary. Another view on the slope measured **23.9 FPS**. |

## Need for Speed III

**Windows 98 · Glide 3** — Install the [Fenix86 Velocity9x driver](../../../drivers/windows9x/velocity9x/README.md#windows-glide).
If the game includes `DRIVERS\GLIDE3X\GLIDE3X.DLL`, back it up and replace it with
`VELOCITY\GLIDE3X.DLL` from the same Fenix86 driver CD. The game loads that copy
before the one in Windows. Leave `VOODOO2A.DLL` unchanged.

Hometown, Chevrolet Corvette, 640 × 480 in 16-bit colour with the rear-view mirror enabled.
Each run measures guest page flips for 20 seconds. The recording measures changes in the race
clock over an 18-second excerpt. The two measurements use different time windows.

| System and renderer | Guest flips (FPS) | Visible changes per second |
|---|---:|---:|
| Windows 98, Direct3D 5 | 56.45 | 55.50 |
| Windows 2000, Direct3D 5 | 55.75 | 54.44 |
| Windows 98, Glide 3 | 24.45 | 24.50 |
