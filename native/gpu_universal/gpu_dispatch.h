/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_GPU_DISPATCH_H
#define FENIX86_GPU_DISPATCH_H

#include "gpu_arch.h"

typedef enum {
    BARE_GPU_STATE_COLD = 0,
    BARE_GPU_STATE_READY,
    BARE_GPU_STATE_SUSPENDED,
    BARE_GPU_STATE_QUARANTINED,
} BareGpuState;

/* Hardware submission/execution callback provided by each vendor transport
 * (Intel ring/execlist/GuC, AMD PM4/SDMA/MES, NVIDIA FIFO/GSP-RM). */
typedef struct {
    void *ctx;
    bool (*submit_and_wait)(void *ctx, const BareGpuProfile *prof,
                            const uint32_t *cmd_dwords, size_t dword_count,
                            uint32_t expected_fence);
    bool (*quiesce_for_s3)(void *ctx, const BareGpuProfile *prof);
    bool (*rearm_after_s3)(void *ctx, const BareGpuProfile *prof, uint64_t new_epoch);
} BareGpuTransport;

typedef struct {
    BareGpuProfile   profile;
    BareGpuState     state;
    BareGpuTransport io;
    uint64_t         epoch;
    uint32_t         next_fence;
    uint32_t         ops_completed;
    uint32_t         tiles_completed;
    uint32_t         s3_cycles;
    bool             self_test_passed;
    uint8_t         *src_stage_cpu;
    uint64_t         src_stage_gpu;
    uint8_t         *dst_stage_cpu;
    uint64_t         dst_stage_gpu;
    uint64_t         fence_gpu;
    size_t           stage_bytes;
} BareGpuContext;

/* Initialize and run mandatory first-use private-surface self-test (color + sentinel padding + fence).
 * On any failure, leaves context in COLD/QUARANTINED so caller falls back cleanly to software CPU. */
bool bare_gpu_ctx_init(BareGpuContext *ctx, uint16_t vendor_id, uint16_t device_id,
                       const BareGpuTransport *io, uint64_t epoch,
                       uint8_t *src_cpu, uint64_t src_gpu,
                       uint8_t *dst_cpu, uint64_t dst_gpu,
                       uint64_t fence_gpu, size_t stage_bytes);

/* Execute an arbitrary-size (including >4 KiB multi-page) pitched RGB565/XRGB8888 fill or copy,
 * automatically tiling to fit stage_bytes while preserving all non-rectangle row padding untouched. */
bool bare_gpu_ctx_rect_op(BareGpuContext *ctx, uint64_t live_epoch,
                          bool is_fill, uint32_t width_px, uint32_t height_px, uint32_t bpp,
                          uint32_t src_pitch, uint32_t dst_pitch, uint32_t fill_color,
                          const uint8_t *guest_src, uint8_t *guest_dst);

/* Ordered S3 suspend & wake rearm across all 35 architectures. */
bool bare_gpu_ctx_s3_suspend(BareGpuContext *ctx);
bool bare_gpu_ctx_s3_resume(BareGpuContext *ctx, uint64_t new_epoch);

#endif
