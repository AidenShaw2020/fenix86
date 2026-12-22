# Testing Fenix86

## Quick checks

Use a Windows checkout with Git Bash, LLVM, Python 3.11 or later and QEMU.
Start with a [build of both targets](../native/README.md#build). The test
fixtures create disposable files under the work directory.

```sh
python native/tests/check.py optical bios ia32 work/test-optical
python native/tests/check.py vbe uefi x64 work/test-vbe
python native/tests/check.py voodoo2 uefi x64 work/test-voodoo2
```

The [hosted tests](../tests/parity/) use LLVM and the Windows SDK.
The shared linker settings are in [host_build.py](../tests/parity/host_build.py).
For example, from the checkout root run

```sh
python -B tests/parity/verify_active_hda_and_voodoo2.py
python -B tests/parity/verify_ohci_pipelined_read.py
python -B tests/parity/verify_igc_driver.py
```

## Firmware inputs

The five external GPU packages are generated separately from vendor inputs.
The default input directory is `work/wysedos-parity/firmware-upstream/`.
Supply the matching source files and `MANIFEST.json` there. The prefix
`wysedos-parity` is a local working directory name. A wyseDOS checkout is
not required.

| File in the input directory | Profile for [gpufw-pack.py](../native/gpufw-pack.py) | Path on the boot volume |
|---|---|---|
| GPUFW-bios-universal.pak | bios-universal | GPUFW.PAK |
| AMD_R12.PAK | amd-rdna12 | GPUFW/AMD_R12.PAK |
| AMD_R34.PAK | amd-rdna34 | GPUFW/AMD_R34.PAK |
| NV_TUR.PAK | uefi-nvidia-turing | GPUFW/NV_TUR.PAK |
| NV_LIB3.PAK | uefi-nvidia-libos3 | GPUFW/NV_LIB3.PAK |

The extended tests also use Polaris 10 files in
`work/radeon-polaris-sdma-probe/polaris10-firmware/` and NVIDIA R570.144
files in `work/turing-nvidia-copy-probe/firmware-570.144/`. The full shader
suite uses vendor and LLVM tools under `work/wysedos-parity/tools/`.
These prerequisites and generated binaries are separate from the source tree.
Keep the firmware digests consistent with the [pinned manifest](../native/gpu_universal/gpu_fw_manifest_sha256.h).

## Firmware media regression

After supplying the inputs and building the firmware, run

```sh
python -B tests/parity/check_gpufw_media.py --run
python -B tests/parity/check_gpufw_media.py
```

The first command runs all six suites. The second checks their saved
results against the current files. Changing a test, a package or a firmware
binary can invalidate older results.

| Software check | P239 baseline |
|---|---|
| BIOS and UEFI firmware media | 46 original cases and 4 additional Polaris controls passed |
| Hosted ESP reader | 18 profiles on each of IA-32 and x86-64 |
| Hosted driver and device tests | 27 suites passed after correcting the host GPU test time limit |
| GPU command and shader checks | 35 architectures covered in software |

These results describe the original validation workspace. A fresh clone
requires its own test runs. Physical device initialization, performance and
resume behavior need [separate hardware testing](hardware-testing.md).
