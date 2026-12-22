/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_DP_TRAIN_H
#define FENIX86_DP_TRAIN_H

#include <stdbool.h>
#include <stdint.h>

enum { BARE_DP_LANE_COUNT_MASK = 0x1f };

/* status is the three-byte DPCD lane status and alignment report. */
bool bare_dp_lanes_equalized(const uint8_t status[3], unsigned lanes);

typedef enum {
    BARE_DP_NORMAL = 0, BARE_DP_TPS1 = 1, BARE_DP_TPS2 = 2,
    BARE_DP_TPS3 = 3, BARE_DP_TPS4 = 7,
} BareDpPattern;

typedef struct {
    void *context;
    bool (*read)(void *context, unsigned address, uint8_t *bytes, unsigned count);
    bool (*write)(void *context, unsigned address, const uint8_t *bytes, unsigned count);
    void (*delay)(void *context, unsigned us);
    bool (*begin)(void *context); /* Snapshot the source and quiesce the exclusive route. */
    bool (*source)(void *context, BareDpPattern pattern, unsigned swing, unsigned emphasis);
    bool (*finish)(void *context, bool trained); /* Resume, or restore even after a partial begin. */
} BareDpTraining;

typedef enum {
    BARE_DP_RETRAIN_SKIPPED, BARE_DP_RETRAIN_COMPLETE, BARE_DP_RETRAIN_RESTORED,
    BARE_DP_RETRAIN_RESTORE_FAILED,
} BareDpRetrain;

/* Same-rate SST recovery for a direct, exclusively owned 8b/10b link.
 * The firmware rate, lane count and signaling must already match both ends.
 * tps3 and tps4 describe source support. A backend must bound every AUX operation. */
BareDpRetrain bare_dp_retrain(const BareDpTraining *ops, unsigned link_rate,
                             unsigned lanes, bool tps3, bool tps4);

#endif
