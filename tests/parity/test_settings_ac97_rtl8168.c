/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Independent behavioral & negative tests for ACTIVE native/settings.c, native/ac97.c & native/rtl8168.c. */
#include "settings.h"
/* The settings fixture has one display. The mirror path is covered in
 * native/tests/check_outputs.py with both shared and separate scanouts. */
bool bare_mirror_available(void) { return false; }
int bare_mirror_get(void) { return 0; }
void bare_mirror_set(int enabled) { (void)enabled; }
#include "ata.h"
#include "host_audio.h"
#include "config_save.h"
#include "payload.h"
#include "storage_pci.h"
#include "ethernet.h"
#include "laptop/suspend.h"
#include <stdint.h>
#include <stddef.h>
#include <string.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);

void *memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i)
        p[i] = (uint8_t)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i)
        if (x[i] != y[i])
            return (int)x[i] - (int)y[i];
    return 0;
}

void bare_serial(const char *s) { (void)s; }
static uint64_t g_time_us = 1000;
uint64_t bare_time_us(void) { g_time_us += 5000; return g_time_us; }

/* Settings disk mock (ATA LBA 0..2) */
static uint8_t g_sectors[4][512];
static bool g_corrupt_write_readback;

bool bare_ata_open(BareAta *ata, unsigned slot)
{
    if (slot != 1) return false;
    memset(ata, 0, sizeof(*ata));
    ata->sectors = BARE_SETTINGS_SECTORS;
    return true;
}

bool bare_ata_read(const BareAta *ata, uint32_t lba, uint8_t *data)
{
    (void)ata;
    if (lba >= 4) return false;
    memcpy(data, g_sectors[lba], 512);
    return true;
}

bool bare_ata_write(const BareAta *ata, uint32_t lba, const uint8_t *data)
{
    (void)ata;
    if (lba >= 4) return false;
    memcpy(g_sectors[lba], data, 512);
    if (g_corrupt_write_readback)
        g_sectors[lba][12] ^= 0xFFu;
    return true;
}

bool bare_ata_s3_save(const BareAta *ata, bool p, uint8_t d[32]) { (void)ata; (void)p; memset(d, 0, 32); return true; }
bool bare_ata_s3_restore(BareAta *ata, const uint8_t d[32]) { (void)ata; (void)d; return true; }
unsigned bare_ahci_settings_count(void) { return 0; }
unsigned bare_nvme_settings_count(void) { return 0; }
bool bare_ahci_settings_read(unsigned lba, uint8_t *d) { (void)lba; (void)d; return false; }
bool bare_ahci_settings_write(unsigned lba, const uint8_t *d) { (void)lba; (void)d; return false; }
bool bare_nvme_settings_read(unsigned lba, uint8_t *d) { (void)lba; (void)d; return false; }
bool bare_nvme_settings_write(unsigned lba, const uint8_t *d) { (void)lba; (void)d; return false; }

