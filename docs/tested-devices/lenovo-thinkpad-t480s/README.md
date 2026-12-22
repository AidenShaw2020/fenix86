# Lenovo ThinkPad T480s

**Source commit** &middot; Not reported

[Tested devices](../) &middot; [Hardware test guide](../../hardware-testing.md) &middot; [Original report and photo](https://github.com/AidenShaw2020/fenix86/issues/5)

**Host CPU and GPU** &middot; Not reported

**User testing** &middot; v0.1.0-alpha.5 &middot; 21 December 2026

[leukoplast1980](https://github.com/leukoplast1980) reported that Fenix86 started from Live USB in all three firmware configurations, including pure UEFI.

| Firmware configuration | Reported boot result |
|---|---|
| Legacy boot | PASS |
| UEFI with CSM | PASS |
| UEFI without CSM | PASS |

## Hardware Test

The [results photo](https://github.com/user-attachments/assets/19e03ac6-0284-49db-aabc-f76969d5732d) shows ten passes. The report does not identify which boot mode was used for this screen.

| Tests | Displayed result |
|---|---|
| VGA graphics / 2D and Voodoo2 / 3D | PASS |
| Sound Blaster and OPL3 stereo | PASS |
| Keyboard and mouse | PASS |
| CPU speed and guest RAM | PASS |
| IDE disk in RAM and native disk test | PASS |
| Floppy, CD-ROM and Ethernet | N/A |

The 3D test alone cannot confirm hardware acceleration. The exact GPU, rendering path, DOS game performance and Windows compatibility are still unknown.
