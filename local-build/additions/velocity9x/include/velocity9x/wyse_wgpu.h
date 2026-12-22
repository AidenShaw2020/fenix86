/*
 * The wyseDOS GPU render channel ("WGPU"), as the Velocity9x VBE family
 * drives it on a Dell Wyse 3040 running wyseDOS.
 *
 * WGPU is a paravirtual PCI device the wyseDOS monitor puts beside the QEMU
 * std-vga: it lends the guest the 3D engine of the host's Intel GPU
 * (Cherryview, Gen8) without the GPU's display, rings or page table. The
 * monitor owns all three; the guest writes batch buffers into an aperture of
 * memory the GPU can see and asks the monitor to run them. The display stays
 * the std-vga the VBE family already drives, and the GPU sees that
 * framebuffer too, at LFB_GFX, so a batch can render straight into it.
 *
 * The authoritative description is wyseDOS's pc\wgpu.h; this header repeats
 * the part a driver needs. Shared by the 16-bit and 32-bit sides, so C89 and
 * no enum.
 *
 *  PCI 8086:22B0, class 0B40, subsystem 1234:5747 (config dword 2Ch reads
 *  57471234h). BAR0: 4 KiB of registers, 32-bit accesses, every one a VM
 *  exit. BAR2: the aperture, ordinary memory; offset o of it is graphics
 *  address APERTURE_GFX + o.
 */
#ifndef VELOCITY9X_WYSE_WGPU_H
#define VELOCITY9X_WYSE_WGPU_H

#define V9X_WGPU_VENDOR_ID      0x8086u
#define V9X_WGPU_DEVICE_ID      0x22b0u
#define V9X_WGPU_SUBSYSTEM      0x57471234ul
#define V9X_WGPU_MAGIC          0x55504757ul   /* 'WGPU' */
#define V9X_WGPU_REGISTER_BYTES 0x1000ul

/* Register offsets in BAR0. */
#define V9X_WGPU_REG_MAGIC         0x00ul
#define V9X_WGPU_REG_VERSION       0x04ul
#define V9X_WGPU_REG_GPU_ID        0x08ul
#define V9X_WGPU_REG_STATUS        0x0cul
#define V9X_WGPU_REG_APERTURE_SIZE 0x10ul
#define V9X_WGPU_REG_APERTURE_GFX  0x14ul
#define V9X_WGPU_REG_LFB_SIZE      0x18ul
#define V9X_WGPU_REG_LFB_GFX       0x1cul
#define V9X_WGPU_REG_FENCE_OFFSET  0x20ul
#define V9X_WGPU_REG_SUBMIT        0x24ul
#define V9X_WGPU_REG_SUBMITTED     0x28ul
#define V9X_WGPU_REG_COMPLETED     0x2cul
#define V9X_WGPU_REG_ERROR_ACK     0x30ul
#define V9X_WGPU_REG_RESETS        0x34ul
#define V9X_WGPU_REG_SUBMITS       0x38ul
#define V9X_WGPU_REG_FEATURES      0x3cul
#define V9X_WGPU_REG_USER_3D_SUBMITS 0x40ul
#define V9X_WGPU_FEATURE_USER_3D   1ul
#define V9X_WGPU_FLAG_USER_3D      1ul

#define V9X_WGPU_STATUS_READY 0x1ul
#define V9X_WGPU_STATUS_ERROR 0x2ul
#define V9X_WGPU_STATUS_BUSY  0x4ul

/* What a read of SUBMIT answers about the last write to it. */
#define V9X_WGPU_SUBMIT_OK             0ul
#define V9X_WGPU_SUBMIT_BAD_DESCRIPTOR 1ul
#define V9X_WGPU_SUBMIT_NO_ENGINE      2ul
#define V9X_WGPU_SUBMIT_RING_FULL      3ul

/*
 * How this driver lays out the aperture. Every process that maps the HAL
 * sees the same aperture, so everything shared lives here rather than in
 * the DLL, as the Haswell engine keeps its sequences in its status page.
 *
 *  0000  status page: the fence the monitor writes (dword 0), the last
 *        fence value this driver submitted (dword 1), LFB_GFX (dword 2),
 *        the smoke test's target (dwords 4..7), descriptors from 0100h
 *        (16 bytes each).
 *  1000  the smoke test's batch.
 *  4000  Direct3D's kernel cache keys (d3d\d3d_gen8.c).
 *  10000 batches and kernels, from here to the end of the aperture
 *        (d3d\d3d_gen8.c lays them out: kernels from 10000, its draw slot
 *        from 100000).
 */
