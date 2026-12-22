/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hosted behavioral & negative-boundary verification of ACTIVE native/usb_audio.c */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "usb_audio.h"

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);

static void fail(unsigned code)
{
    ExitProcess(code);
}

static void check(bool cond, unsigned code)
{
    if (!cond)
        fail(code);
}

static void test_uac1_descriptors(void)
{
    /* Valid UAC1 asynchronous stereo 16-bit 48 kHz playback with feedback endpoint */
    static const uint8_t cfg_async[] = {
        /* Config descriptor (9) */
        9, 2, 0, 0, 2, 1, 0, 0x80, 50,
        /* Interface 1 alt 1: AudioStreaming, 2 endpoints */
        9, 4, 1, 1, 2, 1, 2, 0, 0,
        /* CS_INTERFACE AS_GENERAL (7): PCM format tag = 0x0001 */
        7, 0x24, 1, 1, 1, 1, 0,
        /* CS_INTERFACE FORMAT_TYPE (11): Type I, 2ch, 2B, 16-bit, 1 discrete rate = 48000 (0x00BB80) */
        11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xBB, 0x00,
        /* Isochronous OUT data endpoint 0x01, async (0x05), maxPacket = 196 (49 frames), bInterval=1, bSynchAddress=0x81 */
        9, 5, 0x01, 0x05, 196, 0, 1, 0, 0x81,
        /* CS_ENDPOINT EP_GENERAL (7): attributes=0 */
        7, 0x25, 1, 0, 0, 0, 0,
        /* Isochronous IN feedback endpoint 0x81, feedback (0x11), maxPacket=3, bInterval=1, bRefresh=4, bSynchAddress=0 */
        9, 5, 0x81, 0x11, 3, 0, 1, 4, 0,
    };
    BareUac1Playback pb = {0};
    check(bare_uac1_playback(cfg_async, sizeof(cfg_async), &pb), 10);
    check(pb.interface == 1 && pb.alternate == 1 && pb.endpoint == 0x01, 11);
    check(pb.max_packet == 196 && !pb.set_rate, 12);
    check(pb.feedback_endpoint == 0x81 && pb.feedback_refresh == 4, 13);

    /* Negative: NULL pointers */
    check(!bare_uac1_playback(NULL, sizeof(cfg_async), &pb), 14);
    check(!bare_uac1_playback(cfg_async, sizeof(cfg_async), NULL), 15);
    /* Negative: truncated descriptor */
    check(!bare_uac1_playback(cfg_async, sizeof(cfg_async) - 2, &pb), 16);

    /* Negative: async endpoint missing feedback endpoint (max_packet too small = 192 < 196) */
    uint8_t bad_async[sizeof(cfg_async)];
    for (size_t i = 0; i < sizeof(cfg_async); ++i) bad_async[i] = cfg_async[i];
    bad_async[9 + 9 + 7 + 11 + 4] = 192; /* maxPacket = 192 < BARE_UAC1_BYTES + 4 */
    check(!bare_uac1_playback(bad_async, sizeof(bad_async), &pb), 17);
}

static void test_feedback_rate_and_bounds(void)
{
    /* Positive UAC1 Q10.14 feedback: 48.0 samples/ms = 48 << 14 = 0x0C0000 */
    const uint8_t fb3_nom[3] = {0x00, 0x00, 0x0C};
    uint32_t r = bare_uac1_feedback_rate(fb3_nom, 200);
    check(r == 48u * BARE_UAC1_FEEDBACK_ONE, 20);

    /* Positive UAC2 High-Speed Q16.16 feedback: 6.0 samples/uframe = 6 << 16 = 0x00060000;
       interval=3 (8 uframes/ms -> 48 frames nominal), (0x60000 << 3) >> 2 = 0x0C0000 */
    const uint8_t fb4_nom[4] = {0x00, 0x00, 0x06, 0x00};
    r = bare_usb_audio_feedback_rate(fb4_nom, 4, 3, 48, 50);
    check(r == 48u * BARE_UAC1_FEEDBACK_ONE, 21);

    /* Negative: NULL feedback pointer */
    check(bare_uac1_feedback_rate(NULL, 200) == 0, 22);
    check(bare_usb_audio_feedback_rate(NULL, 4, 3, 48, 50) == 0, 23);

    /* Negative: short / malformed feedback packet byte count (must reject bytes != 3 && bytes != 4) */
    check(bare_usb_audio_feedback_rate(fb3_nom, 0, 3, 48, 50) == 0, 24);
    check(bare_usb_audio_feedback_rate(fb3_nom, 1, 3, 48, 50) == 0, 25);
    check(bare_usb_audio_feedback_rate(fb3_nom, 2, 3, 48, 50) == 0, 26);
    check(bare_usb_audio_feedback_rate(fb4_nom, 5, 3, 48, 50) == 0, 27);

    /* Negative: interval >= 13 shift-overflow / UB attack on 4-byte Q16.16 feedback */
    check(bare_usb_audio_feedback_rate(fb4_nom, 4, 13, 48, 50) == 0, 28);
    check(bare_usb_audio_feedback_rate(fb4_nom, 4, 32, 48, 50) == 0, 29);

    /* Negative: zero or huge nominal_frames (32-bit multiplication overflow) */
    check(bare_usb_audio_feedback_rate(fb3_nom, 3, 3, 0, 50) == 0, 30);
    check(bare_usb_audio_feedback_rate(fb3_nom, 3, 3, 0x40000u, 0x40002u) == 0, 31);

    /* Negative: out-of-tolerance rate (e.g., 55 frames/ms > 48 + 2) */
    const uint8_t fb3_hi[3] = {0x00, 0xC0, 0x0D}; /* 55.0 */
    check(bare_uac1_feedback_rate(fb3_hi, 256) == 0, 32);
}

