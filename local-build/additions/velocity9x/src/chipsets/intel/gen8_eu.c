/*
 * Gen8 EU instruction encoding from the Haswell encoder's output. See
 * include\velocity9x\intel_gen8_eu.h for which fields moved; every Gen8
 * position below is Mesa elk_inst.h's Gen8 column, counted from bit 0 of
 * the 128-bit instruction (DW1 bit 0 is bit 32).
 */
#include "velocity9x/intel_gen8_eu.h"

/* DW0 bit 29: CmptCtrl. Every kernel here is native; a compacted one is not
 * what the generators make. */
#define V9X_GEN8_EU_COMPACTED ((v9x_u32)0x20000000ul)

/* DW0 bits 11-9: Gen7.5's NoDDChk 11, NoDDClr 10 and MaskCtrl 9; Gen8's
 * NibCtrl 11, NoDDChk 10 and NoDDClr 9. */
#define V9X_GEN8_EU_DW0_MOVED ((v9x_u32)0x00000e00ul)

static void v9x_gen8_ps_grf(struct v9x_hsw_eu_operand *op, v9x_u8 nr)
{
    op->file = V9X_HSW_EU_FILE_GRF;
    op->type = V9X_HSW_EU_TYPE_UD;
    op->nr = nr;
    op->vstride = V9X_HSW_EU_VSTRIDE_8;
    op->width = V9X_HSW_EU_WIDTH_8;
    op->hstride = V9X_HSW_EU_HSTRIDE_1;
}

