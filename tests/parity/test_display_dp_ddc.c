/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hosted behavioral & negative verification of ACTIVE native/dp_train.c,
 * native/display_dp_aux.c, native/display_ddc.c, and pc/edid.c (IA-32 & x64). */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "dp_train.h"
#include "display_dp_aux.h"
#include "display_ddc.h"
#include "edid.h"

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);

void *memset(void *dst, int c, size_t n) { uint8_t *p = dst; for (size_t i = 0; i < n; ++i) p[i] = (uint8_t)c; return dst; }
void *memcpy(void *dst, const void *src, size_t n) { uint8_t *d = dst; const uint8_t *s = src; for (size_t i = 0; i < n; ++i) d[i] = s[i]; return dst; }
int memcmp(const void *a, const void *b, size_t n) { const uint8_t *x = a, *y = b; for (size_t i = 0; i < n; ++i) if (x[i] != y[i]) return (int)x[i] - (int)y[i]; return 0; }

static uint64_t g_fake_us = 1000u;
uint64_t bare_time_us(void) { g_fake_us += 1u; return g_fake_us; }

static void check(bool cond, unsigned code)
{
    if (!cond) ExitProcess(code);
}

/* ==================== 1. DP 1.4 Link Training Mock ==================== */
typedef struct {
    uint8_t dpcd[0x2300];
    unsigned phase_calls, cr_rounds, eq_rounds, finishes;
    bool fail_eq, fail_restore_readback, last_finish_ok;
    BareDpPattern last_pattern;
    unsigned last_swing, last_emph;
} DpMock;

static bool dp_read(void *ctx, unsigned addr, uint8_t *buf, unsigned len)
{
    DpMock *m = (DpMock *)ctx;
    if (addr + len > sizeof(m->dpcd)) return false;
    if (addr == 0x202u && len == 6u) {
        if (m->last_pattern == BARE_DP_TPS1) {
            m->cr_rounds++;
            if (m->cr_rounds == 1u) {
                /* Request swing=2, emphasis=2 -> clamped to swing=1, emphasis=2 (swing+emph<=3) */
                buf[0] = 0x00u; buf[1] = 0x00u; buf[2] = 0x00u; buf[3] = 0x00u;
                buf[4] = 0xAAu; buf[5] = 0xAAu;
                return true;
            }
            /* CR locked on all 4 lanes */
            buf[0] = 0x11u; buf[1] = 0x11u; buf[2] = 0x00u; buf[3] = 0x00u;
            buf[4] = 0x00u; buf[5] = 0x00u;
            return true;
        }
        if (m->last_pattern == BARE_DP_TPS4 || m->last_pattern == BARE_DP_TPS3 || m->last_pattern == BARE_DP_TPS2) {
            m->eq_rounds++;
            if (m->fail_eq) {
                /* Keep CR locked but never achieve EQ */
                buf[0] = 0x11u; buf[1] = 0x11u; buf[2] = 0x00u; buf[3] = 0x00u;
                buf[4] = 0x00u; buf[5] = 0x00u;
                return true;
            }
            buf[0] = 0x77u; buf[1] = 0x77u; buf[2] = 0x01u; buf[3] = 0x00u;
            buf[4] = 0x00u; buf[5] = 0x00u;
            return true;
        }
        /* NORMAL */
        buf[0] = 0x77u; buf[1] = 0x77u; buf[2] = 0x01u; buf[3] = 0x00u;
        buf[4] = 0x00u; buf[5] = 0x00u;
        return true;
    }
    for (unsigned i = 0u; i < len; ++i) buf[i] = m->dpcd[addr + i];
    if (m->fail_restore_readback && addr == 0x102u && len > 1u)
        buf[0] ^= 0x01u;
    return true;
}

static bool dp_write(void *ctx, unsigned addr, const uint8_t *buf, unsigned len)
{
    DpMock *m = (DpMock *)ctx;
    if (addr + len > sizeof(m->dpcd)) return false;
    for (unsigned i = 0u; i < len; ++i) m->dpcd[addr + i] = buf[i];
    return true;
}

static bool dp_begin(void *ctx) { (void)ctx; return true; }
static bool dp_source(void *ctx, BareDpPattern p, unsigned sw, unsigned em)
{
    DpMock *m = (DpMock *)ctx;
    m->last_pattern = p;
    m->last_swing = sw;
    m->last_emph = em;
    m->phase_calls++;
    return true;
}
static void dp_delay(void *ctx, unsigned us) { (void)ctx; g_fake_us += us; }
static bool dp_finish(void *ctx, bool ok)
{
    DpMock *m = (DpMock *)ctx;
    m->finishes++;
    m->last_finish_ok = ok;
    return true;
}

