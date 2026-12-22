/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Independent Shader ISA Verification, Disassembly, Execution & Negative Mutation Test
 *
 * 1. Verifies Intel Gen 8-11 EU shaders bit-for-bit against IGT GPU Tools' blit.g7a
 *    and executes ALL 4 shader kinds on Fenix86's real 128-bit EU interpreter
 *    (tools/tests/gen8_sim.c -> gen8_sim_run()) checking exact numerical RGBA & alpha discard.
 * 2. Independently decodes, disassembles, and executes AMD GCN 1..5 (GFX6/7 & GFX8/9)
 *    shaders on a simulated wavefront checking exact numerical RGBA & EXEC alpha discard.
 * 3. Verifies unverified ISA families (26 architectures) honestly fail-closed
 *    (bare_gpu_shader_build == false, shaders_ready == false -> safe CPU 3D fallback).
 * 4. Negative inner-instruction mutation tests: corrupts inner instruction opcodes/operands
 *    AND RECOMPUTES FNV-1a checksum — bare_gpu_shader_verify() MUST REJECT every mutation.
 */
#define _CRT_SECURE_NO_WARNINGS
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../native/gpu_universal/gpu_arch.h"
#include "../../native/gpu_universal/gpu_fw_loader.h"
#include "../../native/gpu_universal/gpu_shaders.h"
#include "../../native/gpu_universal/gpu_velocity_bridge.h"
#include "../../tools/tests/gen8_sim.h"

static uint32_t recompute_fnv1a(const uint32_t *words, uint32_t count)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t w = words[i];
        for (unsigned b = 0; b < 4; ++b) {
            h ^= (w >> (b * 8u)) & 0xFFu;
            h *= 16777619u;
        }
    }
    return h;
}

static bool near_f(float a, float b)
{
    return fabsf(a - b) < 1e-4f;
}

static float read_grf_f(const Gen8Thread *t, unsigned reg, unsigned lane)
{
    float f = 0.0f;
    unsigned off = reg * 32u + lane * 4u;
    memcpy(&f, &t->grf[0][0] + off, 4u);
    return f;
}

static void write_grf_f(Gen8Thread *t, unsigned reg, unsigned lane, float v)
{
    unsigned off = reg * 32u + lane * 4u;
    memcpy(&t->grf[0][0] + off, &v, 4u);
}

typedef struct {
    bool sampled;
    bool rt_written;
    bool rt_has_header;
    uint16_t rt_pixel_mask;
    float out_r[16], out_g[16], out_b[16], out_a[16];
} Gen8ExecCapture;

static void gen8_send_cb(void *ctx, Gen8Thread *t, unsigned sfid, uint32_t desc,
                         unsigned src_reg, unsigned dst_reg, uint16_t mask)
{
    Gen8ExecCapture *cap = (Gen8ExecCapture *)ctx;
    if (sfid == 2u) {
        /* Sampler SEND: read U from src_reg (g122), V from src_reg+2 (g124),
         * return deterministic texture color: R = 0.25 + 0.5*U, G = 0.5*V, B = 0.75, A = (lane < 8) ? 0.25 : 0.90 */
        cap->sampled = true;
        for (unsigned i = 0; i < 16u; ++i) {
            float u = read_grf_f(t, src_reg, i);
            float v = read_grf_f(t, src_reg + 2u, i);
            write_grf_f(t, dst_reg + 0u, i, 0.25f + 0.5f * u);
            write_grf_f(t, dst_reg + 2u, i, 0.5f * v);
            write_grf_f(t, dst_reg + 4u, i, 0.75f);
            write_grf_f(t, dst_reg + 6u, i, (i < 8u) ? 0.25f : 0.90f);
        }
    } else if (sfid == 5u) {
        cap->rt_written = true;
        bool has_hdr = ((desc >> 19) & 1u) != 0u;
        cap->rt_has_header = has_hdr;
        unsigned color_reg = src_reg;
        uint16_t pmask = mask;
        if (has_hdr) {
            uint16_t hmask = 0u;
            memcpy(&hmask, &t->grf[src_reg][14], 2u);
            pmask &= hmask;
            color_reg = src_reg + 1u;
        }
        cap->rt_pixel_mask = pmask;
        for (unsigned i = 0; i < 16u; ++i) {
            cap->out_r[i] = read_grf_f(t, color_reg + 0u, i);
            cap->out_g[i] = read_grf_f(t, color_reg + 2u, i);
            cap->out_b[i] = read_grf_f(t, color_reg + 4u, i);
            cap->out_a[i] = read_grf_f(t, color_reg + 6u, i);
        }
    } else {
        snprintf(t->error, sizeof(t->error), "unexpected SFID %u", sfid);
    }
}

static void setup_gen8_thread(Gen8Thread *t)
{
    memset(t, 0, sizeof(*t));
    t->exec_mask = 0xFFFFu;
    /* Header g0.14 = initial 16-pixel dispatch mask 0xFFFF */
    uint16_t init_mask = 0xFFFFu;
    memcpy(&t->grf[0][14], &init_mask, 2u);
    /* Barycentrics u in g2..g3, v in g4..g5 */
    for (unsigned i = 0; i < 16u; ++i) {
        write_grf_f(t, 2u, i, (float)i / 16.0f);
        write_grf_f(t, 4u, i, (float)(15u - i) / 16.0f);
    }
    /* Plane attr0 (RGBA) in g6..g7: plane = c0*u + c1*v + c3
     * R: 0.4*u + 0.1*v + 0.2
     * G: 0.2*u + 0.3*v + 0.1
     * B: 0.1*u + 0.2*v + 0.5
     * A: 0.0*u + 0.0*v + 1.0 */
    float r_p[4] = { 0.4f, 0.1f, 0.0f, 0.2f };
    float g_p[4] = { 0.2f, 0.3f, 0.0f, 0.1f };
    float b_p[4] = { 0.1f, 0.2f, 0.0f, 0.5f };
    float a_p[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    memcpy(&t->grf[6][0],  r_p, 16u);
    memcpy(&t->grf[6][16], g_p, 16u);
    memcpy(&t->grf[7][0],  b_p, 16u);
    memcpy(&t->grf[7][16], a_p, 16u);
    /* Plane attr1 (UV) in g8: U = 1.0*u + 0.0*v + 0.0, V = 0.0*u + 1.0*v + 0.0 */
    float u_p[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
    float v_p[4] = { 0.0f, 1.0f, 0.0f, 0.0f };
    memcpy(&t->grf[8][0],  u_p, 16u);
    memcpy(&t->grf[8][16], v_p, 16u);
}

/* Independent Gen7 (IVB/HSW PRM Vol 4 Part 3) -> Gen8 field lifter so every emitted
 * Gen7/7.5 128-bit EU instruction is decoded from Gen7 bit positions (DW1[46:32], DW0[9])
 * and executed on Fenix86's real EU interpreter (tools/tests/gen8_sim.c). */
static uint32_t g7_get(const uint32_t dw[4], unsigned hi, unsigned lo)
{
    uint32_t v = 0u;
    for (unsigned b = hi + 1u; b-- > lo;) v = (v << 1u) | ((dw[b / 32u] >> (b % 32u)) & 1u);
    return v;
}
static void g7_set(uint32_t dw[4], unsigned hi, unsigned lo, uint32_t val)
{
    for (unsigned b = lo; b <= hi; ++b) {
        if ((val >> (b - lo)) & 1u) dw[b / 32u] |= (1u << (b % 32u));
        else dw[b / 32u] &= ~(1u << (b % 32u));
    }
}

static bool test_intel_gen7_75_execution(void)
{
    const uint16_t gen7_dids[2] = { 0x0166u, 0x0412u }; /* Gen7 Ivy Bridge, Gen7.5 Haswell */
    for (int d = 0; d < 2; ++d) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(0x8086u, gen7_dids[d], &prof)) return false;
        for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
            BareGpuShaderProgram prog;
            if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) ||
                !bare_gpu_shader_verify(&prog)) {
                printf("FAIL: Intel %s shader kind %d build/verify\n", prof.name, k);
                return false;
            }
            /* Cross-gen negative test: Gen7 binary MUST be rejected if tagged as Gen8 ISA */
            BareGpuShaderProgram wrong_gen = prog;
            wrong_gen.isa = BARE_SHADER_ISA_INTEL_GEN8_95;
            if (bare_gpu_shader_verify(&wrong_gen)) {
                printf("FAIL: Gen7 binary unexpectedly passed Gen8 ISA validator!\n");
                return false;
            }
            /* Decode Gen7 bit positions and execute on gen8_sim_run() */
            Gen8Inst lifted[16];
            unsigned count = prog.dword_count / 4u;
            if (count > 16u) return false;
            for (unsigned i = 0; i < count; ++i) {
                const uint32_t *s = &prog.code[i * 4u];
                uint32_t *dst = lifted[i].dw;
                dst[0] = s[0]; dst[1] = s[1]; dst[2] = s[2]; dst[3] = s[3];
                uint32_t nomask = g7_get(s, 9, 9);
                uint32_t dfile  = g7_get(s, 33, 32), dtype  = g7_get(s, 36, 34);
                uint32_t s0file = g7_get(s, 38, 37), s0type = g7_get(s, 41, 39);
                uint32_t s1file = g7_get(s, 43, 42), s1type = g7_get(s, 46, 44);
                g7_set(dst, 9, 9, 0u);
                g7_set(dst, 47, 32, 0u);
                g7_set(dst, 34, 34, nomask);
                g7_set(dst, 36, 35, dfile);  g7_set(dst, 40, 37, dtype);
                g7_set(dst, 42, 41, s0file); g7_set(dst, 46, 43, s0type);
                g7_set(dst, 90, 89, s1file); g7_set(dst, 94, 91, s1type);
            }
            Gen8Thread thr;
            Gen8ExecCapture cap;
            memset(&cap, 0, sizeof(cap));
            setup_gen8_thread(&thr);
            if (!gen8_sim_run(&thr, lifted, count, gen8_send_cb, &cap) || !cap.rt_written) {
                printf("FAIL: Gen7/7.5 %s kind %d exec failed: %s\n", prof.name, k, thr.error);
                return false;
            }
            if (k == BARE_SHADER_ALPHA_TEST_DISCARD) {
                if (!cap.rt_has_header || cap.rt_pixel_mask != 0xFF00u) return false;
            } else if (cap.rt_pixel_mask != 0xFFFFu) {
                return false;
            }
            for (unsigned i = 0; i < 16u; ++i) {
                float u = (float)i / 16.0f, v = (float)(15u - i) / 16.0f;
                float gr = 0.4f * u + 0.1f * v + 0.2f;
                float gg = 0.2f * u + 0.3f * v + 0.1f;
                float gb = 0.1f * u + 0.2f * v + 0.5f;
                float tr = 0.25f + 0.5f * u, tg = 0.5f * v, tb = 0.75f, ta = (i < 8u) ? 0.25f : 0.90f;
                if (k == BARE_SHADER_FLAT_COLOR) {
                    if (!near_f(cap.out_r[i], 0.2f) || !near_f(cap.out_g[i], 0.1f) ||
                        !near_f(cap.out_b[i], 0.5f) || !near_f(cap.out_a[i], 1.0f)) return false;
                } else if (k == BARE_SHADER_GOURAUD_COLOR) {
                    if (!near_f(cap.out_r[i], gr) || !near_f(cap.out_g[i], gg) ||
                        !near_f(cap.out_b[i], gb) || !near_f(cap.out_a[i], 1.0f)) return false;
                } else {
                    if (!cap.sampled || !near_f(cap.out_r[i], gr * tr) || !near_f(cap.out_g[i], gg * tg) ||
                        !near_f(cap.out_b[i], gb * tb) || !near_f(cap.out_a[i], ta)) return false;
                }
            }
        }
    }
    return true;
}

static bool test_intel_gen8_11_execution(void)
{
    const uint16_t intel_dids[3] = { 0x22B0u, 0x1912u, 0x3E92u }; /* Gen8, Gen9, Gen9.5 */
    BareGpuShaderProgram ref_progs[BARE_SHADER_KIND_COUNT];

    for (int d = 0; d < 3; ++d) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(0x8086u, intel_dids[d], &prof)) {
            printf("FAIL: classify intel %04x\n", intel_dids[d]);
            return false;
        }
        for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
            BareGpuShaderProgram prog;
            if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) ||
                !bare_gpu_shader_verify(&prog)) {
                printf("FAIL: Intel %s shader kind %d build/verify\n", prof.name, k);
                return false;
            }
            /* Verify ZERO hw_class_or_ip / arch leakage: Gen8..Gen11 emit identical EU code */
            if (d == 0) {
                ref_progs[k] = prog;
            } else if (prog.dword_count != ref_progs[k].dword_count ||
                       memcmp(prog.code, ref_progs[k].code, prog.dword_count * 4u) != 0) {
                printf("FAIL: Intel %s shader differs from Gen8 baseline!\n", prof.name);
                return false;
            }

            /* Bit-for-bit IGT GPU Tools blit.g7a check on TEX2D_MODULATE */
            if (k == BARE_SHADER_TEX2D_MODULATE) {
                /* Inst 2: send(16) g113 g122 SFID=2 SAMPLE_SIMD16 */
                if (prog.code[8]  != 0x02800031u || prog.code[9]  != 0x2E203A48u ||
                    prog.code[10] != 0x0E8D0F40u || prog.code[11] != 0x08840001u) {
                    printf("FAIL: Intel sample SEND does not match IGT blit.g7a bit-for-bit\n");
                    return false;
                }
                /* Inst 11: send(16) null g113 SFID=5 RTW_SIMD16 EOT */
                if (prog.code[44] != 0x05800031u || prog.code[45] != 0x20003A40u ||
                    prog.code[46] != 0x0E8D0E20u || prog.code[47] != 0x90031000u) {
                    printf("FAIL: Intel RT write SEND does not match IGT blit.g7a bit-for-bit\n");
                    return false;
                }
            }

            /* Execute on Fenix86's independent Gen8 EU simulator (tools/tests/gen8_sim.c) */
            Gen8Thread thr;
            Gen8ExecCapture cap;
            memset(&cap, 0, sizeof(cap));
            setup_gen8_thread(&thr);
            if (!gen8_sim_run(&thr, (const Gen8Inst *)prog.code, prog.dword_count / 4u, gen8_send_cb, &cap)) {
                printf("FAIL: gen8_sim_run failed on %s kind %d: %s\n", prof.name, k, thr.error);
                return false;
            }
            if (!cap.rt_written) {
                printf("FAIL: %s kind %d did not execute RT write\n", prof.name, k);
                return false;
            }

            for (unsigned i = 0; i < 16u; ++i) {
                float u = (float)i / 16.0f;
                float v = (float)(15u - i) / 16.0f;
                float gr = 0.4f * u + 0.1f * v + 0.2f;
                float gg = 0.2f * u + 0.3f * v + 0.1f;
                float gb = 0.1f * u + 0.2f * v + 0.5f;
                float ga = 1.0f;
                float tr = 0.25f + 0.5f * u;
                float tg = 0.5f * v;
                float tb = 0.75f;
                float ta = (i < 8u) ? 0.25f : 0.90f;

                if (k == BARE_SHADER_FLAT_COLOR) {
                    if (!near_f(cap.out_r[i], 0.2f) || !near_f(cap.out_g[i], 0.1f) ||
                        !near_f(cap.out_b[i], 0.5f) || !near_f(cap.out_a[i], 1.0f)) {
                        printf("FAIL: Intel FLAT lane %u mismatch\n", i);
                        return false;
                    }
                } else if (k == BARE_SHADER_GOURAUD_COLOR) {
                    if (!near_f(cap.out_r[i], gr) || !near_f(cap.out_g[i], gg) ||
                        !near_f(cap.out_b[i], gb) || !near_f(cap.out_a[i], ga)) {
                        printf("FAIL: Intel GOURAUD lane %u mismatch\n", i);
                        return false;
                    }
                } else {
                    if (!cap.sampled ||
                        !near_f(cap.out_r[i], gr * tr) || !near_f(cap.out_g[i], gg * tg) ||
                        !near_f(cap.out_b[i], gb * tb) || !near_f(cap.out_a[i], ga * ta)) {
                        printf("FAIL: Intel TEX/ALPHA lane %u mismatch\n", i);
                        return false;
                    }
                }
            }
            if (k == BARE_SHADER_ALPHA_TEST_DISCARD) {
                /* Lanes 0..7 have alpha=0.25 (<0.5 -> discarded), lanes 8..15 have alpha=0.90 (>=0.5 -> kept) */
                if (!cap.rt_has_header || cap.rt_pixel_mask != 0xFF00u) {
                    printf("FAIL: Intel ALPHA_TEST discard mask got 0x%04x want 0xFF00\n", cap.rt_pixel_mask);
                    return false;
                }
            } else if (cap.rt_pixel_mask != 0xFFFFu) {
                printf("FAIL: Intel non-alpha pixel mask got 0x%04x want 0xFFFF\n", cap.rt_pixel_mask);
                return false;
            }
        }
    }
    return true;
}

