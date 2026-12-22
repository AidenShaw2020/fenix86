/*
 * Gen8 (Broadwell, Cherryview) EU instruction encoding for the kernels the
 * Haswell generators build (velocity9x\intel_hsw_eu.h), Phase G1 of
 * docs\plans\wyse-wgpu-gen8.md.
 *
 * Gen8 kept Gen7.5's instruction set and its 128-bit native format, and
 * moved a handful of fields. Per Mesa's elk_inst.h (the F8/FF entries, Gen8
 * column), between the two:
 *
 *  - two-source instructions: the low half of DW1 is rebuilt - flag
 *    sub-register 32, flag register 33, mask control 34 (Gen7: 9), the
 *    destination file 36:35 and type 40:37, source 0 file 42:41 and type
 *    46:43, types four bits wide; source 1's file 90:89 and type 94:91 move
 *    into DW2's top, where Gen7 kept the flag selection. The destination
 *    region (DW1 31:16), both source regions, immediates and the send
 *    descriptor are where they were.
 *  - three-source instructions: the low half of DW1 again - flags 32/33,
 *    mask control 34, source 1 and 2 half-float bits 36/35 (left zero), the
 *    abs/negate pairs from 37, the source type 45:43 and destination type
 *    48:46; everything from the write mask up, and DW2 and DW3, unchanged.
 *  - DW0 bits 9-11 are NoDDClr, NoDDChk and NibCtrl on Gen8; mask control
 *    left bit 9 for 34.
 *
 * So the Gen8 form is computed from the Gen7.5 one: the Haswell encoder
 * validates and lays out the instruction, and this moves the fields that
 * moved. A whole kernel built by the Haswell generators is translated the
 * same way, instruction by instruction, through the Haswell decoder - which
 * is why the host test also proves the decoder loses nothing on every
 * kernel the generators make.
 *
 * What this cannot change is semantics. The kernels' payload layout, message
 * descriptors and register use are Gen7.5's, which Gen8 shares for the
 * pixel shader path (render-target write, SIMD8/16 sample); the state that
 * places the payload is the Gen8 state builders' to match.
 */
#ifndef VELOCITY9X_INTEL_GEN8_EU_H
#define VELOCITY9X_INTEL_GEN8_EU_H

#include "velocity9x/intel_hsw_eu.h"

/* One instruction in Gen8's native format. Refuses what the Haswell
 * encoder refuses. */
v9x_status v9x_intel_gen8_eu_encode(const struct v9x_hsw_eu_inst *inst,
                                    v9x_u32 out[4]);

/* A Gen7.5 native-format kernel of `instructions` instructions, as the
 * Haswell generators write it, into Gen8's; in and out may be the same
 * buffer. Refuses a compacted instruction or one the decoder does not
 * know, leaving out partly written. */
v9x_status v9x_intel_gen8_eu_translate(const v9x_u32 *in, v9x_u32 *out,
                                       v9x_u32 instructions);

/* Haswell stage kernels translated for Gen8. A keyed single-stage kernel
 * uses sample_killpix and forwards its mask in an explicit RT header. */
v9x_status v9x_intel_gen8_ps_kernel_build(v9x_u32 *out, v9x_u32 capacity,
    const struct v9x_hsw_ps_desc *desc, int keyed, v9x_u32 *used);

#endif
