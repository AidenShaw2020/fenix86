/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "dp_train.h"

enum {
    RECEIVER_CAPS = 0, EXTENDED_CAPS = 0x2200, LINK_BW_SET = 0x100,
    PATTERN_SET = 0x102, LANE0_SET = 0x103, LANE_STATUS = 0x202,
    CLOCK_RECOVERY = 1, CHANNEL_EQ = 7, ALIGNED = 1,
    SCRAMBLING_DISABLED = 0x20, MAX_SWING = 4, MAX_EMPHASIS = 0x20,
};

static unsigned lane_nibble(const uint8_t *pairs, unsigned lane)
{
    return (pairs[lane / 2] >> ((lane & 1) * 4)) & 15;
}

static bool lanes_ready(const uint8_t *status, unsigned lanes, unsigned mask)
{
    for (unsigned lane = 0; lane < lanes; ++lane)
        if ((lane_nibble(status, lane) & mask) != mask)
            return false;
    return mask == CLOCK_RECOVERY || (status[2] & ALIGNED);
}

bool bare_dp_lanes_equalized(const uint8_t status[3], unsigned lanes)
{
    return status && (lanes == 1 || lanes == 2 || lanes == 4) && lanes_ready(status, lanes, CHANNEL_EQ);
}

static void requested_levels(const uint8_t *status, unsigned lanes, unsigned *swing, unsigned *emphasis)
{
    *swing = 0;
    *emphasis = 0;
    for (unsigned lane = 0; lane < lanes; ++lane) {
        const unsigned adjust = lane_nibble(status + 4, lane);
        const unsigned v = adjust & 3, e = adjust >> 2;
        if (v > *swing)
            *swing = v;
        if (e > *emphasis)
            *emphasis = e;
    }
    if (*swing + *emphasis > 3)
        *swing = 3 - *emphasis;
}

static bool train_phase(const BareDpTraining *ops, BareDpPattern pattern, unsigned delay,
                        unsigned lanes, unsigned limit, unsigned *swing, unsigned *emphasis,
                        bool *sink_touched)
{
    const bool clock_phase = pattern == BARE_DP_TPS1;
    unsigned same_swing = 1;
    for (unsigned round = 0; round < limit; ++round) {
        uint8_t command[5] = {(uint8_t)(pattern | (pattern == BARE_DP_TPS4 ? 0 : SCRAMBLING_DISABLED))};
        for (unsigned lane = 0; lane < lanes; ++lane)
            command[lane + 1] = (uint8_t)(*swing | *emphasis << 3 |
                                          (*swing == 3 ? MAX_SWING : 0) |
                                          (*emphasis == 3 ? MAX_EMPHASIS : 0));
        if (!ops->source(ops->context, pattern, *swing, *emphasis))
            return false;
        *sink_touched = true; /* A failed AUX write can already have changed the sink. */
        if (!ops->write(ops->context, round ? LANE0_SET : PATTERN_SET,
                        command + (round != 0), lanes + (round == 0)))
            return false;
        ops->delay(ops->context, delay);
        uint8_t status[6];
        if (!ops->read(ops->context, LANE_STATUS, status, sizeof(status)))
            return false;
        if (lanes_ready(status, lanes, clock_phase ? CLOCK_RECOVERY : CHANNEL_EQ))
            return true;
        if (clock_phase ? (*swing == 3 || same_swing == 5) :
                          !lanes_ready(status, lanes, CLOCK_RECOVERY))
            return false;
        const unsigned previous_swing = *swing;
        requested_levels(status, lanes, swing, emphasis);
        same_swing = *swing == previous_swing ? same_swing + 1 : 1;
    }
    return false;
}

BareDpRetrain bare_dp_retrain(const BareDpTraining *ops, unsigned link_rate,
                             unsigned lanes, bool tps3, bool tps4)
{
    if (!ops || !ops->read || !ops->write || !ops->begin || !ops->source || !ops->delay || !ops->finish)
        return BARE_DP_RETRAIN_SKIPPED;
    if ((lanes != 1 && lanes != 2 && lanes != 4) ||
        (link_rate != 0x06 && link_rate != 0x0a && link_rate != 0x14 && link_rate != 0x1e))
        return BARE_DP_RETRAIN_SKIPPED;
    uint8_t caps[15], saved[7];
    if (!ops->read(ops->context, RECEIVER_CAPS, caps, sizeof(caps)) ||
        ((caps[14] & 0x80) && !ops->read(ops->context, EXTENDED_CAPS, caps, sizeof(caps))) ||
        !ops->read(ops->context, LINK_BW_SET, saved, 3 + lanes))
        return BARE_DP_RETRAIN_SKIPPED;
    const unsigned revision = caps[0], interval = caps[14] & 0x7f;
    if (revision < 0x10 || revision > 0x14 || interval > 4 || caps[1] < link_rate ||
        (caps[2] & BARE_DP_LANE_COUNT_MASK) < lanes || saved[0] != link_rate || (saved[1] & BARE_DP_LANE_COUNT_MASK) != lanes ||
        (saved[2] & 0x2f)) /* Require normal signaling, with scrambling enabled. */
        return BARE_DP_RETRAIN_SKIPPED;
    const bool use_tps4 = tps4 && revision >= 0x14 && (caps[3] & 0x80);
    if (link_rate == 0x1e && !use_tps4)
        return BARE_DP_RETRAIN_SKIPPED;
    const BareDpPattern eq = use_tps4 ? BARE_DP_TPS4 :
                             tps3 && revision >= 0x12 && (caps[2] & 0x40) ? BARE_DP_TPS3 : BARE_DP_TPS2;
    const unsigned clock_delay = revision >= 0x14 || !interval ? 100 : interval * 4000;
    const unsigned eq_delay = interval ? interval * 4000 : 400;
    /* DP 1.4 specifies ten attempts. Earlier sinks can keep changing their
     * request. Use a separate bound while retaining the same-swing limit. */
    const unsigned clock_limit = revision >= 0x14 ? 10 : 80;

    unsigned swing = 0, emphasis = 0;
    bool sink_touched = false;
    if (ops->begin(ops->context) &&
        train_phase(ops, BARE_DP_TPS1, clock_delay, lanes, clock_limit, &swing, &emphasis, &sink_touched) &&
        train_phase(ops, eq, eq_delay, lanes, 5, &swing, &emphasis, &sink_touched)) {
        uint8_t status[6];
        if (ops->source(ops->context, BARE_DP_NORMAL, swing, emphasis) &&
            ops->write(ops->context, PATTERN_SET, saved + 2, 1)) {
            ops->delay(ops->context, eq_delay);
            uint8_t pattern;
            if (ops->read(ops->context, PATTERN_SET, &pattern, 1) && pattern == saved[2] &&
                ops->read(ops->context, LANE_STATUS, status, sizeof(status)) &&
                bare_dp_lanes_equalized(status, lanes) && ops->finish(ops->context, true))
                return BARE_DP_RETRAIN_COMPLETE;
        }
    }
    uint8_t restored[5];
    bool sink_ok = !sink_touched;
    if (sink_touched && ops->write(ops->context, PATTERN_SET, saved + 2, 1 + lanes) &&
        ops->read(ops->context, PATTERN_SET, restored, 1 + lanes)) {
        sink_ok = true;
        for (unsigned i = 0; i <= lanes; ++i)
            sink_ok &= restored[i] == saved[2 + i];
    }
    const bool source_ok = ops->finish(ops->context, false);
    return sink_ok && source_ok ? BARE_DP_RETRAIN_RESTORED : BARE_DP_RETRAIN_RESTORE_FAILED;
}
