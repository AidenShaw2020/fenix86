/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display_ddc.h"
#include "edid.h"
#include "x86.h"

enum { DDC_HALF_PERIOD_US = 5, DDC_STRETCH_US = 2200, DDC_BUDGET_US = 80000 };

static bool ddc_pause(const BareDdcBus *bus)
{
    const uint64_t end = bare_time_us() + DDC_HALF_PERIOD_US;
    if (end > bus->deadline)
        return false;
    while (bare_time_us() < end)
        cpu_pause();
    return true;
}

static bool ddc_clock_high(const BareDdcBus *bus, bool data)
{
    bus->lines(bus->context, true, data);
    uint64_t end = bare_time_us() + DDC_STRETCH_US;
    if (end > bus->deadline)
        end = bus->deadline;
    do {
        const uint32_t pins = bus->sample(bus->context);
        if (pins == UINT32_MAX)
            return false;
        if (pins & BARE_DDC_CLOCK)
            return ddc_pause(bus);
        cpu_pause();
    } while (bare_time_us() < end);
    return false;
}

static bool ddc_data_high(const BareDdcBus *bus)
{
    const uint32_t pins = bus->sample(bus->context);
    return pins != UINT32_MAX && (pins & BARE_DDC_DATA);
}

static bool ddc_start(const BareDdcBus *bus)
{
    if (!ddc_clock_high(bus, true) || !ddc_data_high(bus))
        return false;
    bus->lines(bus->context, true, false);
    if (!ddc_pause(bus))
        return false;
    bus->lines(bus->context, false, false);
    return true;
}

static bool ddc_stop(const BareDdcBus *bus)
{
    bus->lines(bus->context, false, false);
    const bool stopped = ddc_pause(bus) && ddc_clock_high(bus, false);
    bus->lines(bus->context, true, true);
    return stopped && ddc_pause(bus) && ddc_data_high(bus);
}

static bool ddc_bit(const BareDdcBus *bus, bool data, bool *sample)
{
    bus->lines(bus->context, false, data);
    if (!ddc_pause(bus) || !ddc_clock_high(bus, data))
        return false;
    if (sample) {
        const uint32_t pins = bus->sample(bus->context);
        if (pins == UINT32_MAX)
            return false;
        *sample = (pins & BARE_DDC_DATA) != 0;
    }
    bus->lines(bus->context, false, data);
    return true;
}

static bool ddc_send(const BareDdcBus *bus, uint8_t byte)
{
    for (unsigned bit = 0x80; bit; bit >>= 1)
        if (!ddc_bit(bus, (byte & bit) != 0, NULL))
            return false;
    bool nack;
    return ddc_bit(bus, true, &nack) && !nack;
}

static bool ddc_receive(const BareDdcBus *bus, uint8_t *byte, bool last)
{
    unsigned value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        bool high;
        if (!ddc_bit(bus, true, &high))
            return false;
        value = (value << 1) | high;
    }
    *byte = (uint8_t)value;
    return ddc_bit(bus, last, NULL);
}

static bool ddc_block(const BareDdcBus *bus, uint8_t offset, uint8_t *edid)
{
    if (!ddc_start(bus))
        return false;

    bool ok = ddc_send(bus, 0xa0) && ddc_send(bus, offset) &&
              ddc_start(bus) && ddc_send(bus, 0xa1);
    for (unsigned i = 0; ok && i < 128; ++i)
        ok = ddc_receive(bus, &edid[i], i == 127);
    const bool stopped = ddc_stop(bus);
    return ok && stopped;
}

unsigned bare_display_read_ddc(BareDdcBus *bus, uint8_t edid[256])
{
    if (!bus || !bus->lines || !bus->sample || !edid)
        return 0;
    bus->deadline = bare_time_us() + DDC_BUDGET_US;
    unsigned bytes = 0;
    if (ddc_block(bus, 0, edid) && edid_valid_bytes(edid, 128)) {
        bytes = 128;
        if (edid[126] && ddc_block(bus, 128, edid + 128))
            bytes = edid_valid_bytes(edid, 256);
    }
    bus->lines(bus->context, true, true);
    return bytes;
}
