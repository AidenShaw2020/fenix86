/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "usb_audio.h"

static unsigned frequency(const uint8_t *d)
{
    return d[0] | (unsigned)d[1] << 8 | (unsigned)d[2] << 16;
}

static bool playback_rate(const uint8_t *d, unsigned length, bool *fixed)
{
    if (length < 8 || d[3] != 1 || d[4] != 2 || d[5] != 2 || d[6] != 16)
        return false;
    const unsigned count = d[7];
    if (!count) {
        if (length != 14)
            return false;
        const unsigned lower = frequency(d + 8), upper = frequency(d + 11);
        *fixed = lower == upper;
        return lower <= BARE_UAC1_RATE && upper >= BARE_UAC1_RATE;
    }
    if (length != 8 + 3 * count)
        return false;
    *fixed = count == 1;
    for (unsigned i = 0; i < count; ++i) {
        if (frequency(d + 8 + 3 * i) == BARE_UAC1_RATE)
            return true;
    }
    return false;
}

static bool select_stream(BareUac1Playback *out, BareUac1Playback candidate,
                          bool pcm, bool rate, bool fixed, uint8_t attributes,
                          unsigned endpoints, bool asynchronous, uint8_t sync_address)
{
    const bool max_only = (attributes & 0x80) != 0;
    const bool rate_control = (attributes & 1) != 0;
    if (!pcm || !rate || !candidate.endpoint || (max_only && candidate.max_packet != BARE_UAC1_BYTES) ||
        (!fixed && !rate_control))
        return false;
    if (asynchronous) {
        if (endpoints != 2 || !candidate.feedback_endpoint ||
            sync_address != candidate.feedback_endpoint || max_only ||
            candidate.max_packet < BARE_UAC1_BYTES + BARE_UAC1_FRAME_BYTES)
            return false;
    } else if (endpoints != 1 || sync_address || candidate.feedback_endpoint) {
        return false;
    }
    candidate.set_rate = !fixed;
    *out = candidate;
    return true;
}

bool bare_uac1_playback(const uint8_t *config, unsigned total, BareUac1Playback *playback)
{
    if (!config || !playback || total < 9 || config[0] != 9 || config[1] != 2)
        return false;
    BareUac1Playback candidate = {0};
    bool streaming = false, pcm = false, rate = false, fixed = false;
    bool asynchronous = false;
    unsigned endpoints = 0;
    uint8_t sync_address = 0;
    uint8_t attributes = 0;
    for (unsigned offset = 9; offset < total;) {
        const uint8_t *d = config + offset;
        const unsigned length = d[0];
        if (length < 2 || length > total - offset)
            return false;
        if (d[1] == 4) {
            if (select_stream(playback, candidate, streaming && pcm, rate, fixed, attributes,
                              endpoints, asynchronous, sync_address))
                return true;
            streaming = length >= 9 && d[3] && (d[4] == 1 || d[4] == 2) &&
                        d[5] == 1 && d[6] == 2 && d[7] == 0;
            pcm = rate = fixed = asynchronous = false;
            endpoints = sync_address = 0;
            attributes = 0;
            candidate = (BareUac1Playback){0};
            if (streaming) {
                endpoints = d[4];
                candidate.interface = d[2];
                candidate.alternate = d[3];
            }
        } else if (streaming && d[1] == 0x24 && length >= 3) {
            if (d[2] == 1)
                pcm = length >= 7 && d[5] == 1 && d[6] == 0;
            if (d[2] == 2)
                rate = playback_rate(d, length, &fixed);
        } else if (streaming && d[1] == 5) {
            const unsigned packet = length >= 6 ? d[4] | (unsigned)d[5] << 8 : 0;
            if (length < 9 || !(d[2] & 15) || (d[2] & 0x70) || d[6] != 1) {
                streaming = false;
            } else if (d[2] & 0x80) {
                if (candidate.feedback_endpoint || (d[3] != 0x01 && d[3] != 0x11) ||
                    packet != BARE_UAC1_FEEDBACK_BYTES || !d[7] || d[7] > 9 || d[8]) {
                    streaming = false;
                } else {
                    candidate.feedback_endpoint = d[2];
                    candidate.feedback_refresh = d[7];
                }
            } else if (candidate.endpoint || (d[3] != 0x05 && d[3] != 0x09 && d[3] != 0x0d) ||
                       packet < BARE_UAC1_BYTES || packet > 1023) {
                streaming = false;
            } else {
                asynchronous = d[3] == 0x05;
                sync_address = d[8];
                candidate.endpoint = d[2];
                candidate.max_packet = (uint16_t)packet;
            }
        } else if (streaming && d[1] == 0x25) {
            if (!candidate.endpoint || length < 7 || d[2] != 1)
                streaming = pcm = rate = false;
            else
                attributes = d[3];
        }
        offset += length;
    }
    return select_stream(playback, candidate, streaming && pcm, rate, fixed, attributes,
                         endpoints, asynchronous, sync_address);
}