/* Config getters/setters */
static int g_vol = 8, g_mouse_spd = 100;
#define CFG_STUB(name, var) int config_get_##name(void) { return var; } void config_set_##name(int v) { var = v; }
static int g_b0;
CFG_STUB(volume, g_vol)
CFG_STUB(pcspeaker, g_b0)
CFG_STUB(adlib, g_b0)
CFG_STUB(soundblaster, g_b0)
CFG_STUB(mpu401, g_b0)
CFG_STUB(tandy, g_b0)
CFG_STUB(covox, g_b0)
CFG_STUB(dss, g_b0)
CFG_STUB(mix_pcspeaker, g_b0)
CFG_STUB(mix_adlib, g_b0)
CFG_STUB(mix_soundblaster, g_b0)
CFG_STUB(mix_midi, g_b0)
CFG_STUB(mix_tandy, g_b0)
CFG_STUB(mix_covox, g_b0)
CFG_STUB(mouse_speed, g_mouse_spd)
CFG_STUB(mouse_invert_y, g_b0)
static int mem, cpu, fpu, vga, voodoo, vmem, speed, mouse, joystick, headphones, picture;
CFG_STUB(mem_size_mb, mem)
CFG_STUB(cpu_gen, cpu)
CFG_STUB(fpu, fpu)
CFG_STUB(vga_mem_kb, vga)
CFG_STUB(voodoo2, voodoo)
CFG_STUB(voodoo2_mem, vmem)
CFG_STUB(mouse, mouse)
CFG_STUB(joystick, joystick)
CFG_STUB(picture, picture)
CFG_STUB(mix_headphones, headphones)
CFG_STUB(speed_mhz, speed)
void config_note_machine(int size, int profile) { mem = size; cpu = profile; }
void config_note_fpu(int enabled) { fpu = enabled; }
void config_note_vga_mem(int kb) { vga = kb; }
void config_note_voodoo2(int on, int mb) { voodoo = on; vmem = mb; }
const int *config_mem_options(int *n) { static const int sizes[] = {8, 64, 128}; *n=3; return sizes; }
const int *config_speed_options(int *n) { static const int speeds[] = {100, 0}; *n=2; return speeds; }
const int *config_vga_mem_options(int *n) { static const int sizes[] = {4096, 8192}; *n=2; return sizes; }
bool bare_local_config_read(unsigned slot, uint8_t *data)
{
    if (!slot || slot > 2) return false;
    memcpy(data, g_sectors[slot], 512);
    return true;
}
bool bare_local_config_write(unsigned slot, const uint8_t *data)
{
    if (!slot || slot > 2) return false;
    memcpy(g_sectors[slot], data, 512);
    return true;
}
void config_apply_all(void) {}
void config_clear_changes(void) {}

/* Audio stubs */
volatile int g_audio_pause;
void bare_audio_bind(PC *pc) { (void)pc; }
void bare_audio_set_analog_preference(BareHdaAnalogPreference p) { (void)p; }

/* PCI + RTL8168 MMIO mock */
static uint8_t g_rtl_mmio[256];
static uint16_t g_pci_cmd = 0x0001;
static unsigned g_pci_cmd_writes;

uint32_t bare_pci_read(BarePci pci, unsigned offset)
{
    (void)pci;
    if (offset == 0) return UINT32_C(0x816810ec);
    if (offset == 4) return g_pci_cmd;
    return 0;
}
void bare_pci_write(BarePci pci, unsigned offset, uint32_t v) { (void)pci; (void)offset; (void)v; }
void bare_pci_set_command(BarePci pci, uint16_t cmd) { (void)pci; g_pci_cmd = cmd; ++g_pci_cmd_writes; }
void bare_pci_enable_io_dma(BarePci pci) { (void)pci; g_pci_cmd |= 5u; }
void bare_pci_enable_dma(BarePci pci) { (void)pci; g_pci_cmd |= 6u; }
bool bare_pci_next(uint16_t cc, unsigned *cur, BarePci *out) { (void)cc; (void)cur; (void)out; return false; }
uintptr_t bare_pci_mmio(BarePci pci, unsigned bar, unsigned bytes, bool high)
{
    (void)pci; (void)bar; (void)bytes; (void)high;
    return (uintptr_t)g_rtl_mmio;
}

void ne2000_set_mac(NE2000State *card, const uint8_t mac[6]) { (void)card; (void)mac; }
void ne2000_set_host(const NE2000Host *host) { (void)host; }
void bare_ethernet_set_sleep_ops(BarePci pci, const BareEthernetSleepOps *ops) { (void)pci; (void)ops; }

/* Dummy firmware blobs referenced by rtl8168.c */
const uint8_t bare_rtl8168d_1[4] = {0}, bare_rtl8168d_1_end[1] = {0};
const uint8_t bare_rtl8168d_2[4] = {0}, bare_rtl8168d_2_end[1] = {0};
const uint8_t bare_rtl8168e_1[4] = {0}, bare_rtl8168e_1_end[1] = {0};
const uint8_t bare_rtl8168e_2[4] = {0}, bare_rtl8168e_2_end[1] = {0};
const uint8_t bare_rtl8168e_3[4] = {0}, bare_rtl8168e_3_end[1] = {0};
const uint8_t bare_rtl8168f_1[4] = {0}, bare_rtl8168f_1_end[1] = {0};
const uint8_t bare_rtl8168f_2[4] = {0}, bare_rtl8168f_2_end[1] = {0};
const uint8_t bare_rtl8168g_2[4] = {0}, bare_rtl8168g_2_end[1] = {0};
const uint8_t bare_rtl8168g_3[4] = {0}, bare_rtl8168g_3_end[1] = {0};
const uint8_t bare_rtl8168h_2[4] = {0}, bare_rtl8168h_2_end[1] = {0};

