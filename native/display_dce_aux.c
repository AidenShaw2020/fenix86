/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display.h"
#include "display_dp_aux.h"
#include "x86.h"

enum {
    DCE_AUX0 = 0x5c00, DCE_AUX_STEP = 0x1c, DCE_AUX_COUNT = 6, DCE_DDC1_MASK = 0x4868,
    AUX_CONTROL = 0, AUX_SW_CONTROL = 1, AUX_ARB = 2, AUX_INTERRUPT = 3,
    AUX_STATUS = 4, AUX_DATA = 6,
    PAD_AUX = 1u << 16, PAD_GPIO = 0x101,
    AUX_ENABLE = 1, AUX_HPD_SHIFT = 20, AUX_IGNORE_HPD = 1u << 16,
    ARB_OWNER = 3u << 2, ARB_SW_OWNER = 1u << 2,
    ARB_SW_REQUEST = 1u << 16, ARB_SW_RELEASE = 1u << 17, ARB_DMCU_REQUEST = 1u << 24,
    SW_GO = 1, SW_LENGTH = 31u << 16, SW_DELAY = 15u << 4, SW_LS_TRIGGER = 1u << 2,
    IRQ_SW_DONE_ACK = 1u << 1, IRQ_LS_DONE_ACK = 1u << 5, IRQ_SYNC_DONE_ACK = 1u << 9,
    STATUS_DONE = 1, STATUS_REQUEST = 1u << 1, STATUS_TIMEOUT = 15u << 4,
    STATUS_DISCONNECT = 1u << 9, STATUS_RX_ERRORS = 0xde5d00, STATUS_LENGTH_SHIFT = 24,
    DPCD_REVISION = 0, DPCD_LINK_SETTINGS = 0x100, DPCD_LANE_STATUS = 0x202,
    DATA_READ = 1, DATA_INDEX_SHIFT = 16, DATA_VALUE_SHIFT = 8,
};
#define DATA_NO_INCREMENT (UINT32_C(1) << 31)

typedef struct {
    volatile uint32_t *mmio;
    unsigned engine, pad, hpd;
    uint32_t control;
} DceAux;

static uint32_t dce_aux_read(const DceAux *aux, unsigned index)
{
    return aux->mmio[index];
}

static void dce_aux_write(const DceAux *aux, unsigned index, uint32_t value)
{
    aux->mmio[index] = value;
}

static bool wait_aux(const DceAux *aux, unsigned reg, uint32_t mask, uint32_t value, unsigned us)
{
    const uint64_t until = bare_time_us() + us;
    for (unsigned attempt = 0; attempt < 100000; ++attempt) {
        const uint32_t state = dce_aux_read(aux, reg);
        if (state == UINT32_MAX)
            return false;
        if ((state & mask) == value)
            return true;
        if (bare_time_us() >= until)
            break;
        cpu_pause();
    }
    return false;
}

static bool aux_wired(const DceAux *aux)
{
    const uint32_t pad = dce_aux_read(aux, aux->pad);
    const uint32_t control = dce_aux_read(aux, aux->engine + AUX_CONTROL);
    return (pad & (PAD_AUX | PAD_GPIO)) == PAD_AUX && (control & (AUX_ENABLE | AUX_IGNORE_HPD)) == AUX_ENABLE &&
           ((control >> AUX_HPD_SHIFT) & 7) == aux->hpd;
}

static bool aux_idle(const DceAux *aux)
{
    return !(dce_aux_read(aux, aux->engine + AUX_SW_CONTROL) & (SW_GO | SW_LS_TRIGGER)) &&
           !(dce_aux_read(aux, aux->engine + AUX_STATUS) & STATUS_REQUEST);
}

static void ack_done(const DceAux *aux)
{
    const unsigned reg = aux->engine + AUX_INTERRUPT;
    const uint32_t irq = dce_aux_read(aux, reg);
    if (irq != UINT32_MAX)
        dce_aux_write(aux, reg, (irq & ~(IRQ_LS_DONE_ACK | IRQ_SYNC_DONE_ACK)) | IRQ_SW_DONE_ACK);
}