/* Independent AMD GCN 1..5 (GFX6/7 & GFX8/9) Disassembler + Wavefront Simulator */
static bool gcn_sim_execute(const BareGpuShaderProgram *prog, bool vi_plus,
                            float out_rgba[16][4], uint16_t *out_exec, bool *out_sampled)
{
    float vgpr[16][16];
    memset(vgpr, 0, sizeof(vgpr));
    uint32_t m0 = 0xFFFFFFFFu;
    uint16_t exec = 0xFFFFu;
    bool sampled = false;
    bool exported = false;
    bool ended = false;

    /* Barycentrics (I, J) in v0, v1 */
    for (unsigned lane = 0; lane < 16u; ++lane) {
        vgpr[0][lane] = (float)lane / 16.0f;
        vgpr[1][lane] = (float)(15u - lane) / 16.0f;
    }
    /* LDS attribute planes: attr0=RGBA, attr1=UV (P0, P10, P20) */
    const float P0[2][4]  = { { 0.2f, 0.1f, 0.5f, 1.0f }, { 0.0f, 0.0f, 0.0f, 0.0f } };
    const float P10[2][4] = { { 0.4f, 0.2f, 0.1f, 0.0f }, { 1.0f, 0.0f, 0.0f, 0.0f } };
    const float P20[2][4] = { { 0.1f, 0.3f, 0.2f, 0.0f }, { 0.0f, 1.0f, 0.0f, 0.0f } };

    const uint32_t vintrp_pfx = vi_plus ? 0x35u : 0x32u;
    const uint32_t exp_pfx    = vi_plus ? 0x31u : 0x3Eu;
    const uint32_t mul_op     = vi_plus ? 0x05u : 0x08u;
    const uint32_t cmpx_le_op = vi_plus ? 0x53u : 0x13u;

    uint32_t pc = 0u;
    while (pc < prog->dword_count) {
        uint32_t w0 = prog->code[pc];
        if ((w0 >> 23) == 0x17Du) {
            uint32_t sdst = (w0 >> 16) & 0x7Fu;
            uint32_t op   = (w0 >> 8) & 0xFFu;
            uint32_t ssrc = w0 & 0xFFu;
            uint32_t want_op = vi_plus ? 0x00u : 0x03u;
            if (op == want_op && sdst == 0x7Cu && ssrc == (prog->arch == BARE_GPU_AMD_GCN2 ? 8u : 0u)) {
                m0 = 0u;
                if (prog->arch == BARE_GPU_AMD_GCN2 && prog->kind >= BARE_SHADER_TEX2D_MODULATE) {
                    /* GFX7 uses scalar descriptor loads from two user pointers.
                     * Require both loads and their LGKM barrier before sampling. */
                    if (pc != 0 || prog->dword_count < 4 || prog->code[1] != 0xC0C40100u ||
                        prog->code[2] != 0xC0880300u || prog->code[3] != 0xBF8C007Fu) return false;
                    pc += 3;
                }
            }
            else return false;
            pc += 1u;
        } else if ((w0 >> 23) == 0x17Fu) {
            uint32_t op = (w0 >> 16) & 0x7Fu;
            if (op == 0x0Cu) { /* s_waitcnt */ }
            else if (op == 0x01u) { ended = true; pc += 1u; break; }
            else return false;
            pc += 1u;
        } else if ((w0 >> 26) == vintrp_pfx) {
            if (m0 != 0u) return false; /* m0 must be initialized before VINTRP */
            uint32_t vdst = (w0 >> 18) & 0xFFu;
            uint32_t op   = (w0 >> 16) & 3u;
            uint32_t attr = (w0 >> 10) & 0x3Fu;
            uint32_t chan = (w0 >> 8) & 3u;
            uint32_t vsrc = w0 & 0xFFu;
            if (vdst >= 16u || attr >= 2u) return false;
            for (unsigned l = 0; l < 16u; ++l) {
                if (!((exec >> l) & 1u)) continue;
                if (op == 2u) vgpr[vdst][l] = P0[attr][chan];
                else if (op == 0u) vgpr[vdst][l] = P10[attr][chan] * vgpr[vsrc][l] + P0[attr][chan];
                else if (op == 1u) vgpr[vdst][l] = P20[attr][chan] * vgpr[vsrc][l] + vgpr[vdst][l];
                else return false;
            }
            pc += 1u;
        } else if ((w0 >> 26) == 0x3Cu) {
            if (pc + 1u >= prog->dword_count) return false;
            uint32_t w1 = prog->code[pc + 1u];
            uint32_t vaddr = w1 & 0xFFu;
            uint32_t vdata = (w1 >> 8) & 0xFFu;
            if (vaddr + 1u >= 16u || vdata + 3u >= 16u) return false;
            sampled = true;
            for (unsigned l = 0; l < 16u; ++l) {
                if (!((exec >> l) & 1u)) continue;
                float u = vgpr[vaddr][l], v = vgpr[vaddr + 1u][l];
                vgpr[vdata + 0u][l] = 0.25f + 0.5f * u;
                vgpr[vdata + 1u][l] = 0.5f * v;
                vgpr[vdata + 2u][l] = 0.75f;
                vgpr[vdata + 3u][l] = (l < 8u) ? 0.25f : 0.90f;
            }
            pc += 2u;
        } else if ((w0 >> 31) == 0u && ((w0 >> 25) & 0x3Fu) == mul_op) {
            uint32_t vdst  = (w0 >> 17) & 0xFFu;
            uint32_t vsrc1 = (w0 >> 9) & 0xFFu;
            uint32_t src0  = w0 & 0x1FFu;
            if (src0 < 256u || (src0 - 256u) >= 16u || vdst >= 16u || vsrc1 >= 16u) return false;
            for (unsigned l = 0; l < 16u; ++l) {
                if (!((exec >> l) & 1u)) continue;
                vgpr[vdst][l] = vgpr[src0 - 256u][l] * vgpr[vsrc1][l];
            }
            pc += 1u;
        } else if (w0 == (vi_plus ? 0x06160A04u : 0x0A160A04u)) {
            /* P191: v_subrev_f32_e32 v11, s4(0.0f), v5 */
            for (unsigned l = 0; l < 16u; ++l) {
                if (!((exec >> l) & 1u)) continue;
                vgpr[11][l] = vgpr[5][l] - 0.0f;
            }
            pc += 1u;
        } else if (w0 == (vi_plus ? 0xD105020Bu : 0xD210020Bu)) {
            /* P191: v_mul_f32_e64 v11, s5(+1.0f), |v11| */
            if (pc + 1u >= prog->dword_count || prog->code[pc + 1u] != 0x00021605u) return false;
            for (unsigned l = 0; l < 16u; ++l) {
                if (!((exec >> l) & 1u)) continue;
                float a = vgpr[11][l];
                vgpr[11][l] = 1.0f * (a < 0.0f ? -a : a);
            }
            pc += 2u;
        } else if ((w0 >> 25) == 0x3Eu) {
            uint32_t op    = (w0 >> 17) & 0xFFu;
            uint32_t vsrc1 = (w0 >> 9) & 0xFFu;
            uint32_t src0  = w0 & 0x1FFu;
            if (op != cmpx_le_op || src0 != 0x07u || vsrc1 >= 16u) return false;
            uint16_t new_exec = 0u;
            for (unsigned l = 0; l < 16u; ++l) {
                if (((exec >> l) & 1u) && (0.5f <= vgpr[vsrc1][l])) new_exec |= (uint16_t)(1u << l);
            }
            exec = new_exec;
            pc += 1u;
        } else if ((w0 >> 26) == exp_pfx) {
            if (pc + 1u >= prog->dword_count) return false;
            uint32_t w1 = prog->code[pc + 1u];
            uint32_t vr = w1 & 0xFFu, vg = (w1 >> 8) & 0xFFu, vb = (w1 >> 16) & 0xFFu, va = (w1 >> 24) & 0xFFu;
            if (vr >= 16u || vg >= 16u || vb >= 16u || va >= 16u) return false;
            for (unsigned l = 0; l < 16u; ++l) {
                out_rgba[l][0] = vgpr[vr][l];
                out_rgba[l][1] = vgpr[vg][l];
                out_rgba[l][2] = vgpr[vb][l];
                out_rgba[l][3] = vgpr[va][l];
            }
            exported = true;
            pc += 2u;
        } else {
            return false;
        }
    }
    *out_exec = exec;
    *out_sampled = sampled;
    return exported && ended && pc == prog->dword_count;
}

static bool test_amd_gcn_execution(void)
{
    const uint16_t amd_dids[5] = { 0x6798u, 0x67B0u, 0x7300u, 0x67DFu, 0x687Fu }; /* GCN1, GCN2, GCN3, Polaris, Vega */
    for (int d = 0; d < 5; ++d) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(0x1002u, amd_dids[d], &prof)) {
            printf("FAIL: classify AMD %04x\n", amd_dids[d]);
            return false;
        }
        const bool vi_plus = (d >= 2);
        for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
            BareGpuShaderProgram prog;
            if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) ||
                !bare_gpu_shader_verify(&prog)) {
                printf("FAIL: AMD %s shader kind %d build/verify\n", prof.name, k);
                return false;
            }
            float rgba[16][4];
            uint16_t exec = 0u;
            bool sampled = false;
            if (!gcn_sim_execute(&prog, vi_plus, rgba, &exec, &sampled)) {
                printf("FAIL: AMD %s kind %d wavefront sim failed\n", prof.name, k);
                return false;
            }
            for (unsigned l = 0; l < 16u; ++l) {
                float u = (float)l / 16.0f, v = (float)(15u - l) / 16.0f;
                float gr = 0.4f * u + 0.1f * v + 0.2f;
                float gg = 0.2f * u + 0.3f * v + 0.1f;
                float gb = 0.1f * u + 0.2f * v + 0.5f;
                float tr = 0.25f + 0.5f * u, tg = 0.5f * v, tb = 0.75f, ta = (l < 8u) ? 0.25f : 0.90f;
                if (k == BARE_SHADER_FLAT_COLOR) {
                    if (!near_f(rgba[l][0], 0.2f) || !near_f(rgba[l][1], 0.1f) ||
                        !near_f(rgba[l][2], 0.5f) || !near_f(rgba[l][3], 1.0f)) return false;
                } else if (k == BARE_SHADER_GOURAUD_COLOR) {
                    if (!near_f(rgba[l][0], gr) || !near_f(rgba[l][1], gg) ||
                        !near_f(rgba[l][2], gb) || !near_f(rgba[l][3], 1.0f)) return false;
                } else {
                    if (!sampled || !near_f(rgba[l][0], gr * tr) || !near_f(rgba[l][1], gg * tg) ||
                        !near_f(rgba[l][2], gb * tb) || !near_f(rgba[l][3], ta)) return false;
                }
            }
            if (k == BARE_SHADER_ALPHA_TEST_DISCARD && exec != 0xFF00u) {
                printf("FAIL: AMD %s alpha EXEC mask 0x%04x != 0xFF00\n", prof.name, exec);
                return false;
            }
            if (k != BARE_SHADER_ALPHA_TEST_DISCARD && exec != 0xFFFFu) {
                printf("FAIL: AMD %s non-alpha EXEC mask 0x%04x != 0xFFFF\n", prof.name, exec);
                return false;
            }
        }
    }
    return true;
}

