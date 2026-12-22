/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "settings.h"
#include "ata.h"
#include "media.h"
#include "cpu_profile.h"
#include "host_audio.h"
#include "config_save.h"
#include "payload.h"
#include "storage_pci.h"
#include <stddef.h>
#include <string.h>

static const uint8_t identity[512] = "BARE86-SETTINGS1";
static const char record_magic[] = "B86CFG01";

typedef struct {
    int (*get)(void);
    void (*set)(int);
    unsigned lower, upper;
} Setting;

#define SETTING(name, low, high) {config_get_##name, config_set_##name, low, high}
/* The order is part of the first on-disk record format. */
static const Setting fields[] = {
    SETTING(volume, 0, 16),
    SETTING(pcspeaker, 0, 1), SETTING(adlib, 0, 1),
    SETTING(soundblaster, 0, 1), SETTING(mpu401, 0, 1), SETTING(tandy, 0, 1),
    SETTING(covox, 0, 1), SETTING(dss, 0, 1),
    SETTING(mix_pcspeaker, 0, 16), SETTING(mix_adlib, 0, 16), SETTING(mix_soundblaster, 0, 16),
    SETTING(mix_midi, 0, 16), SETTING(mix_tandy, 0, 16), SETTING(mix_covox, 0, 16),
    SETTING(mouse_speed, 25, 400), SETTING(mouse_invert_y, 0, 1),
};
enum { FIELD_COUNT = sizeof(fields) / sizeof(fields[0]) };

typedef struct {
    char magic[8];
    uint32_t generation;
    uint16_t values[FIELD_COUNT];
    /* Zero preserves the payload default for records from older builds. */
    uint8_t wgpu_choice;
    uint8_t audio_route;
    uint8_t hda_analog_preference;
    uint8_t machine_version, cpu, fpu, ram_lo, ram_hi, vga_units, voodoo, voodoo_mib;
    uint8_t ui_version, mouse, joystick, headphones, picture, speed_lo, speed_hi, restart, lid;
    /* Keep the original seven slots and mirror byte at their on-disk offsets. */
    uint16_t bindings[BIND_DISPLAY];
    uint8_t binding_version;
    uint8_t mirror;
    uint16_t display_binding;
    uint8_t reserved[512 - 38 - 2 * FIELD_COUNT - 2 * BIND_COUNT];
    uint32_t crc;
} Record;

_Static_assert(sizeof(Record) == 512 && offsetof(Record, crc) == 508, "settings record layout");
static BareAta disk;
static unsigned reserved_slots;
static bool available;
static Record restored;
static bool restored_valid, pata_settings_saved;
static uint8_t pata_settings_digest[32];
static const int wgpu_options[] = {0, 1, 32, 64, 128};
static int wgpu_ceiling, wgpu_pending, wgpu_saved, wgpu_preferred;
static uint16_t bindings[BIND_COUNT], saved_bindings[BIND_COUNT];

unsigned bare_binding(unsigned action)
{
    return action < BIND_COUNT ? bindings[action] : 0;
}

const char *bare_binding_name(unsigned key)
{
    static const char *const names[256] = {
        [2]="1","2","3","4","5","6","7","8","9","0","-","=",
        [16]="Q","W","E","R","T","Y","U","I","O","P","[","]",
        [30]="A","S","D","F","G","H","J","K","L",";","'","~",
        [43]="\\","Z","X","C","V","B","N","M",",",".","/",
        [59]="F1","F2","F3","F4","F5","F6","F7","F8","F9","F10",
        [71]="Num 7","Num 8","Num 9","Num -","Num 4","Num 5","Num 6","Num +",
             "Num 1","Num 2","Num 3","Num 0","Num .",
        [87]="F11","F12", [0xa0]="Mute", [0xae]="Volume -", [0xb0]="Volume +",
        [0xc7]="Home","Up","Page up", [0xcb]="Left", [0xcd]="Right",
        [0xcf]="End","Down","Page down","Insert"
    };
    return key < 512 ? names[key & 255] : NULL;
}