uint32_t bare_uac1_feedback_rate(const uint8_t *feedback, unsigned max_packet)
{
    return bare_usb_audio_feedback_rate(feedback, BARE_UAC1_FEEDBACK_BYTES, 3,
                                        BARE_UAC1_FRAMES, max_packet / BARE_UAC1_FRAME_BYTES);
}

static uint32_t le32(const uint8_t *d)
{
    return frequency(d) | (uint32_t)d[3] << 24;
}

uint32_t bare_usb_audio_feedback_rate(const uint8_t *feedback, unsigned bytes, unsigned interval,
                                      unsigned nominal_frames, unsigned capacity)
{
    if (!feedback || (bytes != 3u && bytes != 4u) || !nominal_frames || nominal_frames > 0x3FFFFu)
        return 0;
    uint32_t rate = frequency(feedback);
    if (bytes == 4u) {
        /* High-speed and SuperSpeed Q16.16 report samples per microframe. Work in Q10.14
           samples per playback service interval. */
        if (interval > 12u)
            return 0;
        const uint32_t microframe_rate = le32(feedback);
        if (microframe_rate > (8u << 16))
            return 0;
        const uint64_t scaled = ((uint64_t)microframe_rate << interval) >> 2;
        if (scaled > UINT32_MAX)
            return 0;
        rate = (uint32_t)scaled;
    }
    const unsigned maximum = capacity < nominal_frames + 2 ? capacity : nominal_frames + 2;
    const unsigned tolerance = nominal_frames * BARE_UAC1_FEEDBACK_ONE / 24;
    const unsigned nominal = nominal_frames * BARE_UAC1_FEEDBACK_ONE;
    return rate >= nominal - tolerance && rate <= nominal + tolerance &&
           rate <= maximum * BARE_UAC1_FEEDBACK_ONE ? rate : 0;
}

void bare_usb_audio_expand(int16_t *pcm, unsigned frames, unsigned sample_bytes)
{
    if (!pcm || !frames || sample_bytes < 2u || sample_bytes > 4u || sample_bytes == sizeof(*pcm))
        return;
    uint8_t *bytes = (uint8_t *)pcm;
    for (unsigned index = frames * 2; index; --index) {
        const uint16_t sample = (uint16_t)pcm[index - 1];
        uint8_t *output = bytes + (index - 1) * sample_bytes;
        output[0] = 0;
        if (sample_bytes == 4)
            output[1] = 0;
        output[sample_bytes - 2] = (uint8_t)sample;
        output[sample_bytes - 1] = sample >> 8;
    }
}

bool bare_uac2_supports_rate(const uint8_t *ranges, unsigned length, uint32_t rate)
{
    if (!ranges || length < 2)
        return false;
    const unsigned count = ranges[0] | (unsigned)ranges[1] << 8;
    if (length != 2 + count * 12)
        return false;
    for (unsigned i = 2; i < length; i += 12) {
        const uint32_t lower = le32(ranges + i), upper = le32(ranges + i + 4), step = le32(ranges + i + 8);
        if (lower <= rate && rate <= upper && (!step || (rate - lower) % step == 0))
            return true;
    }
    return false;
}

static unsigned descriptor_length(const uint8_t *descriptor, unsigned remaining)
{
    return remaining >= 2 && descriptor[0] >= 2 && descriptor[0] <= remaining ? descriptor[0] : 0;
}