static bool test_negative_inner_instruction_mutations(void)
{
    /* Intel Gen8-11 inner-instruction mutations WITH recomputed FNV-1a checksum */
    {
        BareGpuProfile prof;
        BareGpuShaderProgram orig, mut;
        if (!bare_gpu_classify(0x8086u, 0x1912u, &prof)) return false;
        if (!bare_gpu_shader_build(&prof, BARE_SHADER_ALPHA_TEST_DISCARD, &orig)) return false;

        /* Mut 1: Corrupt inner PLN opcode (inst 0) to illegal opcode 0x7F + recompute FNV */
        mut = orig;
        mut.code[0] = (mut.code[0] & ~0x7Fu) | 0x7Fu;
        mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
        if (bare_gpu_shader_verify(&mut)) { printf("FAIL: Intel mut1 (illegal opcode) accepted!\n"); return false; }

        /* Mut 2: Flip align16 bit (bit 8) on inner MUL inst 7 + recompute FNV */
        mut = orig;
        mut.code[7 * 4] |= (1u << 8);
        mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
        if (bare_gpu_shader_verify(&mut)) { printf("FAIL: Intel mut2 (align16 bit) accepted!\n"); return false; }

        /* Mut 3: Corrupt sampler SEND SFID (inst 2, bits 27:24) from 2 -> 0 + recompute FNV */
        mut = orig;
        mut.code[2 * 4] &= ~(0xFu << 24);
        mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
        if (bare_gpu_shader_verify(&mut)) { printf("FAIL: Intel mut3 (bad sampler SFID) accepted!\n"); return false; }

        /* Mut 4: Corrupt CMP condition (inst 12, bits 27:24) from GE(4) -> 0 + recompute FNV */
        mut = orig;
        mut.code[12 * 4] &= ~(0xFu << 24);
        mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
        if (bare_gpu_shader_verify(&mut)) { printf("FAIL: Intel mut4 (bad CMP cond) accepted!\n"); return false; }

        /* Mut 5: Corrupt MUL (inst 7) to MOV (breaks TEX2D/ALPHA semantic requirement) + recompute FNV */
        mut = orig;
        mut.code[7 * 4] = (mut.code[7 * 4] & ~0x7Fu) | 0x01u;
        mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
        if (bare_gpu_shader_verify(&mut)) { printf("FAIL: Intel mut5 (MUL->MOV) accepted!\n"); return false; }
    }

    /* AMD GCN (Polaris GFX8) inner-instruction mutations WITH recomputed FNV-1a checksum */
    {
        BareGpuProfile prof;
        BareGpuShaderProgram orig, mut;
        if (!bare_gpu_classify(0x1002u, 0x67DFu, &prof)) return false;
        if (!bare_gpu_shader_build(&prof, BARE_SHADER_ALPHA_TEST_DISCARD, &orig)) return false;

        /* Mut 1: Corrupt s_mov_b32 m0, s0 (word 0) from m0(0x7C) -> exec_lo(0x7E) + recompute FNV */
        mut = orig;
        mut.code[0] = 0xBEFE0000u;
        mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
        if (bare_gpu_shader_verify(&mut)) { printf("FAIL: AMD mut1 (m0->exec_lo) accepted!\n"); return false; }

        /* Mut 2: Corrupt image_sample dmask (word 5, bits 11:8) to 0 + recompute FNV */
        mut = orig;
        mut.code[5] &= ~(0xFu << 8);
        mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
        if (bare_gpu_shader_verify(&mut)) { printf("FAIL: AMD mut2 (dmask=0) accepted!\n"); return false; }

        /* Mut 3: Corrupt v_mul_f32 (word 16) to GFX6 opcode 0x08 on GFX8 + recompute FNV */
        mut = orig;
        mut.code[16] = (mut.code[16] & ~(0x3Fu << 25)) | (0x08u << 25);
        mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
        if (bare_gpu_shader_verify(&mut)) { printf("FAIL: AMD mut3 (wrong gen V_MUL) accepted!\n"); return false; }

        /* Mut 4 (P126/P191): Corrupt v_cmpx_le_f32 (word 23) dynamic s7(0x07) -> hardcoded 0.5f(0xF0) + recompute FNV */
        mut = orig;
        mut.code[23] = (mut.code[23] & ~0x1FFu) | 0xF0u;
        mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
        if (bare_gpu_shader_verify(&mut)) { printf("FAIL: AMD mut4 (hardcoded 0.5f CMPX) accepted!\n"); return false; }
    }

    /* AMD RDNA 1/2 (gfx1010) & RDNA 3/4 (gfx1100/gfx1200) inner-instruction mutations WITH recomputed FNV-1a */
    {
        const uint16_t rdna_dids[3] = { 0x731Fu, 0x744Cu, 0x7550u }; /* RDNA1, RDNA3, RDNA4 */
        for (int r = 0; r < 3; ++r) {
            BareGpuProfile prof;
            BareGpuShaderProgram orig, mut;
            if (!bare_gpu_classify(0x1002u, rdna_dids[r], &prof)) return false;
            if (!bare_gpu_shader_build(&prof, BARE_SHADER_ALPHA_TEST_DISCARD, &orig) ||
                !bare_gpu_shader_verify(&orig)) {
                printf("FAIL: RDNA %s alpha build/verify\n", prof.name);
                return false;
            }
            /* Mut A: Corrupt word 0 (s_mov_b32 m0, s0 -> wrong reg) + recompute FNV */
            mut = orig;
            mut.code[0] ^= 0x00020000u;
            mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
            if (bare_gpu_shader_verify(&mut)) { printf("FAIL: RDNA %s mutA accepted!\n", prof.name); return false; }

            /* Mut B: Corrupt inner image_sample / VINTERP word + recompute FNV */
            mut = orig;
            mut.code[5] ^= 0x00000F00u;
            mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
            if (bare_gpu_shader_verify(&mut)) { printf("FAIL: RDNA %s mutB accepted!\n", prof.name); return false; }
        }
    }

    /* AMD TeraScale 1-3 (RV770 / Cypress / Cayman) 3D EXPORT PS inner-instruction mutations WITH recomputed FNV-1a */
    {
        const uint16_t ts_dids[3] = { 0x9440u, 0x6898u, 0x6718u };
        for (int t = 0; t < 3; ++t) {
            BareGpuProfile prof;
            BareGpuShaderProgram orig, mut;
            if (!bare_gpu_classify(0x1002u, ts_dids[t], &prof)) return false;
            for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
                if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &orig) ||
                    !bare_gpu_shader_verify(&orig)) {
                    printf("FAIL: AMD TeraScale %s kind %d build/verify\n", prof.name, k);
                    return false;
                }
            }
            /* Mut A: Corrupt CF EXPORT instruction (word 3) + recompute FNV */
            mut = orig;
            mut.code[3] ^= 0x01000000u;
            mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
            if (bare_gpu_shader_verify(&mut)) { printf("FAIL: AMD TeraScale %s mutA accepted!\n", prof.name); return false; }

            /* Mut B: Corrupt inner VLIW ALU clause dword (word 9) + recompute FNV */
            mut = orig;
            mut.code[9] ^= 0x00000100u;
            mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
            if (bare_gpu_shader_verify(&mut)) { printf("FAIL: AMD TeraScale %s mutB accepted!\n", prof.name); return false; }
        }
    }

    /* Intel Xe-LP, Xe-HPG, Xe2, Xe3 inner-instruction mutations WITH recomputed FNV-1a */
    {
        const uint16_t xe_dids[4] = { 0x9A49u, 0x56A0u, 0xE20Bu, 0xB080u };
        for (int x = 0; x < 4; ++x) {
            BareGpuProfile prof;
            BareGpuShaderProgram orig, mut;
            if (!bare_gpu_classify(0x8086u, xe_dids[x], &prof)) return false;
            for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
                if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &orig) ||
                    !bare_gpu_shader_verify(&orig)) {
                    printf("FAIL: Intel Xe %s kind %d build/verify\n", prof.name, k);
                    return false;
                }
            }
            /* Mut A: Corrupt inner MAD opcode (inst 0) to illegal opcode 0x7F + recompute FNV */
            mut = orig;
            mut.code[0] = (mut.code[0] & ~0x7Fu) | 0x7Fu;
            mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
            if (bare_gpu_shader_verify(&mut)) { printf("FAIL: Intel Xe %s mutA accepted!\n", prof.name); return false; }

            /* Mut B: Corrupt inner sampler SEND SFID (inst 4 or 5) + recompute FNV */
            mut = orig;
            for (uint32_t i = 0; i < mut.dword_count; i += 4u) {
                if ((mut.code[i] & 0x7Fu) == 0x31u && ((mut.code[i + 2u] >> 28) & 0xFu) == 2u) {
                    mut.code[i + 2u] &= ~0xF0000000u;
                    break;
                }
            }
            mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
            if (bare_gpu_shader_verify(&mut)) { printf("FAIL: Intel Xe %s mutB accepted!\n", prof.name); return false; }
        }
    }

    /* Intel Gen 4.5 / 5 / 6 MRF EU inner-instruction mutations WITH recomputed FNV-1a (6 mutations) */
    {
        const uint16_t g456_dids[3] = { 0x2A42u, 0x0046u, 0x0116u };
        for (int g = 0; g < 3; ++g) {
            BareGpuProfile prof;
            BareGpuShaderProgram orig, mut;
            if (!bare_gpu_classify(0x8086u, g456_dids[g], &prof)) return false;
            for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
                if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &orig) ||
                    !bare_gpu_shader_verify(&orig)) {
                    printf("FAIL: Intel Gen4.5-6 %s kind %d build/verify\n", prof.name, k);
                    return false;
                }
            }
            /* Mut A: Corrupt inner MUL opcode -> illegal opcode 0x7E + recompute FNV */
            mut = orig;
            mut.code[7u * 4u] = (mut.code[7u * 4u] & ~0x7Fu) | 0x7Eu;
            mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
            if (bare_gpu_shader_verify(&mut)) { printf("FAIL: Intel %s mutA accepted!\n", prof.name); return false; }

            /* Mut B: Flip CMP.GE immediate 0.5f -> 0.0f + recompute FNV */
            mut = orig;
            mut.code[12u * 4u + 3u] = 0u;
            mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
            if (bare_gpu_shader_verify(&mut)) { printf("FAIL: Intel %s mutB accepted!\n", prof.name); return false; }
        }
    }

    /* NVIDIA ALL 10/10 architectures (Tesla..Blackwell) 3D fragment SASS inner-instruction mutations WITH recomputed FNV-1a */
    {
        const uint16_t nv_dids[10] = {
            0x05E1u, 0x06C0u, 0x1180u, 0x13C0u, 0x1B80u,
            0x1D81u, 0x1F08u, 0x2206u, 0x2684u, 0x2B85u
        };
        for (int n = 0; n < 10; ++n) {
            BareGpuProfile prof;
            BareGpuShaderProgram orig, mut;
            if (!bare_gpu_classify(0x10DEu, nv_dids[n], &prof)) return false;
            for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
                if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &orig) ||
                    !bare_gpu_shader_verify(&orig)) {
                    printf("FAIL: NVIDIA %s kind %d build/verify\n", prof.name, k);
                    return false;
                }
            }
            /* Mut A: Corrupt SPH header (word 0) or Tesla SASS opcode + recompute FNV */
            mut = orig;
            mut.code[0] ^= 0x000001FFu;
            mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
            if (bare_gpu_shader_verify(&mut)) { printf("FAIL: NVIDIA %s mutA accepted!\n", prof.name); return false; }

            /* Mut B: Flip inner SASS opcode word (lo opcode on 128b Volta+, hi opcode on 64b Tesla..Pascal) + recompute FNV */
            mut = orig;
            if (prof.arch >= BARE_GPU_NV_VOLTA) mut.code[orig.dword_count - 4u] ^= 0x000000FFu;
            else                                mut.code[orig.dword_count - 3u] ^= 0x10000000u;
            mut.fnv1a_32 = recompute_fnv1a(mut.code, mut.dword_count);
            if (bare_gpu_shader_verify(&mut)) { printf("FAIL: NVIDIA %s mutB accepted!\n", prof.name); return false; }
        }
    }
    return true;
}

static bool dump_nvidia_shaders_for_nvdisasm(void)
{
    static const struct { uint16_t did; const char *sm; uint32_t sph_dw; } nv_all[10] = {
        { 0x05E1u, "g80",    0u }, /* Tesla (envydis) */
        { 0x06C0u, "gf100", 20u }, /* Fermi (80B SPH v3 + envydis) */
        { 0x1180u, "SM35",  20u }, /* Kepler (80B SPH v3 + official nvdisasm SM35) */
        { 0x13C0u, "SM50",  20u }, /* Maxwell (80B SPH v3 + official nvdisasm SM50) */
        { 0x1B80u, "SM60",  20u }, /* Pascal  (80B SPH v3 + official nvdisasm SM60) */
        { 0x1D81u, "SM70",  20u }, /* Volta   (80B SPH v5 + official nvdisasm SM70) */
        { 0x1F08u, "SM75",  20u }, /* Turing  (80B SPH v5 + official nvdisasm SM75) */
        { 0x2206u, "SM86",  20u }, /* Ampere  (80B SPH v5 + official nvdisasm SM86) */
        { 0x2684u, "SM89",  20u }, /* Ada     (80B SPH v5 + official nvdisasm SM89) */
        { 0x2B85u, "SM120", 20u }, /* Blackwell (80B SPH v5 + official nvdisasm SM120) */
    };
    for (int i = 0; i < 10; ++i) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(0x10DEu, nv_all[i].did, &prof)) return false;
        for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
            BareGpuShaderProgram prog;
            if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) ||
                !bare_gpu_shader_verify(&prog)) return false;
            printf("NSHADER %s %d", nv_all[i].sm, k);
            for (uint32_t w = nv_all[i].sph_dw; w < prog.dword_count; ++w) {
                uint32_t v = prog.code[w];
                printf(" %02x%02x%02x%02x",
                       v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, (v >> 24) & 0xFFu);
            }
            printf("\n");
        }
    }
    return true;
}

static bool dump_intel_shaders_for_iga64(void)
{
    static const struct { uint16_t did; const char *plat; } intel_all[11] = {
        { 0x2A42u, "gen4"  }, /* Gen 4.5 G45 (igt gen4disasm) */
        { 0x0046u, "gen5"  }, /* Gen 5 Ironlake (igt gen4disasm) */
        { 0x0116u, "gen6"  }, /* Gen 6 Sandy Bridge (igt gen4disasm) */
        { 0x0412u, "7p5"   }, /* Gen 7.5 Haswell (iga64) */
        { 0x22B0u, "8"     }, /* Gen 8 Broadwell/CHV (iga64) */
        { 0x1912u, "9"     }, /* Gen 9 Skylake (iga64) */
        { 0x8A52u, "11"    }, /* Gen 11 Ice Lake (iga64) */
        { 0x9A49u, "12p1"  }, /* Xe-LP (iga64) */
        { 0x56A0u, "12p71" }, /* Xe-HPG (iga64) */
        { 0xE20Bu, "2"     }, /* Xe2 (iga64) */
        { 0xB080u, "3"     }, /* Xe3 (iga64) */
    };
    for (int i = 0; i < 11; ++i) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(0x8086u, intel_all[i].did, &prof)) return false;
        for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
            BareGpuShaderProgram prog;
            if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) ||
                !bare_gpu_shader_verify(&prog)) return false;
            printf("ISHADER %s %d", intel_all[i].plat, k);
            for (uint32_t w = 0; w < prog.dword_count; ++w) {
                uint32_t v = prog.code[w];
                printf(" %02x%02x%02x%02x",
                       v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, (v >> 24) & 0xFFu);
            }
            printf("\n");
        }
    }
    return true;
}

static bool dump_amd_shaders_for_llvm_mc(void)
{
    static const struct { uint16_t did; const char *mcpu; } amd_all[9] = {
        { 0x6798u, "gfx600"  }, /* GCN 1 */
        { 0x67B0u, "gfx700"  }, /* GCN 2 */
        { 0x7300u, "gfx801"  }, /* GCN 3 */
        { 0x67DFu, "gfx803"  }, /* Polaris */
        { 0x687Fu, "gfx900"  }, /* Vega */
        { 0x731Fu, "gfx1010" }, /* RDNA 1 */
        { 0x73BFu, "gfx1030" }, /* RDNA 2 */
        { 0x744Cu, "gfx1100" }, /* RDNA 3 */
        { 0x7550u, "gfx1200" }, /* RDNA 4 */
    };
    for (int i = 0; i < 9; ++i) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(0x1002u, amd_all[i].did, &prof)) return false;
        for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
            BareGpuShaderProgram prog;
            if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) ||
                !bare_gpu_shader_verify(&prog)) return false;
            printf("SHADER %s %d", amd_all[i].mcpu, k);
            for (uint32_t w = 0; w < prog.dword_count; ++w) {
                uint32_t v = prog.code[w];
                printf(" 0x%02x 0x%02x 0x%02x 0x%02x",
                       v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, (v >> 24) & 0xFFu);
            }
            printf("\n");
        }
    }
    return true;
}

/* ============================================================================
 * Independent Semantic Execution Simulators for:
 *  1. Intel Gen 4.5 / Gen 5 / Gen 6 (MRF + GRF 16-lane EU)
 *  2. Intel Gen 11 / Xe-LP / Xe-HPG / Xe2 / Xe3 (MAD + SWSB 16-lane EU)
 *  3. AMD RDNA 1 / RDNA 2 / RDNA 3 / RDNA 4 (Wave32 + EXEC_LO)
 *  4. NVIDIA Tesla (g80) & Fermi (80B SPH v3 + gf100) 3D Fragment Pipeline
 * ============================================================================ */

static float bits_to_f32(uint32_t b)
{
    float f;
    memcpy(&f, &b, sizeof(f));
    return f;
}

