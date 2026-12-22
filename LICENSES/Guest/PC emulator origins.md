# PC emulator origins

Tiny386 -> FRANK 386 -> X86Pi -> wyseDOS -> Fenix86

Chunhui He wrote Tiny386, including the i386 emulator and PC device models.
FRANK 386 adapted Tiny386 for the RP2350. X86Pi built on that port.
wyseDOS adapted the emulator for the Dell Wyse 3040.
Fenix86 extended wyseDOS to other x86 PCs.

The local build retrieves selected FRANK 386 source files at revision
0a662fe6189b567da37ea9c4f2a2ba79b8405643 and applies project patches.
The dependency list and checksums are in local-build/inputs.json.
The family tree describes the CPU and PC device models. Other components
such as firmware and audio libraries have their own notices.

Tiny386 (BSD 3-Clause)
https://github.com/hchunhui/tiny386/blob/10003c36b948662e5851cff5ca448aaeea78c207/LICENSE

FRANK 386 (MIT, with separate third-party notices)
https://github.com/rh1tech/frank-386/tree/0a662fe6189b567da37ea9c4f2a2ba79b8405643

X86Pi (GPLv3)
https://github.com/AidenShaw2020/x86pi

wyseDOS
https://github.com/AidenShaw2020/wysedos