bool bare_uac2_clock_entity(const uint8_t *descriptors, unsigned total, unsigned id,
                            BareUac2Clock *clock)
{
    if (!descriptors || !clock || !id)
        return false;
    for (unsigned offset = 0; offset < total;) {
        const uint8_t *d = descriptors + offset;
        const unsigned length = descriptor_length(d, total - offset);
        if (!length)
            return false;
        if (d[1] == 0x24 && length >= 4 && d[2] != 1 && d[3] == id) {
            if (d[2] == 0x0a && length == 8 && (d[5] & 1)) {
                *clock = (BareUac2Clock){.controls = d[5], .kind = BARE_UAC2_SOURCE};
                return true;
            }
            if (d[2] == 0x0b && length >= 8 && d[4] && length == 7u + d[4]) {
                const unsigned controls = d[5 + d[4]] & 3;
                if ((controls & 1) || (d[4] == 1 && !controls)) {
                    *clock = (BareUac2Clock){.inputs = d + 5, .pin_count = d[4], .controls = controls,
                                             .kind = BARE_UAC2_SELECTOR};
                    return true;
                }
            }
            /* Both multiplier controls must be readable to resolve the rate. */
            if (d[2] == 0x0c && length == 7 && d[4] && (d[5] & 15) == 5) {
                *clock = (BareUac2Clock){.inputs = d + 4, .pin_count = 1,
                                         .kind = BARE_UAC2_MULTIPLIER};
                return true;
            }
            return false;
        }
        offset += length;
    }
    return false;
}

/* A UAC2 function's first interface is AudioControl. Keep the descriptor
   span and the entity linked to the USB streaming Input Terminal. */
static bool uac2_clock(const uint8_t *config, unsigned total, unsigned control,
                        unsigned terminal, BareUac2Playback *playback)
{
    uint8_t seen[32] = {0};
    const uint8_t *input = 0;
    unsigned start = 0, offset = 9;
    for (; offset < total;) {
        const uint8_t *d = config + offset;
        const unsigned length = descriptor_length(d, total - offset);
        if (!length)
            return false;
        if (d[1] == 4 || d[1] == 11) {
            if (start)
                break;
            if (d[1] == 4 && length >= 9 && d[2] == control && !d[3] && d[5] == 1 && d[6] == 1 && d[7] == 0x20)
                start = offset + length;
        } else if (start && d[1] == 0x24 && length >= 4 && d[2] != 1) {
            const unsigned id = d[3], mask = 1u << (id & 7);
            if (!id || (seen[id >> 3] & mask))
                return false;
            seen[id >> 3] |= mask;
            if (id == terminal)
                input = d;
        }
        offset += length;
    }
    if (!input || input[0] != 17 || input[2] != 2 || input[4] != 1 || input[5] != 1 || input[8] != 2)
        return false;
    BareUac2Clock clock;
    if (!bare_uac2_clock_entity(config + start, offset - start, input[7], &clock))
        return false;
    playback->clock_index = (unsigned)input[7] << 8 | control;
    playback->clock_offset = start;
    playback->clock_length = offset - start;
    return true;
}

typedef struct {
    unsigned packet, payload, burst, mult, extra;
} Uac2Endpoint;

static bool uac2_endpoint(const uint8_t *d, unsigned length, unsigned remaining,
                          unsigned speed, Uac2Endpoint *endpoint)
{
    if (length < 7 || !(d[2] & 15) || (d[2] & 0x70) || !d[6])
        return false;
    Uac2Endpoint result = {.packet = d[4] | (unsigned)d[5] << 8};
    if (!result.packet || result.packet > (speed == BARE_USB_AUDIO_FULL ? 1023u : 1024u))
        return false;
    result.payload = result.packet;
    if (speed == BARE_USB_AUDIO_SUPER) {
        const uint8_t *companion = d + length;
        if (remaining - length < 6 || companion[0] != 6 || companion[1] != 0x30)
            return false;
        result.burst = companion[2];
        result.mult = companion[3]; /* Reject SSP and reserved bits. */
        result.payload = companion[4] | (unsigned)companion[5] << 8;
        if (result.burst > 15 || result.mult > 2 || (result.burst ? result.packet != 1024 : result.mult != 0) ||
            !result.payload || result.payload > result.packet * (result.burst + 1) * (result.mult + 1))
            return false;
        result.extra = 6;
    }
    *endpoint = result;
    return true;
}

static bool uac2_capture_clock(const uint8_t *config, const BareUac2Playback *playback, unsigned terminal)
{
    const unsigned end = playback->clock_offset + playback->clock_length;
    for (unsigned offset = playback->clock_offset; offset < end; offset += config[offset]) {
        const uint8_t *d = config + offset;
        if (d[0] == 12 && d[1] == 0x24 && d[2] == 3 && d[3] == terminal)
            return d[4] == 1 && d[5] == 1 && d[8] == (playback->clock_index >> 8);
    }
    return false;
}

