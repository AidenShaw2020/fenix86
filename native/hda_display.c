/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "hda_display.h"
#include <string.h>

enum {
    GET_PIN = 0xf07, GET_SENSE = 0xf09, GET_DIP_SIZE = 0xf2e, GET_ELD = 0xf2f,
    GET_DIP_XMIT = 0xf32, SET_PIN = 0x707, PIN_OUTPUT = 0x40,
    SET_DIGITAL = 0x70d, SET_CHANNELS = 0x72d, SET_SLOT = 0x734,
    SET_DIP_INDEX = 0x730, SET_DIP_BYTE = 0x731, SET_DIP_XMIT = 0x732,
    PIN_HDMI = 1u << 7, PIN_DP = 1u << 24,
    ELD_SIZE = 8, ELD_HEADER_BYTES = 20, ELD_MONITOR_ID = 16,
    PCM = 1, RATE_48KHZ = 4, SAMPLE_16BIT = 1,
};

static bool read_eld(HdaVerb verb, unsigned pin, unsigned offset, uint8_t *data, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i) {
        uint32_t value;
        if (!verb(pin, GET_ELD, offset + i, &value) || value == UINT32_MAX || !(value & (UINT32_C(1) << 31)))
            return false;
        data[i] = (uint8_t)value;
    }
    return true;
}

/* The AUX reader validates both EDID checksums. Require an explicit
 * stereo LPCM descriptor for the stream format programmed by HDA. */
bool bare_hda_cta_stereo(const uint8_t cta[128])
{
    if (!cta || cta[0] != 2 || cta[1] < 3 || cta[2] < 4 || cta[2] > 127)
        return false;
    bool found = false;
    for (unsigned i = 4; i < cta[2];) {
        const unsigned header = cta[i++], length = header & 31;
        if (length > cta[2] - i)
            return false;
        if (header >> 5 == 1) {
            if (!length || length % 3)
                return false;
            for (unsigned j = i; j < i + length; j += 3)
                if ((cta[j] >> 3) == PCM && (cta[j] & 7) >= 1 &&
                    (cta[j + 1] & RATE_48KHZ) && (cta[j + 2] & SAMPLE_16BIT))
                    found = true;
        }
        i += length;
    }
    return found;
}

bool bare_hda_display_capable(unsigned pin_caps)
{
    return (pin_caps & (PIN_HDMI | PIN_DP)) != 0;
}

bool bare_hda_display_present(HdaVerb verb, unsigned pin)
{
    uint32_t sense;
    return verb && verb(pin, GET_SENSE, 0, &sense) && sense != UINT32_MAX && (sense >> 30) == 3;
}

bool bare_hda_display_enabled(HdaVerb verb, unsigned pin)
{
    uint32_t control, transmit;
    return verb && verb(pin, GET_PIN, 0, &control) && control != UINT32_MAX && (control & PIN_OUTPUT) &&
           verb(pin, SET_DIP_INDEX, 0, NULL) && verb(pin, GET_DIP_XMIT, 0, &transmit) &&
           transmit != UINT32_MAX && (transmit & 0xc0) == 0xc0;
}

void bare_hda_display_disable(HdaVerb verb, unsigned pin)
{
    if (!verb)
        return;
    verb(pin, SET_DIP_INDEX, 0, NULL);
    verb(pin, SET_DIP_XMIT, 0, NULL);
    verb(pin, SET_PIN, 0, NULL);
}

bool bare_hda_display_quiet(HdaVerb verb, unsigned pin, unsigned converter)
{
    uint32_t control, transmit, stream;
    if (!verb)
        return false;
    const bool index = verb(pin, SET_DIP_INDEX, 0, NULL);
    const bool dip = verb(pin, SET_DIP_XMIT, 0, NULL);
    const bool output = verb(pin, SET_PIN, 0, NULL);
    const bool unbound = verb(converter, 0x706, 0, NULL);
    return index && dip && output && unbound &&
           verb(pin, GET_PIN, 0, &control) && !(control & PIN_OUTPUT) &&
           verb(pin, GET_DIP_XMIT, 0, &transmit) && !(transmit & 0xc0) &&
           verb(converter, 0xf06, 0, &stream) && stream == 0;
}

