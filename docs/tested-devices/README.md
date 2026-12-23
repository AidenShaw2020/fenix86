# Tested devices

Select a device for its test configuration and measurements. The GPU column lists installed hardware. See each test for the renderer used.

Gameplay examples are available for the [Dell Wyse 3040](dell-wyse-3040/) and [ASUS Eee PC 1005HA](asus-eee-pc-1005ha/).

**Commit** identifies the Fenix86 sources used for a test. **Legacy** marks tests that predate the current source history. Their exact commits are unavailable. [Find your build ID](../hardware-testing.md#identify-the-tested-build).

| Device | Processor | GPU | Boot | Commit | Results |
|---|---|---|---|---|---|
| [ASUS Eee PC 1005HA](asus-eee-pc-1005ha/) | Intel Atom N270 | Intel GMA 950 | BIOS, IA-32 | Legacy | DOS boots. Six videos show performance on a single core. |
| [Dell Latitude E5470](dell-latitude-e5470/) | Intel Core i5-6300U | Intel HD Graphics 520 | UEFI, x64 | Legacy | DOS and Windows benchmarks, dock display and audio switching, lid and battery events, and power-off. |
| [Dell Wyse 3040](dell-wyse-3040/) | Intel Atom x5-Z8350 | Intel HD Graphics 400 | UEFI, x64 | Legacy | DOS benchmarks including Tomb Raider, plus Need for Speed III on Windows 98 and 2000. |
| [Fujitsu Futro S720](fujitsu-futro-s720/) | AMD G-Series GX-222GC | AMD Radeon R5E | BIOS, x64 | Legacy | DOS games, Radeon 3D tests and three Windows race measurements. Windows 3D performance remains limited. |
| [HP EliteBook 840 G3](hp-elitebook-840-g3/) | Intel Core i5-6300U | Intel HD Graphics 520 | UEFI, x64 | Legacy | DOS and Windows benchmarks, dock display switching and audio tests. |
| [HP ProDesk 400 G5 MT](hp-prodesk-400-g5-mt/) | Intel Core i7-8700 | Intel UHD Graphics 630 + GeForce GTX 1050 Ti | UEFI, x64 | [d6a5699](https://github.com/AidenShaw2020/fenix86/commit/d6a56998ac1d8c19d120ddd71ef6379f25c9a6e3) + local changes (GPU verification) | In progress. DOS and read-only SATA and NVMe tests passed. Direct3D 5 tested on Windows 98 and 2000. CPU batches were faster than mixed GTX and CPU rendering. |
| [Lenovo ThinkPad T61](lenovo-thinkpad-t61/) | Core 2 Duo T8100 | Intel GMA X3100 | BIOS, x64 and IA-32 | Legacy | DOS games ran. Windows 98 3D was slow. **Windows 2000 is unstable.** |

## User testing

| Device | Processor | GPU | Commit | Reported results |
|---|---|---|---|---|
| [Lenovo ThinkPad T480s](lenovo-thinkpad-t480s/) | Not reported | Not reported | Not reported | Live USB booted in Legacy, UEFI with CSM and pure UEFI. Ten Hardware Test checks passed. |

[Hardware test guide](../hardware-testing.md) · [Documentation](../index.md)
