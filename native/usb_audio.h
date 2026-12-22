/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_USB_AUDIO_H
#define FENIX86_USB_AUDIO_H

#include <stdbool.h>
#include <stdint.h>

enum {
    BARE_UAC1_RATE = 48000,
    BARE_UAC1_FRAMES = BARE_UAC1_RATE / 1000,
    BARE_UAC1_FRAME_BYTES = 2 * sizeof(int16_t),
    BARE_UAC1_BYTES = BARE_UAC1_FRAMES * BARE_UAC1_FRAME_BYTES,
    BARE_UAC1_FEEDBACK_BYTES = 3,
    BARE_UAC1_FEEDBACK_ONE = 1 << 14,
    BARE_UAC1_MAX_FRAMES = BARE_UAC1_FRAMES + 2,
    BARE_UAC2_CAPTURE_BYTES = 1024
};

typedef struct {
    uint16_t max_packet;
    uint8_t interface, alternate, endpoint;
    bool set_rate;
    uint8_t feedback_endpoint, feedback_refresh;
} BareUac1Playback;

enum { BARE_USB_AUDIO_FULL = 1, BARE_USB_AUDIO_HIGH = 3, BARE_USB_AUDIO_SUPER = 4 };

typedef struct {
    uint16_t max_packet, max_payload, clock_index, clock_offset, clock_length;
    uint16_t feedback_packet, feedback_payload;
    uint8_t interface, alternate, endpoint, interval;
    uint8_t feedback_endpoint, feedback_interval, sample_bytes;
    uint8_t frames, max_burst, mult;
    uint8_t feedback_interface, feedback_alternate, feedback_frame_bytes, feedback_burst, feedback_mult;
} BareUac2Playback;

enum { BARE_UAC2_SOURCE, BARE_UAC2_SELECTOR, BARE_UAC2_MULTIPLIER };

typedef struct {
    const uint8_t *inputs;
    uint8_t pin_count, controls, kind;
} BareUac2Clock;

bool bare_uac1_playback(const uint8_t *config, unsigned total, BareUac1Playback *playback);
uint32_t bare_uac1_feedback_rate(const uint8_t *feedback, unsigned max_packet);
unsigned bare_uac1_packet_frames(uint32_t rate, unsigned *phase);
bool bare_uac2_playback(const uint8_t *config, unsigned total, unsigned speed,
                        BareUac2Playback *playback);
bool bare_uac2_clock_entity(const uint8_t *descriptors, unsigned length, unsigned id,
                            BareUac2Clock *clock);
bool bare_uac2_supports_rate(const uint8_t *ranges, unsigned length, uint32_t rate);
uint32_t bare_usb_audio_feedback_rate(const uint8_t *feedback, unsigned bytes, unsigned interval,
                                      unsigned nominal_frames, unsigned capacity);
void bare_usb_audio_expand(int16_t *pcm, unsigned frames, unsigned sample_bytes);

#endif
