/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_SETTINGS_H
#define FENIX86_SETTINGS_H

#include <stdbool.h>
#include <stdint.h>

/* Low byte is a Set 1 slot (bit 7 denotes E0). Bit 8 adds either Win key. */
enum { BIND_VOLUME_DOWN, BIND_VOLUME_UP, BIND_MUTE, BIND_PHONES_DOWN, BIND_PHONES_UP,
       BIND_SETTINGS, BIND_DISKS, BIND_DISPLAY, BIND_COUNT, BIND_WIN = 256 };
unsigned bare_binding(unsigned action);
const char *bare_binding_name(unsigned key);
const char *bare_binding_set(unsigned action, unsigned key);

#define BARE_SETTINGS_SECTORS 2048u

bool bare_settings_identity(const uint8_t *header);
bool bare_settings_block_identity(const uint8_t *header, unsigned block_bytes);
void bare_settings_open(uint32_t flags);
void bare_settings_load(void);
void bare_settings_profile(int memory, int cpu, int vga, bool voodoo, bool installed);
bool bare_settings_machine(void);
const int *bare_machine_ram_options(int *count);
const int *bare_machine_vga_options(int *count);
bool bare_machine_voodoo(void);
void bare_settings_restore(void);
const int *bare_settings_wgpu_options(int *count);
int bare_settings_wgpu_get(void);
void bare_settings_wgpu_set(int mib);
enum { BARE_AUDIO_AUTO, BARE_AUDIO_ANALOG, BARE_AUDIO_DIGITAL, BARE_AUDIO_OFF, BARE_AUDIO_BOTH };
void bare_settings_ssp_start(void);
void bare_audio_capabilities(bool analog, bool digital, bool simultaneous, bool hda_pins);
bool bare_audio_pins_available(void);
bool bare_audio_live(void);
bool bare_mirror_available(void);
int bare_mirror_get(void);
const char *bare_output_label(int mode);
enum { OUTPUT_PRIMARY, OUTPUT_MIRROR, OUTPUT_SECONDARY };
const int *bare_output_options(int *count);
void bare_mirror_set(int mode);
bool bare_mirror_failed(void);
int bare_mirror_live(void);
const int *bare_settings_audio_options(int *count);
int bare_settings_audio_get(void);
void bare_settings_audio_set(int route);
uint32_t bare_settings_audio_flags(void);
typedef enum {
    BARE_HDA_ANALOG_AUTO, BARE_HDA_ANALOG_LINE_OUT, BARE_HDA_ANALOG_SPEAKER, BARE_HDA_ANALOG_HEADPHONES, BARE_HDA_ANALOG_BOTH,
} BareHdaAnalogPreference;
void bare_settings_hda_outputs(unsigned mask);
const int *bare_settings_hda_analog_options(int *count);
int bare_settings_hda_analog_get(void);
void bare_settings_hda_analog_set(int preference);
void bare_settings_revert_boot_changes(void);
bool bare_settings_reserved(unsigned ata_slot);
bool bare_settings_available(void);
void bare_s3_pata_settings_suspend(void);
void bare_s3_pata_settings_resume(void);
bool bare_settings_save(void);
bool bare_settings_dirty(void);
int bare_3d_get(void);
void bare_3d_set(int enabled);
int bare_3d_memory(void);
int bare_restart_get(void);
void bare_restart_set(int value);
int bare_lid_get(void);
void bare_lid_set(int value);
bool bare_lid_available(void);
bool bare_cpu_speed_available(void);

#endif
