/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Intel 965 PRM volumes 2 and 4. Private to voodoo2_gpu.c. Operands
 * come from the shared pixel pipeline, never from guest EU code.
 * Gen4 uses a separate message register file, one 16-bit flag and
 * the low half of r0.0 as its mutable pixel mask. */
#ifndef FENIX86_VOODOO2_GEN4_H
#define FENIX86_VOODOO2_GEN4_H

static void v4_emit(G *g, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    emit(g, (Gen8Inst){{a,b,c,d}});
}

/* Record references in generated EU instructions are direct scalar K/KF
 * operands. Keep the whole instruction stream, including response reads
 * and flag producers, and upload only scalars the shader consumes. */
static void v4_constants(const G *g, uint32_t constants[3])
{
    memset(constants, 0, 3*sizeof(*constants));
    for (unsigned i = 0; i < g->n; ++i) {
        const uint32_t *p = g->code[i].dw;
        for (unsigned j = 0; j < 2; ++j) {
            if (((p[1] >> (5+5*j)) & 3) != GEN8_GRF) continue;
            unsigned src = p[2+j], r = (src >> 5) & 127;
            if (r >= REC_GRF && r < VAL_FIRST) {
                unsigned bit = (r-REC_GRF)*8 + ((src&31)/4);
                constants[bit/32] |= 1u << (bit%32);
            }
        }
    }
}

static unsigned v4_region(Gen8Src s)
{
    unsigned v = s.vstride ? 32u - __builtin_clz((unsigned)s.vstride) : 0;
    unsigned w = s.width ? 31u - __builtin_clz((unsigned)s.width) : 0;
    unsigned h = s.hstride ? 32u - __builtin_clz((unsigned)s.hstride) : 0;
    return (v << 21) | (w << 18) | (h << 16) | (s.negate << 14) |
           (s.abs << 13) | (s.reg << 5) | s.subreg;
}

static void v4_op(G *g, unsigned op, int dst, unsigned type, Gen8Src a, Gen8Src b, Gen8Ctl ctl)
{
    /* Gen4 SEL consumes a predicate. Conditional min/max on newer
     * hardware needs a separate comparison here. */
    if (op == GEN8_OP_SEL && ctl.cond) {
        v4_op(g, GEN8_OP_CMP, -1, type, a, b, ctl);
        ctl.cond = 0;
        ctl.predicate = 1;
    }
    if (op == GEN8_OP_MATH) {
        /* SIMD8 extended math messages. The second send addresses the
         * upper register explicitly. Both halves have their own results. */
        if (ctl.cond != GEN8_MATH_INV && ctl.cond != GEN8_MATH_LOG) { g->fail = true; return; }
        for (unsigned half = 0; half < 2; ++half)
            v4_emit(g, 0x00600031u | (half << 12), 0x20001fbdu | ((dst+half) << 21),
                    0x008d0000u | ((a.reg+half) << 5), 0x01110000u | ctl.cond);
        return;
    }
    bool unary = op == GEN8_OP_MOV || op == GEN8_OP_LZD ||
                 op == GEN8_OP_RNDD || op == GEN8_OP_RNDZ;
    if (unary) b = (Gen8Src){0};
    if (dst >= 128 || a.reg >= 128 || b.reg >= 128 || (!unary && a.file == GEN8_IMM) ||
        ctl.flag_sub || ctl.nomask || type > 7 || a.type > 7 || b.type > 7) {
        g->fail = true;
        return;
    }
    /* A packed coordinate add fills a single GRF. Other destinations
     * occupy two GRFs, with interleaved W sources for integer multiply. */
    unsigned control = type == GEN8_TYPE_UW ? 0x00800000u : 0x00802000u;
    unsigned destination = dst < 0 ? 0 : (1u | ((unsigned)dst << 21));
    unsigned fields = 0x20000000u | destination | (type << 2) |
                      (a.file << 5) | (a.type << 7) | (b.file << 10) | (b.type << 12);
    unsigned last = a.file == GEN8_IMM ? a.value : b.file == GEN8_IMM ? b.value : v4_region(b);
    v4_emit(g, control | op | (ctl.predicate << 16) | (ctl.pred_inv << 20) |
            (ctl.cond << 24) | ((unsigned)ctl.saturate << 31), fields,
            a.file == GEN8_IMM ? 0 : v4_region(a), last);
    /* 965 PRM vol. 4, 14.2.6. CMP defines only bit zero of each lane.
     * The common pipeline consumes full 0/-1 masks, including for
     * rejecting pixels and rotating stipple. Flag-only compares have
     * no vector result to normalize. */
    if (op == GEN8_OP_CMP && dst >= 0) {
        Gen8Src v = gen8_vec_t(dst, GEN8_TYPE_D);
        v4_op(g, GEN8_OP_SHL, dst, GEN8_TYPE_D, v, gen8_immd(31), (Gen8Ctl){0});
        v4_op(g, GEN8_OP_ASR, dst, GEN8_TYPE_D, v, gen8_immd(31), (Gen8Ctl){0});
    }
}

/* SIMD16 buffer ld, UINT32 return. Only U is present. The sampler
 * header's coordinate offsets must be zero, even after an RT write. */
static void v4_load(G *g, unsigned bt)
{
    if (bt < V2G_BT_FB || bt > V2G_BT_DATA4) { g->fail = true; return; }
    v4_emit(g, 0x00600201, 0x20200022, 0x008d0000, 0);
    v4_emit(g, 0x00000201, 0x20280062, 0, 0);
    v4_emit(g, 0x00802001, 0x20400022, 0x008d0000 | (LD_MSG << 5), 0);
    v4_emit(g, 0x01800031, 0x20001d09 | (LD_ANSWER << 21), 0x008d0000, 0x0238e000 | bt);
}

static void v4_store(G *g, unsigned binding, int value, bool last)
{
    /* Single R16_UINT target. The remaining channels are ignored.
     * Message order is r0, r1, R0, G0, B0, A0, R1, G1, B1, A1. */
    v4_emit(g, 0x00600201, 0x20200022, 0x008d0020, 0);
    v4_emit(g, 0x00600001, 0x20400022, 0x008d0000 | (value << 5), 0);
    v4_emit(g, 0x00601001, 0x20c00022, 0x008d0000 | ((value+1) << 5), 0);
    v4_emit(g, 0x00800031, 0x20001d28, 0x008d0000 | (RT_MSG << 5),
            (last ? 0x85a04800u : 0x05a04000u) | binding);
}

static bool v4_targets(G *g, int result, int alive, int color, int aux)
{
    /* Keep the original dispatch mask for scoreboard retirement. Send
     * reasons for rejected fragments before narrowing the write mask. */
    v4_emit(g, 0x00600201, 0x20000021 | (RT_MSG << 21), 0x008d0000, 0);
    if (result >= 0) v4_store(g, V2G_BT_FRAGMENT, result, false);
    Gen8Ctl test = { .cond = GEN8_COND_NZ };
    v4_op(g, GEN8_OP_CMP, -1, GEN8_TYPE_D, gen8_vec_t(alive, GEN8_TYPE_D), gen8_immd(0), test);
    /* and (1) r112.0:uw f0.0:uw r0.0:uw { NoMask } */
    v4_emit(g, 0x00000205, 0x20002509 | (RT_MSG << 21), 0x00000600, 0);
    if (color >= 0) v4_store(g, V2G_BT_COLOR, color, aux < 0);
    if (aux >= 0) v4_store(g, V2G_BT_AUX, aux, true);
    return !g->fail && (color >= 0 || aux >= 0);
}
#endif