HdaDisplay bare_hda_display_sink(HdaVerb verb, unsigned pin, unsigned pin_caps,
                                  const uint8_t *monitor_id)
{
    uint32_t size;
    uint8_t eld[ELD_HEADER_BYTES];
    if (!bare_hda_display_capable(pin_caps) || !bare_hda_display_present(verb, pin) ||
        !verb(pin, GET_DIP_SIZE, ELD_SIZE, &size) ||
        size < sizeof(eld) || size > 256 || !read_eld(verb, pin, 0, eld, sizeof(eld)))
        return HDA_NO_DISPLAY;

    unsigned version = eld[0] >> 3;
    unsigned name_bytes = eld[4] & 31;
    unsigned descriptors = eld[5] >> 4;
    unsigned offset = sizeof(eld) + name_bytes;
    unsigned end = offset + descriptors * 3;
    if ((version != 2 && version != 31) || name_bytes > 16 ||
        end > size || end > 4u + eld[2] * 4u ||
        (monitor_id && memcmp(eld + ELD_MONITOR_ID, monitor_id, 4)))
        return HDA_NO_DISPLAY;

    unsigned connection = (eld[5] >> 2) & 3;
    HdaDisplay link = HDA_NO_DISPLAY;
    if (connection == 0 && (pin_caps & PIN_HDMI))
        link = HDA_HDMI;
    if (connection == 1 && (pin_caps & PIN_DP))
        link = HDA_DISPLAYPORT;
    if (!link)
        return HDA_NO_DISPLAY;
    for (; offset < end; offset += 3) {
        uint8_t descriptor[3];
        if (!read_eld(verb, pin, offset, descriptor, sizeof(descriptor)))
            return HDA_NO_DISPLAY;
        if (((descriptor[0] >> 3) & 15) == PCM && (descriptor[0] & 7) >= 1 &&
            (descriptor[1] & RATE_48KHZ) && (descriptor[2] & SAMPLE_16BIT))
            return link;
    }
    return HDA_NO_DISPLAY;
}

bool bare_hda_display_setup(HdaVerb verb, unsigned pin, unsigned converter, HdaDisplay link)
{
    if (!verb)
        return false;
    uint8_t packet[14] = {0x84};
    if (link == HDA_HDMI) {
        packet[1] = 1;
        packet[2] = 10;
        packet[4] = 1; /* Two channels, coding and rate follow the stream. */
        packet[3] = (uint8_t)-(0x84 + 1 + 10 + 1);
    } else if (link == HDA_DISPLAYPORT) {
        packet[1] = 0x1b;
        packet[2] = 0x44;
        packet[3] = 1;
    } else {
        return false;
    }
    uint32_t capacity;
    if (!verb(pin, GET_DIP_SIZE, 0, &capacity) || capacity < sizeof(packet) || capacity > UINT8_MAX ||
        !verb(pin, SET_DIP_INDEX, 0, NULL) || !verb(pin, SET_DIP_XMIT, 0, NULL) ||
        !verb(converter, SET_CHANNELS, 1, NULL) || !verb(converter, SET_DIGITAL, 1, NULL))
        return false;
    for (unsigned slot = 0; slot < 8; ++slot) {
        unsigned channel = slot < 2 ? slot : 15;
        if (!verb(pin, SET_SLOT, channel << 4 | slot, NULL))
            return false;
    }
    if (!verb(pin, SET_DIP_INDEX, 0, NULL))
        return false;
    if (capacity > 32)
        capacity = 32;
    for (unsigned i = 0; i < capacity; ++i) {
        unsigned byte = i < sizeof(packet) ? packet[i] : 0;
        if (!verb(pin, SET_DIP_BYTE, byte, NULL))
            return false;
    }
    return verb(pin, SET_DIP_INDEX, 0, NULL) && verb(pin, SET_DIP_XMIT, 0xc0, NULL);
}

/* Revision 3 and later discrete Radeon codecs expose sink data and stereo
 * channel assignment through vendor verbs instead of the standard DIP/ELD. */
enum {
    AMD_CODEC = 0x1002aa01,
    AMD_GET_SPEAKERS = 0xf70, AMD_SELECT_DESCRIPTOR = 0x776, AMD_GET_DESCRIPTOR = 0xf76,
    AMD_GET_SINK_INDEX = 0xf80, AMD_SET_SINK_INDEX = 0x780, AMD_GET_SINK_DATA = 0xf81,
    AMD_MANUFACTURER = 0, AMD_PRODUCT = 1, AMD_LINK_DP = 0x200, AMD_LINK_HDMI = 0x100,
    AMD_SET_CHANNEL_ALLOCATION = 0x771, AMD_SET_DOWNMIX = 0x772,
    AMD_SET_SLOT_0 = 0x777, AMD_SET_SLOT_1 = 0x785, AMD_SET_SINGLE_SLOTS = 0x789,
    AMD_GET_SLOT_0 = 0xf77, AMD_GET_SLOT_1 = 0xf85,
    AMD_SET_RAMP_RATE = 0x770, AMD_OUTPUT_ENABLE = 1, AMD_OUTPUT_MUTED = 2,
};

bool bare_hda_amd_display_codec(uint32_t id, uint32_t revision)
{
    return id == AMD_CODEC && revision != UINT32_MAX && (revision & 0xff00) >= 0x300;
}