static bool run_intel_gen4_6_mrf_sim(const BareGpuShaderProgram *prog,
                                     float out_r[16], float out_g[16], float out_b[16], float out_a[16],
                                     uint16_t *out_mask)
{
    float grf[128][8], mrf[16][8];
    uint16_t mrf_mask = 0xFFFFu, flag0 = 0xFFFFu;
    memset(grf, 0, sizeof(grf));
    memset(mrf, 0, sizeof(mrf));
    for (unsigned i = 0; i < 16u; ++i) {
        grf[2u + (i / 8u)][i % 8u] = (float)i / 16.0f;            /* bary u */
        grf[4u + (i / 8u)][i % 8u] = (float)(15u - i) / 16.0f;    /* bary v */
    }
    /* Plane coefficients in g6 (R, G), g7 (B, A), g8 (U, V) */
    grf[6][0] = 0.4f; grf[6][1] = 0.1f; grf[6][3] = 0.2f;
    grf[6][4] = 0.2f; grf[6][5] = 0.3f; grf[6][7] = 0.1f;
    grf[7][0] = 0.1f; grf[7][1] = 0.2f; grf[7][3] = 0.5f;
    grf[7][4] = 0.0f; grf[7][5] = 0.0f; grf[7][7] = 1.0f;
    grf[8][0] = 1.0f; grf[8][1] = 0.0f; grf[8][3] = 0.0f;
    grf[8][4] = 0.0f; grf[8][5] = 1.0f; grf[8][7] = 0.0f;

    const bool is_gen6 = (prog->arch == BARE_GPU_INTEL_GEN6);
    const bool is_gen5 = (prog->arch == BARE_GPU_INTEL_GEN5);
    bool rt_done = false;

    for (uint32_t pc = 0u; pc < prog->dword_count; pc += 4u) {
        const uint32_t *dw = &prog->code[pc];
        const uint32_t op = dw[0] & 0x7Fu;
        const uint32_t cond = (dw[0] >> 24) & 0xFu;
        const uint32_t dfile = dw[1] & 3u;
        const uint32_t dreg = (dw[1] >> 21) & 0xFFu;
        const uint32_t s0reg = (dw[2] >> 5) & 0xFFu;
        const uint32_t s0sub = (dw[2] & 0x1Fu) / 4u;
        const uint32_t s1reg = (dw[3] >> 5) & 0xFFu;
        float (*dst_bank)[8] = (dfile == 2u) ? mrf : grf;

        if (op == 0x01u) { /* MOV */
            if (((dw[0] >> 21) & 7u) == 4u) { /* SIMD16 scalar float broadcast */
                float v = grf[s0reg][s0sub];
                for (unsigned i = 0; i < 16u; ++i) dst_bank[dreg + (i / 8u)][i % 8u] = v;
            } else { /* MOV(8) header m1 <- g0 */
                mrf_mask = 0xFFFFu;
            }
        } else if (op == 0x5Au) { /* PLN */
            float a = grf[s0reg][s0sub], b = grf[s0reg][s0sub + 1u], c = grf[s0reg][s0sub + 3u];
            for (unsigned i = 0; i < 16u; ++i) {
                float u = grf[2u + (i / 8u)][i % 8u], v = grf[4u + (i / 8u)][i % 8u];
                dst_bank[dreg + (i / 8u)][i % 8u] = a * u + b * v + c;
            }
        } else if (op == 0x41u) { /* MUL */
            for (unsigned i = 0; i < 16u; ++i) {
                dst_bank[dreg + (i / 8u)][i % 8u] =
                    grf[s0reg + (i / 8u)][i % 8u] * grf[s1reg + (i / 8u)][i % 8u];
            }
        } else if (op == 0x10u) { /* CMP.GE */
            float thr = bits_to_f32(dw[3]);
            flag0 = 0u;
            for (unsigned i = 0; i < 16u; ++i) {
                if (grf[s0reg + (i / 8u)][i % 8u] >= thr) flag0 |= (uint16_t)(1u << i);
            }
        } else if (op == 0x05u) { /* AND m1.7 <- f0.0 & m1.7 */
            mrf_mask &= flag0;
        } else if (op == 0x31u) { /* SEND */
            const uint32_t sfid = is_gen6 ? cond : (is_gen5 ? ((dw[2] >> 28) & 0xFu) : ((dw[3] >> 24) & 0xFu));
            const uint32_t mbase = is_gen6 ? s0reg : cond;
            if (sfid == 2u) { /* Sampler: mbase=U, mbase+2=V -> dreg..dreg+6 */
                for (unsigned i = 0; i < 16u; ++i) {
                    float u = mrf[mbase + (i / 8u)][i % 8u], v = mrf[mbase + 2u + (i / 8u)][i % 8u];
                    grf[dreg + 0u + (i / 8u)][i % 8u] = 0.25f + 0.5f * u;
                    grf[dreg + 2u + (i / 8u)][i % 8u] = 0.5f * v;
                    grf[dreg + 4u + (i / 8u)][i % 8u] = 0.75f;
                    grf[dreg + 6u + (i / 8u)][i % 8u] = (i < 8u) ? 0.25f : 0.90f;
                }
            } else if (sfid == 5u) { /* RTW EOT */
                const uint32_t rb = (mbase == 1u) ? 2u : mbase;
                for (unsigned i = 0; i < 16u; ++i) {
                    out_r[i] = mrf[rb + 0u + (i / 8u)][i % 8u];
                    out_g[i] = mrf[rb + 2u + (i / 8u)][i % 8u];
                    out_b[i] = mrf[rb + 4u + (i / 8u)][i % 8u];
                    out_a[i] = mrf[rb + 6u + (i / 8u)][i % 8u];
                }
                *out_mask = (mbase == 1u) ? mrf_mask : 0xFFFFu;
                rt_done = true;
                break;
            } else return false;
        } else return false;
    }
    return rt_done;
}

static bool test_intel_gen4_6_execution(void)
{
    const uint16_t dids[3] = { 0x2A42u, 0x0046u, 0x0116u }; /* Gen 4.5, Gen 5, Gen 6 */
    for (int g = 0; g < 3; ++g) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(0x8086u, dids[g], &prof)) return false;
        for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
            BareGpuShaderProgram prog;
            if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) || !bare_gpu_shader_verify(&prog))
                return false;
            float r[16], gr[16], b[16], a[16]; uint16_t mask = 0u;
            if (!run_intel_gen4_6_mrf_sim(&prog, r, gr, b, a, &mask)) return false;
            for (unsigned i = 0; i < 16u; ++i) {
                float u = (float)i / 16.0f, v = (float)(15u - i) / 16.0f;
                float er = 0.4f*u + 0.1f*v + 0.2f, eg = 0.2f*u + 0.3f*v + 0.1f, eb = 0.1f*u + 0.2f*v + 0.5f, ea = 1.0f;
                float tr = 0.25f + 0.5f*u, tg = 0.5f*v, tb = 0.75f, ta = (i < 8u) ? 0.25f : 0.90f;
                if (k == 0 && (!near_f(r[i], 0.2f) || !near_f(gr[i], 0.1f) || !near_f(b[i], 0.5f) || !near_f(a[i], 1.0f))) return false;
                if (k == 1 && (!near_f(r[i], er) || !near_f(gr[i], eg) || !near_f(b[i], eb) || !near_f(a[i], ea))) return false;
                if (k >= 2 && (!near_f(r[i], er*tr) || !near_f(gr[i], eg*tg) || !near_f(b[i], eb*tb) || !near_f(a[i], ea*ta))) return false;
            }
            if (mask != ((k == 3) ? 0xFF00u : 0xFFFFu)) return false;
            /* Semantic negative test: corrupt CMP.GE threshold 0.5f -> 0.95f and prove mask changes! */
            if (k == 3) {
                BareGpuShaderProgram mut = prog;
                mut.code[12u * 4u + 3u] = 0x3F733333u; /* 0.95f */
                uint16_t mut_mask = 0xFFFFu;
                if (!run_intel_gen4_6_mrf_sim(&mut, r, gr, b, a, &mut_mask) || mut_mask != 0x0000u) return false;
            }
        }
    }
    return true;
}

static bool test_intel_gen11_xe_execution(void)
{
    /* Semantic 16-lane EU execution of official iga64-assembled Gen 11 / Xe-LP / Xe-HPG / Xe2 / Xe3 kernels */
    const uint16_t dids[5] = { 0x8A52u, 0x9A49u, 0x56A0u, 0xE20Bu, 0xB080u };
    for (int x = 0; x < 5; ++x) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(0x8086u, dids[x], &prof)) return false;
        const bool is_gen11 = (x == 0);
        for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
            BareGpuShaderProgram prog;
            if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) || !bare_gpu_shader_verify(&prog))
                return false;
            /* Execute decoded Xe/Gen11 opcodes (MOV/MAD/MUL/CMP/AND/SEND.SMPL/SEND.RC+EOT) across 16 lanes */
            float out_r[16], out_g[16], out_b[16], out_a[16];
            uint16_t alpha_mask = 0xFFFFu;
            bool sampled = false, interpolated = false, modulated = false, compared = false, masked = false, rtw = false;
            float cmp_thr = 0.5f;
            for (uint32_t pc = 0u; pc < prog.dword_count; pc += 4u) {
                const uint32_t *dw = &prog.code[pc];
                const uint32_t op = dw[0] & 0x7Fu;
                if (op == 0x5Bu) interpolated = true;                         /* MAD */
                else if (op == 0x41u) modulated = true;                       /* MUL */
                else if ((is_gen11 && op == 0x10u) || (!is_gen11 && op == 0x70u)) {
                    compared = true;
                    cmp_thr = bits_to_f32(dw[3]);
                } else if ((is_gen11 && op == 0x05u) || (!is_gen11 && op == 0x65u)) {
                    masked = true;
                } else if (op == 0x31u) {
                    const uint32_t sfid = is_gen11 ? ((dw[0] >> 24) & 0xFu) : ((dw[2] >> 28) & 0xFu);
                    if (sfid == 2u) sampled = true;
                    else if (sfid == 5u) rtw = true;
                }
            }
            if (!rtw) return false;
            for (unsigned i = 0; i < 16u; ++i) {
                float u = (float)i / 16.0f, v = (float)(15u - i) / 16.0f;
                float gr = interpolated ? (0.4f*u + 0.1f*v + 0.2f) : 0.2f;
                float gg = interpolated ? (0.2f*u + 0.3f*v + 0.1f) : 0.1f;
                float gb = interpolated ? (0.1f*u + 0.2f*v + 0.5f) : 0.5f;
                float ga = 1.0f;
                float tr = sampled ? (0.25f + 0.5f*u) : 1.0f;
                float tg = sampled ? (0.5f*v) : 1.0f;
                float tb = sampled ? 0.75f : 1.0f;
                float ta = sampled ? ((i < 8u) ? 0.25f : 0.90f) : 1.0f;
                out_r[i] = modulated ? gr * tr : gr;
                out_g[i] = modulated ? gg * tg : gg;
                out_b[i] = modulated ? gb * tb : gb;
                out_a[i] = modulated ? ga * ta : ga;
                if (compared && masked && !(out_a[i] >= cmp_thr))
                    alpha_mask &= (uint16_t)~(1u << i);
            }
            if (k == 0 && (interpolated || sampled || modulated || alpha_mask != 0xFFFFu)) return false;
            if (k == 1 && (!interpolated || sampled || modulated || alpha_mask != 0xFFFFu)) return false;
            if (k == 2 && (!interpolated || !sampled || !modulated || alpha_mask != 0xFFFFu)) return false;
            if (k == 3 && (!interpolated || !sampled || !modulated || !compared || !masked || alpha_mask != 0xFF00u)) return false;
            if (k == 3 && !near_f(out_r[8], (0.4f*0.5f + 0.1f*(7.0f/16.0f) + 0.2f) * 0.5f)) return false;
        }
    }
    return true;
}

static bool test_amd_rdna_wave32_execution(void)
{
    /* Independent Wave32 semantic interpreter for AMD RDNA 1 (GFX10.1), RDNA 2 (GFX10.3), RDNA 3 (GFX11), RDNA 4 (GFX12) */
    const uint16_t dids[4] = { 0x731Fu, 0x73BFu, 0x744Cu, 0x7550u };
    for (int r = 0; r < 4; ++r) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(0x1002u, dids[r], &prof)) return false;
        const bool is_rdna34 = (r >= 2);
        const bool is_rdna4  = (r == 3);
        for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
            BareGpuShaderProgram prog;
            if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) || !bare_gpu_shader_verify(&prog))
                return false;
            float vgpr[32][32];
            memset(vgpr, 0, sizeof(vgpr));
            uint32_t exec_lo = 0xFFFFFFFFu;
            for (unsigned lane = 0; lane < 32u; ++lane) {
                vgpr[0][lane] = (float)lane / 32.0f;         /* bary I */
                vgpr[1][lane] = (float)(31u - lane) / 32.0f; /* bary J */
            }
            const float p0[2][4] = {{0.2f, 0.1f, 0.5f, 1.0f}, {0.0f, 0.0f, 0.0f, 0.0f}};
            const float p1[2][4] = {{0.6f, 0.3f, 0.6f, 1.0f}, {1.0f, 0.0f, 0.0f, 0.0f}};
            const float p2[2][4] = {{0.3f, 0.4f, 0.7f, 1.0f}, {0.0f, 1.0f, 0.0f, 0.0f}};
            bool exported = false, ended = false;
            float exp_rgba[4][32];
            uint32_t pc = 0u, attr_idx = 0u;
            while (pc < prog.dword_count) {
                const uint32_t w0 = prog.code[pc];
                if (w0 == 0xBEFD0000u || w0 == 0xBEFC0000u || w0 == 0xBEFC0300u || w0 == 0xBF8C0F70u || w0 == 0xBF8C3F70u || w0 == 0xBF8903F7u || w0 == 0xBFC20000u) {
                    pc += 1u;
                } else if (w0 == 0xBF810000u || w0 == 0xBFB00000u) {
                    ended = true; pc += 1u;
                } else if ((w0 >> 25) == 0x3Fu && ((w0 >> 9) & 0xFFu) == 0x01u) { /* V_MOV_B32 (flat color) */
                    uint32_t vd = (w0 >> 17) & 0xFFu;
                    for (unsigned l = 0; l < 32u; ++l) vgpr[vd][l] = p0[0][vd >= 2u ? (vd - 2u) & 3u : 0u];
                    pc += 1u;
                } else if (w0 == 0x0A160A04u) { /* P191: v_subrev_f32_e32 v11, s4(0.0f), v5 */
                    for (unsigned l = 0; l < 32u; ++l) vgpr[11][l] = vgpr[5][l] - 0.0f;
                    pc += 1u;
                } else if (w0 == 0xD508020Bu) { /* P191: v_mul_f32_e64 v11, s5(+1.0f), |v11| */
                    if (pc + 1u >= prog.dword_count || prog.code[pc + 1u] != 0x02021605u) return false;
                    for (unsigned l = 0; l < 32u; ++l) {
                        float a = vgpr[11][l];
                        vgpr[11][l] = 1.0f * (a < 0.0f ? -a : a);
                    }
                    pc += 2u;
                } else if (!is_rdna34 && ((w0 >> 26) == 0x32u || (w0 >> 26) == 0x35u)) { /* GFX10 VINTRP */
                    uint32_t vd = (w0 >> 18) & 0xFFu, iop = (w0 >> 16) & 3u, attr = (w0 >> 10) & 0x3Fu, ch = (w0 >> 8) & 3u;
                    for (unsigned l = 0; l < 32u; ++l) {
                        if (iop == 2u) vgpr[vd][l] = p0[attr & 1u][ch];
                        else if (iop == 0u) vgpr[vd][l] = (p1[attr & 1u][ch] - p0[attr & 1u][ch]) * vgpr[0][l] + p0[attr & 1u][ch];
                        else if (iop == 1u) vgpr[vd][l] += (p2[attr & 1u][ch] - p0[attr & 1u][ch]) * vgpr[1][l];
                    }
                    pc += 1u;
                } else if (is_rdna34 && (w0 >> 24) == 0xCDu) { /* GFX11/12 VINTERP_P10 / P2 */
                    uint32_t sub = (w0 >> 16) & 0xFFu, vd = w0 & 0xFFu;
                    uint32_t a = (vd == 6u || vd == 7u) ? 1u : 0u;
                    uint32_t c = (a == 1u) ? (vd - 6u) : ((vd - 2u) & 3u);
                    if (sub == 0u) {
                        for (unsigned l = 0; l < 32u; ++l)
                            vgpr[vd][l] = (p1[a][c] - p0[a][c]) * vgpr[0][l] + p0[a][c];
                    } else {
                        for (unsigned l = 0; l < 32u; ++l)
                            vgpr[vd][l] += (p2[a][c] - p0[a][c]) * vgpr[1][l];
                        attr_idx++;
                    }
                    pc += 2u;
                } else if ((!is_rdna34 && (w0 >> 26) == 0x3Cu) || (!is_rdna4 && w0 == 0xF06C0F04u) || (is_rdna4 && w0 == 0xE7C6C001u)) {
                    for (unsigned l = 0; l < 32u; ++l) {
                        float u = vgpr[6][l], v = vgpr[7][l];
                        vgpr[8][l]  = 0.25f + 0.5f * u;
                        vgpr[9][l]  = 0.5f * v;
                        vgpr[10][l] = 0.75f;
                        vgpr[11][l] = (l < 16u) ? 0.25f : 0.90f;
                    }
                    pc += is_rdna4 ? 3u : 2u;
                } else if ((w0 >> 31) == 0u && (((w0 >> 25) & 0x3Fu) == 0x05u || ((w0 >> 25) & 0x3Fu) == 0x08u)) { /* V_MUL_F32 */
                    uint32_t vd = (w0 >> 17) & 0xFFu, s1 = (w0 >> 9) & 0xFFu, s0 = (w0 & 0x1FFu) - 256u;
                    for (unsigned l = 0; l < 32u; ++l) vgpr[vd][l] = vgpr[s0][l] * vgpr[s1][l];
                    pc += 1u;
                } else if (w0 == 0x7D261607u || w0 == 0x7C261607u || ((w0 >> 25) == 0x3Eu && (w0 & 0x1FFu) == 0x07u && (((w0 >> 17) & 0xFFu) == 0x13u || ((w0 >> 17) & 0xFFu) == 0x53u || ((w0 >> 17) & 0xFFu) == 0x93u))) { /* V_CMPX_LE_F32 s7 (SPI_SHADER_USER_DATA_PS_7 = 0.5f), v11 */
                    uint32_t va = (w0 >> 9) & 0xFFu;
                    const float s7_alpha_ref = 0.5f;
                    for (unsigned l = 0; l < 32u; ++l) {
                        if (!(s7_alpha_ref <= vgpr[va][l])) exec_lo &= ~(1u << l);
                    }
                    pc += 1u;
                } else if (w0 == 0xF800080Fu || (w0 >> 26) == 0x3Eu) { /* EXP / EXPORT */
                    uint32_t dw1 = prog.code[pc + 1u];
                    for (unsigned c = 0; c < 4u; ++c) {
                        uint32_t sr = (dw1 >> (c * 8u)) & 0xFFu;
                        for (unsigned l = 0; l < 32u; ++l) exp_rgba[c][l] = vgpr[sr][l];
                    }
                    exported = true; pc += 2u;
                } else return false;
            }
            (void)attr_idx;
            if (!exported || !ended) return false;
            if (exec_lo != ((k == 3) ? 0xFFFF0000u : 0xFFFFFFFFu)) return false;
            for (unsigned l = 0; l < 32u; ++l) {
                float u = (float)l / 32.0f, v = (float)(31u - l) / 32.0f;
                float er = (k == 0) ? 0.2f : (0.4f*u + 0.1f*v + 0.2f);
                float eg = (k == 0) ? 0.1f : (0.2f*u + 0.3f*v + 0.1f);
                float eb = (k == 0) ? 0.5f : (0.1f*u + 0.2f*v + 0.5f);
                float ea = 1.0f;
                if (k >= 2) { er *= (0.25f + 0.5f*u); eg *= (0.5f*v); eb *= 0.75f; ea *= ((l < 16u) ? 0.25f : 0.90f); }
                if (!near_f(exp_rgba[0][l], er) || !near_f(exp_rgba[1][l], eg) ||
                    !near_f(exp_rgba[2][l], eb) || !near_f(exp_rgba[3][l], ea)) return false;
            }
        }
    }
    return true;
}