static void init_dp_mock(DpMock *m, uint8_t rev, uint8_t rate, uint8_t lanes, bool tps4_cap)
{
    uint8_t *raw = (uint8_t *)m;
    for (size_t i = 0; i < sizeof(*m); ++i) raw[i] = 0u;
    m->dpcd[0x000] = rev;
    m->dpcd[0x001] = rate;
    m->dpcd[0x002] = lanes | 0x40u; /* TPS3 capable */
    m->dpcd[0x003] = tps4_cap ? 0x80u : 0x00u;
    m->dpcd[0x00E] = 0x01u; /* interval=1 (4ms) */
    m->dpcd[0x100] = rate;
    m->dpcd[0x101] = lanes;
    m->dpcd[0x102] = 0x00u; /* normal signaling, scrambling enabled */
    m->dpcd[0x103] = 0x01u; m->dpcd[0x104] = 0x01u; m->dpcd[0x105] = 0x01u; m->dpcd[0x106] = 0x01u;
}

static void test_dp_retrain(void)
{
    /* Negative NULL & invalid lane checks */
    check(!bare_dp_lanes_equalized(NULL, 4u), 10);
    const uint8_t eq_ok[3] = {0x77u, 0x77u, 0x01u};
    check(bare_dp_lanes_equalized(eq_ok, 4u), 11);
    check(!bare_dp_lanes_equalized(eq_ok, 3u), 12);
    check(bare_dp_retrain(NULL, 0x1Eu, 4u, true, true) == BARE_DP_RETRAIN_SKIPPED, 13);

    static DpMock m;
    BareDpTraining ops = {.context = &m, .read = dp_read, .write = dp_write,
                          .delay = dp_delay, .begin = dp_begin, .source = dp_source, .finish = dp_finish};

    /* Positive DP 1.4 4-lane HBR3 (0x1E) with TPS4 + swing/emphasis clamping */
    init_dp_mock(&m, 0x14u, 0x1Eu, 4u, true);
    check(bare_dp_retrain(&ops, 0x1Eu, 4u, true, true) == BARE_DP_RETRAIN_COMPLETE, 14);
    check(m.last_pattern == BARE_DP_NORMAL && m.last_swing == 1u && m.last_emph == 2u && m.last_finish_ok, 15);

    /* Negative: HBR3 (0x1E) without TPS4 capability MUST skip */
    init_dp_mock(&m, 0x14u, 0x1Eu, 4u, false);
    check(bare_dp_retrain(&ops, 0x1Eu, 4u, true, true) == BARE_DP_RETRAIN_SKIPPED, 16);

    /* Negative: EQ fails after sink touched -> restores saved PATTERN_SET + LANE0..3_SET -> RESTORED */
    init_dp_mock(&m, 0x12u, 0x14u, 2u, false);
    m.fail_eq = true;
    check(bare_dp_retrain(&ops, 0x14u, 2u, true, false) == BARE_DP_RETRAIN_RESTORED, 17);
    check(!m.last_finish_ok && m.dpcd[0x102] == 0x00u && m.dpcd[0x103] == 0x01u, 18);

    /* Negative: restore readback mismatch -> RESTORE_FAILED */
    init_dp_mock(&m, 0x12u, 0x14u, 2u, false);
    m.fail_eq = true;
    m.fail_restore_readback = true;
    check(bare_dp_retrain(&ops, 0x14u, 2u, true, false) == BARE_DP_RETRAIN_RESTORE_FAILED, 19);
}

/* ==================== 2. Valid 128-byte EDID Builder ==================== */
static void make_valid_edid(uint8_t edid[128], uint8_t ext_count)
{
    for (unsigned i = 0u; i < 128u; ++i) edid[i] = 0u;
    edid[1] = edid[2] = edid[3] = edid[4] = edid[5] = edid[6] = 0xFFu;
    edid[18] = 1u; edid[19] = 4u;
    edid[126] = ext_count;
    uint8_t sum = 0u;
    for (unsigned i = 0u; i < 127u; ++i) sum = (uint8_t)(sum + edid[i]);
    edid[127] = (uint8_t)(0u - sum);
}

/* ==================== 3. DP AUX I2C-over-AUX EDID Mock ==================== */
typedef struct {
    uint8_t rom[256];
    unsigned ptr, defer_left;
    bool busy;
} AuxMock;

static int aux_xfer(void *ctx, const uint8_t *req, unsigned bytes, uint8_t resp[20])
{
    AuxMock *a = (AuxMock *)ctx;
    if (a->busy) return AUX_ALREADY_BUSY;
    if (a->defer_left > 0u) {
        a->defer_left--;
        resp[0] = (req[0] == 0x50u) ? 0x80u : 0x20u; /* I2C_DEFER or NATIVE_DEFER */
        return 1;
    }
    if (bytes == 5u && req[0] == 0x40u && req[2] == 0x50u) {
        a->ptr = req[4];
        resp[0] = 0u;
        return 1;
    }
    if (bytes == 4u && req[0] == 0x50u && req[2] == 0x50u) {
        const unsigned count = (unsigned)req[3] + 1u;
        resp[0] = 0u;
        for (unsigned i = 0u; i < count; ++i) resp[1u + i] = a->rom[(a->ptr++) & 255u];
        return (int)(1u + count);
    }
    if (bytes == 3u && req[0] == 0x10u && req[2] == 0x50u) {
        resp[0] = 0u;
        return 1;
    }
    return AUX_UNCERTAIN_XFER;
}

