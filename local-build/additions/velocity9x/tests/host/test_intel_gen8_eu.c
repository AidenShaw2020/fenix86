#include <stdio.h>

#include "velocity9x/intel_gen8_eu.h"

static unsigned int failures = 0u;

#define CHECK(expression) do { \
    if (!(expression)) { \
        printf("FAIL %s:%u: %s\n", __FILE__, (unsigned int)__LINE__, #expression); \
        ++failures; \
    } \
} while (0)

/*
 * Two kinds of expectation.
 *
 * The align1 cases are the words wyseDOS's gen8_asm.c emits for the same
 * instructions, the encoder whose PLN, send, MOV, ADD and MUL kernels drew
 * pixel-exact on the Wyse 3040's Cherryview GPU (wyseDOS ledger,
 * 2026-11-08). Where the two encoders choose differently for a field the
 * hardware ignores, the expected word is gen8_asm's with that field changed,
 * and the comment says which: an absent source 1 is typed like source 0 here
 * (the Haswell encoder's "Non-present Operands" rule) where gen8_asm leaves
 * it zero, and a send's descriptor immediate is UD here and D there.
 *
 * The align16 and three-source cases are set field by field from Mesa
 * elk_inst.h's Gen8 column by v9x_set below, independently of the encoder.
 */

static void v9x_clear(struct v9x_hsw_eu_inst *inst)
{
    unsigned char *bytes = (unsigned char *)inst;
    unsigned int index;

    for (index = 0u; index < sizeof(*inst); ++index) {
        bytes[index] = 0u;
    }
}

static void v9x_grf(struct v9x_hsw_eu_operand *op, v9x_u8 nr, v9x_u8 type)
{
    op->file = V9X_HSW_EU_FILE_GRF;
    op->type = type;
    op->nr = nr;
    op->subnr = 0u;
    op->vstride = V9X_HSW_EU_VSTRIDE_8;
    op->width = V9X_HSW_EU_WIDTH_8;
    op->hstride = V9X_HSW_EU_HSTRIDE_1;
}

static void v9x_set(v9x_u32 inst[4], unsigned int high, unsigned int low,
                    v9x_u32 value)
{
    unsigned int bit;

    for (bit = low; bit <= high; ++bit) {
        if (((value >> (bit - low)) & 1ul) != 0ul) {
            inst[bit / 32u] |= 1ul << (bit % 32u);
        }
    }
}

static int v9x_same(const v9x_u32 a[4], v9x_u32 w0, v9x_u32 w1, v9x_u32 w2,
                    v9x_u32 w3)
{
    return a[0] == w0 && a[1] == w1 && a[2] == w2 && a[3] == w3;
}

/* pln(16) g113<1>:F g6.0<0,1,0>:F g2<8,8,1>:F, and the g7.16 plane. */
static void test_pln(void)
{
    struct v9x_hsw_eu_inst inst;
    v9x_u32 out[4];

    v9x_clear(&inst);
    inst.opcode = V9X_HSW_EU_OP_PLN;
    inst.exec_size = V9X_HSW_EU_EXEC_16;
    v9x_grf(&inst.dst, 113u, V9X_HSW_EU_TYPE_F);
    v9x_grf(&inst.src0, 6u, V9X_HSW_EU_TYPE_F);
    inst.src0.vstride = V9X_HSW_EU_VSTRIDE_0;
    inst.src0.width = V9X_HSW_EU_WIDTH_1;
    inst.src0.hstride = V9X_HSW_EU_HSTRIDE_0;
    v9x_grf(&inst.src1, 2u, V9X_HSW_EU_TYPE_F);
    CHECK(v9x_intel_gen8_eu_encode(&inst, out) == V9X_STATUS_OK);
    CHECK(v9x_same(out, 0x0080005aul, 0x2e203ae8ul, 0x3a0000c0ul,
                   0x008d0040ul));

    inst.dst.nr = 119u;
    inst.src0.nr = 7u;
    inst.src0.subnr = 16u;
    CHECK(v9x_intel_gen8_eu_encode(&inst, out) == V9X_STATUS_OK);
    CHECK(v9x_same(out, 0x0080005aul, 0x2ee03ae8ul, 0x3a0000f0ul,
                   0x008d0040ul));
}