static int dce_aux_transfer(void *context, const uint8_t *request, unsigned bytes, uint8_t response[20])
{
    const DceAux *aux = context;
    const unsigned base = aux->engine;
    if (bytes < 3 || bytes > 20 || !aux_wired(aux))
        return AUX_UNCERTAIN_XFER;
    if ((dce_aux_read(aux, base + AUX_ARB) & ARB_OWNER) != ARB_SW_OWNER || !aux_idle(aux))
        return AUX_ALREADY_BUSY;
    ack_done(aux);
    if (!wait_aux(aux, base + AUX_STATUS, STATUS_DONE, 0, 1000))
        return AUX_UNCERTAIN_XFER;

    for (unsigned i = 0; i < bytes; ++i)
        dce_aux_write(aux, base + AUX_DATA, DATA_NO_INCREMENT | (i << DATA_INDEX_SHIFT) |
                      ((uint32_t)request[i] << DATA_VALUE_SHIFT));
    const uint32_t control = aux->control & ~(SW_LENGTH | SW_DELAY);
    dce_aux_write(aux, base + AUX_SW_CONTROL, control | (bytes << 16) | SW_GO);
    if (!wait_aux(aux, base + AUX_STATUS, STATUS_DONE, STATUS_DONE, 3000))
        return AUX_UNCERTAIN_XFER;

    const uint32_t status = dce_aux_read(aux, base + AUX_STATUS);
    if (status == UINT32_MAX || (status & STATUS_RX_ERRORS))
        return AUX_UNCERTAIN_XFER;
    if (status & (STATUS_TIMEOUT | STATUS_DISCONNECT))
        return AUX_HW_TIMEOUT;
    const unsigned length = (status >> STATUS_LENGTH_SHIFT) & 31;
    if (!length || length > 20)
        return AUX_UNCERTAIN_XFER;
    for (unsigned i = 0; i < length; ++i) {
        dce_aux_write(aux, base + AUX_DATA, DATA_NO_INCREMENT | (i << DATA_INDEX_SHIFT) | DATA_READ);
        const uint32_t data = dce_aux_read(aux, base + AUX_DATA);
        if (data == UINT32_MAX)
            return AUX_UNCERTAIN_XFER;
        response[i] = (uint8_t)(data >> DATA_VALUE_SHIFT);
    }
    response[0] &= 0xf0;
    return (int)length;
}

static bool aux_open(DceAux *aux, uintptr_t registers, unsigned gpio, unsigned hpd)
{
    if (!registers || !gpio || gpio > DCE_AUX_COUNT || hpd >= BARE_DCE_HPD_COUNT)
        return false;
    *aux = (DceAux){ .mmio = (void *)registers, .engine = DCE_AUX0 + (gpio - 1) * DCE_AUX_STEP,
                     .pad = DCE_DDC1_MASK + (gpio - 1) * 4, .hpd = hpd };
    const unsigned base = aux->engine;
    const uint32_t arb = dce_aux_read(aux, base + AUX_ARB);
    if ((arb & (ARB_OWNER | ARB_SW_REQUEST | ARB_DMCU_REQUEST)) || !aux_wired(aux) || !aux_idle(aux))
        return false;
    aux->control = dce_aux_read(aux, base + AUX_SW_CONTROL);
    dce_aux_write(aux, base + AUX_ARB, (arb & ~ARB_SW_RELEASE) | ARB_SW_REQUEST);
    return true;
}

static bool aux_claim(const DceAux *aux)
{
    return wait_aux(aux, aux->engine + AUX_ARB, ARB_OWNER, ARB_SW_OWNER, 1000);
}

static bool aux_close(const DceAux *aux, bool claimed)
{
    const unsigned base = aux->engine;
    const uint32_t current = dce_aux_read(aux, base + AUX_ARB);
    if (current == UINT32_MAX)
        return false;
    const bool owned = (current & ARB_OWNER) == ARB_SW_OWNER;
    if (owned && claimed && aux_idle(aux)) {
        ack_done(aux);
        dce_aux_write(aux, base + AUX_SW_CONTROL, aux->control);
    }
    dce_aux_write(aux, base + AUX_ARB, (current & ~(ARB_SW_REQUEST | ARB_SW_RELEASE)) |
                  (owned ? ARB_SW_RELEASE : 0));
    return owned && aux_wired(aux);
}