static bool uac2_capture(const uint8_t *config, unsigned total, unsigned offset,
                         unsigned speed, BareUac2Playback *playback)
{
    const bool full = speed == BARE_USB_AUDIO_FULL;
    const uint8_t *interface = config + offset;
    unsigned terminal = 0, channels = 0, sample = 0, address = 0, interval = 0;
    Uac2Endpoint input = {0};
    for (offset += interface[0]; offset < total;) {
        const uint8_t *d = config + offset;
        const unsigned length = descriptor_length(d, total - offset);
        if (!length)
            return false;
        if (d[1] == 4 || d[1] == 11)
            break;
        if (d[1] == 0x24 && length >= 3) {
            if (d[2] == 1 && length == 16 && d[5] == 1 && (d[6] & 1)) {
                terminal = d[3];
                channels = d[10];
            }
            if (d[2] == 2 && length == 6 && d[3] == 1 && d[4] >= 1 && d[4] <= 4 &&
                d[5] && d[5] <= 8 * d[4])
                sample = d[4];
        } else if (d[1] == 5) {
            if (address || !uac2_endpoint(d, length, total - offset, speed, &input) ||
                !(d[2] & 0x80) || d[3] != 0x25 || d[6] > (full ? 1u : 4u))
                return false;
            const unsigned number = d[2] & 15;
            if (number > playback->endpoint || (playback->feedback_endpoint & 15) >= number)
                return false;
            address = d[2];
            interval = d[6] - 1 + (full ? 3 : 0);
            offset += input.extra;
        }
        offset += length;
    }
    const unsigned frame = channels * sample;
    if (!address || !frame || input.payload > BARE_UAC2_CAPTURE_BYTES ||
        input.payload < (6u << interval) * frame || !uac2_capture_clock(config, playback, terminal))
        return false;
    playback->feedback_endpoint = address;
    playback->feedback_interval = interval;
    playback->feedback_packet = input.packet;
    playback->feedback_payload = input.payload;
    playback->feedback_burst = input.burst;
    playback->feedback_mult = input.mult;
    playback->feedback_frame_bytes = frame;
    playback->feedback_interface = interface[2];
    playback->feedback_alternate = interface[3];
    return true;
}

static bool uac2_implicit_feedback(const uint8_t *config, unsigned total, unsigned collection,
                                   unsigned speed, BareUac2Playback *playback)
{
    const unsigned first = config[collection + 2], end = first + config[collection + 3];
    for (unsigned offset = collection + 8; offset < total;) {
        const uint8_t *d = config + offset;
        const unsigned length = descriptor_length(d, total - offset);
        if (!length || d[1] == 11)
            break;
        if (d[1] == 4 && length >= 9 && d[2] > first && d[2] < end && d[2] != playback->interface &&
            d[3] && d[4] == 1 && d[5] == 1 && d[6] == 2 && d[7] == 0x20 &&
            uac2_capture(config, total, offset, speed, playback) &&
            (playback->feedback_endpoint & 15) == playback->endpoint)
            break;
        offset += length;
    }
    return playback->feedback_endpoint != 0;
}