/* send(16) null g113 RT write, EOT; send(16) g20:UW g30 sample. */
static void test_send(void)
{
    struct v9x_hsw_eu_inst inst;
    v9x_u32 out[4];

    v9x_clear(&inst);
    inst.opcode = V9X_HSW_EU_OP_SEND;
    inst.exec_size = V9X_HSW_EU_EXEC_16;
    inst.sfid = V9X_HSW_SFID_DP_RC;
    inst.eot = 1u;
    inst.desc = 0x10031000ul;
    inst.dst.file = V9X_HSW_EU_FILE_ARF;
    inst.dst.type = V9X_HSW_EU_TYPE_UW;
    inst.dst.hstride = V9X_HSW_EU_HSTRIDE_1;
    v9x_grf(&inst.src0, 113u, V9X_HSW_EU_TYPE_F);
    CHECK(v9x_intel_gen8_eu_encode(&inst, out) == V9X_STATUS_OK);
    /* gen8_asm: DW2 0e8d0e20, its descriptor typed D. */
    CHECK(v9x_same(out, 0x05800031ul, 0x20003a40ul, 0x068d0e20ul,
                   0x90031000ul));

    v9x_clear(&inst);
    inst.opcode = V9X_HSW_EU_OP_SEND;
    inst.exec_size = V9X_HSW_EU_EXEC_16;
    inst.sfid = V9X_HSW_SFID_SAMPLER;
    inst.desc = 0x08840001ul;
    v9x_grf(&inst.dst, 20u, V9X_HSW_EU_TYPE_UW);
    v9x_grf(&inst.src0, 30u, V9X_HSW_EU_TYPE_F);
    CHECK(v9x_intel_gen8_eu_encode(&inst, out) == V9X_STATUS_OK);
    /* gen8_asm: DW2 0e8d03c0, its descriptor typed D. */
    CHECK(v9x_same(out, 0x02800031ul, 0x22803a48ul, 0x068d03c0ul,
                   0x08840001ul));
}

/* mov(16), add(8) with an immediate, saturated, mul(16), and a NoMask
 * mov(8) of an immediate into a sub-register. */
static void test_alu(void)
{
    struct v9x_hsw_eu_inst inst;
    v9x_u32 out[4];

    v9x_clear(&inst);
    inst.opcode = V9X_HSW_EU_OP_MOV;
    inst.exec_size = V9X_HSW_EU_EXEC_16;
    v9x_grf(&inst.dst, 10u, V9X_HSW_EU_TYPE_F);
    v9x_grf(&inst.src0, 2u, V9X_HSW_EU_TYPE_F);
    CHECK(v9x_intel_gen8_eu_encode(&inst, out) == V9X_STATUS_OK);
    /* gen8_asm: DW2 008d0040, the absent source 1 untyped. */
    CHECK(v9x_same(out, 0x00800001ul, 0x21403ae8ul, 0x388d0040ul, 0ul));

    v9x_clear(&inst);
    inst.opcode = V9X_HSW_EU_OP_ADD;
    inst.exec_size = V9X_HSW_EU_EXEC_8;
    inst.saturate = 1u;
    v9x_grf(&inst.dst, 20u, V9X_HSW_EU_TYPE_F);
    v9x_grf(&inst.src0, 3u, V9X_HSW_EU_TYPE_F);
    inst.src1.file = V9X_HSW_EU_FILE_IMM;
    inst.src1.type = V9X_HSW_EU_TYPE_F;
    inst.src1.imm = 0x3f800000ul;
    CHECK(v9x_intel_gen8_eu_encode(&inst, out) == V9X_STATUS_OK);
    CHECK(v9x_same(out, 0x80600040ul, 0x22803ae8ul, 0x3e8d0060ul,
                   0x3f800000ul));

    v9x_clear(&inst);
    inst.opcode = V9X_HSW_EU_OP_MUL;
    inst.exec_size = V9X_HSW_EU_EXEC_16;
    v9x_grf(&inst.dst, 40u, V9X_HSW_EU_TYPE_F);
    v9x_grf(&inst.src0, 30u, V9X_HSW_EU_TYPE_F);
    v9x_grf(&inst.src1, 20u, V9X_HSW_EU_TYPE_F);
    CHECK(v9x_intel_gen8_eu_encode(&inst, out) == V9X_STATUS_OK);
    CHECK(v9x_same(out, 0x00800041ul, 0x25003ae8ul, 0x3a8d03c0ul,
                   0x008d0280ul));

    v9x_clear(&inst);
    inst.opcode = V9X_HSW_EU_OP_MOV;
    inst.exec_size = V9X_HSW_EU_EXEC_8;
    inst.mask_disable = 1u;
    v9x_grf(&inst.dst, 4u, V9X_HSW_EU_TYPE_UD);
    inst.dst.subnr = 4u;
    inst.src0.file = V9X_HSW_EU_FILE_IMM;
    inst.src0.type = V9X_HSW_EU_TYPE_UD;
    inst.src0.imm = 0x12345678ul;
    CHECK(v9x_intel_gen8_eu_encode(&inst, out) == V9X_STATUS_OK);
    /* NoMask at bit 34, not DW0 bit 9 as on Gen7.5. */
    CHECK(v9x_same(out, 0x00600001ul, 0x2084060cul, 0ul, 0x12345678ul));
}