bool bare_hda_amd_display_present(HdaVerb verb, unsigned pin)
{
    uint32_t sense;
    if (!verb || !verb(pin, GET_SENSE, 0, &sense) || !(sense >> 31))
        return false;
    if (sense != UINT32_MAX)
        return true;
    /* An AMD digital pin can report an undefined 31-bit impedance with
     * presence set. Require independent HDMI and stereo PCM responses. */
    uint32_t speakers, pcm;
    return verb(pin, AMD_GET_SPEAKERS, 0, &speakers) && speakers == (AMD_LINK_HDMI | 1) &&
           verb(pin, AMD_SELECT_DESCRIPTOR, PCM << 3, NULL) &&
           verb(pin, AMD_GET_DESCRIPTOR, 0, &pcm) && pcm != UINT32_MAX &&
           (pcm & 7) && ((pcm >> 8) & RATE_48KHZ) && ((pcm >> 16) & SAMPLE_16BIT);
}

static bool amd_monitor_matches(HdaVerb verb, unsigned pin, const uint8_t monitor_id[4])
{
    uint32_t old_index, manufacturer, product;
    if (!verb(pin, AMD_GET_SINK_INDEX, 0, &old_index) || old_index > UINT8_MAX)
        return false;
    const bool read = verb(pin, AMD_SET_SINK_INDEX, AMD_MANUFACTURER, NULL) &&
                      verb(pin, AMD_GET_SINK_DATA, 0, &manufacturer) &&
                      verb(pin, AMD_SET_SINK_INDEX, AMD_PRODUCT, NULL) &&
                      verb(pin, AMD_GET_SINK_DATA, 0, &product);
    const bool restored = verb(pin, AMD_SET_SINK_INDEX, old_index, NULL);
    return read && restored && manufacturer != UINT32_MAX && product != UINT32_MAX &&
           (uint16_t)manufacturer == (monitor_id[0] | (unsigned)monitor_id[1] << 8) &&
           (uint16_t)product == (monitor_id[2] | (unsigned)monitor_id[3] << 8);
}

HdaDisplay bare_hda_amd_display_sink(HdaVerb verb, unsigned pin, unsigned pin_caps,
                                    const uint8_t *monitor_id)
{
    uint32_t speakers, descriptor;
    if (!bare_hda_display_capable(pin_caps) || !bare_hda_amd_display_present(verb, pin) ||
        !verb(pin, AMD_GET_SPEAKERS, 0, &speakers) || !speakers || speakers == UINT32_MAX ||
        (speakers & (AMD_LINK_DP | AMD_LINK_HDMI)) == (AMD_LINK_DP | AMD_LINK_HDMI))
        return HDA_NO_DISPLAY;
    const bool dp = (speakers & AMD_LINK_DP) != 0;
    if (!(pin_caps & (dp ? PIN_DP : PIN_HDMI)) ||
        (monitor_id && !amd_monitor_matches(verb, pin, monitor_id)) ||
        !verb(pin, AMD_SELECT_DESCRIPTOR, PCM << 3, NULL) ||
        !verb(pin, AMD_GET_DESCRIPTOR, 0, &descriptor) || descriptor == UINT32_MAX)
        return HDA_NO_DISPLAY;
    const bool stereo = ((descriptor >> 24) & RATE_48KHZ) ||
                        ((descriptor & 7) >= 1 && ((descriptor >> 8) & RATE_48KHZ));
    return stereo && ((descriptor >> 16) & SAMPLE_16BIT) ? (dp ? HDA_DISPLAYPORT : HDA_HDMI) :
                                                            HDA_NO_DISPLAY;
}

bool bare_hda_amd_display_setup(HdaVerb verb, unsigned pin, unsigned converter)
{
    if (!verb || !verb(pin, AMD_SET_DOWNMIX, 0, NULL) || !verb(pin, AMD_SET_SINGLE_SLOTS, 1, NULL) ||
        !verb(pin, AMD_SET_CHANNEL_ALLOCATION, 0, NULL) ||
        !verb(converter, SET_CHANNELS, 1, NULL) || !verb(converter, SET_DIGITAL, 1, NULL) ||
        !verb(converter, AMD_SET_RAMP_RATE, 180, NULL))
        return false;
    for (unsigned slot = 0; slot < 8; ++slot) {
        const unsigned command = (slot & 1 ? AMD_SET_SLOT_1 : AMD_SET_SLOT_0) + slot / 2;
        const unsigned data = slot < 2 ? slot << 4 | AMD_OUTPUT_ENABLE : 0;
        if (!verb(pin, command, data, NULL))
            return false;
    }
    return true;
}

bool bare_hda_amd_display_enabled(HdaVerb verb, unsigned pin)
{
    uint32_t control, left, right;
    return verb && verb(pin, GET_PIN, 0, &control) && control != UINT32_MAX && (control & PIN_OUTPUT) &&
           verb(pin, AMD_GET_SLOT_0, 0, &left) && verb(pin, AMD_GET_SLOT_1, 0, &right) &&
           (left & (0xf0 | AMD_OUTPUT_MUTED | AMD_OUTPUT_ENABLE)) == AMD_OUTPUT_ENABLE &&
           (right & (0xf0 | AMD_OUTPUT_MUTED | AMD_OUTPUT_ENABLE)) == (0x10 | AMD_OUTPUT_ENABLE);
}