static bool uac2_stream(const uint8_t *config, unsigned total, unsigned offset, unsigned control,
                        unsigned speed, unsigned collection, BareUac2Playback *playback)
{
    const bool microframes = speed != BARE_USB_AUDIO_FULL;
    const bool superspeed = speed == BARE_USB_AUDIO_SUPER;
    const uint8_t *interface = config + offset;
    BareUac2Playback result = {.interface = interface[2], .alternate = interface[3]};
    unsigned terminal = 0, attributes = 0, sync_type = 0;
    for (offset += interface[0]; offset < total;) {
        const uint8_t *d = config + offset;
        const unsigned length = descriptor_length(d, total - offset);
        if (!length)
            return false;
        if (d[1] == 4 || d[1] == 11)
            break;
        if (d[1] == 0x24 && length >= 3) {
            if (d[2] == 1 && length == 16 && d[5] == 1 && (d[6] & 1) && d[10] == 2)
                terminal = d[3];
            if (d[2] == 2 && length == 6 && d[3] == 1 && d[4] >= 2 && d[4] <= 4 &&
                d[5] >= 16 && d[5] <= 8 * d[4])
                result.sample_bytes = d[4];
        } else if (d[1] == 0x25 && length == 8 && d[2] == 1) {
            attributes = d[3];
        } else if (d[1] == 5) {
            Uac2Endpoint endpoint;
            if (!uac2_endpoint(d, length, total - offset, speed, &endpoint))
                return false;
            const unsigned packet = endpoint.packet, payload = endpoint.payload;
            const unsigned burst = endpoint.burst, mult = endpoint.mult;
            offset += endpoint.extra;
            if (d[2] & 0x80) {
                if (result.feedback_endpoint || d[3] != 0x11 || d[6] > (microframes ? 16 : 13) ||
                    packet != (microframes ? 4 : 3) || payload != packet || burst || mult)
                    return false;
                result.feedback_endpoint = d[2];
                result.feedback_interval = d[6] - 1 + (microframes ? 0 : 3);
                result.feedback_packet = packet;
                result.feedback_payload = payload;
            } else {
                if (result.endpoint || (d[3] != 0x05 && d[3] != 0x09 && d[3] != 0x0d) ||
                    d[6] > (microframes ? 4 : 1))
                    return false;
                sync_type = d[3];
                result.endpoint = d[2];
                result.max_packet = packet;
                result.max_payload = payload;
                result.max_burst = burst;
                result.mult = mult;
                result.interval = d[6] - 1 + (microframes ? 0 : 3);
            }
        } else if (superspeed && d[1] == 0x30) {
            return false; /* A companion must immediately follow its endpoint. */
        }
        offset += length;
    }
    if (!terminal || !result.endpoint || !result.sample_bytes)
        return false;
    result.frames = 6u << result.interval;
    const unsigned frame_bytes = result.sample_bytes * 2;
    const unsigned nominal = result.frames * frame_bytes;
    if (sync_type == 0x05) {
        if (interface[4] != 1u + !!result.feedback_endpoint || (attributes & 0x80) ||
            result.max_payload < nominal + frame_bytes)
            return false;
    } else if (interface[4] != 1 || result.feedback_endpoint || result.max_payload < nominal ||
               ((attributes & 0x80) && result.max_payload != nominal)) {
        return false;
    }
    if (!uac2_clock(config, total, control, terminal, &result))
        return false;
    if (sync_type == 0x05 && !result.feedback_endpoint &&
        !uac2_implicit_feedback(config, total, collection, speed, &result))
        return false;
    *playback = result;
    return true;
}

bool bare_uac2_playback(const uint8_t *config, unsigned total, unsigned speed, BareUac2Playback *playback)
{
    if (!config || !playback)
        return false;
    if (speed != BARE_USB_AUDIO_FULL && speed != BARE_USB_AUDIO_HIGH && speed != BARE_USB_AUDIO_SUPER)
        return false;
    if (total < 9 || total > UINT16_MAX || config[0] != 9 || config[1] != 2)
        return false;
    unsigned control = 0, limit = 0, collection = 0;
    for (unsigned offset = 9; offset < total;) {
        const uint8_t *d = config + offset;
        const unsigned length = descriptor_length(d, total - offset);
        if (!length)
            return false;
        if (d[1] == 11) {
            limit = 0;
            if (length == 8 && d[3] > 1 && d[4] == 1 && d[5] == 0 && d[6] == 0x20) {
                collection = offset;
                control = d[2];
                limit = control + d[3];
            }
        } else if (d[1] == 4 && length >= 9 && d[2] > control && d[2] < limit &&
                   d[3] && d[5] == 1 && d[6] == 2 && d[7] == 0x20 &&
                   uac2_stream(config, total, offset, control, speed, collection, playback)) {
            return true;
        }
        offset += length;
    }
    return false;
}

unsigned bare_uac1_packet_frames(uint32_t rate, unsigned *phase)
{
    if (!rate)
        rate = BARE_UAC1_FRAMES * BARE_UAC1_FEEDBACK_ONE;
    if (!phase)
        return rate / BARE_UAC1_FEEDBACK_ONE;
    const uint64_t total = (uint64_t)(*phase % BARE_UAC1_FEEDBACK_ONE) + rate;
    *phase = (unsigned)(total % BARE_UAC1_FEEDBACK_ONE);
    return (unsigned)(total / BARE_UAC1_FEEDBACK_ONE);
}
