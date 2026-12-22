/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Decode the Gen4 subset used by Voodoo2 into the existing host ALU
 * model. Check MRF transfers and descriptors before modelling a message.
 * This does not model caches, URB dispatch, scheduling or hardware math. */
static bool test_gm965;

static unsigned decode_v4(const Gen8Inst *code, unsigned count, Gen8Inst *out)
{
    unsigned n = 0;
    assert(count <= 1600);
    for (unsigned pc = 0; pc < count; ++pc) {
        const uint32_t *p = code[pc].dw;
        uint32_t a=p[0], b=p[1], c=p[2], d=p[3];
        if (a == 0x00600201 && b == 0x20200022) {
            assert(pc+3 < count);
            const uint32_t *q=code[pc+1].dw, *r=code[pc+2].dw, *s=code[pc+3].dw;
            unsigned bt=s[3]&255;
            if (c == 0x008d0000) {
                assert(q[0]==0x201 && q[1]==0x20280062 && !q[3]);
                assert(r[0]==0x00802001 && r[1]==0x20400022 && r[2]==0x008d0c00);
                assert(s[0]==0x01800031 && s[1]==0x2c801d09 && s[2]==0x008d0000 &&
                       (s[3]&~255u)==0x0238e000);
                out[n++]=gen8_send(2,100,96,GEN8_DESC_LD16(bt),0);
            } else {
                assert(c==0x008d0020 && q[0]==0x00600001 && q[1]==0x20400022);
                assert(r[0]==0x00601001 && r[1]==0x20c00022 && r[2]==q[2]+32);
                unsigned last=s[3]>>31;
                assert(s[0]==0x00800031 && s[1]==0x20001d28 && s[2]==0x008d0e00 &&
                       (s[3]&~255u)==(last?0x85a04800u:0x05a04000u));
                Gen8Src v=gen8_vec_t((q[2]>>5)&127,GEN8_TYPE_UD);
                out[n++]=gen8_inst(1,16,gen8_dst(114,0,0),v,v,(Gen8Ctl){0});
                out[n++]=gen8_send(5,0,112,GEN8_DESC_RTW16_HDR(bt,last),last);
            }
            pc+=3;
            continue;
        }
        if (a==0x00600031) {
            assert(pc+1<count && (d==0x01110001 || d==0x01110002));
            const uint32_t *q=code[++pc].dw;
            assert(q[0]==0x00601031 && q[1]==b+(1u<<21) && q[2]==c+32 && q[3]==d);
            out[n++]=gen8_inst(GEN8_OP_MATH,16,gen8_dst((b>>21)&127,0,7),
                gen8_vec((c>>5)&127),gen8_null_src(7),(Gen8Ctl){.cond=d&15});
            continue;
        }
        if (a==0x00600201 && b==0x2e000021) {
            assert(c==0x008d0000);
            Gen8Src v=gen8_vec_t(1,0);
            out[n++]=gen8_inst(1,8,gen8_dst(113,0,0),v,v,(Gen8Ctl){.nomask=1});
            continue;
        }
        if (a==0x205) {
            assert(b==0x2e002509 && c==0x600 && !d);
            out[n++]=gen8_inst(5,1,gen8_dst(113,28,2),gen8_flag(0),
                              gen8_scalar_t(1,28,2),(Gen8Ctl){.nomask=1});
            continue;
        }
        assert((a&0x00e00000)==0x00800000 && (b&3)<=1);
        assert((a&0x3000)==(((b>>2)&7)==2?0:0x2000));
        out[n++]=(Gen8Inst){{a&~0x3000u, (b&0xffff0000u)|((b&31)<<3)|((b&0x3e0)<<4),
                              c|((b&0x7c00)<<15),d}};
        /* 965 PRM 14.2.6. Force unpredictable upper bits on vector CMP
         * results. The flag register remains correct. */
        if ((a&127)==GEN8_OP_CMP && (b&3)==GEN8_GRF) {
            unsigned reg=(b>>21)&127;
            out[n++]=gen8_inst(GEN8_OP_XOR,16,gen8_dst(reg,0,GEN8_TYPE_D),
                gen8_vec_t(reg,GEN8_TYPE_D),gen8_immd(0x5a5a5a5a),(Gen8Ctl){0});
        }
    }
    return n;
}