/* Predicated, flag f1.1, cmp with a conditional modifier, align1: the flag
 * selection moves from DW2 26:25 to 33:32. */
static void test_flags(void)
{
    struct v9x_hsw_eu_inst inst;
    v9x_u32 out[4];
    v9x_u32 want[4] = { 0ul, 0ul, 0ul, 0ul };

    v9x_clear(&inst);
    inst.opcode = V9X_HSW_EU_OP_CMP;
    inst.exec_size = V9X_HSW_EU_EXEC_8;
    inst.cond_mod = 4u;
    inst.pred_ctrl = 1u;
    inst.pred_inv = 1u;
    inst.flag_reg = 1u;
    inst.flag_subreg = 1u;
    inst.dst.file = V9X_HSW_EU_FILE_ARF;
    inst.dst.type = V9X_HSW_EU_TYPE_F;
    inst.dst.hstride = V9X_HSW_EU_HSTRIDE_1;
    v9x_grf(&inst.src0, 5u, V9X_HSW_EU_TYPE_F);
    v9x_grf(&inst.src1, 6u, V9X_HSW_EU_TYPE_F);
    CHECK(v9x_intel_gen8_eu_encode(&inst, out) == V9X_STATUS_OK);

    v9x_set(want, 6u, 0u, V9X_HSW_EU_OP_CMP);
    v9x_set(want, 19u, 16u, 1ul);
    v9x_set(want, 20u, 20u, 1ul);
    v9x_set(want, 23u, 21u, V9X_HSW_EU_EXEC_8);
    v9x_set(want, 27u, 24u, 4ul);
    v9x_set(want, 32u, 32u, 1ul);                     /* flag_subreg_nr */
    v9x_set(want, 33u, 33u, 1ul);                     /* flag_reg_nr */
    v9x_set(want, 36u, 35u, V9X_HSW_EU_FILE_ARF);
    v9x_set(want, 40u, 37u, V9X_HSW_EU_TYPE_F);
    v9x_set(want, 42u, 41u, V9X_HSW_EU_FILE_GRF);
    v9x_set(want, 46u, 43u, V9X_HSW_EU_TYPE_F);
    v9x_set(want, 62u, 61u, V9X_HSW_EU_HSTRIDE_1);
    v9x_set(want, 76u, 69u, 5ul);
    v9x_set(want, 81u, 80u, V9X_HSW_EU_HSTRIDE_1);
    v9x_set(want, 84u, 82u, V9X_HSW_EU_WIDTH_8);
    v9x_set(want, 88u, 85u, V9X_HSW_EU_VSTRIDE_8);
    v9x_set(want, 90u, 89u, V9X_HSW_EU_FILE_GRF);
    v9x_set(want, 94u, 91u, V9X_HSW_EU_TYPE_F);
    v9x_set(want, 108u, 101u, 6ul);
    v9x_set(want, 113u, 112u, V9X_HSW_EU_HSTRIDE_1);
    v9x_set(want, 116u, 114u, V9X_HSW_EU_WIDTH_8);
    v9x_set(want, 120u, 117u, V9X_HSW_EU_VSTRIDE_8);
    CHECK(v9x_same(out, want[0], want[1], want[2], want[3]));
}

