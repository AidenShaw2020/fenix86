# SPDX-License-Identifier: GPL-3.0-or-later
"""Check Voodoo2 translation eligibility before any costly snapshots."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

code = r'''
#include "render_universal.h"
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
/* WGPU_TEST_API */
static BareGpuDriverCaps caps;
static WgpuState device;
static _Alignas(4096) uint8_t aperture[4096];
static bool begin(void *p, const WgpuColorWindow *w) { (void)p; (void)w; return true; }
static void batch(void *p, const WgpuTextureTriangleCommand *cmd, unsigned n)
{ (void)p; (void)cmd; (void)n; }
static void check_batch_transition(void)
{
    WgpuBackend *be = &device.be;
    be->aperture = aperture;
    be->aperture_size = sizeof aperture;
    be->private_ram = true;
    be->resident_begin = begin;
    be->texture_batch = batch;
    CHECK(!wgpu_select_cpu_batches(NULL));
    CHECK(!wgpu_select_cpu_batches(&device));
    be->isolated_commands = true;
    be->aperture++;
    CHECK(!wgpu_select_cpu_batches(&device));
    be->aperture--;
    device.opened = true;
    CHECK(!wgpu_select_cpu_batches(&device));
    device.opened = false;
    device.resident_active = true;
    CHECK(!wgpu_select_cpu_batches(&device));
    device.resident_active = false;
    CHECK(be->resident_begin == begin && !be->flat_batch);
    CHECK(wgpu_select_cpu_batches(&device));
    CHECK(!be->resident_begin && be->flat_batch && be->texture_batch == batch);
    CHECK(private_commands(&device) && be->aperture == aperture);
    CHECK(!wgpu_select_cpu_batches(&device));
}
void start(void) {
    CHECK(!bare_gpu_voodoo_route(NULL, true));
    caps.backend = BARE_GPU_BACKEND_GEN8_HW;
    caps.can_3d_triangle = true;
    CHECK(!bare_gpu_voodoo_route(&caps, true));
    caps.is_probed = true;
    CHECK(!bare_gpu_voodoo_route(&caps, false));
    CHECK(bare_gpu_voodoo_route(&caps, true));
    caps.hw_ring_armed = true;
    CHECK(bare_gpu_voodoo_route(&caps, false));
    caps.can_3d_triangle = false;
    CHECK(!bare_gpu_voodoo_route(&caps, false));
    caps.hw_ring_armed = false;
    caps.backend = BARE_GPU_BACKEND_CPU_FALLBACK;
    CHECK(!bare_gpu_voodoo_route(&caps, true));
    caps.backend = BARE_GPU_BACKEND_VIRGL;
    CHECK(bare_gpu_voodoo_route(&caps, false));
    CHECK(!bare_gpu_needs_textured_w_workaround(NULL));
    caps.profile.arch = BARE_GPU_INTEL_GEN9;
    CHECK(!bare_gpu_needs_textured_w_workaround(&caps));
    caps.backend = BARE_GPU_BACKEND_INTEL_NATIVE;
    CHECK(bare_gpu_needs_textured_w_workaround(&caps));
    caps.hw_ring_armed = caps.can_3d_triangle = true;
    caps.pci_vendor = 0x8086;
    caps.pci_device = 0x2a02;
    CHECK(!bare_gpu_voodoo_route(&caps, false));
    CHECK(!bare_gpu_voodoo_route(&caps, true));
    caps.pci_device = 0x1916;
    CHECK(bare_gpu_voodoo_route(&caps, false));
    caps.profile.arch = BARE_GPU_INTEL_GEN9_5;
    CHECK(!bare_gpu_needs_textured_w_workaround(&caps));
    caps.backend = BARE_GPU_BACKEND_VIRGL;
    caps.pci_vendor = 0x1002;
    caps.pci_device = 0x9837;
    CHECK(bare_gpu_voodoo_route(&caps, false));
    caps.backend = BARE_GPU_BACKEND_AMD_NATIVE;
    CHECK(!bare_gpu_voodoo_route(&caps, false));
    CHECK(!bare_gpu_voodoo_route(&caps, true));
    caps.pci_device = 0x9830;
    CHECK(bare_gpu_voodoo_route(&caps, false));
    caps.hw_ring_armed = false;
    CHECK(!bare_gpu_voodoo_route(&caps, false));
    caps.hw_ring_armed = true;
    caps.can_3d_triangle = false;
    CHECK(!bare_gpu_voodoo_route(&caps, true));
    caps.can_3d_triangle = true;
    CHECK(bare_gpu_voodoo_route(&caps, false));
    caps.backend = BARE_GPU_BACKEND_VIRGL;
    caps.quarantined = true;
    CHECK(!bare_gpu_voodoo_route(&caps, true));
    caps.quarantined = false;
    caps.backend = BARE_GPU_BACKEND_NVIDIA_NATIVE;
    caps.pci_vendor = 0x10de;
    caps.pci_device = 0x1c82;
    const char *brand = "Intel(R) Core(TM) i7-8700 CPU @ 3.20GHz";
    CHECK(bare_gpu_voodoo_route(&caps, false));
    CHECK(bare_v2_cpu_preferred(&caps, brand, true, false));
    CHECK(!bare_v2_cpu_preferred(&caps, brand, true, true));
    CHECK(!bare_v2_cpu_preferred(&caps, brand, false, false));
    CHECK(!bare_v2_cpu_preferred(&caps, "Intel i7-8700K CPU", true, false));
    caps.pci_device = 0x1c81;
    CHECK(!bare_v2_cpu_preferred(&caps, brand, true, false));
    caps.backend = BARE_GPU_BACKEND_INTEL_NATIVE;
    caps.pci_vendor = 0x8086;
    caps.pci_device = 0x3e92;
    caps.profile.arch = BARE_GPU_INTEL_GEN9_5;
    caps.gen9_resident_fog = true;
    CHECK(!bare_v2_cpu_preferred(&caps, brand, true, false));
    CHECK(bare_gpu_voodoo_route(&caps, false));
#if defined(__x86_64__)
    CHECK(bare_uhd630_cpu_batches(&caps, brand, true, false));
#else
    CHECK(!bare_uhd630_cpu_batches(&caps, brand, true, false));
#endif
    CHECK(!bare_uhd630_cpu_batches(&caps, brand, false, false));
    CHECK(!bare_uhd630_cpu_batches(&caps, brand, true, true));
    CHECK(!bare_uhd630_cpu_batches(&caps, "Intel i7-8700K CPU", true, false));
    caps.quarantined = true;
    CHECK(!bare_uhd630_cpu_batches(&caps, brand, true, false));
    caps.quarantined = false;
    caps.hw_ring_armed = false;
    CHECK(!bare_uhd630_cpu_batches(&caps, brand, true, false));
    caps.hw_ring_armed = true;
    caps.pci_device = 0x1916;
    CHECK(!bare_uhd630_cpu_batches(&caps, brand, true, false));
    CHECK(!bare_wgpu_cpu_single(&caps, 3));
    caps.pci_device = 0x3e92;
    CHECK(!bare_wgpu_cpu_single(&caps, 0));
    CHECK(bare_wgpu_cpu_single(&caps, 3));
    caps.backend = BARE_GPU_BACKEND_NVIDIA_NATIVE;
    CHECK(!bare_wgpu_cpu_single(&caps, 3));
    caps.pci_vendor = 0x10de;
    caps.pci_device = 0x1c82;
    caps.profile.fw_chip = BARE_GPU_FW_CHIP_NV_GP107;
    CHECK(!bare_wgpu_cpu_single(&caps, 0));
    CHECK(bare_wgpu_cpu_single(&caps, 3));
    caps.pci_device = 0x1c81;
    CHECK(!bare_wgpu_cpu_single(&caps, 3));
    check_batch_transition();
    ExitProcess(0);
}
'''
with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'voodoo_route.c'
    # Exercise the actual state transition without linking the external PCI bus.
    h = (ROOT / 'pc/wgpu.h').read_text().replace('#include "pci.h"',
        'typedef struct PCIBus PCIBus; typedef struct PCIDevice PCIDevice;')
    c = (ROOT / 'pc/wgpu.c').read_text()
    api = h + '\n' + c[c.index('struct WgpuState {'):c.index('/* BAR0 always')]
    api += c[c.index('static bool private_commands('):c.index('bool wgpu_ram_window(')]
    api += c[c.index('bool wgpu_select_cpu_batches('):c.index('static bool ensure_open(')]
    source.write_text(code.replace('/* WGPU_TEST_API */', api))
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / 'submit.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Inative', '-Inative/gpu_universal', '-Iefi/include', '-Ipc', '-Iefi/platform',
                        '-DFENIX86_BUILD=1', '-ffunction-sections', '-fno-builtin')
        exe = directory / 'submit.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: Voodoo2 routes and isolated F86GCU CPU batch selection')