static void test_dp_aux_edid(void)
{
    static AuxMock am;
    static uint8_t out[256];
    BareAux aux = {&am, aux_xfer};

    /* Negative NULL pointers */
    check(bare_display_dp_edid(NULL, out) == 0u, 30);
    check(bare_display_dp_edid(&aux, NULL) == 0u, 31);

    /* Positive 128-byte EDID with DEFER retries */
    make_valid_edid(am.rom, 0u);
    am.ptr = 0u; am.defer_left = 3u; am.busy = false;
    check(bare_display_dp_edid(&aux, out) == 128u && out[18] == 1u && out[19] == 4u, 32);

    /* Negative: AUX_ALREADY_BUSY */
    am.busy = true;
    check(bare_display_dp_edid(&aux, out) == 0u, 33);

    /* Negative: corrupted EDID checksum */
    am.busy = false; am.defer_left = 0u;
    am.rom[127] ^= 0xFFu;
    check(bare_display_dp_edid(&aux, out) == 0u, 34);
}

/* ==================== 4. DDC I2C Bit-Bang EDID Mock ==================== */
typedef struct {
    uint8_t rom[128];
    bool host_scl, host_sda, slave_sda;
    unsigned state; /* 0=idle, 1=addr, 2=off, 3=read */
    unsigned bit_idx, byte_acc, ptr;
    bool fault_bus, nack_addr;
} DdcMock;

static void ddc_lines(void *ctx, bool scl, bool sda)
{
    DdcMock *d = (DdcMock *)ctx;
    const bool prev_scl = d->host_scl, prev_sda = d->host_sda;
    d->host_scl = scl; d->host_sda = sda;
    if (prev_scl && scl && prev_sda && !sda) { /* START */
        d->state = 1u; d->bit_idx = 0u; d->byte_acc = 0u; d->slave_sda = true;
        return;
    }
    if (prev_scl && scl && !prev_sda && sda) { /* STOP */
        d->state = 0u; d->slave_sda = true;
        return;
    }
    if (!prev_scl && scl) { /* Rising edge: sample host SDA during write/ack */
        if (d->state == 1u || d->state == 2u) {
            if (d->bit_idx < 8u) {
                d->byte_acc = (d->byte_acc << 1) | (sda ? 1u : 0u);
                d->bit_idx++;
            } else {
                d->bit_idx = 0u;
                if (d->state == 1u) {
                    if (d->byte_acc == 0xA0u) d->state = 2u;
                    else if (d->byte_acc == 0xA1u) d->state = 3u;
                    else d->state = 0u;
                } else if (d->state == 2u) {
                    d->ptr = d->byte_acc & 127u;
                }
                d->byte_acc = 0u;
            }
        } else if (d->state == 3u) {
            d->bit_idx++;
            if (d->bit_idx == 9u) {
                d->bit_idx = 0u;
                d->ptr = (d->ptr + 1u) & 127u;
            }
        }
    } else if (prev_scl && !scl) { /* Falling edge: drive slave SDA */
        if ((d->state == 1u || d->state == 2u) && d->bit_idx == 8u) {
            const bool valid = (d->state == 2u) || (!d->nack_addr && (d->byte_acc == 0xA0u || d->byte_acc == 0xA1u));
            d->slave_sda = !valid; /* ACK = pull SDA low (false) */
        } else if (d->state == 3u && d->bit_idx < 8u) {
            d->slave_sda = ((d->rom[d->ptr] >> (7u - d->bit_idx)) & 1u) != 0u;
        } else {
            d->slave_sda = true;
        }
    }
}

static uint32_t ddc_sample(void *ctx)
{
    DdcMock *d = (DdcMock *)ctx;
    if (d->fault_bus) return UINT32_MAX;
    uint32_t pins = 0u;
    if (d->host_scl) pins |= BARE_DDC_CLOCK;
    if (d->host_sda && d->slave_sda) pins |= BARE_DDC_DATA;
    return pins;
}

static void test_ddc_edid(void)
{
    static DdcMock dm;
    static uint8_t out[256];
    BareDdcBus bus = {&dm, ddc_lines, ddc_sample, 0u};

    /* Negative NULL pointers */
    check(bare_display_read_ddc(NULL, out) == 0u, 40);
    check(bare_display_read_ddc(&bus, NULL) == 0u, 41);

    /* Positive 128-byte DDC I2C EDID read */
    make_valid_edid(dm.rom, 0u);
    dm.host_scl = dm.host_sda = dm.slave_sda = true;
    dm.state = 0u; dm.fault_bus = false; dm.nack_addr = false;
    check(bare_display_read_ddc(&bus, out) == 128u && out[18] == 1u && out[19] == 4u, 42);

    /* Negative: NACK on 0xA0 */
    dm.nack_addr = true;
    check(bare_display_read_ddc(&bus, out) == 0u, 43);

    /* Negative: bus fault (0xFFFFFFFF) */
    dm.nack_addr = false; dm.fault_bus = true;
    check(bare_display_read_ddc(&bus, out) == 0u, 44);
}

void start(void)
{
    test_dp_retrain();
    test_dp_aux_edid();
    test_ddc_edid();
    ExitProcess(0);
}