/* dp4(8) g12.x:F g5.xyzw:F -g6.yxwz:F, align16. */
static void test_align16(void)
{
    struct v9x_hsw_eu_inst inst;
    v9x_u32 out[4];
    v9x_u32 want[4] = { 0ul, 0ul, 0ul, 0ul };

    v9x_clear(&inst);
    inst.opcode = V9X_HSW_EU_OP_DP4;
    inst.exec_size = V9X_HSW_EU_EXEC_8;
    inst.align16 = 1u;
    v9x_grf(&inst.dst, 12u, V9X_HSW_EU_TYPE_F);
    inst.dst.chan = 0x1u;
    v9x_grf(&inst.src0, 5u, V9X_HSW_EU_TYPE_F);
    inst.src0.vstride = V9X_HSW_EU_VSTRIDE_4;
    inst.src0.chan = V9X_HSW_EU_SWIZZLE_XYZW;
    v9x_grf(&inst.src1, 6u, V9X_HSW_EU_TYPE_F);
    inst.src1.vstride = V9X_HSW_EU_VSTRIDE_4;
    inst.src1.subnr = 16u;
    inst.src1.mod = V9X_HSW_EU_MOD_NEG;
    inst.src1.chan = 0xb1u;                            /* y x w z */
    CHECK(v9x_intel_gen8_eu_encode(&inst, out) == V9X_STATUS_OK);

    v9x_set(want, 6u, 0u, V9X_HSW_EU_OP_DP4);
    v9x_set(want, 8u, 8u, 1ul);                       /* access_mode */
    v9x_set(want, 23u, 21u, V9X_HSW_EU_EXEC_8);
    v9x_set(want, 36u, 35u, V9X_HSW_EU_FILE_GRF);
    v9x_set(want, 40u, 37u, V9X_HSW_EU_TYPE_F);
    v9x_set(want, 42u, 41u, V9X_HSW_EU_FILE_GRF);
    v9x_set(want, 46u, 43u, V9X_HSW_EU_TYPE_F);
    v9x_set(want, 51u, 48u, 0x1ul);                   /* da16_writemask */
    v9x_set(want, 60u, 53u, 12ul);
    v9x_set(want, 62u, 61u, V9X_HSW_EU_HSTRIDE_1);    /* "must be 01" */
    v9x_set(want, 65u, 64u, 0ul);                     /* src0 swizzle x */
    v9x_set(want, 67u, 66u, 1ul);                     /* y */
    v9x_set(want, 76u, 69u, 5ul);
    v9x_set(want, 81u, 80u, 2ul);                     /* z */
    v9x_set(want, 83u, 82u, 3ul);                     /* w */
    v9x_set(want, 88u, 85u, V9X_HSW_EU_VSTRIDE_4);
    v9x_set(want, 90u, 89u, V9X_HSW_EU_FILE_GRF);
    v9x_set(want, 94u, 91u, V9X_HSW_EU_TYPE_F);
    v9x_set(want, 97u, 96u, 1ul);                     /* src1 swizzle y */
    v9x_set(want, 99u, 98u, 0ul);                     /* x */
    v9x_set(want, 100u, 100u, 1ul);                   /* da16 subreg */
    v9x_set(want, 108u, 101u, 6ul);
    v9x_set(want, 110u, 110u, 1ul);                   /* negate */
    v9x_set(want, 113u, 112u, 3ul);                   /* w */
    v9x_set(want, 115u, 114u, 2ul);                   /* z */
    v9x_set(want, 120u, 117u, V9X_HSW_EU_VSTRIDE_4);
    CHECK(v9x_same(out, want[0], want[1], want[2], want[3]));
}

