# Fenix86 documentation

| Start here | What you will find |
|---|---|
| [Build Fenix86](../native/README.md#build) | Toolchain, firmware targets and guest payload options |
| [After an update](../native/README.md#updating-guest-drivers-and-game-libraries) | Check drivers in each guest OS and libraries installed with games |
| [Boot and install](../native/README.md#installation-from-bios-or-uefi) | Live USB, one installer, target selection and updates |
| [Fenix86 driver CD](../native/README.md#fenix86-driver-cd) | DOS and Windows drivers |
| [Tested devices](tested-devices/) | Gameplay videos and measurements by device |
| [Host hardware](../native/hardware.md) | Device families, implemented paths and outstanding physical checks |
| [Software verification](testing.md) | Repeatable tests, prerequisites and boundaries of the results |
| [Hardware test checklist](hardware-testing.md) | First boot and evidence to collect on a real machine |
| [Change history](../CHANGELOG.md) | Fenix86 development milestones |

## Reference material from wyseDOS

These guides describe v1.1.20 on the Dell Wyse 3040.
They distinguish supported mechanisms from configurations actually tested on
hardware. Detailed engineering reports retain their original test conditions.

### User guides

| Guide | Contents |
|---|---|
| [Installation](installation.md) | Release files, New installation, data-preserving upgrade, DOS and Windows setup |
| [Configuration](configuration.md) | Controls, persistent settings, CPU speed, GPU memory, RAM and sound |
| [Windows 98 graphics](../drivers/windows9x/velocity9x/INSTALL.TXT) | Velocity9x installation, Direct3D, Glide and OpenGL |
| [Windows 2000 and XP](nt5-support.md) | Installation, graphics preview, hardware checks and limits |
| [DOS Glide](voodoo2.md) | Voodoo2 emulation, memory and renderer |
| [Storage](storage.md) | Native C:, USB disks, images and exclusive ownership |
| [Compatibility](compatibility.md) | Tested systems/games, performance and limits |
| [Troubleshooting](troubleshooting.md) | Boot, display, sound, USB and bug reports |

### Technical documentation

| Guide | Contents |
|---|---|
| [Architecture](architecture.md) | VT-x, firmware dependencies, core allocation and source map |
| [Development](development.md) | Build requirements, regression tests and release verification |
| [wyseDOS release history](https://github.com/AidenShaw2020/wysedos/blob/main/CHANGELOG.md) | Selected verified release changes |
| [Third-party notices](../README.md#acknowledgements-and-licence) | Bundled components and excluded packages |
| [SeaBIOS provenance](../LICENSES/seabios.md) | Licence texts, ROM hashes and remaining source gap |
| [NT graphics notices](../LICENSES/winvbe.md) | WINVBE and Velocity9x source and licence information |

### Engineering reports

- [USB storage and image ownership qualification](usb-validation.md)
- [Input timing and PS/2 idle handling](input-timing.md)
- [Display-derived audio clocks](audio-clock.md)
- [Sound Blaster DMA ownership](sound-dma.md)
- [Analog headphone volume and codec routing](headphone-volume.md)
- [VGA page flips and wide virtual surfaces](vga-page-flips.md)
- [VBE protected-mode addresses and text screen copies](vbe-protected-mode.md)

Reports describe specific runs, not universal compatibility. Earlier pending
installation steps in a dated report are historical; consult the guides for
the current overview.