static void test_expand_and_packet_frames(void)
{
    /* Guard canaries around PCM buffer to prove zero underflow/overflow on invalid sample_bytes */
    uint8_t buf[64];
    for (size_t i = 0; i < sizeof(buf); ++i) buf[i] = 0xA5u;
    int16_t *pcm = (int16_t *)(buf + 16);
    pcm[0] = (int16_t)0x1234;
    pcm[1] = (int16_t)0x5678;

    /* Negative: sample_bytes = 0, 1, 5 and NULL / 0 frames MUST be no-ops leaving canaries intact */
    bare_usb_audio_expand(NULL, 1, 3);
    bare_usb_audio_expand(pcm, 0, 3);
    bare_usb_audio_expand(pcm, 1, 0);
    bare_usb_audio_expand(pcm, 1, 1);
    bare_usb_audio_expand(pcm, 1, 5);
    for (size_t i = 0; i < 16; ++i) check(buf[i] == 0xA5u, 40);
    check(pcm[0] == (int16_t)0x1234 && pcm[1] == (int16_t)0x5678, 41);

    /* Positive: 16 -> 24-bit expansion (sample_bytes == 3) */
    bare_usb_audio_expand(pcm, 1, 3);
    check(buf[16] == 0x00 && buf[17] == 0x34 && buf[18] == 0x12, 42);
    check(buf[19] == 0x00 && buf[20] == 0x78 && buf[21] == 0x56, 43);
    for (size_t i = 0; i < 16; ++i) check(buf[i] == 0xA5u, 44);
    check(buf[22] == 0xA5u, 45);

    /* Positive: 16 -> 32-bit expansion (sample_bytes == 4) */
    pcm[0] = (int16_t)0x1234;
    pcm[1] = (int16_t)0x5678;
    bare_usb_audio_expand(pcm, 1, 4);
    check(buf[16] == 0x00 && buf[17] == 0x00 && buf[18] == 0x34 && buf[19] == 0x12, 46);
    check(buf[20] == 0x00 && buf[21] == 0x00 && buf[22] == 0x78 && buf[23] == 0x56, 47);
    check(buf[24] == 0xA5u, 48);

    /* Positive & negative packet frame phase accumulator */
    unsigned phase = 0;
    const uint32_t rate_48_5 = (48u * BARE_UAC1_FEEDBACK_ONE) + (BARE_UAC1_FEEDBACK_ONE / 2u);
    check(bare_uac1_packet_frames(rate_48_5, &phase) == 48u && phase == BARE_UAC1_FEEDBACK_ONE / 2u, 49);
    check(bare_uac1_packet_frames(rate_48_5, &phase) == 49u && phase == 0u, 50);
    /* Negative: NULL phase pointer & corrupted huge phase */
    check(bare_uac1_packet_frames(0, NULL) == BARE_UAC1_FRAMES, 51);
    phase = 0xFFFF0000u;
    unsigned f = bare_uac1_packet_frames(48u * BARE_UAC1_FEEDBACK_ONE, &phase);
    check(f == 48u && phase < BARE_UAC1_FEEDBACK_ONE, 52);
}