/* mad(8) g10.xyzw:F g2:F -g3:F |g4.w|:F, align16, NoMask, flag f0.1. */
static void test_three_source(void)
{
    struct v9x_hsw_eu_inst inst;
    v9x_u32 out[4];
    v9x_u32 want[4] = { 0ul, 0ul, 0ul, 0ul };

    v9x_clear(&inst);
    inst.opcode = V9X_HSW_EU_OP_MAD;
    inst.exec_size = V9X_HSW_EU_EXEC_8;
    inst.align16 = 1u;
    inst.mask_disable = 1u;
    inst.flag_subreg = 1u;
    v9x_grf(&inst.dst, 10u, V9X_HSW_EU_TYPE3_F);
    inst.dst.chan = 0xfu;
    v9x_grf(&inst.src0, 2u, V9X_HSW_EU_TYPE3_F);
    inst.src0.chan = V9X_HSW_EU_SWIZZLE_XYZW;
    v9x_grf(&inst.src1, 3u, V9X_HSW_EU_TYPE3_F);
    inst.src1.chan = V9X_HSW_EU_SWIZZLE_XYZW;
    inst.src1.mod = V9X_HSW_EU_MOD_NEG;
    v9x_grf(&inst.src2, 4u, V9X_HSW_EU_TYPE3_F);
    inst.src2.chan = 0xffu;                            /* w w w w */
    inst.src2.subnr = 8u;
    inst.src2.mod = V9X_HSW_EU_MOD_ABS;
    CHECK(v9x_intel_gen8_eu_encode(&inst, out) == V9X_STATUS_OK);

    v9x_set(want, 6u, 0u, V9X_HSW_EU_OP_MAD);
    v9x_set(want, 8u, 8u, 1ul);
    v9x_set(want, 23u, 21u, V9X_HSW_EU_EXEC_8);
    v9x_set(want, 32u, 32u, 1ul);                     /* flag_subreg_nr */
    v9x_set(want, 34u, 34u, 1ul);                     /* mask_control */
    v9x_set(want, 40u, 40u, 1ul);                     /* src1 negate */
    v9x_set(want, 41u, 41u, 1ul);                     /* src2 abs */
    v9x_set(want, 52u, 49u, 0xful);                   /* writemask */
    v9x_set(want, 63u, 56u, 10ul);
    v9x_set(want, 72u, 65u, V9X_HSW_EU_SWIZZLE_XYZW);
    v9x_set(want, 83u, 76u, 2ul);
    v9x_set(want, 93u, 86u, V9X_HSW_EU_SWIZZLE_XYZW);
    v9x_set(want, 104u, 97u, 3ul);
    v9x_set(want, 114u, 107u, 0xfful);
    v9x_set(want, 117u, 115u, 2ul);                   /* src2 subreg / 4 */
    v9x_set(want, 125u, 118u, 4ul);
    CHECK(v9x_same(out, want[0], want[1], want[2], want[3]));

    /* Source and destination types (D) land at 45:43 and 48:46. */
    inst.dst.type = V9X_HSW_EU_TYPE3_D;
    inst.src0.type = V9X_HSW_EU_TYPE3_D;
    CHECK(v9x_intel_gen8_eu_encode(&inst, out) == V9X_STATUS_OK);
    v9x_set(want, 45u, 43u, V9X_HSW_EU_TYPE3_D);
    v9x_set(want, 48u, 46u, V9X_HSW_EU_TYPE3_D);
    CHECK(v9x_same(out, want[0], want[1], want[2], want[3]));
}

/* What the Haswell encoder refuses, this refuses. */
static void test_refusals(void)
{
    struct v9x_hsw_eu_inst inst;
    v9x_u32 out[4];
    v9x_u32 compacted[4] = { 0x20000001ul, 0ul, 0ul, 0ul };

    v9x_clear(&inst);
    inst.opcode = 0x7fu;
    CHECK(v9x_intel_gen8_eu_encode(&inst, out) == V9X_STATUS_UNSUPPORTED);
    CHECK(v9x_intel_gen8_eu_encode(0, out) == V9X_STATUS_INVALID_ARGUMENT);
    CHECK(v9x_intel_gen8_eu_translate(compacted, out, 1ul) ==
          V9X_STATUS_UNSUPPORTED);
}

/*
 * Every texture-stage kernel the Haswell generator makes translates, and
 * each translated instruction is the Gen8 encoding of the decoded original
 * - which the translation only allows when the decoder lost nothing.
 */
