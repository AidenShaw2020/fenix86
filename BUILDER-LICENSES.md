Fenix86 Builder 1.3.2
Copyright (C) 2026 AidenShaw2020 and contributors

The builder is free software under the GNU GPL version 3. You may copy, modify and redistribute it under the GPL. It comes without warranty to the extent permitted by law. See LICENSE in this menu for the complete terms.

Corresponding source and packaging scripts
https://github.com/AidenShaw2020/fenix86/tree/builder-v1.3.2

The download includes the wizard, USB writer, artwork, build instructions and notices. Both Windows and Debian build the Windows 98 VBE driver locally in the full build. The Windows EXE includes the VBE build adapter. Debian uses the adapter from the selected project sources. No guest drivers, installation images, toolchains, game files or GPU firmware are distributed in the launcher. Downloaded components keep their own terms. A successful build grants no additional redistribution rights.

Select Firmware, Components or Tools to read individual notices offline. See the upstream distributions for file-specific terms.

PC emulator origins
Tiny386 -> FRANK 386 -> X86Pi -> wyseDOS -> Fenix86
See Components for the upstream notices and the history of the CPU and device models.

Local build inputs
- Python and Tcl/Tk, Pillow, pefile and pycdlib are runtime dependencies. The Windows launcher prepares a private runtime on request. Debian uses system packages.
- Git, LLVM, Open Watcom, MinGW-w64 headers, PowerShell and JWasm are development tools. The Windows wizard can fetch the portable PowerShell ZIP from Microsoft. See its LICENSE.txt and ThirdPartyNotices.txt. See their licenses in the installed or extracted tool directories. The Open Watcom distribution includes multiple host compilers.
- DIBENG import definitions come from JHRobotics/vmdisp9x (MIT). Its license accompanies the local inputs. An optional Microsoft DDK must be supplied under your own license.
- For guest drivers, BIOS, DOS utilities, audio, libraries and firmware, review the project notices in this menu, BUILD.md, and the original terms in each downloaded archive. Where applicable, keep those notices and corresponding source with local output. Do not redistribute an image without checking all applicable permissions.

Upstream information
https://www.python.org/psf/license/
https://www.tcl.tk/software/tcltk/license.html
https://github.com/python-pillow/Pillow
https://github.com/erocarrera/pefile
https://github.com/clalancette/pycdlib
https://git-scm.com/
https://llvm.org/LICENSE.txt
https://github.com/open-watcom/open-watcom-v2
https://www.mingw-w64.org/
https://github.com/PowerShell/PowerShell
https://github.com/Baron-von-Riedesel/JWasm
https://github.com/JHRobotics/vmdisp9x