static void test_uac2_descriptors_and_rates(void)
{
    /* Valid UAC2 High-Speed playback with Clock Source (id=10), Input Terminal (id=1),
       AudioStreaming interface 1 alt 1, async data EP 0x01 + explicit feedback EP 0x81 */
    static const uint8_t cfg_uac2[] = {
        /* Config (9) */
        9, 2, 0, 0, 2, 1, 0, 0x80, 50,
        /* IAD (8): first=0, count=2, class=1(Audio), sub=0, proto=0x20(UAC2) */
        8, 11, 0, 2, 1, 0, 0x20, 0,
        /* Interface 0 alt 0: AudioControl UAC2 */
        9, 4, 0, 0, 0, 1, 1, 0x20, 0,
        /* CS_INTERFACE AC_HEADER (9) */
        9, 0x24, 1, 0x00, 0x02, 1, 34, 0, 0,
        /* CS_INTERFACE CLOCK_SOURCE (8): id=10, attr=1(internal), controls=3(RW freq) */
        8, 0x24, 0x0A, 10, 1, 3, 0, 0,
        /* CS_INTERFACE INPUT_TERMINAL (17): id=1, type=0x0101(USB streaming), clock=10, channels=2 */
        17, 0x24, 2, 1, 1, 1, 0, 10, 2, 3, 0, 0, 0, 0, 0, 0, 0,
        /* Interface 1 alt 1: AudioStreaming UAC2, 2 endpoints */
        9, 4, 1, 1, 2, 1, 2, 0x20, 0,
        /* CS_INTERFACE AS_GENERAL (16): terminal=1, formatType=1, formats=1(PCM), ch=2 */
        16, 0x24, 1, 1, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
        /* CS_INTERFACE FORMAT_TYPE (6): Type I, subslotSize=3(24-bit), bitRes=24 */
        6, 0x24, 2, 1, 3, 24,
        /* Isoch OUT EP 0x01, async(0x05), maxPacket=42 (7 frames * 6B), bInterval=1 (1 uframe -> 6 frames nom) */
        7, 5, 0x01, 0x05, 42, 0, 1,
        /* CS_ENDPOINT AS_EP_GENERAL (8): attr=0 */
        8, 0x25, 1, 0, 0, 0, 0, 0,
        /* Isoch IN feedback EP 0x81, feedback(0x11), maxPacket=4, bInterval=4 */
        7, 5, 0x81, 0x11, 4, 0, 4,
    };
    BareUac2Playback pb = {0};
    check(bare_uac2_playback(cfg_uac2, sizeof(cfg_uac2), BARE_USB_AUDIO_HIGH, &pb), 60);
    check(pb.interface == 1 && pb.alternate == 1 && pb.endpoint == 0x01, 61);
    check(pb.sample_bytes == 3 && pb.frames == 6 && pb.interval == 0, 62);
    check(pb.feedback_endpoint == 0x81 && pb.feedback_packet == 4, 63);
    check((pb.clock_index >> 8) == 10 && (pb.clock_index & 0xFFu) == 0, 64);

    /* Clock entity lookup positive & negative */
    BareUac2Clock clk = {0};
    check(bare_uac2_clock_entity(cfg_uac2 + pb.clock_offset, pb.clock_length, 10, &clk), 65);
    check(clk.kind == BARE_UAC2_SOURCE && clk.controls == 3, 66);
    check(!bare_uac2_clock_entity(NULL, pb.clock_length, 10, &clk), 67);
    check(!bare_uac2_clock_entity(cfg_uac2 + pb.clock_offset, pb.clock_length, 10, NULL), 68);
    check(!bare_uac2_clock_entity(cfg_uac2 + pb.clock_offset, pb.clock_length, 0, &clk), 69);

    /* Rate range table positive & negative */
    static const uint8_t ranges[] = {
        1, 0, /* count = 1 */
        0x44, 0xAC, 0x00, 0x00, /* min = 44100 */
        0x80, 0xBB, 0x00, 0x00, /* max = 48000 */
        0x3C, 0x0F, 0x00, 0x00, /* res = 3900 -> 44100 and 48000 */
    };
    check(bare_uac2_supports_rate(ranges, sizeof(ranges), 48000), 70);
    check(bare_uac2_supports_rate(ranges, sizeof(ranges), 44100), 71);
    check(!bare_uac2_supports_rate(ranges, sizeof(ranges), 46000), 72);
    check(!bare_uac2_supports_rate(NULL, sizeof(ranges), 48000), 73);
    check(!bare_uac2_supports_rate(ranges, 1, 48000), 74);

    /* Negative UAC2 NULL pointers & bad speed */
    check(!bare_uac2_playback(NULL, sizeof(cfg_uac2), BARE_USB_AUDIO_HIGH, &pb), 75);
    check(!bare_uac2_playback(cfg_uac2, sizeof(cfg_uac2), BARE_USB_AUDIO_HIGH, NULL), 76);
    check(!bare_uac2_playback(cfg_uac2, sizeof(cfg_uac2), 99, &pb), 77);
}

void start(void)
{
    test_uac1_descriptors();
    test_feedback_rate_and_bounds();
    test_expand_and_packet_frames();
    test_uac2_descriptors_and_rates();
    ExitProcess(0);
}