static void test_translate_generator(void)
{
    static v9x_u32 g7[1024];
    static v9x_u32 g8[1024];
    struct v9x_hsw_ps_desc desc;
    struct v9x_hsw_eu_inst inst;
    v9x_u32 used;
    v9x_u32 one[4];
    v9x_u32 index;
    unsigned int stage0;
    unsigned int stage1;
    unsigned int extra;
    unsigned int kernels = 0u;
    unsigned int instructions = 0u;
    int ok;

    for (stage0 = 0u; stage0 <= V9X_HSW_PS_STAGE0_LAST; ++stage0) {
        for (stage1 = 0u; stage1 <= V9X_HSW_PS_STAGE1_LAST; ++stage1) {
            for (extra = 0u; extra < 4u; ++extra) {
                desc.stage0 = (v9x_u8)stage0;
                desc.stage1 = (v9x_u8)stage1;
                desc.fog = (v9x_u8)(extra & 1u);
                desc.specular = (v9x_u8)(extra >> 1);
                desc.fog_rgb[0] = 0x3e800000ul;
                desc.fog_rgb[1] = 0x3f000000ul;
                desc.fog_rgb[2] = 0x3f400000ul;
                if (v9x_intel_hsw_ps_kernel_build(g7, 1024ul, &desc, &used) !=
                    V9X_STATUS_OK) {
                    continue;
                }
                ++kernels;
                CHECK((used % 4ul) == 0ul);
                CHECK(v9x_intel_gen8_eu_translate(g7, g8, used / 4ul) ==
                      V9X_STATUS_OK);
                ok = 1;
                for (index = 0ul; index < used / 4ul; ++index) {
                    if (v9x_intel_hsw_eu_decode(g7 + index * 4ul, &inst) !=
                            V9X_STATUS_OK ||
                        v9x_intel_gen8_eu_encode(&inst, one) !=
                            V9X_STATUS_OK ||
                        !v9x_same(g8 + index * 4ul, one[0], one[1], one[2],
                                  one[3]) ||
                        /* opcode, exec size, predication, condition */
                        (g8[index * 4ul] & 0xfffff1fful) !=
                            (g7[index * 4ul] & 0xfffff1fful)) {
                        ok = 0;
                    }
                }
                CHECK(ok);
                /* In place gives the same words. */
                CHECK(v9x_intel_gen8_eu_translate(g7, g7, used / 4ul) ==
                      V9X_STATUS_OK);
                for (index = 0ul; index < used; ++index) {
                    if (g7[index] != g8[index]) {
                        ok = 0;
                    }
                }
                CHECK(ok);
                instructions += (unsigned int)(used / 4ul);
            }
        }
    }
    CHECK(kernels > 100u);
    printf("  gen8 translate: %u texture-stage kernels, %u instructions\n",
           kernels, instructions);

    CHECK(v9x_intel_hsw_vs_kernel_position(g7, 1024ul, &used) ==
          V9X_STATUS_OK);
    CHECK(v9x_intel_gen8_eu_translate(g7, g8, used / 4ul) == V9X_STATUS_OK);
}

/* Implicit derivatives read the other pixels in a 2x2 quad, including
 * helpers outside the triangle. Both UV payload registers must be filled
 * without coverage masking; the sampler and RT writes keep their masks. */
static void test_sampler_helper_coordinates(void)
{
    struct v9x_hsw_ps_desc desc;
    v9x_u32 code[256];
    v9x_u32 used;
    v9x_u32 i;
    unsigned int coordinates = 0u;
    unsigned int sends = 0u;

    desc.stage0 = V9X_HSW_PS_TEXTURE;
    desc.stage1 = V9X_HSW_PS_STAGE1_NONE;
    desc.fog = desc.specular = 0u;
    desc.fog_rgb[0] = desc.fog_rgb[1] = desc.fog_rgb[2] = 0ul;
    CHECK(v9x_intel_gen8_ps_kernel_build(code, 256ul, &desc, 0, &used) ==
          V9X_STATUS_OK);
    for (i = 0ul; i < used; i += 4ul) {
        if ((code[i] & 127ul) == V9X_HSW_EU_OP_PLN) {
            CHECK((code[i + 1ul] & (1ul << 2)) != 0ul);
            ++coordinates;
        }
        if ((code[i] & 127ul) == V9X_HSW_EU_OP_SEND) {
            CHECK((code[i + 1ul] & (1ul << 2)) == 0ul);
            ++sends;
        }
    }
    CHECK(coordinates == 2u && sends == 2u);
}