static int read_dpcd(DceAux *aux, unsigned address, unsigned bytes, uint8_t response[20])
{
    const uint8_t request[] = {0x90 | (uint8_t)(address >> 16),
                               (uint8_t)(address >> 8), (uint8_t)address, (uint8_t)(bytes - 1)};
    enum { NATIVE_DEFER = 0x20, DEFER_US = 500, ATTEMPTS = 7 };
    for (unsigned attempt = 1; attempt <= ATTEMPTS; ++attempt) {
        const int size = dce_aux_transfer(aux, request, sizeof(request), response);
        if (size != 1 || response[0] != NATIVE_DEFER)
            return size;
        if (attempt == ATTEMPTS)
            break;
        const uint64_t retry_at = bare_time_us() + DEFER_US;
        unsigned spin = 0;
        while (bare_time_us() < retry_at) {
            if (++spin == 100000)
                return AUX_UNCERTAIN_XFER;
            cpu_pause();
        }
    }
    return AUX_UNCERTAIN_XFER;
}

static BareDceDpStatus receiver_status(DceAux *aux)
{
    uint8_t reply[20];
    const int size = read_dpcd(aux, DPCD_REVISION, 1, reply);
    if (size == AUX_HW_TIMEOUT || (size == 1 && reply[0] == 0x10))
        return BARE_DCE_DP_DOWN;
    if (size != 2 || reply[0] || reply[1] < 0x10 || reply[1] >= 0x30)
        return BARE_DCE_DP_UNKNOWN;
    return BARE_DCE_DP_READY;
}

unsigned bare_display_dce_aux_edid(uintptr_t registers, unsigned gpio, unsigned hpd, uint8_t edid[256])
{
    DceAux aux;
    if (!aux_open(&aux, registers, gpio, hpd))
        return 0;
    const bool claimed = aux_claim(&aux);
    unsigned bytes = 0;
    if (claimed && receiver_status(&aux) == BARE_DCE_DP_READY) {
        const BareAux transport = { .context = &aux, .transfer = dce_aux_transfer };
        bytes = bare_display_dp_edid(&transport, edid);
    }
    return aux_close(&aux, claimed) ? bytes : 0;
}

static BareDceDpStatus lane_status(DceAux *aux, unsigned lanes)
{
    const BareDceDpStatus receiver = receiver_status(aux);
    if (receiver != BARE_DCE_DP_READY)
        return receiver;
    uint8_t reply[20];
    if (read_dpcd(aux, DPCD_LINK_SETTINGS, 2, reply) != 3 || reply[0])
        return BARE_DCE_DP_UNKNOWN;
    if (reply[1] != 0x06 && reply[1] != 0x0a && reply[1] != 0x14 && reply[1] != 0x1e)
        return BARE_DCE_DP_UNKNOWN;
    const unsigned sink_lanes = reply[2] & BARE_DP_LANE_COUNT_MASK;
    if (sink_lanes != lanes)
        return BARE_DCE_DP_DOWN;
    if (read_dpcd(aux, DPCD_LANE_STATUS, 3, reply) != 4 || reply[0])
        return BARE_DCE_DP_UNKNOWN;
    return bare_dp_lanes_equalized(reply + 1, lanes) ? BARE_DCE_DP_READY : BARE_DCE_DP_DOWN;
}

BareDceDpStatus bare_display_dce_aux_status(uintptr_t registers, unsigned gpio, unsigned hpd, unsigned lanes)
{
    DceAux aux;
    if ((lanes != 1 && lanes != 2 && lanes != 4) || !aux_open(&aux, registers, gpio, hpd))
        return BARE_DCE_DP_UNKNOWN;
    const bool claimed = aux_claim(&aux);
    const BareDceDpStatus status = claimed ? lane_status(&aux, lanes) : BARE_DCE_DP_UNKNOWN;
    return aux_close(&aux, claimed) ? status : BARE_DCE_DP_UNKNOWN;
}