static void fail(unsigned code) { ExitProcess(code); }

static void test_settings(void)
{
    /* NULL & identity tests */
    if (bare_settings_identity(NULL)) fail(10);
    if (bare_settings_block_identity(NULL, 512)) fail(11);
    if (bare_settings_block_identity(NULL, 4096)) fail(12);

    memset(g_sectors, 0, sizeof(g_sectors));
    memcpy(g_sectors[0], "BARE86-SETTINGS1", 16);
    if (!bare_settings_identity(g_sectors[0])) fail(13);
    if (!bare_settings_block_identity(g_sectors[0], 512)) fail(14);
    if (bare_settings_block_identity(g_sectors[0], 4096)) fail(15);

    uint8_t id4k[512];
    memset(id4k, 0, sizeof(id4k));
    memcpy(id4k, "BARE86-SETTINGS4K1", 18);
    if (!bare_settings_block_identity(id4k, 4096)) fail(16);
    if (bare_settings_block_identity(id4k, 1024)) fail(17);

    /* Open settings disk + NULL-safe option queries */
    bare_settings_open(BARE_SETTINGS_DISK | BARE_HDA_AUDIO);
    if (!bare_settings_available()) fail(18);
    if (!bare_settings_wgpu_options(NULL)) fail(19);
    if (!bare_settings_audio_options(NULL)) fail(20);
    if (!bare_settings_hda_analog_options(NULL)) fail(21);

    /* Save slot 1 (gen=1), then save slot 2 (gen=2) */
    g_vol = 12;
    g_mouse_spd = 150;
    if (!bare_settings_save()) fail(22);
    g_vol = 5;
    g_mouse_spd = 200;
    if (!bare_settings_save()) fail(23);

    /* Corrupt newer slot 2 CRC -> bare_settings_load must fall back to slot 1 (vol=12, spd=150) */
    g_sectors[2][508] ^= 0xAAu;
    g_vol = 0;
    g_mouse_spd = 25;
    bare_settings_load();
    bare_settings_restore();
    if (g_vol != 12 || g_mouse_spd != 150) fail(24);

    /* Write readback mismatch must fail closed */
    g_corrupt_write_readback = true;
    if (bare_settings_save()) fail(25);
    g_corrupt_write_readback = false;
}

static void test_ac97_and_rtl8168(void)
{
    /* AC97 NULL safety + unattached S3 no-op */
    if (bare_ac97_start(NULL)) fail(30);
    bare_ac97_pump(NULL);
    bare_ac97_pump_staged(NULL, NULL);
    if (!bare_s3_ac97_suspend()) fail(31);
    if (!bare_s3_ac97_resume()) fail(32);

    /* RTL8168 NULL card must fail without touching PCI command */
    BarePci pci = {0};
    g_pci_cmd = 0x0001;
    g_pci_cmd_writes = 0;
    if (bare_rtl8168_attach(pci, NULL, true)) fail(40);
    if (g_pci_cmd_writes != 0) fail(41);

    /* RTL8168 failed initialize() (stuck CMD_RESET=0x10) must restore original PCI command! */
    memset(g_rtl_mmio, 0, sizeof(g_rtl_mmio));
    /* TX_CONFIG @ 0x40: XID = 0x380 (RTL8111B/8168B) -> 0x380 << 20 */
    uint32_t tx_cfg = 0x380u << 20;
    memcpy(g_rtl_mmio + 0x40, &tx_cfg, 4);
    /* CHIP_CMD @ 0x37 stays 0x10 (CMD_RESET stuck) so reset_mac() times out */
    g_rtl_mmio[0x37] = 0x10;
    uint8_t dummy_card[16] = {0};
    g_pci_cmd = 0x0001;
    if (bare_rtl8168_attach(pci, (NE2000State *)dummy_card, true)) fail(42);
    if (g_pci_cmd != 0x0001) fail(43);
}

void start(void)
{
    test_settings();
    test_ac97_and_rtl8168();
    ExitProcess(0);
}