static void test_keyed_kernel(void)
{
    v9x_u32 plain[256];
    v9x_u32 keyed[256];
    v9x_u32 used;
    v9x_u32 plain_used;
    v9x_u32 i;
    v9x_u32 samples;
    struct v9x_hsw_ps_desc desc;

    desc.stage0 = V9X_HSW_PS_TEXTURE;
    desc.stage1 = V9X_HSW_PS_STAGE1_NONE;
    desc.fog = 0u;
    desc.specular = 0u;
    desc.fog_rgb[0] = desc.fog_rgb[1] = desc.fog_rgb[2] = 0ul;
    CHECK(v9x_intel_hsw_ps_kernel_build(plain, 256ul, &desc, &plain_used) ==
          V9X_STATUS_OK);
    CHECK(v9x_intel_gen8_eu_translate(plain, plain, plain_used / 4ul) ==
          V9X_STATUS_OK);
    CHECK(v9x_intel_gen8_ps_kernel_build(keyed, 256ul, &desc, 0, &used) ==
          V9X_STATUS_OK);
    CHECK(used == plain_used);
    for (i = 0ul; i < used; ++i) {
        v9x_u32 expected = plain[i];
        if ((i % 4ul) == 1ul &&
            (plain[i - 1ul] & 127ul) == V9X_HSW_EU_OP_PLN) {
            expected |= 1ul << 2;
        }
        CHECK(keyed[i] == expected);
    }
    CHECK(v9x_intel_gen8_ps_kernel_build(keyed, 256ul, &desc, 1, &used) ==
          V9X_STATUS_OK);
    CHECK(used == plain_used + 12ul);
    samples = 0ul;
    for (i = 0ul; i < used; i += 4ul) {
        if ((keyed[i] & 127ul) == V9X_HSW_EU_OP_SEND &&
            ((keyed[i] >> 24) & 15ul) == V9X_HSW_SFID_SAMPLER) {
            CHECK(((keyed[i + 3] >> 12) & 31ul) == 12ul);
            CHECK(((keyed[i + 3] >> 20) & 31ul) == 5ul);
            ++samples;
        }
    }
    CHECK(samples == 1ul);
    /* The two copied header GRFs, scalar AND of R1.7 with g36.0, then
     * RT write from g110 (two header plus four colour GRFs). */
    CHECK((keyed[used - 16ul] & 127ul) == V9X_HSW_EU_OP_MOV);
    CHECK(((keyed[used - 15ul] >> 21) & 255ul) == 110ul);
    CHECK(((keyed[used - 11ul] >> 21) & 255ul) == 111ul);
    CHECK((keyed[used - 8ul] & 127ul) == V9X_HSW_EU_OP_AND);
    CHECK(((keyed[used - 7ul] >> 16) & 31ul) == 28ul);
    CHECK(((keyed[used - 6ul] >> 5) & 255ul) == 111ul);
    CHECK((keyed[used - 6ul] & 31ul) == 28ul);
    CHECK(((keyed[used - 5ul] >> 5) & 255ul) == 36ul);
    CHECK(((keyed[used - 2ul] >> 5) & 255ul) == 110ul);
    CHECK(((keyed[used - 1ul] >> 25) & 15ul) == 6ul);
    CHECK((keyed[used - 1ul] & (1ul << 19)) != 0ul);
    CHECK(v9x_intel_gen8_ps_kernel_build(keyed, plain_used + 11ul,
                                          &desc, 1, &used) != V9X_STATUS_OK);
    desc.stage0 = V9X_HSW_PS_DIFFUSE;
    CHECK(v9x_intel_gen8_ps_kernel_build(keyed, 256ul, &desc, 1, &used) !=
          V9X_STATUS_OK);
}

unsigned int v9x_run_intel_gen8_eu_tests(void)
{
    failures = 0u;
    test_pln();
    test_send();
    test_alu();
    test_flags();
    test_align16();
    test_three_source();
    test_refusals();
    test_translate_generator();
    test_keyed_kernel();
    test_sampler_helper_coordinates();
    return failures;
}
