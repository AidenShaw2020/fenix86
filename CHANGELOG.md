# Fenix86 changelog

## v0.1.0-alpha.4 (pre-release)

- Added [HP EliteBook 840 G3 measurements and eight videos](docs/tested-devices/hp-elitebook-840-g3/).
- Improved Direct3D command submission on supported Intel Gen9 hardware and texture perspective in the Windows 98 driver.
- Added laptop display switching, dock hotplug handling, audio routing and built-in keyboard and pointing device fixes.
- Moved machine controls to Settings > Power and hid unavailable lid sleep. Host S3 remains unavailable with hardware virtualization.
- Separated HDA shutdown from sleep eligibility and fixed the power dialog background after the guest stops.
- Fixed ACPI preparation for power-off on the HP EliteBook 840 G3.

## v0.1.0-alpha.3 (pre-release)

- Fenix86 branding across firmware, installer, diagnostics, driver media and documentation. Older disk identifiers remain readable.
- Updated Intel graphics batching and cache flushing. New recordings and offline gallery.
- Installer, Live USB and driver CD downloads are ZIP archives with a SHA-256 manifest.

## Earlier builds

- BIOS and UEFI loaders for IA-32 and x86-64.
- A single installer for 512-byte and 4Kn targets, plus a separate Live USB image.
- Unified host graphics support for Intel, AMD and NVIDIA. See [tested devices](docs/tested-devices/) for the scope of physical testing.

For earlier project history see the [wyseDOS changelog](https://github.com/AidenShaw2020/wysedos/blob/main/CHANGELOG.md).