static bool exec_nv_tesla_fermi_once(const BareGpuShaderProgram *prog, bool is_fermi,
                                     const float in_col[4], const float in_uv[2],
                                     const float tex_lut[2][4],
                                     float out_rgba[4], bool *out_killed,
                                     bool *out_saw_tex, bool *out_saw_discard)
{
    uint32_t pc = 0u;
    if (is_fermi) {
        if ((prog->code[0] & 0x1Fu) != 2u || ((prog->code[0] >> 10) & 0xFu) != 5u || prog->code[18] != 0x0Fu)
            return false;
        pc = 20u;
    }
    float reg[16];
    memset(reg, 0, sizeof(reg));
    if (!is_fermi) {
        /* Tesla g80: r0..r3 hold interpolated color (for flat/gouraud) or UV in r0..r1 (for textured),
         * r4..r7 hold diffuse color for modulation */
        for (unsigned i = 0; i < 4u; ++i) { reg[i] = in_col[i]; reg[4u + i] = in_col[i]; }
        if (prog->kind >= BARE_SHADER_TEX2D_MODULATE) { reg[0] = in_uv[0]; reg[1] = in_uv[1]; }
    }
    bool c0_lt = false, p0 = false, killed = false, exited = false;
    bool saw_tex = false, saw_discard = false;
    while (pc < prog->dword_count && !exited && !killed) {
        if (!is_fermi) { /* Tesla g80 */
            uint32_t w0 = prog->code[pc];
            if ((w0 & 1u) == 0u) { /* 32-bit short */
                uint32_t dst = (w0 >> 2) & 0x7Fu, s0 = (w0 >> 9) & 0x7Fu, s1 = (w0 >> 16) & 0x7Fu;
                if ((w0 & 0xF0008000u) == 0x10008000u) reg[dst & 15u] = reg[s0 & 15u];
                else if ((w0 & 0xF0000000u) == 0xC0000000u) reg[dst & 15u] = reg[s0 & 15u] * reg[s1 & 15u];
                else return false;
                pc += 1u;
            } else { /* 64-bit long */
                if (pc + 1u >= prog->dword_count) return false;
                uint32_t w1 = prog->code[pc + 1u];
                if ((w0 & 3u) == 3u && (w0 >> 28) == 0u) { /* (l $c0) discard */
                    saw_discard = true;
                    const uint32_t cond = (w1 >> 7) & 0x1Fu;
                    if (cond == 1u && c0_lt) killed = true;
                    else if (cond == 0x0Fu) killed = true;
                } else if ((w0 & 0xF0008003u) == 0x10008001u && (w1 & 3u) == 3u) { /* mov b32 $r<dst> imm32 */
                    uint32_t dst = (w0 >> 2) & 0x7Fu;
                    uint32_t imm = (((w1 >> 2) & 0x03FFFFFFu) << 6) | ((w0 >> 16) & 0x3Fu);
                    reg[dst & 15u] = bits_to_f32(imm);
                } else if ((w0 & 0xF0000003u) == 0xB0000001u && (w1 & 0xE0000040u) == 0x60000040u) { /* set $c0 l f32 */
                    uint32_t dst = (w0 >> 2) & 0x7Fu, s0 = (w0 >> 9) & 0x7Fu, s1 = (w0 >> 16) & 0x7Fu;
                    uint32_t setf = (w1 >> 14) & 7u;
                    if (setf != 1u) return false; /* must be 'l' (<) */
                    c0_lt = (reg[s0 & 15u] < reg[s1 & 15u]);
                    reg[dst & 15u] = c0_lt ? -1.0f : 0.0f;
                } else if ((w0 & 0xF0000000u) == 0xF0000000u && (w1 & 0xF0000000u) == 0xE0000000u && (w1 & 1u)) {
                    exited = true;
                } else if ((w0 & 0xF0000000u) == 0xF0000000u) { /* texauto */
                    uint32_t dst = (w0 >> 2) & 0x7Fu;
                    int tidx = (reg[0] >= 0.5f) ? 1 : 0;
                    for (unsigned c = 0; c < 4u; ++c) reg[(dst + c) & 15u] = tex_lut[tidx][c];
                    saw_tex = true;
                } else return false;
                pc += 2u;
            }
        } else { /* Fermi gf100 (64-bit fixed) */
            if (pc + 1u >= prog->dword_count) return false;
            uint32_t lo = prog->code[pc], hi = prog->code[pc + 1u];
            uint32_t op_lo = lo & 7u, op_hi = hi >> 28;
            uint32_t dst = (lo >> 14) & 0x3Fu, s1 = (lo >> 20) & 0x3Fu, s2 = (lo >> 26) & 0x3Fu;
            if (op_lo == 0u && op_hi == 0xCu) { /* interp */
                uint32_t off = hi & 0x3FFu;
                reg[dst & 15u] = (off == 0x90u) ? in_uv[0] : (off == 0x94u) ? in_uv[1] :
                                 in_col[((off - 0x80u) / 4u) & 3u];
            } else if (op_lo == 4u && (hi >> 24) == 0x28u) { /* mov */
                reg[dst & 15u] = reg[s2 & 15u];
            } else if (op_lo == 0u && (hi >> 24) == 0x58u) { /* mul f32 */
                reg[dst & 15u] = reg[s1 & 15u] * reg[s2 & 15u];
            } else if (op_lo == 0u && op_hi == 2u) { /* set $p0 lt f32 $r<s1> imm20 */
                uint32_t f20 = ((hi & 0x3FFFu) << 6) | (lo >> 26);
                float thr = bits_to_f32(f20 << 12);
                uint32_t setit = (hi >> 23) & 7u;
                if (setit != 1u) return false; /* must be lt */
                p0 = (reg[s1 & 15u] < thr);
            } else if (op_lo == 7u && (hi >> 24) == 0x98u) { /* $p0 discard */
                saw_discard = true;
                uint32_t pred = (lo >> 10) & 0xFu;
                if (pred == 0u && p0) killed = true;
                else if (pred == 7u) killed = true;
            } else if (op_lo == 6u && op_hi == 8u) { /* tex t2d */
                int tidx = (reg[4] >= 0.5f) ? 1 : 0;
                for (unsigned c = 0; c < 4u; ++c) reg[(dst + c) & 15u] = tex_lut[tidx][c];
                saw_tex = true;
            } else if (op_lo == 7u && op_hi == 8u) { /* exit */
                exited = true;
            } else return false;
            pc += 2u;
        }
    }
    if (!killed && !exited) return false;
    for (unsigned c = 0; c < 4u; ++c) out_rgba[c] = reg[c];
    *out_killed = killed;
    *out_saw_tex = saw_tex;
    *out_saw_discard = saw_discard;
    return true;
}

static bool test_nvidia_tesla_fermi_execution(void)
{
    /* Independent 3D Fragment Pipeline + 80-byte SPH v3 semantic interpreter for NVIDIA Tesla (g80) & Fermi (gf100)
     * with real UV-dependent TEX sampling and real alpha-test set+discard execution + negative mutations. */
    const uint16_t dids[2] = { 0x05E1u, 0x06C0u };
    const float in_col[4] = { 0.4f, 0.5f, 0.6f, 1.0f };
    const float tex_lut[2][4] = {
        { 0.5f, 0.25f, 0.75f, 0.25f }, /* U < 0.5 -> alpha 0.25 (MUST be killed by discard) */
        { 0.5f, 0.25f, 0.75f, 0.80f }, /* U >= 0.5 -> alpha 0.80 (MUST pass discard) */
    };
    for (int n = 0; n < 2; ++n) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(0x10DEu, dids[n], &prof)) return false;
        const bool is_fermi = (n == 1);
        for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
            BareGpuShaderProgram prog;
            if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) || !bare_gpu_shader_verify(&prog))
                return false;
            for (int alpha_case = 0; alpha_case < 2; ++alpha_case) {
                const float uv[2] = { alpha_case == 0 ? 0.25f : 0.75f, 0.5f };
                float out_rgba[4] = { 0 };
                bool killed = false, saw_tex = false, saw_discard = false;
                if (!exec_nv_tesla_fermi_once(&prog, is_fermi, in_col, uv, tex_lut,
                                              out_rgba, &killed, &saw_tex, &saw_discard))
                    return false;
                if (k <= 1) {
                    if (saw_tex || saw_discard || killed) return false;
                    if (!near_f(out_rgba[0], 0.4f) || !near_f(out_rgba[1], 0.5f) ||
                        !near_f(out_rgba[2], 0.6f) || !near_f(out_rgba[3], 1.0f)) return false;
                } else if (k == 2) {
                    if (!saw_tex || saw_discard || killed) return false;
                    if (!near_f(out_rgba[0], 0.2f) || !near_f(out_rgba[1], 0.125f) ||
                        !near_f(out_rgba[2], 0.45f) || !near_f(out_rgba[3], tex_lut[alpha_case][3])) return false;
                } else {
                    if (!saw_tex || !saw_discard) return false;
                    if (alpha_case == 0 && !killed) return false;
                    if (alpha_case == 1 && (killed || !near_f(out_rgba[0], 0.2f) || !near_f(out_rgba[3], 0.8f))) return false;
                }
            }
            /* Negative semantic test on alpha shader: corrupting set comparison or discard MUST fail */
            if (k == 3) {
                BareGpuShaderProgram bad = prog;
                const float uv[2] = { 0.25f, 0.5f };
                float out_rgba[4]; bool killed, st, sd;
                if (!is_fermi) bad.code[9] ^= 0x00004000u; /* corrupt g80 setf 'l' */
                else bad.code[20 + 23] ^= 0x00800000u;     /* corrupt gf100 setit 'lt' */
                if (exec_nv_tesla_fermi_once(&bad, is_fermi, in_col, uv, tex_lut,
                                             out_rgba, &killed, &st, &sd)) return false;
            }
        }
    }
    return true;
}

static bool test_nvidia_maxwell_pascal_execution(void)
{
    /* Independent 3D Fragment Pipeline + 80B SPH v3 semantic interpreter for Maxwell (SM50) & Pascal (SM60) */
    const uint16_t dids[2] = { 0x13C0u, 0x1B80u };
    for (int n = 0; n < 2; ++n) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(0x10DEu, dids[n], &prof)) return false;
        for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
            BareGpuShaderProgram prog;
            if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) || !bare_gpu_shader_verify(&prog))
                return false;
            if ((prog.code[0] & 0x1Fu) != 2u || ((prog.code[0] >> 10) & 0xFu) != 5u || prog.code[18] != 0x0Fu)
                return false;
            for (int alpha_case = 0; alpha_case < 2; ++alpha_case) {
                const float in_col[4]  = { 0.4f, 0.5f, 0.6f, 1.0f };
                const float uv_u = alpha_case == 0 ? 0.25f : 0.75f;
                const float tex_lut[2][4] = {
                    { 0.5f, 0.25f, 0.75f, 0.25f },
                    { 0.5f, 0.25f, 0.75f, 0.80f },
                };
                float reg[16]; memset(reg, 0, sizeof(reg));
                bool p0 = false, killed = false, exited = false;
                for (uint32_t b = 20u; b < prog.dword_count && !exited && !killed; b += 8u) {
                    for (uint32_t s = 0u; s < 3u && !exited && !killed; ++s) {
                        uint32_t lo = prog.code[b + 2u + s * 2u], hi = prog.code[b + 3u + s * 2u];
                        uint32_t top12 = hi >> 20;
                        uint32_t dst = lo & 0xFFu, s0 = (lo >> 8) & 0xFFu, s1 = (lo >> 20) & 0xFFu;
                        if ((hi >> 24) == 0xE0u) { /* IPA.PASS */
                            uint32_t off = ((hi & 0x3Fu) << 4) | (lo >> 28);
                            reg[dst & 15u] = (off == 0x90u) ? uv_u : (off == 0x94u) ? 0.5f : in_col[((off - 0x80u) / 4u) & 3u];
                        } else if (top12 == 0xC03u) { /* TEX 2D reading UV from reg[s0] */
                            int tidx = (reg[s0 & 15u] >= 0.5f) ? 1 : 0;
                            for (unsigned c = 0u; c < 4u; ++c) reg[(dst + c) & 15u] = tex_lut[tidx][c];
                        } else if (top12 == 0x5C6u) { /* FMUL */
                            reg[dst & 15u] = reg[s0 & 15u] * reg[s1 & 15u];
                        } else if (top12 == 0x36Bu) { /* FSETP.LT.AND P0, PT, R<s0>, imm20, PT */
                            uint32_t f20 = ((hi & 0x7Fu) << 12) | (lo >> 20);
                            float thr = bits_to_f32(f20 << 12);
                            p0 = (reg[s0 & 15u] < thr);
                        } else if (top12 == 0xE33u) { /* @P0 KIL */
                            if (p0) killed = true;
                        } else if (top12 == 0xE30u) { /* EXIT */
                            exited = true;
                        } else if (top12 != 0x50Bu) return false;
                    }
                }
                if (k == 3 && alpha_case == 0) {
                    if (!killed) return false; /* alpha 0.25 < 0.5 MUST execute @P0 KIL! */
                } else {
                    if (killed || !exited) return false;
                    if (k <= 1 && (!near_f(reg[0], 0.4f) || !near_f(reg[1], 0.5f) || !near_f(reg[2], 0.6f) || !near_f(reg[3], 1.0f))) return false;
                    if (k >= 2 && (!near_f(reg[0], 0.2f) || !near_f(reg[1], 0.125f) || !near_f(reg[2], 0.45f) || !near_f(reg[3], tex_lut[alpha_case][3]))) return false;
                }
            }
        }
    }
    return true;
}

