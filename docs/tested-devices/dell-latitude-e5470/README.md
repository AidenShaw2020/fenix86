# Dell Latitude E5470

**Source commit** &middot; Legacy build. The exact revision is unavailable.

[Tested devices](../) · [Hardware test guide](../../hardware-testing.md) · [Documentation](../../index.md)

This docked Latitude ran DOS, Windows 98 and Windows 2000. Fenix86 booted over UEFI IPv4 PXE. The Windows images loaded from USB into RAM.

| Component | Observed on this machine |
|---|---|
| CPU | Intel Core i5-6300U |
| GPU | Intel HD Graphics 520, internal LCD and dock DisplayPort |
| Displays | Mirroring worked. Unplugging the cable in external-only mode restored the LCD. Reconnecting it restored the external display and turned off the LCD backlight. |
| Audio | Digital game audio and analog playback together. Inserting headphones into either the laptop or dock muted the speakers. Removing them restored the speakers. |
| Input | Built-in keyboard, touchpad, pointing stick and USB keyboard input |
| Lid | The external display stayed on and the LCD picture returned on reopening during a mirrored test. ACPI delivered both lid transitions. |

The power panel switched to battery discharge on unplugging dock power and back to AC on reconnection. These transitions used firmware notifications. Battery runtime, undocked operation, other display connectors and sleep/resume remain unverified.

A short press of the power button in DOS opened a confirmation dialog. Cancel returned to Settings. Both the Fenix86 power menu and Shut Down in Windows 2000 powered off the whole notebook.

## DOS games

The videos show normal playback with sound. Timedemos ran separately. A 60 Hz recording can show at most 60 different frames per second.

| Game | Measurement |
|---|---|
| Doom | Demo3 without sound measured **187.2 FPS**. Normal gameplay runs at 35 Hz. |
| Quake 1.06 | Two demo1 runs at 320 × 200 measured **609.8** and **653.2 FPS**. |
| Duke Nukem 3D | DNRATE showed **640–698 FPS** on the E1L1 rooftop in a separate sample. |
| Tyrian 2000 | Episode 1 on Normal with FM music and Sound Blaster effects. |
| Tomb Raider | DOS Glide in Caves. **30 FPS** at spawn and **23.4 FPS** over a separate 20-second interval. |

| Doom | Quake 1.06 |
| :---: | :---: |
| https://github.com/user-attachments/assets/4212b211-2aff-47e4-bf4c-1673a94c5e3e | https://github.com/user-attachments/assets/4725fe1e-da05-4f5d-a113-1a009048c1aa |
| 18 s | 18 s |

| Duke Nukem 3D | Tyrian 2000 |
| :---: | :---: |
| https://github.com/user-attachments/assets/71f32bef-febe-42a5-bca5-6e249a783cca | https://github.com/user-attachments/assets/a111d98f-a647-4d8a-bb83-d5030b030ac9 |
| 17 s | 18 s |

| Tomb Raider DOS Glide |
| :---: |
| https://github.com/user-attachments/assets/90791640-ac1d-494b-b5b0-8019f454a6d0 |
| 20 s |

## Need for Speed III

**Windows 98 · Glide 3** — Install the [Fenix86 Velocity9x driver](../../../drivers/windows9x/velocity9x/README.md#windows-glide).
If the game includes `DRIVERS\GLIDE3X\GLIDE3X.DLL`, back it up and replace it with
`VELOCITY\GLIDE3X.DLL` from the same Fenix86 driver CD. The game loads that copy
before the one in Windows. Leave `VOODOO2A.DLL` unchanged.

Hometown, Chevrolet Corvette, 640 × 480 in 16-bit color with the rear-view mirror enabled. The guest rate counts page flips over 20 seconds. The capture estimate counts changes in the race clock over 18 seconds of video.

| Guest | Renderer | Guest FPS | Visible changes per second |
|---|---|---:|---:|
| Windows 98 | Direct3D 5 | 59.75 | 59.3 |
| Windows 98 | Glide 3 | 29.80 | 29.8 |
| Windows 2000 | Direct3D 5 | 61.95 | 57.7 |

Detail settings matter. A repeat on Windows 2000 with mirrored displays measured 61.75 FPS at the reference settings and 33.85 FPS at High/Full.

| Windows 98 / Direct3D 5 | Windows 2000 / Direct3D 5 |
| :---: | :---: |
| https://github.com/user-attachments/assets/870a4c4a-4a17-4bf7-9d88-b3740be27e38 | https://github.com/user-attachments/assets/fde8eea1-dde5-4606-baa3-6ade9811ecb8 |
| 18 s | 18 s |

| Windows 98 / Glide 3 |
| :---: |
| https://github.com/user-attachments/assets/94283b0f-9166-42a1-8b27-8c2f530a1a52 |
| 18 s |