v9x_status v9x_intel_gen8_ps_kernel_build(v9x_u32 *out, v9x_u32 capacity,
    const struct v9x_hsw_ps_desc *desc, int keyed, v9x_u32 *used)
{
    struct v9x_hsw_eu_inst inst;
    struct v9x_hsw_eu_inst op;
    unsigned char *zero;
    v9x_u32 count;
    v9x_u32 i;
    v9x_u32 j;
    int sampled = 0;

    if (out == 0 || desc == 0 || used == 0 ||
        (keyed && (capacity < 16ul ||
                   desc->stage1 != V9X_HSW_PS_STAGE1_NONE))) {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    if (v9x_intel_hsw_ps_kernel_build(out, capacity - (keyed ? 12ul : 0ul),
                                       desc, &count) != V9X_STATUS_OK) {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    /* Fill implicit-derivative coordinates for the whole pixel quad.
     * Coverage-masked PLN leaves helper lanes undefined at triangle edges;
     * the sampler then sees arbitrary gradients. Keep SEND and RT masks. */
    for (i = 0ul; i < count; i += 4ul) {
        if (v9x_intel_hsw_eu_decode(out + i, &inst) != V9X_STATUS_OK) {
            return V9X_STATUS_INVALID_ARGUMENT;
        }
        if (inst.opcode == V9X_HSW_EU_OP_PLN &&
            inst.dst.nr >= 28u && inst.dst.nr <= 31u) {
            inst.mask_disable = 1u;
            if (v9x_intel_hsw_eu_encode(&inst, out + i) != V9X_STATUS_OK) {
                return V9X_STATUS_INVALID_ARGUMENT;
            }
        }
    }
    if (keyed) {
        for (i = 0ul; i < count; i += 4ul) {
            if (v9x_intel_hsw_eu_decode(out + i, &inst) != V9X_STATUS_OK) {
                return V9X_STATUS_INVALID_ARGUMENT;
            }
            if (inst.opcode != V9X_HSW_EU_OP_SEND) {
                continue;
            }
            if (inst.sfid == V9X_HSW_SFID_SAMPLER) {
                /* One unit only: g32..35 are RGBA, g36 is otherwise unused.
                 * Gen8 PRM Vol7, SIMD8 sampler return W4.0: low eight bits
                 * are surviving pixels; every other bit is one. */
                if (sampled || inst.dst.nr != 32u ||
                    inst.exec_size != V9X_HSW_EU_EXEC_8 ||
                    ((inst.desc >> 12) & 31ul) != 0ul ||
                    ((inst.desc >> 20) & 31ul) != 4ul) {
                    return V9X_STATUS_INVALID_ARGUMENT;
                }
                inst.desc = (inst.desc & ~((31ul << 12) | (31ul << 20))) |
                             (12ul << 12) | (5ul << 20);
                if (v9x_intel_hsw_eu_encode(&inst, out + i) != V9X_STATUS_OK) {
                    return V9X_STATUS_INVALID_ARGUMENT;
                }
                sampled = 1;
            } else if (inst.sfid == V9X_HSW_SFID_DP_RC && inst.eot) {
                if (!sampled || i + 4ul != count || inst.src0.nr != 112u) {
                    return V9X_STATUS_INVALID_ARGUMENT;
                }
                /* Keep the existing colours in g112..115, prepend g0/g1
                 * in g110/111. This is the same header form as the monitor's
                 * Gen8 pixel-mask writes. Never modify original R1. */
                zero = (unsigned char *)&op;
                for (j = 0ul; j < sizeof(op); ++j) zero[j] = 0u;
                op.opcode = V9X_HSW_EU_OP_MOV;
                op.exec_size = V9X_HSW_EU_EXEC_8;
                op.mask_disable = 1u;
                op.sources = 1u;
                v9x_gen8_ps_grf(&op.dst, 110u);
                v9x_gen8_ps_grf(&op.src0, 0u);
                if (v9x_intel_hsw_eu_encode(&op, out + i) != V9X_STATUS_OK)
                    return V9X_STATUS_INVALID_ARGUMENT;
                op.dst.nr = 111u;
                op.src0.nr = 1u;
                if (v9x_intel_hsw_eu_encode(&op, out + i + 4ul) != V9X_STATUS_OK)
                    return V9X_STATUS_INVALID_ARGUMENT;
                op.opcode = V9X_HSW_EU_OP_AND;
                op.exec_size = V9X_HSW_EU_EXEC_1;
                op.sources = 2u;
                op.dst.subnr = 28u;
                op.src0.nr = 111u;
                op.src0.subnr = 28u;
                op.src0.vstride = V9X_HSW_EU_VSTRIDE_0;
                op.src0.width = V9X_HSW_EU_WIDTH_1;
                op.src0.hstride = V9X_HSW_EU_HSTRIDE_0;
                v9x_gen8_ps_grf(&op.src1, 36u);
                op.src1.vstride = V9X_HSW_EU_VSTRIDE_0;
                op.src1.width = V9X_HSW_EU_WIDTH_1;
                op.src1.hstride = V9X_HSW_EU_HSTRIDE_0;
                if (v9x_intel_hsw_eu_encode(&op, out + i + 8ul) != V9X_STATUS_OK)
                    return V9X_STATUS_INVALID_ARGUMENT;
                inst.src0.nr = 110u;
                inst.desc = (inst.desc & ~(15ul << 25)) |
                             (6ul << 25) | (1ul << 19);
                if (v9x_intel_hsw_eu_encode(&inst, out + i + 12ul) != V9X_STATUS_OK)
                    return V9X_STATUS_INVALID_ARGUMENT;
            }
        }
        if (!sampled) return V9X_STATUS_INVALID_ARGUMENT;
        count += 12ul;
    }
    if (v9x_intel_gen8_eu_translate(out, out, count / 4ul) != V9X_STATUS_OK)
        return V9X_STATUS_INVALID_ARGUMENT;
    *used = count;
    return V9X_STATUS_OK;
}

static int v9x_gen8_eu_three_source(v9x_u8 opcode)
{
    return opcode == V9X_HSW_EU_OP_MAD || opcode == V9X_HSW_EU_OP_LRP;
}

static v9x_u32 v9x_gen8_eu_dw0(const v9x_u32 g7[4])
{
    v9x_u32 dw;

    dw = g7[0] & ~V9X_GEN8_EU_DW0_MOVED;
    /* NoDDClr and NoDDChk each move down a bit. */
    dw |= ((g7[0] >> 10) & 1ul) << 9;
    dw |= ((g7[0] >> 11) & 1ul) << 10;
    return dw;
}

/* Abs (bit 0 of the modifier) then negate (bit 1), as Gen8 orders them. */
static v9x_u32 v9x_gen8_eu_mod(v9x_u8 mod)
{
    return (v9x_u32)(mod & 3u);
}

v9x_status v9x_intel_gen8_eu_encode(const struct v9x_hsw_eu_inst *inst,
                                    v9x_u32 out[4])
{
    v9x_u32 g7[4];
    v9x_u32 dw1;
    v9x_status status;

    if (inst == 0 || out == 0) {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    status = v9x_intel_hsw_eu_encode(inst, g7);
    if (status != V9X_STATUS_OK) {
        return status;
    }

    if (v9x_gen8_eu_three_source(inst->opcode)) {
        /* From the write mask up (52:49, sub-register 55:53, register
         * 63:56) DW1 is unchanged; DW2 and DW3 are the three source
         * operands, also unchanged. The low bits: flags 32 and 33, mask
         * control 34, the half-float source bits 36:35 (zero: no half
         * float here), abs/negate pairs from 37, the source type 45:43,
         * the destination type 48:46. */
        dw1 = g7[1] & 0xfffe0000ul;
        dw1 |= (v9x_u32)(inst->flag_subreg & 1u);
        dw1 |= ((v9x_u32)(inst->flag_reg & 1u)) << 1;
        dw1 |= ((v9x_u32)(inst->mask_disable & 1u)) << 2;
        dw1 |= v9x_gen8_eu_mod(inst->src0.mod) << 5;
        dw1 |= v9x_gen8_eu_mod(inst->src1.mod) << 7;
        dw1 |= v9x_gen8_eu_mod(inst->src2.mod) << 9;
        dw1 |= ((v9x_u32)(inst->src0.type & 7u)) << 11;
        dw1 |= ((v9x_u32)(inst->dst.type & 7u)) << 14;
        out[0] = v9x_gen8_eu_dw0(g7);
        out[1] = dw1;
        out[2] = g7[2];
        out[3] = g7[3];
        return V9X_STATUS_OK;
    }

    /* Two-source (and one-source and send) form. The Haswell encoder has
     * already normalised source 1 - null ARF typed as source 0 when absent,
     * an immediate UD descriptor for a send - so its file and type are read
     * back from Gen7.5's DW1 (11:10 and 14:12) rather than worked out
     * again. */
    dw1 = g7[1] & 0xffff0000ul;
    dw1 |= (g7[2] >> 25) & 1ul;                        /* flag sub-register */
    dw1 |= ((g7[2] >> 26) & 1ul) << 1;                 /* flag register */
    dw1 |= ((g7[0] >> 9) & 1ul) << 2;                  /* mask control */
    dw1 |= (g7[1] & 3ul) << 3;                         /* dst file */
    dw1 |= ((g7[1] >> 2) & 7ul) << 5;                  /* dst type */
    dw1 |= ((g7[1] >> 5) & 3ul) << 9;                  /* src0 file */
    dw1 |= ((g7[1] >> 7) & 7ul) << 11;                 /* src0 type */
    out[0] = v9x_gen8_eu_dw0(g7);
    out[1] = dw1;
    out[2] = (g7[2] & 0x01fffffful) |
             (((g7[1] >> 10) & 3ul) << 25) |           /* src1 file */
             (((g7[1] >> 12) & 7ul) << 27);            /* src1 type */
    out[3] = g7[3];
    return V9X_STATUS_OK;
}

v9x_status v9x_intel_gen8_eu_translate(const v9x_u32 *in, v9x_u32 *out,
                                       v9x_u32 instructions)
{
    struct v9x_hsw_eu_inst inst;
    v9x_u32 again[4];
    v9x_u32 index;
    v9x_u32 word;
    v9x_status status;

    if (in == 0 || out == 0) {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    for (index = 0ul; index < instructions; ++index) {
        const v9x_u32 *g7 = in + index * 4ul;

        if ((g7[0] & V9X_GEN8_EU_COMPACTED) != 0ul) {
            return V9X_STATUS_UNSUPPORTED;
        }
        status = v9x_intel_hsw_eu_decode(g7, &inst);
        if (status != V9X_STATUS_OK) {
            return status;
        }
        /* The decoder must have kept everything: re-encoding gives back the
         * same words, or the instruction has a field this path would drop. */
        status = v9x_intel_hsw_eu_encode(&inst, again);
        if (status != V9X_STATUS_OK) {
            return status;
        }
        for (word = 0ul; word < 4ul; ++word) {
            if (again[word] != g7[word]) {
                return V9X_STATUS_UNSUPPORTED;
            }
        }
        status = v9x_intel_gen8_eu_encode(&inst, out + index * 4ul);
        if (status != V9X_STATUS_OK) {
            return status;
        }
    }
    return V9X_STATUS_OK;
}