#define V9X_WGPU_AP_FENCE      0x0000ul
#define V9X_WGPU_AP_SENT       0x0004ul
/* LFB_GFX, copied here at validation so a draw need not read a register. */
#define V9X_WGPU_AP_LFB_GFX    0x0008ul
#define V9X_WGPU_AP_SMOKE      0x0010ul
/*
 * The framebuffer bytes the GPU has written and the CPU has not yet been
 * made to see: [start, end) as framebuffer offsets, end 0 for none. The
 * guest maps the std-vga's framebuffer write-back (this machine's virtual
 * CPU has no MTRRs the driver may program), and the GPU's writes do not
 * invalidate CPU cache lines, so eng_wgpu.c CLFLUSHes this range once the
 * GPU is idle, before any CPU access (wyseDOS pc\wgpu.h, "Coherence").
 */
/* The last engine fault, for the monitor's `wgpu peek 20 4`: its kind
 * (V9X_WGPU_FAULT_*), the fence and sent values at the time, and one more
 * word (the smoke target, or STATUS). */
#define V9X_WGPU_AP_FAULT       0x0020ul
#define V9X_WGPU_FAULT_SMOKE_SUBMIT  1ul
#define V9X_WGPU_FAULT_SMOKE_FENCE   2ul
#define V9X_WGPU_FAULT_SMOKE_VALUE   3ul
#define V9X_WGPU_FAULT_IDLE          4ul
#define V9X_WGPU_AP_DIRTY_START 0x0040ul
#define V9X_WGPU_AP_DIRTY_END   0x0044ul
/* A second dirty range avoids flushing the gap between color and Z. Both
 * ranges are invalidated at every ordinary idle, exactly as before. */
#define V9X_WGPU_AP_DIRTY_SECOND_START 0x0048ul
#define V9X_WGPU_AP_DIRTY_SECOND_END   0x004cul
/* Scoped access reason (wgpu_access.h): 0 CPU, 1 GPU-only, 2 read-only
 * presentation. GPU waits retain dirty ranges; presentation invalidates
 * them without forgetting CPU-clean metadata. Win16 serializes callbacks. */
#define V9X_WGPU_AP_GPU_ONLY_WAIT 0x0050ul
/* Exact color-target CPU-clean interval. CPU-facing idle clears it even
 * with no pending GPU write; never derive this from conservative dirty ranges. */
#define V9X_WGPU_AP_CLEAN_START 0x0054ul
#define V9X_WGPU_AP_CLEAN_END   0x0058ul
#define V9X_WGPU_AP_DESCRIPTOR 0x0100ul
/* Bounded Gen8 diagnostics, published at accepted Flip (readiness failures
 * immediately), readable without entering the guest's GDI.
 * dword0 magic G8DG, 1 readiness failures, 2..5 framebuffer w/h/bpp/pitch,
 * 6 map calls, 7 last refusal, 8 draw calls, 9 refused draws,
 * 10..19 map-result counters (0 accepted), 20..27 last mapped draw:
 * target offset/pitch/w/h, texture object/format, min/mag, colour-key enable.
 * The descriptor at 0100h and smoke batch at 1000h do not overlap this. */
#define V9X_WGPU_AP_GEN8_DIAG 0x0800ul
/* Performance counters, modulo 32 bits, published from WB CPU metadata on
 * accepted Flip. Times are TSC ticks divided by 1024.
 * 0 magic G8PF, 1 draws, 2 complete draw time, 3 idle (including coherence),
 * 4 kernel/state, 5 texture flush, 6 target flush, 7 vertex/batch/submit;
 * 8 vertex copy, 9 batch construction, 10 submit, 11 dirty bookkeeping;
 * 12 batch template hits, 13 misses, 14 relocation refusals;
 * 16 flush calls, 17 cache lines, 18 flush time, 19 fence waits, 20 wait time;
 * 21 handled Flips, 22 GetTickCount at publication (compare with host time).
 * Read deltas over a bounded interval; no rendering policy depends on them. */
#define V9X_WGPU_AP_GEN8_PERF 0x0900ul
#define V9X_WGPU_AP_CALLBACK_PERF 0x0a00ul
#define V9X_WGPU_AP_SMOKE_BATCH 0x1000ul
#define V9X_WGPU_AP_BATCHES    0x10000ul

/* Immutable draw storage. Eight draws per submission, four submissions per
 * arena lap. Reuse after a lap requires the last submitted fence. */
#define V9X_WGPU_DRAW_FIRST 0x100000ul
#define V9X_WGPU_DRAW_BYTES 0x40000ul
#define V9X_WGPU_DRAW_SLOTS 32ul
#define V9X_WGPU_DRAW_QUEUE 8ul
#define V9X_WGPU_DRAW_END (V9X_WGPU_DRAW_FIRST + V9X_WGPU_DRAW_BYTES * V9X_WGPU_DRAW_SLOTS)

/* The submit descriptor's dwords. */
#define V9X_WGPU_DESC_BATCH 0u
#define V9X_WGPU_DESC_BYTES 1u
#define V9X_WGPU_DESC_FENCE 2u
#define V9X_WGPU_DESC_FLAGS 3u

/* The smallest aperture the layout above fits in; the device offers
 * 32 MiB and more. */
#define V9X_WGPU_APERTURE_MIN 0x00100000ul

#endif