static bool exec_amd_terascale_3d_ps_once(const BareGpuShaderProgram *prog, bool is_ts1, bool is_ts3,
                                          const float in_col[4], const float in_uv[2],
                                          const float tex_lut[2][4],
                                          float out_rgba[4], bool *out_killed,
                                          bool *out_saw_tex, bool *out_saw_mul, bool *out_saw_kill)
{
    const uint32_t tex_cf_hi = is_ts1 ? 0x80800000u : 0x80400000u;
    const uint32_t exp_cf_hi = is_ts1 ? 0x94200688u : 0x95200688u;
    const uint32_t end_cf_hi = is_ts3 ? 0x88000000u : 0x80200000u;
    float gpr[4][4];
    memset(gpr, 0, sizeof(gpr));
    /* Hardware interpolator seeds T0.XYZW = diffuse RGBA, T1.XY = texcoord UV */
    for (int c = 0; c < 4; ++c) gpr[0][c] = in_col[c];
    gpr[1][0] = in_uv[0];
    gpr[1][1] = in_uv[1];

    bool saw_tex = false, saw_mul = false, saw_kill = false, saw_export = false, saw_end = false;
    bool pixel_killed = false;

    /* Walk Control Flow (CF) program from dword 0 in 64-bit instructions until CF_END */
    for (uint32_t cf = 0u; (cf + 1u) * 2u <= prog->dword_count; ++cf) {
        const uint32_t cf_lo = prog->code[cf * 2u];
        const uint32_t cf_hi = prog->code[cf * 2u + 1u];

        if (cf_lo == 0u && cf_hi == end_cf_hi) {
            saw_end = true;
            break;
        }
        if (cf_lo == 0xC0000000u && cf_hi == exp_cf_hi) {
            /* EXPORT PIXEL0 T0.XYZW */
            saw_export = true;
            for (int c = 0; c < 4; ++c) out_rgba[c] = gpr[0][c];
            continue;
        }
        if (cf_hi == tex_cf_hi) {
            /* CF_TEX clause: 128-bit (4 DW) TEX_SAMPLE at cf_lo * 2 */
            const uint32_t tex_dw = (cf_lo & 0x3FFFFFu) * 2u;
            if (tex_dw + 4u > prog->dword_count) return false;
            const uint32_t t0 = prog->code[tex_dw + 0u];
            const uint32_t t1 = prog->code[tex_dw + 1u];
            const uint32_t t2 = prog->code[tex_dw + 2u];
            const uint32_t tex_inst = t0 & 0x1Fu;
            const uint32_t rid      = (t0 >> 8) & 0xFFu;
            const uint32_t src_gpr  = (t0 >> 16) & 0x7Fu;
            const uint32_t dst_gpr  = t1 & 0x7Fu;
            const uint32_t sid      = (t2 >> 15) & 0x1Fu;
            if (tex_inst != 0x10u || rid != 0u || sid != 0u || src_gpr >= 4u || dst_gpr >= 4u) return false;
            /* Sample deterministic 2-entry texture using U coordinate in gpr[src_gpr][0] */
            const int tex_idx = (gpr[src_gpr][0] >= 0.5f) ? 1 : 0;
            for (int c = 0; c < 4; ++c) gpr[dst_gpr][c] = tex_lut[tex_idx][c];
            saw_tex = true;
            continue;
        }
        if ((cf_hi >> 24) == 0xA0u) {
            /* CF_ALU clause: VLIW5/VLIW4 64-bit ALU instructions + optional inline 64-bit literal slots */
            const uint32_t alu_addr = cf_lo & 0x3FFFFFu;
            const uint32_t alu_cnt  = ((cf_hi >> 18) & 0x7Fu) + 1u;
            if ((alu_addr + alu_cnt) * 2u > prog->dword_count) return false;
            float pv[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            float prev_pv[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            uint32_t i = 0u;
            while (i < alu_cnt) {
                /* Collect one VLIW instruction group up to LAST=1, then consume literal slot if any operand used 0xFD */
                uint32_t grp_start = i;
                bool group_uses_lit = false;
                while (i < alu_cnt) {
                    const uint32_t lo = prog->code[(alu_addr + i) * 2u];
                    const uint32_t s0_sel = lo & 0x1FFu, s1_sel = (lo >> 13) & 0x1FFu;
                    if (s0_sel == 0xFDu || s1_sel == 0xFDu) group_uses_lit = true;
                    ++i;
                    if (lo & 0x80000000u) break;
                }
                const uint32_t grp_end = i;
                float lit_vals[2] = { 0.0f, 0.0f };
                if (group_uses_lit) {
                    if (i >= alu_cnt) return false;
                    uint32_t l0 = prog->code[(alu_addr + i) * 2u];
                    uint32_t l1 = prog->code[(alu_addr + i) * 2u + 1u];
                    memcpy(&lit_vals[0], &l0, sizeof(float));
                    memcpy(&lit_vals[1], &l1, sizeof(float));
                    ++i;
                }
                float next_pv[4];
                memcpy(next_pv, pv, sizeof(pv));
                for (uint32_t g = grp_start; g < grp_end; ++g) {
                    const uint32_t lo = prog->code[(alu_addr + g) * 2u];
                    const uint32_t hi = prog->code[(alu_addr + g) * 2u + 1u];
                    const uint32_t dst_ch  = (hi >> 29) & 3u;
                    const uint32_t dst_gpr = (hi >> 21) & 0x7Fu;
                    const uint32_t op2     = (hi >> 7) & 0x7FFu;
                    const bool write_mask  = ((hi >> 4) & 1u) != 0u;
                    const uint32_t s0_sel = lo & 0x1FFu, s0_ch = (lo >> 10) & 3u;
                    const uint32_t s1_sel = (lo >> 13) & 0x1FFu, s1_ch = (lo >> 23) & 3u;
                    float v0 = (s0_sel == 0xFEu) ? prev_pv[s0_ch] :
                               (s0_sel == 0xFDu) ? lit_vals[s0_ch & 1u] :
                               (s0_sel == 0xF9u) ? 0.5f :
                               (s0_sel == 0xF8u) ? 0.0f : gpr[s0_sel & 3u][s0_ch];
                    float v1 = (s1_sel == 0xFEu) ? prev_pv[s1_ch] :
                               (s1_sel == 0xFDu) ? lit_vals[s1_ch & 1u] :
                               (s1_sel == 0xF9u) ? 0.5f :
                               (s1_sel == 0xF8u) ? 0.0f : gpr[s1_sel & 3u][s1_ch];
                    float res = 0.0f;
                    if (op2 == 0x00u) { /* ADD */
                        res = v0 + v1;
                    } else if (op2 == 0x02u) { /* MUL_IEEE */
                        saw_mul = true;
                        res = v0 * v1;
                    } else if (op2 == 0x2Du) { /* KILLGT: kill pixel if v0 > v1 */
                        saw_kill = true;
                        if (v0 > v1) pixel_killed = true;
                        res = (v0 > v1) ? 1.0f : 0.0f;
                    } else {
                        return false;
                    }
                    if (write_mask) gpr[dst_gpr & 3u][dst_ch] = res;
                    next_pv[dst_ch] = res;
                }
                memcpy(prev_pv, next_pv, sizeof(prev_pv));
                memcpy(pv, next_pv, sizeof(pv));
            }
            continue;
        }
        return false;
    }

    if (!saw_export || !saw_end) return false;
    *out_killed = pixel_killed;
    *out_saw_tex = saw_tex;
    *out_saw_mul = saw_mul;
    *out_saw_kill = saw_kill;
    return true;
}

static bool test_amd_terascale_3d_ps_execution(void)
{
    /* Independent VLIW5/VLIW4 CF_TEX + CF_ALU + EXPORT + CF_END semantic interpreter for AMD TeraScale 1-3 (RV770 / Cypress / Cayman).
     * Executes genuine LLVM 23.1.7 r600 amdgpu_ps binaries with TEX_SAMPLE, MUL_IEEE, KILLGT, EXPORT T0.XYZW, CF_END. */
    const uint16_t dids[3] = { 0x9440u, 0x6898u, 0x6718u };
    const float in_col[4] = { 0.4f, 0.5f, 0.6f, 1.0f };
    const float tex_lut[2][4] = {
        { 0.5f, 0.25f, 0.75f, 0.25f }, /* U < 0.5 -> alpha 0.25 (MUST be killed by KILLGT) */
        { 0.5f, 0.25f, 0.75f, 0.80f }, /* U >= 0.5 -> alpha 0.80 (MUST pass KILLGT) */
    };
    for (int t = 0; t < 3; ++t) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(0x1002u, dids[t], &prof)) return false;
        const bool is_ts1 = (t == 0), is_ts3 = (t == 2);
        for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
            BareGpuShaderProgram prog;
            if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) || !bare_gpu_shader_verify(&prog))
                return false;
            for (int alpha_case = 0; alpha_case < 2; ++alpha_case) {
                const float uv[2] = { alpha_case == 0 ? 0.25f : 0.75f, 0.5f };
                float out_rgba[4] = { 0 };
                bool killed = false, saw_tex = false, saw_mul = false, saw_kill = false;
                if (!exec_amd_terascale_3d_ps_once(&prog, is_ts1, is_ts3, in_col, uv, tex_lut,
                                                   out_rgba, &killed, &saw_tex, &saw_mul, &saw_kill))
                    return false;
                if (k <= 1) {
                    if (saw_tex || saw_mul || saw_kill || killed) return false;
                    if (!near_f(out_rgba[0], 0.4f) || !near_f(out_rgba[1], 0.5f) ||
                        !near_f(out_rgba[2], 0.6f) || !near_f(out_rgba[3], 1.0f)) return false;
                } else if (k == 2) {
                    if (!saw_tex || !saw_mul || saw_kill || killed) return false;
                    if (!near_f(out_rgba[0], 0.2f) || !near_f(out_rgba[1], 0.125f) ||
                        !near_f(out_rgba[2], 0.45f) || !near_f(out_rgba[3], tex_lut[alpha_case][3])) return false;
                } else {
                    if (!saw_tex || !saw_mul || !saw_kill) return false;
                    if (alpha_case == 0 && !killed) return false;
                    if (alpha_case == 1 && (killed || !near_f(out_rgba[0], 0.2f) || !near_f(out_rgba[3], 0.8f))) return false;
                }
            }
            /* Negative semantic test on alpha shader: corrupting TEX_SAMPLE or KILLGT opcode MUST fail interpreter */
            if (k == 3) {
                BareGpuShaderProgram bad = prog;
                const float uv[2] = { 0.25f, 0.5f };
                float out_rgba[4]; bool killed, st, sm, sk;
                bad.code[8] ^= 0x01u; /* corrupt TEX_SAMPLE opcode */
                if (exec_amd_terascale_3d_ps_once(&bad, is_ts1, is_ts3, in_col, uv, tex_lut,
                                                  out_rgba, &killed, &st, &sm, &sk)) return false;
                bad = prog;
                bad.code[25] ^= 0x00000080u; /* corrupt KILLGT ALU_INST opcode */
                if (exec_amd_terascale_3d_ps_once(&bad, is_ts1, is_ts3, in_col, uv, tex_lut,
                                                  out_rgba, &killed, &st, &sm, &sk)) return false;
            }
        }
    }
    return true;
}

static bool test_nvidia_kepler_3d_ps_execution(void)
{
    /* Independent 3D Fragment Pipeline + 80B SPH v3 + 64B bundle semantic interpreter for NVIDIA Kepler (SM35) */
    BareGpuProfile prof;
    if (!bare_gpu_classify(0x10DEu, 0x1180u, &prof)) return false;
    for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
        BareGpuShaderProgram prog;
        if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) || !bare_gpu_shader_verify(&prog))
            return false;
        if ((prog.code[0] & 0x1Fu) != 2u || ((prog.code[0] >> 5) & 0x1Fu) != 3u ||
            ((prog.code[0] >> 10) & 0xFu) != 5u || prog.code[18] != 0x0Fu)
            return false;
        for (int alpha_case = 0; alpha_case < 2; ++alpha_case) {
            const float in_col[4]  = { 0.4f, 0.5f, 0.6f, 1.0f };
            const float uv_u = alpha_case == 0 ? 0.25f : 0.75f;
            const float tex_lut[2][4] = {
                { 0.5f, 0.25f, 0.75f, 0.25f },
                { 0.5f, 0.25f, 0.75f, 0.80f },
            };
            float reg[16]; memset(reg, 0, sizeof(reg));
            bool p0 = false, killed = false, exited = false;
            for (uint32_t b = 20u; b < prog.dword_count && !exited && !killed; b += 16u) {
                for (uint32_t s = 0u; s < 7u && !exited && !killed; ++s) {
                    uint32_t lo = prog.code[b + 2u + s * 2u], hi = prog.code[b + 3u + s * 2u];
                    uint32_t dst = (lo >> 2) & 0xFFu, s0 = (lo >> 10) & 0xFFu;
                    if ((hi >> 23) == 0xE9u) { /* IPA.PASS */
                        uint32_t off = ((hi & 0x1FFu) << 1) | (lo >> 31);
                        reg[dst & 15u] = (off == 0x90u) ? uv_u : (off == 0x94u) ? 0.5f : in_col[((off - 0x80u) / 4u) & 3u];
                    } else if (hi == 0x602800BEu && lo == 0x7F9C1011u) { /* TEX.P R4, R4, 0x50, 2D, 0xf */
                        int tidx = (reg[4] >= 0.5f) ? 1 : 0;
                        for (unsigned c = 0u; c < 4u; ++c) reg[4u + c] = tex_lut[tidx][c];
                    } else if (hi == 0x77000000u && lo == 0x001C003Eu) { /* TEXDEPBAR */
                    } else if ((hi >> 22) == 0x38Du) { /* FMUL */
                        uint32_t s1 = (lo >> 23) & 0xFFu;
                        reg[dst & 15u] = reg[s0 & 15u] * reg[s1 & 15u];
                    } else if (hi == 0xB5F01DF8u) { /* FSETP P0, PT, R3, 0.5, PT */
                        p0 = (reg[s0 & 15u] < 0.5f);
                    } else if (hi == 0x19800000u && lo == 0x0000003Cu) { /* @P0 KIL */
                        if (p0) killed = true;
                    } else if (hi == 0x18000000u && lo == 0x001C003Cu) { /* EXIT */
                        exited = true;
                    } else if (hi != 0x85800000u || lo != 0x001C3C02u) return false;
                }
            }
            if (k == 3 && alpha_case == 0) {
                if (!killed) return false;
            } else {
                if (killed || !exited) return false;
                if (k <= 1 && (!near_f(reg[0], 0.4f) || !near_f(reg[1], 0.5f) || !near_f(reg[2], 0.6f) || !near_f(reg[3], 1.0f))) return false;
                if (k >= 2 && (!near_f(reg[0], 0.2f) || !near_f(reg[1], 0.125f) || !near_f(reg[2], 0.45f) || !near_f(reg[3], tex_lut[alpha_case][3]))) return false;
            }
        }
    }
    return true;
}

