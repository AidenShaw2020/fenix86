/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_HOST_AUDIO_H
#define FENIX86_HOST_AUDIO_H
#include "pc.h"
#include "boot.h"
#include "settings.h"

enum { BARE_AUDIO_FRAMES = 512 };
typedef void (*BareAudioFill)(int16_t *dst, int frames);

void bare_audio_bind(PC *pc);
void bare_audio_render(int16_t *dst, int frames);
bool bare_audio_setup(PC *pc, const BareBoot *boot, BareHdaAnalogPreference preference);
bool bare_audio_start(PC *pc, bool high_mmio, uint32_t flags, BareHdaAnalogPreference preference);
void bare_audio_set_analog_preference(BareHdaAnalogPreference preference);
bool bare_audio_has_worker(void);
bool bare_audio_pump(uint64_t now);
typedef enum {
    BARE_AUDIO_NO_HANDOFF,
    BARE_AUDIO_HANDOFF,
    BARE_AUDIO_S3_HANDOFF,
} BareAudioPollResult;
BareAudioPollResult bare_audio_poll(PC *pc, uint64_t now);
void bare_audio_produce(uint64_t now);
void bare_audio_worker(void);
bool bare_ac97_start(PC *pc);
void bare_ac97_pump(BareAudioFill fill);
void bare_ac97_pump_staged(BareAudioFill fill, bool (*ready)(void));
extern volatile int g_audio_pause;
#endif
