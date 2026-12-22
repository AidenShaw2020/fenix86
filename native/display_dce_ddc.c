/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display.h"
#include "display_ddc.h"

enum {
    DCE_DDC1_MASK = 0x4868, DCE_DDC1_HW_STATUS = 0x16d8, DCE_DDC_SW_STATUS = 0x16d7,
    DDC_PAD_COUNT = 6, PAD_A = 1, PAD_EN = 2, PAD_Y = 3,
    PAD_CLOCK = 1, PAD_DATA = 1u << 8, PAD_PINS = PAD_CLOCK | PAD_DATA,
    PAD_AUX = 1u << 16, SW_BUSY = 3 | (1u << 18), HW_BUSY = 3 | (3u << 16),
};

typedef struct {
    volatile uint32_t *mmio;
    unsigned pad;
    uint32_t enable;
} DceDdc;

static uint32_t dce_ddc_read(const DceDdc *bus, unsigned index)
{
    return bus->mmio[index];
}

static void dce_ddc_write(const DceDdc *bus, unsigned index, uint32_t value)
{
    bus->mmio[index] = value;
    (void)dce_ddc_read(bus, index);
}

static void dce_ddc_lines(void *context, bool clock, bool data)
{
    const DceDdc *bus = context;
    /* The A register is low on both pins, so EN only sinks current. */
    dce_ddc_write(bus, bus->pad + PAD_EN, bus->enable |
                  (clock ? 0 : PAD_CLOCK) | (data ? 0 : PAD_DATA));
}

static uint32_t dce_ddc_sample(void *context)
{
    const DceDdc *bus = context;
    const uint32_t pins = dce_ddc_read(bus, bus->pad + PAD_Y);
    if (pins == UINT32_MAX)
        return UINT32_MAX;
    return (pins & PAD_CLOCK ? BARE_DDC_CLOCK : 0) | (pins & PAD_DATA ? BARE_DDC_DATA : 0);
}

static unsigned read_ddc(uintptr_t registers, unsigned gpio, uint8_t edid[256], bool kabini)
{
    if (!registers || !gpio || gpio > DDC_PAD_COUNT)
        return 0;
    DceDdc bus = { .mmio = (void *)registers, .pad = (kabini ? 0x194c : DCE_DDC1_MASK) + (gpio - 1) * 4 };
    const uint32_t mask = dce_ddc_read(&bus, bus.pad);
    const uint32_t output = dce_ddc_read(&bus, bus.pad + PAD_A);
    bus.enable = dce_ddc_read(&bus, bus.pad + PAD_EN);
    if ((mask & (PAD_AUX | PAD_PINS)) || output == UINT32_MAX || (bus.enable & PAD_PINS) ||
        (dce_ddc_read(&bus, kabini ? 0x181c : DCE_DDC_SW_STATUS) & SW_BUSY) ||
        (dce_ddc_read(&bus, (kabini ? 0x181d : DCE_DDC1_HW_STATUS) + gpio - 1) & HW_BUSY))
        return 0;

    /* Only acquire idle, already DDC-mode pads and restore the firmware state. */
    dce_ddc_write(&bus, bus.pad + PAD_A, output & ~PAD_PINS);
    dce_ddc_write(&bus, bus.pad, mask | PAD_PINS);
    BareDdcBus gpio_bus = { .context = &bus, .lines = dce_ddc_lines, .sample = dce_ddc_sample };
    const unsigned bytes = bare_display_read_ddc(&gpio_bus, edid);
    dce_ddc_write(&bus, bus.pad, mask);
    dce_ddc_write(&bus, bus.pad + PAD_A, output);
    return bytes;
}

unsigned bare_display_dce_ddc(uintptr_t registers, unsigned gpio, uint8_t edid[256])
{
    return read_ddc(registers, gpio, edid, false);
}

unsigned bare_display_dce8_ddc(uintptr_t registers, unsigned gpio, uint8_t edid[256])
{
    return read_ddc(registers, gpio, edid, true);
}