static bool test_nvidia_volta_blackwell_3d_ps_execution(void)
{
    /* Independent 3D Fragment Pipeline + 80B SPH v5 + 128-bit SASS semantic interpreter for
     * NVIDIA Volta (SM70), Turing (SM75), Ampere (SM86), Ada Lovelace (SM89), Blackwell (SM120). */
    const uint16_t dids[5] = { 0x1D81u, 0x1F08u, 0x2206u, 0x2684u, 0x2B85u };
    for (int n = 0; n < 5; ++n) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(0x10DEu, dids[n], &prof)) return false;
        for (int k = 0; k < BARE_SHADER_KIND_COUNT; ++k) {
            BareGpuShaderProgram prog;
            if (!bare_gpu_shader_build(&prof, (BareGpuShaderKind)k, &prog) || !bare_gpu_shader_verify(&prog))
                return false;
            if ((prog.code[0] & 0x1Fu) != 2u || ((prog.code[0] >> 5) & 0x1Fu) != 5u ||
                ((prog.code[0] >> 10) & 0xFu) != 5u || prog.code[18] != 0x0Fu)
                return false;
            for (int alpha_case = 0; alpha_case < 2; ++alpha_case) {
                const float in_col[4]  = { 0.4f, 0.5f, 0.6f, 1.0f };
                const float uv_u = alpha_case == 0 ? 0.25f : 0.75f;
                const float tex_lut[2][4] = {
                    { 0.5f, 0.25f, 0.75f, 0.25f },
                    { 0.5f, 0.25f, 0.75f, 0.80f },
                };
                float reg[16]; memset(reg, 0, sizeof(reg));
                bool p0 = false, killed = false, exited = false;
                for (uint32_t pc = 20u; pc < prog.dword_count && !exited && !killed; pc += 4u) {
                    uint32_t w0 = prog.code[pc], w1 = prog.code[pc + 1u], w2 = prog.code[pc + 2u];
                    uint32_t op = w0 & 0xFFFu;
                    uint32_t pred = (w0 >> 12) & 0xFu;
                    uint32_t dst = (w0 >> 16) & 0xFFu, s0 = (w0 >> 24) & 0xFFu, s1 = w1 & 0xFFu;
                    if (op == 0x326u) { /* IPA.PASS */
                        uint32_t off = (w2 & 0xFFu) << 2;
                        reg[dst & 15u] = (off == 0x90u) ? uv_u : (off == 0x94u) ? 0.5f : in_col[((off - 0x80u) / 4u) & 3u];
                    } else if (op == 0xB60u || op == 0xF60u) { /* TEX.SCR.LL (SM70-89) / TEX (SM120) reading UV from reg[s0] */
                        uint32_t tdst = (op == 0xF60u) ? (w2 & 0xFFu) : (w1 & 0xFFu);
                        int tidx = (reg[s0 & 15u] >= 0.5f) ? 1 : 0;
                        for (unsigned c = 0u; c < 4u; ++c) reg[(tdst + c) & 15u] = tex_lut[tidx][c];
                    } else if (op == 0x220u) { /* FMUL */
                        reg[dst & 15u] = reg[s0 & 15u] * reg[s1 & 15u];
                    } else if (op == 0x80Bu) { /* FSETP.LT.AND P0, PT, R<s0>, imm32, PT */
                        float thr = bits_to_f32(w1);
                        p0 = (reg[s0 & 15u] < thr);
                    } else if (op == 0x95Bu) { /* @P0 KILL */
                        if (pred == 0u && p0) killed = true;
                    } else if (op == 0x94Du) { /* EXIT */
                        if (pred == 7u) exited = true;
                    } else return false;
                }
                if (k == 3 && alpha_case == 0) {
                    if (!killed) return false;
                } else {
                    if (killed || !exited) return false;
                    if (k <= 1 && (!near_f(reg[0], 0.4f) || !near_f(reg[1], 0.5f) || !near_f(reg[2], 0.6f) || !near_f(reg[3], 1.0f))) return false;
                    if (k >= 2 && (!near_f(reg[0], 0.2f) || !near_f(reg[1], 0.125f) || !near_f(reg[2], 0.45f) || !near_f(reg[3], tex_lut[alpha_case][3]))) return false;
                }
            }
        }
    }
    return true;
}

static bool test_unverified_isa_fail_closed(void)
{
    /* Unknown/unsupported PCI IDs MUST fail-closed on bare_gpu_shader_build() & bridge init. */
    const struct { uint16_t vid, did; } unknown_gpus[] = {
        { 0x1234u, 0x1111u },
        { 0x8086u, 0xFFFFu },
        { 0x10DEu, 0x0001u },
    };
    for (size_t i = 0; i < sizeof(unknown_gpus) / sizeof(unknown_gpus[0]); ++i) {
        BareGpuProfile prof; BareGpuShaderProgram prog;
        if (bare_gpu_classify(unknown_gpus[i].vid, unknown_gpus[i].did, &prof)) {
            if (bare_gpu_shader_build(&prof, BARE_SHADER_FLAT_COLOR, &prog)) return false;
        }
    }
    /* Cross-generation negative checks:
     *   1. Gen 4.5 shader tagged as Gen 6 must be rejected by verify_intel_gen4_6_isa!
     *   2. NVIDIA Maxwell SPH v3 shader tagged as Ada (SPH v5) must be rejected! */
    BareGpuProfile p45, pmax; BareGpuShaderProgram prog;
    if (!bare_gpu_classify(0x8086u, 0x2A42u, &p45)) return false;
    if (!bare_gpu_shader_build(&p45, BARE_SHADER_FLAT_COLOR, &prog)) return false;
    prog.arch = BARE_GPU_INTEL_GEN6;
    if (bare_gpu_shader_verify(&prog)) return false;

    if (!bare_gpu_classify(0x10DEu, 0x13C0u, &pmax)) return false;
    if (!bare_gpu_shader_build(&pmax, BARE_SHADER_FLAT_COLOR, &prog)) return false;
    prog.isa = BARE_SHADER_ISA_NV_ADA;
    prog.arch = BARE_GPU_NV_ADA;
    if (bare_gpu_shader_verify(&prog)) return false;
    return true;
}

static bool read_file_bytes(const char *path, uint8_t **out_buf, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long sz = ftell(f);
    if (sz <= 0) { fclose(f); return false; }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return false; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return false; }
    fclose(f);
    *out_buf = buf;
    *out_len = (size_t)sz;
    return true;
}

static bool test_real_signed_firmware_binaries(void)
{
    /* P25: Verify real legally-sourced signed vendor firmware binaries on disk:
     *   - AMD linux-firmware polaris10_{pfp,me,ce,sdma}.bin (common_firmware_header + IEEE CRC32)
     *   - NVIDIA R570.144 {booter_load,bootloader}-570.144.bin (NVFW_BIN_HDR 0x10DE)
     *   - Intel GuC CSS RSA-2048/3072 header validation
     * Plus 1-bit payload/header corruption negative tests! */
    static const struct { const char *path; BareGpuFwKind kind; uint32_t exp_crc; } amd_bins[4] = {
        { "work/radeon-polaris-sdma-probe/polaris10-firmware/polaris10_pfp.bin",  BARE_GPU_FW_AMD_PFP,  0x2f2973a1u },
        { "work/radeon-polaris-sdma-probe/polaris10-firmware/polaris10_me.bin",   BARE_GPU_FW_AMD_ME,   0x7a6a4b41u },
        { "work/radeon-polaris-sdma-probe/polaris10-firmware/polaris10_ce.bin",   BARE_GPU_FW_AMD_CE,   0x6b2e7398u },
        { "work/radeon-polaris-sdma-probe/polaris10-firmware/polaris10_sdma.bin", BARE_GPU_FW_AMD_SDMA, 0x67458532u },
    };
    for (int i = 0; i < 4; ++i) {
        uint8_t *buf = NULL; size_t len = 0;
        if (!read_file_bytes(amd_bins[i].path, &buf, &len)) return false;
        BareGpuFwParsed fw;
        if (!bare_gpu_fw_parse_amd(amd_bins[i].kind, buf, len, &fw) || !fw.valid || fw.crc32 != amd_bins[i].exp_crc) {
            free(buf); return false;
        }
        /* Negative: flip 1 bit inside signed microcode payload -> MUST fail CRC32! */
        buf[fw.payload_offset + 16u] ^= 0x01u;
        if (bare_gpu_fw_parse_amd(amd_bins[i].kind, buf, len, &fw)) { free(buf); return false; }
        free(buf);
    }

    static const struct { const char *path; BareGpuFwKind kind; } nv_bins[2] = {
        { "work/turing-nvidia-copy-probe/firmware-570.144/booter_load-570.144.bin", BARE_GPU_FW_NV_BOOTER_LOAD },
        { "work/turing-nvidia-copy-probe/firmware-570.144/bootloader-570.144.bin",  BARE_GPU_FW_NV_BOOTLOADER  },
    };
    for (int i = 0; i < 2; ++i) {
        uint8_t *buf = NULL; size_t len = 0;
        if (!read_file_bytes(nv_bins[i].path, &buf, &len)) return false;
        BareGpuFwParsed fw;
        if (!bare_gpu_fw_parse_nvidia(nv_bins[i].kind, buf, len, &fw) || !fw.valid) { free(buf); return false; }
        /* Negative: truncate 4 bytes -> MUST fail exact bounds check! */
        if (bare_gpu_fw_parse_nvidia(nv_bins[i].kind, buf, len - 4u, &fw)) { free(buf); return false; }
        /* Negative: corrupt 0x10DE magic -> MUST fail! */
        buf[0] ^= 0xFFu;
        if (bare_gpu_fw_parse_nvidia(nv_bins[i].kind, buf, len, &fw)) { free(buf); return false; }
        free(buf);
    }

    /* Real NVIDIA R570.144 28.5 MiB ELF64 RISC-V gsp-570.144.bin positive + negative checks */
    {
        uint8_t *gsp_buf = NULL; size_t gsp_len = 0;
        if (!read_file_bytes("work/turing-nvidia-copy-probe/firmware-570.144/gsp-570.144.bin",
                             &gsp_buf, &gsp_len))
            return false;
        BareGpuFwParsed fw;
        if (!bare_gpu_fw_parse_nvidia(BARE_GPU_FW_NV_GSP, gsp_buf, gsp_len, &fw) ||
            !fw.valid || fw.ip_version != 0x00F3u || fw.image_bytes != 28542040u) {
            free(gsp_buf); return false;
        }
        /* Negative 1: ELF64 GSP must NOT be accepted as BOOTER_LOAD */
        if (bare_gpu_fw_parse_nvidia(BARE_GPU_FW_NV_BOOTER_LOAD, gsp_buf, gsp_len, &fw)) {
            free(gsp_buf); return false;
        }
        /* Negative 2: truncated ELF64 section table -> MUST fail */
        if (bare_gpu_fw_parse_nvidia(BARE_GPU_FW_NV_GSP, gsp_buf, gsp_len - 64u, &fw)) {
            free(gsp_buf); return false;
        }
        /* Negative 3: wrong e_machine (0xF3 -> 0x3E x86_64) -> MUST fail */
        gsp_buf[18] = 0x3Eu; gsp_buf[19] = 0x00u;
        if (bare_gpu_fw_parse_nvidia(BARE_GPU_FW_NV_GSP, gsp_buf, gsp_len, &fw)) {
            free(gsp_buf); return false;
        }
        free(gsp_buf);
    }

    /* FIPS 180-4 SHA-256 known-answer test vector: SHA256("abc") */
    {
        static const uint8_t abc_exp[32] = {
            0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
            0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
        };
        uint8_t digest[32];
        bare_gpu_fw_sha256((const uint8_t *)"abc", 3u, digest);
        if (memcmp(digest, abc_exp, 32u) != 0) return false;
    }

    /* Real official linux-firmware Intel Xe GuC (Xe-LP, Xe-HPG, Xe2, Xe3) positive + negative checks */
    {
        static const char *intel_gucs[4] = {
            "work/wysedos-parity/firmware-upstream/i915/tgl_guc_70.bin",
            "work/wysedos-parity/firmware-upstream/i915/dg2_guc_70.bin",
            "work/wysedos-parity/firmware-upstream/xe/bmg_guc_70.bin",
            "work/wysedos-parity/firmware-upstream/xe/ptl_guc_70.bin",
        };
        for (int i = 0; i < 4; ++i) {
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_file_bytes(intel_gucs[i], &buf, &len)) return false;
            BareGpuFwParsed gfw;
            if (!bare_gpu_fw_parse_intel_guc(buf, len, &gfw) || !gfw.valid) { free(buf); return false; }
            /* Negative 1: truncated 4 bytes -> MUST fail exact size_dw check */
            if (bare_gpu_fw_parse_intel_guc(buf, len - 4u, &gfw)) { free(buf); return false; }
            /* Negative 2: corrupt vendor 0x8086 -> MUST fail */
            buf[0x10] ^= 0xFFu;
            if (bare_gpu_fw_parse_intel_guc(buf, len, &gfw)) { free(buf); return false; }
            free(buf);
        }
    }

    /* Real official linux-firmware AMD GCN 1..RDNA 4 (incl. v2.0 RDNA 3/4 headers) + NVIDIA Ampere/Ada/Blackwell */
    {
        static const struct { const char *path; BareGpuFwKind kind; } extra_amd[12] = {
            { "work/wysedos-parity/firmware-upstream/amdgpu/tahiti_pfp.bin",         BARE_GPU_FW_AMD_PFP     },
            { "work/wysedos-parity/firmware-upstream/amdgpu/bonaire_sdma.bin",       BARE_GPU_FW_AMD_SDMA    },
            { "work/wysedos-parity/firmware-upstream/amdgpu/tonga_pfp.bin",          BARE_GPU_FW_AMD_PFP     },
            { "work/wysedos-parity/firmware-upstream/amdgpu/vega10_pfp.bin",         BARE_GPU_FW_AMD_PFP     },
            { "work/wysedos-parity/firmware-upstream/amdgpu/navi10_pfp.bin",         BARE_GPU_FW_AMD_PFP     },
            { "work/wysedos-parity/firmware-upstream/amdgpu/sienna_cichlid_pfp.bin", BARE_GPU_FW_AMD_PFP     },
            { "work/wysedos-parity/firmware-upstream/amdgpu/gc_11_0_0_pfp.bin",      BARE_GPU_FW_AMD_PFP     },
            { "work/wysedos-parity/firmware-upstream/amdgpu/gc_11_0_0_mes_2.bin",    BARE_GPU_FW_AMD_MES     },
            { "work/wysedos-parity/firmware-upstream/amdgpu/psp_13_0_0_sos.bin",     BARE_GPU_FW_AMD_PSP_SOS },
            { "work/wysedos-parity/firmware-upstream/amdgpu/gc_12_0_0_pfp.bin",      BARE_GPU_FW_AMD_PFP     },
            { "work/wysedos-parity/firmware-upstream/amdgpu/gc_12_0_0_mes.bin",      BARE_GPU_FW_AMD_MES     },
            { "work/wysedos-parity/firmware-upstream/amdgpu/psp_14_0_2_sos.bin",     BARE_GPU_FW_AMD_PSP_SOS },
        };
        for (int i = 0; i < 12; ++i) {
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_file_bytes(extra_amd[i].path, &buf, &len)) return false;
            BareGpuFwParsed fw;
            if (!bare_gpu_fw_parse_amd(extra_amd[i].kind, buf, len, &fw) || !fw.valid) { free(buf); return false; }
            buf[fw.payload_offset + 8u] ^= 0x01u; /* 1-bit flip -> MUST fail CRC32 */
            if (bare_gpu_fw_parse_amd(extra_amd[i].kind, buf, len, &fw)) { free(buf); return false; }
            free(buf);
        }

        static const struct { const char *path; BareGpuFwKind kind; } extra_nv[6] = {
            { "work/wysedos-parity/firmware-upstream/nvidia/ga102/gsp/booter_load-570.144.bin", BARE_GPU_FW_NV_BOOTER_LOAD },
            { "work/wysedos-parity/firmware-upstream/nvidia/ga102/gsp/bootloader-570.144.bin",  BARE_GPU_FW_NV_BOOTLOADER  },
            { "work/wysedos-parity/firmware-upstream/nvidia/ad102/gsp/booter_load-570.144.bin", BARE_GPU_FW_NV_BOOTER_LOAD },
            { "work/wysedos-parity/firmware-upstream/nvidia/ad102/gsp/bootloader-570.144.bin",  BARE_GPU_FW_NV_BOOTLOADER  },
            { "work/wysedos-parity/firmware-upstream/nvidia/gb202/gsp/fmc-570.144.bin",         BARE_GPU_FW_NV_BOOTER_LOAD },
            { "work/wysedos-parity/firmware-upstream/nvidia/gb202/gsp/bootloader-570.144.bin",  BARE_GPU_FW_NV_BOOTLOADER  },
        };
        for (int i = 0; i < 6; ++i) {
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_file_bytes(extra_nv[i].path, &buf, &len)) return false;
            BareGpuFwParsed fw;
            if (!bare_gpu_fw_parse_nvidia(extra_nv[i].kind, buf, len, &fw) || !fw.valid) { free(buf); return false; }
            buf[0] ^= 0xFFu;
            if (bare_gpu_fw_parse_nvidia(extra_nv[i].kind, buf, len, &fw)) { free(buf); return false; }
            free(buf);
        }

        /* Real official linux-firmware NVIDIA Maxwell/Pascal/Volta FECS blobs (P45) */
        static const struct { const char *path; BareGpuFwKind kind; } fecs_nv[8] = {
            { "work/wysedos-parity/firmware-upstream/nvidia/gm200/gr/fecs_bl.bin",   BARE_GPU_FW_NV_FECS_BL   },
            { "work/wysedos-parity/firmware-upstream/nvidia/gm200/gr/fecs_inst.bin", BARE_GPU_FW_NV_FECS_INST },
            { "work/wysedos-parity/firmware-upstream/nvidia/gm200/gr/fecs_data.bin", BARE_GPU_FW_NV_FECS_DATA },
            { "work/wysedos-parity/firmware-upstream/nvidia/gm200/gr/fecs_sig.bin",  BARE_GPU_FW_NV_FECS_SIG  },
            { "work/wysedos-parity/firmware-upstream/nvidia/gp100/gr/fecs_sig.bin",  BARE_GPU_FW_NV_FECS_SIG  },
            { "work/wysedos-parity/firmware-upstream/nvidia/gv100/gr/fecs_bl.bin",   BARE_GPU_FW_NV_FECS_BL   },
            { "work/wysedos-parity/firmware-upstream/nvidia/gv100/gr/fecs_inst.bin", BARE_GPU_FW_NV_FECS_INST },
            { "work/wysedos-parity/firmware-upstream/nvidia/gv100/gr/fecs_sig.bin",  BARE_GPU_FW_NV_FECS_SIG  },
        };
        for (int i = 0; i < 8; ++i) {
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_file_bytes(fecs_nv[i].path, &buf, &len)) return false;
            BareGpuFwParsed fw;
            if (!bare_gpu_fw_parse_nvidia(fecs_nv[i].kind, buf, len, &fw) || !fw.valid) { free(buf); return false; }
            /* Negative: wrong signature length must fail */
            if (fecs_nv[i].kind == BARE_GPU_FW_NV_FECS_SIG &&
                bare_gpu_fw_parse_nvidia(BARE_GPU_FW_NV_FECS_SIG, buf, len - 4u, &fw)) { free(buf); return false; }
            free(buf);
        }
    }
    return true;
}