const char *bare_binding_set(unsigned action, unsigned key)
{
    if (action >= BIND_COUNT || (key && !bare_binding_name(key))) return "Choose another key";
    if (key == (BIND_WIN | 87) || key == (BIND_WIN | 88)) return "Reserved by Fenix86";
    for (unsigned i = 0; key && i < BIND_COUNT; ++i)
        if (i != action && bindings[i] == key) return "Key already assigned";
    bindings[action] = key;
    return NULL;
}

static int auto_restart, lid_sleep;
int bare_restart_get(void) { return auto_restart; }
void bare_restart_set(int value) { auto_restart = !!value; }
int bare_lid_get(void) { return lid_sleep; }
void bare_lid_set(int value) { lid_sleep = !!value; }
int bare_3d_get(void) { return wgpu_pending != 0; }
int bare_3d_memory(void) { return wgpu_preferred; }
void bare_3d_set(int enabled) { wgpu_pending = enabled ? wgpu_preferred : 0; }


static uint32_t audio_allowed;
static int mirror_saved;
static bool pins_available, live_audio;
bool bare_audio_live(void) { return live_audio; }
static int audio_options[5] = { BARE_AUDIO_AUTO };
static int audio_count = 1, audio_pending, audio_saved;
static const int hda_analog_defaults[] = {
    BARE_HDA_ANALOG_AUTO, BARE_HDA_ANALOG_SPEAKER, BARE_HDA_ANALOG_HEADPHONES, BARE_HDA_ANALOG_LINE_OUT, BARE_HDA_ANALOG_BOTH,
};
static int hda_analog_pending, hda_analog_saved;
static int hda_analog_options[sizeof(hda_analog_defaults) / sizeof(int)];
static int hda_analog_count;

void bare_settings_hda_outputs(unsigned mask)
{
    hda_analog_count = 0;
    bool supported = false;
    for (unsigned i = 0; i < sizeof(hda_analog_defaults) / sizeof(int); ++i) {
        const int option = hda_analog_defaults[i];
        if (option && !(mask & (1u << option))) continue;
        hda_analog_options[hda_analog_count++] = option;
        if (option == hda_analog_pending) supported = true;
    }
    if (!supported) hda_analog_pending = BARE_HDA_ANALOG_AUTO;
}
bool bare_settings_dirty(void)
{
    return (bare_mirror_available() && bare_mirror_get() != mirror_saved) ||
           memcmp(bindings, saved_bindings, sizeof(bindings)) || wgpu_pending != wgpu_saved || audio_pending != audio_saved ||
           hda_analog_pending != hda_analog_saved;
}
enum { WGPU_SAVED_OFF = 255 };
static enum { SETTINGS_ATA, SETTINGS_AHCI, SETTINGS_NVME, SETTINGS_LOCAL } transport;

