/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display.h"
#include "display_ddc.h"

enum {
    GPIO_BASE = 0x5010, GPIO_VGA = 0, GPIO_PANEL = 2,
    GMBUS_SELECT = 0x5100, GMBUS_STATUS = 0x5108, GMBUS_ACTIVE = 1 << 9,
    CLOCK_DIRECTION = 1 << 0, CLOCK_OUTPUT = 1 << 1, CLOCK_VALUE = 1 << 2,
    CLOCK_INPUT = 1 << 4, CLOCK_PULLUP_DISABLE = 1 << 5,
    DATA_DIRECTION = 1 << 8, DATA_OUTPUT = 1 << 9, DATA_VALUE = 1 << 10,
    DATA_INPUT = 1 << 12, DATA_PULLUP_DISABLE = 1 << 13,
};

typedef struct {
    volatile uint32_t *mmio;
    unsigned gpio;
    uint32_t pullups;
} DdcBus;

static uint32_t ddc_read(const DdcBus *bus, unsigned offset)
{
    return bus->mmio[offset / 4];
}

static void ddc_write(const DdcBus *bus, unsigned offset, uint32_t value)
{
    bus->mmio[offset / 4] = value;
    (void)ddc_read(bus, offset);
}

/* Never drive a logic high. Released lines are pulled up externally. */
static void intel_lines(void *context, bool clock, bool data)
{
    const DdcBus *bus = context;
    uint32_t bits = CLOCK_DIRECTION | DATA_DIRECTION | bus->pullups;
    if (!clock)
        bits |= CLOCK_OUTPUT | CLOCK_VALUE;
    if (!data)
        bits |= DATA_OUTPUT | DATA_VALUE;
    ddc_write(bus, bus->gpio, bits);
}

static uint32_t intel_sample(void *context)
{
    const DdcBus *bus = context;
    const uint32_t pins = ddc_read(bus, bus->gpio);
    if (pins == UINT32_MAX)
        return UINT32_MAX;
    return (pins & CLOCK_INPUT ? BARE_DDC_CLOCK : 0) | (pins & DATA_INPUT ? BARE_DDC_DATA : 0);
}

unsigned bare_display_intel_ddc(uintptr_t registers, unsigned gpio_index, uint8_t edid[256])
{
    DdcBus bus = {(void *)registers, GPIO_BASE + gpio_index * 4, 0};
    const uint32_t select = ddc_read(&bus, GMBUS_SELECT);
    const uint32_t status = ddc_read(&bus, GMBUS_STATUS);
    const uint32_t gpio = ddc_read(&bus, bus.gpio);
    if (select == UINT32_MAX || (status & GMBUS_ACTIVE) || gpio == UINT32_MAX ||
        (gpio & (CLOCK_OUTPUT | DATA_OUTPUT)))
        return 0;

    bus.pullups = gpio & (CLOCK_PULLUP_DISABLE | DATA_PULLUP_DISABLE);
    ddc_write(&bus, GMBUS_SELECT, 0);
    BareDdcBus gpio_bus = { .context = &bus, .lines = intel_lines, .sample = intel_sample };
    const unsigned bytes = bare_display_read_ddc(&gpio_bus, edid);
    ddc_write(&bus, GMBUS_SELECT, select);
    return bytes;
}

unsigned bare_display_i945_edid(uintptr_t registers, BareI945Output output, uint8_t edid[256])
{
    if (output != BARE_I945_VGA && output != BARE_I945_LVDS)
        return 0;
    return bare_display_intel_ddc(registers, output == BARE_I945_LVDS ? GPIO_PANEL : GPIO_VGA, edid);
}