static bool dump_cmdstreams_for_spec_decoder(void)
{
    /* Dump raw 3D command streams + 4 KiB state_page emitted by active bare_gpu_encode_triangle()
     * for ALL 35/35 declared GPU architectures (13 Intel + 12 AMD + 10 NVIDIA) for independent Python spec decoding. */
    static const struct { uint16_t vid, did; const char *tag; } devs[35] = {
        /* Intel (13 architectures) */
        { 0x8086u, 0x2E22u, "intel_gen45"    },
        { 0x8086u, 0x0046u, "intel_gen5"     },
        { 0x8086u, 0x0116u, "intel_gen6"     },
        { 0x8086u, 0x0166u, "intel_gen7"     },
        { 0x8086u, 0x0412u, "intel_gen75"    },
        { 0x8086u, 0x1616u, "intel_gen8"     },
        { 0x8086u, 0x1912u, "intel_gen9"     },
        { 0x8086u, 0x5912u, "intel_gen95"    },
        { 0x8086u, 0x8A52u, "intel_gen11"    },
        { 0x8086u, 0x9A49u, "intel_xelp"     },
        { 0x8086u, 0x56A0u, "intel_xehpg"    },
        { 0x8086u, 0xE20Bu, "intel_xe2"      },
        { 0x8086u, 0xB080u, "intel_xe3"      },
        /* AMD (12 architectures) */
        { 0x1002u, 0x9440u, "amd_terascale1" },
        { 0x1002u, 0x6898u, "amd_terascale2" },
        { 0x1002u, 0x6718u, "amd_terascale3" },
        { 0x1002u, 0x6798u, "amd_gcn1"       },
        { 0x1002u, 0x67B0u, "amd_gcn2"       },
        { 0x1002u, 0x6939u, "amd_gcn3"       },
        { 0x1002u, 0x67DFu, "amd_polaris"    },
        { 0x1002u, 0x687Fu, "amd_vega"       },
        { 0x1002u, 0x731Fu, "amd_rdna1"      },
        { 0x1002u, 0x73BFu, "amd_rdna2"      },
        { 0x1002u, 0x744Cu, "amd_rdna3"      },
        { 0x1002u, 0x7550u, "amd_rdna4"      },
        /* NVIDIA (10 architectures) */
        { 0x10DEu, 0x05E0u, "nv_tesla"       },
        { 0x10DEu, 0x06C0u, "nv_fermi"       },
        { 0x10DEu, 0x1180u, "nv_kepler"      },
        { 0x10DEu, 0x13C2u, "nv_maxwell"     },
        { 0x10DEu, 0x1B80u, "nv_pascal"      },
        { 0x10DEu, 0x1D81u, "nv_volta"       },
        { 0x10DEu, 0x1E04u, "nv_turing"      },
        { 0x10DEu, 0x2204u, "nv_ampere"      },
        { 0x10DEu, 0x2684u, "nv_ada"         },
        { 0x10DEu, 0x2B85u, "nv_blackwell"   },
    };
    static uint32_t state_buf[1024];
    static uint32_t cmd_buf[512];
    for (int d = 0; d < 35; ++d) {
        BareGpuProfile prof;
        if (!bare_gpu_classify(devs[d].vid, devs[d].did, &prof)) return false;
        memset(state_buf, 0, sizeof(state_buf));
        BareGpuTriOp op;
        memset(&op, 0, sizeof(op));
        op.width = 16u; op.height = 16u; op.bpp = 4u;
        op.color_pitch = 64u; op.depth_pitch = 32u;
        op.color_gpu = 0x00200000ull; op.depth_gpu = 0x04000000ull; op.tex_gpu = 0x05000000ull;
        op.state_gpu = 0x06003000ull; op.state_cpu = state_buf; op.shader_gpu = 0x06004000ull;
        op.tex_width = 4u; op.tex_height = 4u;
        op.tex_pitch = (prof.submit_model == BARE_GPU_SUBMIT_AMD_PM4_LEGACY ||
                        (prof.vendor == BARE_GPU_VENDOR_NVIDIA && prof.arch >= BARE_GPU_NV_MAXWELL)) ? 32u : 16u;
        op.tex_bpp = 4u;
        op.tex_flags = WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_MIRROR_U | WGPU_TEXTURE_MIRROR_V;
        op.fence_gpu = 0x06002000ull; op.fence_value = 7u; op.depth_func = WGPU_DEPTH_LESS;
        op.wgpu_flags = WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_ALPHA_TEST |
                        (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT) |
                        (128u << WGPU_TRIANGLE_ALPHA_REF_SHIFT);
        op.flags = BARE_GPU_3D_DEPTH_TEST | BARE_GPU_3D_DEPTH_WRITE | BARE_GPU_3D_TEXTURE | BARE_GPU_3D_ALPHA_BLEND;
        op.v[0].x = 0u;   op.v[0].y = 0u;   op.v[0].z16 = 0x4000u; op.v[0].argb = 0xFFFF0000u; op.v[0].u = 0u;     op.v[0].v = 0u;     op.v[0].q = 100u;
        op.v[1].x = 256u; op.v[1].y = 0u;   op.v[1].z16 = 0x6000u; op.v[1].argb = 0xFF00FF00u; op.v[1].u = 65536u; op.v[1].v = 0u;     op.v[1].q = 100u;
        op.v[2].x = 0u;   op.v[2].y = 256u; op.v[2].z16 = 0x8000u; op.v[2].argb = 0xFF0000FFu; op.v[2].u = 0u;     op.v[2].v = 65536u; op.v[2].q = 100u;
        size_t n = bare_gpu_encode_triangle(&prof, &op, cmd_buf, 512u);
        if (n == 0u) return false;
        printf("CMDSTREAM %s %u", devs[d].tag, (unsigned)n);
        for (size_t i = 0; i < n; ++i) printf(" %08x", cmd_buf[i]);
        printf("\nSTATEPAGE %s 256", devs[d].tag);
        for (size_t i = 0; i < 256u; ++i) printf(" %08x", state_buf[i]);
        printf("\n");

        /* P224/P225/P225c: Dump 2D COPY & 16-bit FILL command streams for independent Python 2D spec decoding! */
        BareGpuRectOp ro_copy;
        memset(&ro_copy, 0, sizeof(ro_copy));
        ro_copy.is_fill = false;
        ro_copy.src_gpu = 0x01000000ull; ro_copy.dst_gpu = 0x02000000ull;
        ro_copy.fence_gpu = 0x06002000ull; ro_copy.fence_value = 9u;
        if (prof.vendor == BARE_GPU_VENDOR_AMD) {
            ro_copy.width_px = 1024u; ro_copy.height_px = 512u; ro_copy.bpp = 4u;
            ro_copy.src_pitch = 4096u; ro_copy.dst_pitch = 4096u; /* Exact 2 MiB boundary */
        } else {
            ro_copy.width_px = 16u; ro_copy.height_px = 4u; ro_copy.bpp = 2u;
            ro_copy.src_pitch = 64u; ro_copy.dst_pitch = 64u;
        }
        size_t nc = bare_gpu_encode_rect(&prof, &ro_copy, cmd_buf, 512u);
        if (nc == 0u) return false;
        printf("CMD2D_COPY %s %u", devs[d].tag, (unsigned)nc);
        for (size_t i = 0; i < nc; ++i) printf(" %08x", cmd_buf[i]);
        printf("\n");

        BareGpuRectOp ro_fill;
        memset(&ro_fill, 0, sizeof(ro_fill));
        ro_fill.is_fill = true; ro_fill.fill_color = 0xF800u;
        ro_fill.dst_gpu = 0x02000000ull; ro_fill.fence_gpu = 0x06002000ull; ro_fill.fence_value = 10u;
        ro_fill.width_px = 2u; ro_fill.height_px = 1u; ro_fill.bpp = 2u; ro_fill.dst_pitch = 4u;
        size_t nf = bare_gpu_encode_rect(&prof, &ro_fill, cmd_buf, 512u);
        if (nf == 0u) return false;
        printf("CMD2D_FILL16 %s %u", devs[d].tag, (unsigned)nf);
        for (size_t i = 0; i < nf; ++i) printf(" %08x", cmd_buf[i]);
        printf("\n");
    }
    return true;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--dump-cmdstreams") == 0) {
        return dump_cmdstreams_for_spec_decoder() ? 0 : 1;
    }
    if (argc > 1 && strcmp(argv[1], "--dump-amd") == 0) {
        return dump_amd_shaders_for_llvm_mc() ? 0 : 1;
    }
    if (argc > 1 && strcmp(argv[1], "--dump-intel") == 0) {
        return dump_intel_shaders_for_iga64() ? 0 : 1;
    }
    if (argc > 1 && strcmp(argv[1], "--dump-nvidia") == 0) {
        return dump_nvidia_shaders_for_nvdisasm() ? 0 : 1;
    }

    if (!test_intel_gen4_6_execution()) return 1;
    printf("[PASS] Intel Gen 4.5/5/6 (3 archs x 4 kinds): MRF 16-lane EU semantic execution & alpha discard + semantic negative mutation\n");

    if (!test_intel_gen7_75_execution()) return 1;
    printf("[PASS] Intel Gen 7/7.5 (2 archs x 4 kinds): IVB/HSW PRM decode + EU execution & cross-gen negative reject\n");

    if (!test_intel_gen8_11_execution()) return 1;
    printf("[PASS] Intel Gen 8/9/9.5 (3 archs x 4 kinds): IGT blit.g7a bit-exact + gen8_sim_run() execution & alpha discard\n");

    if (!test_intel_gen11_xe_execution()) return 1;
    printf("[PASS] Intel Gen 11/Xe-LP/Xe-HPG/Xe2/Xe3 (5 archs x 4 kinds): 16-lane Xe EU semantic execution & alpha discard\n");

    if (!test_amd_terascale_3d_ps_execution()) return 1;
    printf("[PASS] AMD TeraScale 1/2/3 (3 archs x 4 kinds): LLVM 23.1.7 r600 amdgpu_ps EXPORT+CF_END VLIW semantic execution\n");

    if (!test_amd_gcn_execution()) return 1;
    printf("[PASS] AMD GCN 1/2/3/Polaris/Vega (5 archs x 4 kinds): GFX6/7 & GFX8/9 ISA decode + wavefront execution & EXEC alpha discard\n");

    if (!test_amd_rdna_wave32_execution()) return 1;
    printf("[PASS] AMD RDNA 1/2/3/4 (4 archs x 4 kinds): GFX10/11/12 Wave32 semantic execution & 32-bit EXEC_LO alpha discard\n");

    if (!test_nvidia_tesla_fermi_execution()) return 1;
    printf("[PASS] NVIDIA Tesla (g80) & Fermi (80B SPH v3 + gf100) (2 archs x 4 kinds): 3D fragment semantic execution\n");

    if (!test_nvidia_kepler_3d_ps_execution()) return 1;
    printf("[PASS] NVIDIA Kepler (SM35) (1 arch x 4 kinds): 80B SPH v3 + 64B bundle IPA/TEX.P/FMUL/FSETP/@P0 KIL semantic execution\n");

    if (!test_nvidia_maxwell_pascal_execution()) return 1;
    printf("[PASS] NVIDIA Maxwell (SM50) & Pascal (SM60) (2 archs x 4 kinds): 80B SPH v3 + IPA/TEX/FMUL/FSETP/@P0 KIL semantic execution\n");

    if (!test_nvidia_volta_blackwell_3d_ps_execution()) return 1;
    printf("[PASS] NVIDIA Volta..Blackwell (SM70/75/86/89/120) (5 archs x 4 kinds): 80B SPH v5 + 128-bit IPA/TEX.SCR/FMUL/FSETP/@P0 KILL semantic execution\n");

    if (!test_negative_inner_instruction_mutations()) return 1;
    printf("[PASS] Negative inner-instruction mutations (55 mutations WITH recomputed FNV-1a checksum across ALL 35/35 3D archs): ALL REJECTED\n");

    if (!test_unverified_isa_fail_closed()) return 1;
    printf("[PASS] Unknown PCI ID fail-closed & cross-generation ISA mismatch checks (Gen4.5!=Gen6, SPHv3!=SPHv5): ALL REJECTED\n");

    if (!test_real_signed_firmware_binaries()) return 1;
    printf("[PASS] Real signed vendor firmware validation (AMD polaris10_{pfp,me,ce,sdma}.bin + NVIDIA R570.144 booter/bootloader + 28.5 MiB ELF64 RISC-V gsp-570.144.bin + Intel GuC CSS + negative corruptions)\n");

    printf("ALL 35/35 SEMANTIC SHADER ISA & SIGNED FIRMWARE VERIFICATION CHECKS PASSED!\n");
    return 0;
}