static uint32_t checksum(const Record *record)
{
    const uint8_t *bytes = (const uint8_t *)record;
    uint32_t crc = UINT32_MAX;
    for (unsigned i = 0; i < offsetof(Record, crc); ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

static bool valid(const Record *record)
{
    if (memcmp(record->magic, record_magic, sizeof(record->magic)) || record->crc != checksum(record))
        return false;
    for (unsigned i = 0; i < FIELD_COUNT; ++i)
        if (record->values[i] < fields[i].lower || record->values[i] > fields[i].upper)
            return false;
    return true;
}

bool bare_settings_identity(const uint8_t *header)
{
    return header && !memcmp(header, identity, sizeof(identity));
}

bool bare_settings_block_identity(const uint8_t *header, unsigned block_bytes)
{
    static const uint8_t identity_4k[512] = "BARE86-SETTINGS4K1";
    if (!header)
        return false;
    if (block_bytes == 4096)
        return !memcmp(header, identity_4k, sizeof(identity_4k));
    return block_bytes == 512 && bare_settings_identity(header);
}

static bool is_settings_disk(const BareAta *ata)
{
    uint8_t header[512];
    return ata->sectors == BARE_SETTINGS_SECTORS && bare_ata_read(ata, 0, header) &&
           bare_settings_identity(header);
}

static bool read_sector(unsigned lba, uint8_t *data)
{
    if (transport == SETTINGS_LOCAL)
        return bare_local_config_read(lba, data);
    if (transport == SETTINGS_NVME)
        return bare_nvme_settings_read(lba, data);
    if (transport == SETTINGS_AHCI)
        return bare_ahci_settings_read(lba, data);
    return bare_ata_read(&disk, lba, data);
}

static bool write_sector(unsigned lba, const uint8_t *data)
{
    if (transport == SETTINGS_LOCAL)
        return bare_local_config_write(lba, data);
    if (transport == SETTINGS_NVME)
        return bare_nvme_settings_write(lba, data);
    if (transport == SETTINGS_AHCI)
        return bare_ahci_settings_write(lba, data);
    return bare_ata_write(&disk, lba, data);
}

void bare_settings_open(uint32_t flags)
{
    wgpu_ceiling = (int)bare_wgpu_workspace_mib(flags);
    wgpu_preferred = wgpu_pending = wgpu_saved = wgpu_ceiling;
    audio_allowed = flags & BARE_AUDIO_FLAGS;
    mirror_saved = 0;
    live_audio = false;
    pins_available = (audio_allowed & BARE_HDA_AUDIO) != 0;
    audio_count = 1;
    audio_pending = audio_saved = BARE_AUDIO_AUTO;
    hda_analog_pending = hda_analog_saved = BARE_HDA_ANALOG_AUTO;
    bare_settings_hda_outputs(~0u); /* Parse saved values before codec discovery. */
    if (audio_allowed & BARE_HDA_AUDIO)
        audio_options[audio_count++] = BARE_AUDIO_ANALOG;
    if (audio_allowed & BARE_DISPLAY_AUDIO)
        audio_options[audio_count++] = BARE_AUDIO_DIGITAL;
    if (audio_allowed)
        audio_options[audio_count++] = BARE_AUDIO_OFF;
    if (!(flags & BARE_SETTINGS_DISK))
        return;
    unsigned count = 0;
    for (unsigned slot = 1; slot <= 2; ++slot) {
        BareAta candidate;
        if (slot == 2 && (flags & BARE_EXTERNAL_ATAPI))
            continue;
        if (bare_ata_open(&candidate, slot) && is_settings_disk(&candidate)) {
            reserved_slots |= 1u << slot;
            disk = candidate;
            ++count;
        }
    }
    unsigned sata = bare_ahci_settings_count();
    unsigned nvme = bare_nvme_settings_count();
    available = count + sata + nvme == 1;
    if (available && nvme) {
        transport = SETTINGS_NVME;
        bare_serial("Fenix86: NVMe settings disk selected\n");
    } else if (available && sata) {
        transport = SETTINGS_AHCI;
        bare_serial("Fenix86: SATA settings disk selected\n");
    }
    bare_serial(available ? "Fenix86: settings disk ready\n" :
                            "Fenix86: settings disk missing or ambiguous\n");
}

bool bare_settings_reserved(unsigned slot) { return (reserved_slots & (1u << slot)) != 0; }
bool bare_settings_available(void) { return available; }

void bare_s3_pata_settings_suspend(void)
{
    pata_settings_saved = false;
    if (!available || transport != SETTINGS_ATA)
        return;
    pata_settings_saved = bare_ata_s3_save(&disk, true, pata_settings_digest) && is_settings_disk(&disk);
    if (!pata_settings_saved) {
        available = false;
        bare_serial("Fenix86: S3 PATA settings unavailable\n");
    }
}

void bare_s3_pata_settings_resume(void)
{
    if (!pata_settings_saved)
        return;
    pata_settings_saved = false;
    available = bare_ata_s3_restore(&disk, pata_settings_digest) && is_settings_disk(&disk);
    bare_serial(available ? "Fenix86: S3 PATA settings restored\n" :
                            "Fenix86: S3 PATA settings unavailable\n");
}

static int newest(const Record records[2], bool read_a, bool read_b)
{
    bool a = read_a && valid(&records[0]), b = read_b && valid(&records[1]);
    if (a && b)
        return (int32_t)(records[1].generation - records[0].generation) > 0 ? 1 : 0;
    return a ? 0 : (b ? 1 : -1);
}

const int *bare_settings_wgpu_options(int *count)
{
    int n = 0;
    while (n < (int)(sizeof(wgpu_options) / sizeof(wgpu_options[0])) &&
           wgpu_options[n] <= wgpu_ceiling)
        ++n;
    if (count)
        *count = n;
    return wgpu_options;
}

int bare_settings_wgpu_get(void) { return wgpu_pending; }

void bare_settings_wgpu_set(int mib)
{
    int count;
    const int *options = bare_settings_wgpu_options(&count);
    for (int i = 0; i < count; ++i)
        if (mib == options[i]) {
            if (mib) wgpu_preferred = mib;
            wgpu_pending = mib;
            return;
        }
}

bool bare_audio_pins_available(void) { return pins_available; }

/* Called after probing, before opening the OSD. A saved preference for a
 * disconnected sink survives unrelated saves. */
/* Called once after detecting the board codec, before starting audio.
 * A stored headphone level (including mute or maximum) always wins. */
void bare_settings_ssp_start(void)
{
    if (restored_valid && bare_settings_machine() && restored.ui_version == 1 &&
        restored.headphones <= 16)
        return;
    bool changed = config_has_changes();
    config_set_mix_headphones(12);
    if (!changed) config_clear_changes();
}

void bare_audio_capabilities(bool analog, bool digital, bool simultaneous, bool hda_pins)
{
    if (!bare_settings_machine()) return;
    analog = analog && (audio_allowed & BARE_HDA_AUDIO);
    digital = digital && (audio_allowed & BARE_DISPLAY_AUDIO);
    live_audio = simultaneous && digital && analog;
    pins_available = analog && hda_pins;
    audio_count = 1;
    if (analog) audio_options[audio_count++] = BARE_AUDIO_ANALOG;
    if (digital) audio_options[audio_count++] = BARE_AUDIO_DIGITAL;
    if (analog && digital && simultaneous) audio_options[audio_count++] = BARE_AUDIO_BOTH;
    if (audio_allowed) audio_options[audio_count++] = BARE_AUDIO_OFF;
    for (int i = 0; i < audio_count; ++i)
        if (audio_pending == audio_options[i]) return;
    audio_saved = audio_pending = BARE_AUDIO_AUTO;
}

const int *bare_settings_audio_options(int *count)
{
    if (count)
        *count = audio_count;
    return audio_options;
}

int bare_settings_audio_get(void) { return audio_pending; }

void bare_settings_audio_set(int route)
{
    for (int i = 0; i < audio_count; ++i)
        if (route == audio_options[i]) {
            audio_pending = route;
            return;
        }
}

uint32_t bare_settings_audio_flags(void)
{
    switch (audio_pending) {
    case BARE_AUDIO_ANALOG: return audio_allowed & BARE_HDA_AUDIO;
    case BARE_AUDIO_DIGITAL: return audio_allowed & BARE_DISPLAY_AUDIO;
    case BARE_AUDIO_OFF: return 0;
    default: return audio_allowed;
    }
}

const int *bare_settings_hda_analog_options(int *count)
{
    if (count)
        *count = audio_allowed & BARE_HDA_AUDIO ? hda_analog_count : 1;
    return hda_analog_options;
}

int bare_settings_hda_analog_get(void) { return hda_analog_pending; }

void bare_settings_hda_analog_set(int preference)
{
    int count;
    const int *options = bare_settings_hda_analog_options(&count);
    for (int i = 0; i < count; ++i)
        if (preference == options[i]) {
            hda_analog_pending = preference;
            bare_audio_set_analog_preference((BareHdaAnalogPreference)preference);
            return;
        }
}

static int ram_limit, vga_limit;
static bool voodoo_present, session_machine;
static Record saved_machine;

bool bare_settings_machine(void) { return transport == SETTINGS_LOCAL || session_machine; }
bool bare_machine_voodoo(void) { return voodoo_present; }

void bare_settings_profile(int memory, int cpu, int vga, bool voodoo, bool installed)
{
    /* Expose the same pages for an inline DOS image, without selecting
     * an on-disk settings area or claiming that changes survive a reboot. */
    session_machine = !installed;
    if (installed) {
        transport = SETTINGS_LOCAL;
        available = true;
    }
    ram_limit = memory;
    vga_limit = vga;
    voodoo_present = voodoo;
    config_note_machine(memory, cpu);
    config_note_vga_mem(vga);
    config_note_fpu(1);
    config_note_voodoo2(voodoo, 12);
    bare_serial(installed ? "Fenix86: installed settings area selected\n" :
                            "Fenix86: inline machine settings for this session\n");
}

const int *bare_machine_ram_options(int *count)
{
    const int *opt = config_mem_options(count);
    while (*count && opt[*count-1] > ram_limit) --*count;
    while (*count && *opt < 8) { ++opt; --*count; }
    return opt;
}

const int *bare_machine_vga_options(int *count)
{
    const int *opt = config_vga_mem_options(count);
    while (*count && opt[*count-1] > vga_limit) --*count;
    return opt;
}

static void capture_machine(Record *r)
{
    r->machine_version = 1;
    r->cpu = config_get_cpu_gen();
    r->fpu = config_get_fpu();
    r->ram_lo = config_get_mem_size_mb() & 255;
    r->ram_hi = config_get_mem_size_mb() >> 8;
    r->vga_units = config_get_vga_mem_kb() / 256;
    r->voodoo = config_get_voodoo2();
    r->voodoo_mib = config_get_voodoo2_mem();
}

static void apply_machine(const Record *r)
{
    if (r->machine_version != 1 || !pc_cpu_profile_valid(r->cpu))
        return;
    int memory = r->ram_lo + 256 * r->ram_hi, vga = r->vga_units * 256;
    if (memory < 8 || memory > ram_limit || (memory & (memory-1)) ||
        vga < 256 || vga > vga_limit || (vga & (vga-1)))
        return;
    config_note_machine(memory, r->cpu);
    int n;
    const int *options = bare_machine_ram_options(&n);
    if (n && memory > options[n-1])
        config_note_machine(options[n-1], r->cpu);
    config_note_fpu(r->cpu >= PC_CPU_PENTIUM || r->fpu);
    config_note_vga_mem(vga);
    config_note_voodoo2(voodoo_present && r->voodoo, r->voodoo_mib == 8 ? 8 : 12);
}

void bare_settings_revert_boot_changes(void)
{
    if (!session_machine || available)
        memcpy(bindings, saved_bindings, sizeof(bindings));
    wgpu_pending = wgpu_saved;
    if (wgpu_saved) wgpu_preferred = wgpu_saved;
    if (!live_audio) audio_pending = audio_saved;
    if (bare_settings_machine())
        apply_machine(&saved_machine);
}

void bare_settings_load(void)
{
    memset(bindings, 0, sizeof(bindings));
    memset(saved_bindings, 0, sizeof(saved_bindings));
    if (bare_settings_machine())
        capture_machine(&saved_machine);
    if (!available)
        return;
    Record records[2];
    bool a = read_sector(1, (uint8_t *)&records[0]);
    bool b = read_sector(2, (uint8_t *)&records[1]);
    int current = newest(records, a, b);
    if (current < 0)
        return;
    restored = records[current];
    restored_valid = true;
    if (bare_settings_machine()) {
        if (restored.binding_version == 1) {
            for (unsigned i = 0; i < BIND_DISPLAY; ++i)
                bare_binding_set(i, restored.bindings[i]);
            bare_binding_set(BIND_DISPLAY, restored.display_binding);
            memcpy(saved_bindings, bindings, sizeof(bindings));
        }
        apply_machine(&restored);
        capture_machine(&saved_machine);
    }
    if (restored.wgpu_choice)
        bare_settings_wgpu_set(restored.wgpu_choice == WGPU_SAVED_OFF ? 0 : restored.wgpu_choice);
    wgpu_saved = wgpu_pending;
    if (bare_settings_machine() && audio_allowed == BARE_AUDIO_FLAGS && restored.audio_route == BARE_AUDIO_BOTH)
        audio_pending = BARE_AUDIO_BOTH;
    else
        bare_settings_audio_set(restored.audio_route);
    audio_saved = audio_pending;
    bare_settings_hda_analog_set(restored.hda_analog_preference);
    hda_analog_saved = hda_analog_pending;
}

void bare_settings_restore(void)
{
    if (!restored_valid)
        return;
    if (bare_settings_machine() && bare_mirror_available() && restored.mirror <= OUTPUT_SECONDARY) {
        bare_mirror_set(restored.mirror);
        mirror_saved = bare_mirror_get();
    }
    for (unsigned i = 0; i < FIELD_COUNT; ++i)
        fields[i].set(restored.values[i]);
    if (bare_settings_machine() && restored.ui_version == 1) {
        config_set_mouse(!!restored.mouse);
        config_set_joystick(!!restored.joystick);
        if (restored.headphones <= 16) config_set_mix_headphones(restored.headphones);
        if (restored.picture <= PICTURE_SHARP_2X) config_set_picture(restored.picture);
        int n, speed = restored.speed_lo + 256 * restored.speed_hi;
        const int *values = config_speed_options(&n);
        for (int i = 0; i < n; ++i)
            if (values[i] == speed) config_set_speed_mhz(speed);
        bare_restart_set(restored.restart);
        bare_lid_set(restored.lid);
    }
    config_apply_all();
    config_clear_changes();
    bare_serial("Fenix86: saved settings restored\n");
}

bool bare_settings_save(void)
{
    uint8_t header[512];
    if (!available)
        return false;
    /* PCI storage backends check their native block identity before writing. */
    if (transport == SETTINGS_ATA && (!read_sector(0, header) || !bare_settings_identity(header)))
        return false;
    Record records[2];
    if (!read_sector(1, (uint8_t *)&records[0]) ||
        !read_sector(2, (uint8_t *)&records[1]))
        return false;
    int current = newest(records, true, true);
    unsigned lba = current == 0 ? 2 : 1;
    Record next = {.generation = current < 0 ? 1 : records[current].generation + 1};
    memcpy(next.magic, record_magic, sizeof(next.magic));
    for (unsigned i = 0; i < FIELD_COUNT; ++i)
        next.values[i] = (uint16_t)fields[i].get();
    /* A payload that has no workspace must leave any saved GPU choice intact. */
    next.wgpu_choice = current < 0 ? 0 : records[current].wgpu_choice;
    if (wgpu_ceiling && wgpu_pending != wgpu_saved)
        next.wgpu_choice = (uint8_t)(wgpu_pending ? wgpu_pending : WGPU_SAVED_OFF);
    next.mirror = bare_mirror_available() ? bare_mirror_get() : (current < 0 ? 0 : records[current].mirror);
    next.audio_route = current < 0 ? 0 : records[current].audio_route;
    if (audio_allowed && audio_pending != audio_saved)
        next.audio_route = (uint8_t)audio_pending;
    next.hda_analog_preference = current < 0 ? 0 : records[current].hda_analog_preference;
    if ((audio_allowed & BARE_HDA_AUDIO) && hda_analog_pending != hda_analog_saved)
        next.hda_analog_preference = (uint8_t)hda_analog_pending;
    if (bare_settings_machine()) {
        capture_machine(&next);
        next.ui_version = 1;
        next.mouse = config_get_mouse();
        next.joystick = config_get_joystick();
        next.headphones = config_get_mix_headphones();
        next.picture = config_get_picture();
        next.speed_lo = config_get_speed_mhz() & 255;
        next.speed_hi = config_get_speed_mhz() >> 8;
        next.restart = auto_restart;
        next.lid = lid_sleep;
        next.binding_version = 1;
        memcpy(next.bindings, bindings, sizeof(next.bindings));
        next.display_binding = bindings[BIND_DISPLAY];
    }
    next.crc = checksum(&next);
    if (!write_sector(lba, (const uint8_t *)&next) ||
        !read_sector(lba, (uint8_t *)&records[0]) ||
        memcmp(&next, &records[0], sizeof(next)))
        return false;
    if (bare_settings_machine())
        saved_machine = next;
    mirror_saved = bare_mirror_get();
    memcpy(saved_bindings, bindings, sizeof(bindings));
    wgpu_saved = wgpu_pending;
    audio_saved = audio_pending;
    hda_analog_saved = hda_analog_pending;
    config_clear_changes();
    bare_serial("Fenix86: settings saved and verified\n");
    return true;
}
