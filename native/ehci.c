/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "boot.h"
#include "ehci.h"
#include "laptop/suspend.h"
#include "usb_storage.h"
#include "x86.h"
#include <string.h>

enum {
    USBCMD = 0, USBSTS = 4, USBINTR = 8, SEGMENT = 0x10,
    PERIODIC = 0x14, ASYNC = 0x18, CONFIGFLAG = 0x40, PORTSC = BARE_EHCI_PORTSC,
    RUN = 1, RESET = 2, PERIODIC_ENABLE = 16, ASYNC_ENABLE = 32, HALTED = 1 << 12,
    PERIODIC_ACTIVE = 1 << 14, ASYNC_ACTIVE = 1 << 15,
    PORT_CONNECTED = 1, PORT_CONNECTION_CHANGED = 2, PORT_ENABLED = 4,
    PORT_RESET = 1 << 8, PORT_LINE_STATE = 3 << 10, PORT_LOW_SPEED = 1 << 10,
    PORT_POWER = 1 << 12, PORT_OWNER = 1 << 13, PORT_CHANGES = 0x2a,
    MAX_PORTS = 15,
    TERMINATE = 1, QH_LINK = 2, QTD_ACTIVE = 0x80, QTD_HALTED = 0x40, QTD_ERRORS = 0x7c,
    PID_OUT = 0, PID_IN = 1, PID_SETUP = 2,
    MAX_BYTES = 4096, PERIODIC_FRAMES = 1024,
};

typedef struct {
    uint32_t next, alternate, token, page[5], high[5], reserved[3];
} Transfer;

typedef struct {
    uint32_t link, endpoint, capabilities, current;
    uint32_t next, alternate, token, page[5], high[5];
} QueueHead;

_Static_assert(sizeof(Transfer) == 64, "EHCI qTD stride");
_Static_assert(offsetof(QueueHead, next) == 16, "EHCI queue overlay");

static _Alignas(64) volatile QueueHead head;
static _Alignas(64) volatile Transfer transfers[3];
static _Alignas(4096) uint8_t bounce[MAX_BYTES];
static _Alignas(4096) uint32_t periodic_frames[PERIODIC_FRAMES];
static _Alignas(8) uint8_t setup[8];
typedef struct {
    volatile uint32_t *port;
    BareUsbBot bot;
    unsigned address, max_lun;
    uint32_t toggles[2], cbi_toggle, generation;
    bool removed, failed, pinned;
} Storage;

static Storage storage[BARE_EHCI_STORAGE_TARGETS];
static volatile uint32_t *op;
static BarePci controller_device;
static bool controller_failed, controller_companions;
static unsigned controller_ports, periodic_interval;
static uint64_t next_scan;
static struct {
    uint64_t deadline;
    bool resetting, visited;
} routing[MAX_PORTS];

#define REG(offset) op[(offset) / 4]

static uint32_t dma_addr(const volatile void *ptr)
{
    return (uint32_t)(uintptr_t)ptr;
}

static bool wait_bits(volatile uint32_t *reg, uint32_t mask, uint32_t value, unsigned timeout)
{
    uint64_t deadline = bare_time_us() + timeout;
    while ((*reg & mask) != value) {
        if (bare_time_us() >= deadline)
            return false;
        cpu_pause();
    }
    return true;
}

static void delay(unsigned us)
{
    uint64_t deadline = bare_time_us() + us;
    while (bare_time_us() < deadline)
        cpu_pause();
}

static bool take_ownership(BarePci device, unsigned capability)
{
    for (unsigned hops = 0; capability && hops < 48; ++hops) {
        if (capability < 0x40 || capability > 0xfc || (capability & 3))
            return false;
        uint32_t value = bare_pci_read(device, capability);
        if ((value & 255) == 1) {
            if (capability > 0xf8)
                return false;
            bare_pci_write(device, capability, value | (1u << 24));
            uint64_t deadline = bare_time_us() + 250000;
            while (bare_pci_read(device, capability) & (1u << 16)) {
                if (bare_time_us() >= deadline)
                    return false;
                cpu_pause();
            }
            bare_pci_write(device, capability + 4, 0);
            return true;
        }
        capability = (value >> 8) & 255;
    }
    return capability == 0;
}

static void td(unsigned slot, uint32_t next, uint32_t alternative,
               unsigned pid, unsigned length, uint32_t toggle, const void *buffer)
{
    transfers[slot] = (Transfer){
        .next = next, .alternate = alternative,
        .token = (toggle & (1u << 31)) | (length << 16) | (3u << 10) | (pid << 8) | QTD_ACTIVE,
        .page = {dma_addr(buffer)},
    };
}

static bool run(unsigned address, unsigned endpoint, unsigned packet, bool control, uint32_t toggle, unsigned last, unsigned microframe_mask)
{
    if (controller_failed)
        return false;
    const bool periodic = microframe_mask != 0;
    const unsigned schedule_enable = periodic ? PERIODIC_ENABLE : ASYNC_ENABLE;
    const unsigned schedule_active = periodic ? PERIODIC_ACTIVE : ASYNC_ACTIVE;
    head = (QueueHead){
        .link = periodic ? TERMINATE : dma_addr(&head) | QH_LINK,
        .endpoint = address | (endpoint << 8) | (2u << 12) |
                    ((unsigned)control << 14) | ((unsigned)!periodic << 15) | (packet << 16),
        .capabilities = (1u << 30) | microframe_mask,
        .next = dma_addr(transfers), .alternate = TERMINATE, .token = toggle,
    };
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(USBSTS) = 0x3f;
    REG(USBCMD) |= schedule_enable;
    uint64_t deadline = bare_time_us() + 250000 + (periodic ? periodic_interval * 125 : 0);
    bool success = false;
    for (;;) {
        uint32_t status = transfers[last].token;
        if ((head.token & QTD_ERRORS) || (REG(USBSTS) & ((1u << 4) | HALTED)))
            break;
        if (!(status & QTD_ACTIVE)) {
            success = !(status & QTD_ERRORS);
            break;
        }
        if (bare_time_us() >= deadline)
            break;
        cpu_pause();
    }
    REG(USBCMD) &= ~schedule_enable;
    if (!wait_bits(&REG(USBSTS), schedule_active, 0, 50000)) {
        controller_failed = true;
        return false;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return success;
}

static bool control(unsigned address, unsigned type, unsigned request, unsigned value, unsigned index,
                    void *data, unsigned length)
{
    if (length > sizeof(bounce))
        return false;
    const bool in = (type & 0x80) != 0;
    const uint32_t data1 = UINT32_C(1) << 31;
    setup[0] = (uint8_t)type;
    setup[1] = (uint8_t)request;
    setup[2] = (uint8_t)value;
    setup[3] = (uint8_t)(value >> 8);
    setup[4] = (uint8_t)index;
    setup[5] = (uint8_t)(index >> 8);
    setup[6] = (uint8_t)length;
    setup[7] = (uint8_t)(length >> 8);
    unsigned last = length ? 2 : 1;
    uint32_t status = dma_addr(&transfers[last]);
    td(0, dma_addr(&transfers[1]), TERMINATE, PID_SETUP, sizeof(setup), 0, setup);
    if (length) {
        if (!in)
            memcpy(bounce, data, length);
        td(1, status, status, in ? PID_IN : PID_OUT, length, data1, bounce);
    }
    td(last, TERMINATE, TERMINATE, length && in ? PID_OUT : PID_IN, 0, data1, NULL);
    if (!run(address, 0, 64, true, 0, last, 0))
        return false;
    if (length) {
        if ((transfers[1].token >> 16) & 0x7fff)
            return false;
        if (in)
            memcpy(data, bounce, length);
    }
    return true;
}

static unsigned prepare_periodic(unsigned microframes)
{
    unsigned mask = 0;
    for (unsigned slot = 0; slot < 8; slot += microframes)
        mask |= 1u << slot;
    if (periodic_interval != microframes) {
        const unsigned frames = microframes <= 8 ? 1 : microframes / 8;
        for (unsigned frame = 0; frame < PERIODIC_FRAMES; ++frame)
            periodic_frames[frame] = frame % frames ? TERMINATE : dma_addr(&head) | QH_LINK;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        REG(PERIODIC) = dma_addr(periodic_frames);
        periodic_interval = microframes;
    }
    return mask;
}

static bool configure_storage(Storage *slot, unsigned address, bool floppy)
{
    uint8_t desc[512];
    if (!control(0, 0x80, 6, 0x0100, 0, desc, 18) || desc[0] != 18 || desc[1] != 1 || desc[7] != 64 ||
        !control(0, 0, 5, address, 0, NULL, 0))
        return false;
    delay(3000);
    if (!control(address, 0x80, 6, 0x0200, 0, desc, 9) || desc[0] != 9 || desc[1] != 2)
        return false;
    unsigned total = desc[2] | ((unsigned)desc[3] << 8);
    BareUsbBot bot;
    if (total < 9 || total > sizeof(desc) || !control(address, 0x80, 6, 0x0200, 0, desc, total) ||
        !desc[5] || !bare_usb_bot_endpoints(desc, total, BARE_BOT_HIGH_SPEED, floppy, &bot) ||
        !control(address, 0, 9, desc[5], 0, NULL, 0))
        return false;
    uint8_t lun = 0;
    if (bot.status_endpoint) {
        const unsigned microframes = 1u << (bot.status_interval - 1);
        if (microframes > PERIODIC_FRAMES * 8)
            return false;
    } else if (control(address, 0xa1, 0xfe, 0, bot.interface, &lun, 1)) {
        if (lun > 15)
            return false;
    } else {
        /* A single-LUN device may stall this class request. */
        if (controller_failed || (head.token & QTD_ERRORS) != QTD_HALTED)
            return false;
        lun = 0;
    }
    slot->address = address;
    slot->bot = bot;
    slot->max_lun = lun;
    return true;
}

static void reset_port(volatile uint32_t *sc)
{
    *sc = (*sc & ~(PORT_CHANGES | PORT_ENABLED)) | PORT_RESET;
}

static void companion_port(volatile uint32_t *sc)
{
    *sc = (*sc & ~(PORT_CHANGES | PORT_ENABLED | PORT_RESET)) | PORT_OWNER;
    if (*sc & PORT_OWNER)
        bare_serial("Fenix86: EHCI port handed to USB companion\n");
}

static bool start_controller(BarePci device, uintptr_t base)
{
    volatile uint32_t *cap = (void *)base;
    unsigned offset = cap[0] & 255, ports = cap[1] & 15;
    bool switch_power = (cap[1] & 16) != 0;
    if (!bare_ehci_layout(base, offset, ports) ||
        !take_ownership(device, (cap[2] >> 8) & 255))
        return false;
    op = (void *)(base + offset);
    bare_pci_enable_dma(device);
    REG(USBINTR) = 0;
    REG(USBCMD) = 0;
    if (!wait_bits(&REG(USBSTS), HALTED, HALTED, 50000))
        return false;
    REG(USBCMD) = RESET;
    if (!wait_bits(&REG(USBCMD), RESET, 0, 100000))
        return false;
    REG(SEGMENT) = 0;
    REG(ASYNC) = dma_addr(&head);
    REG(USBCMD) = RUN;
    if (!wait_bits(&REG(USBSTS), HALTED, 0, 50000))
        return false;
    REG(CONFIGFLAG) = 1;
    if (switch_power)
        for (unsigned port = 0; port < ports; ++port) {
            volatile uint32_t *sc = &REG(PORTSC + port * 4);
            *sc = (*sc & ~PORT_CHANGES) | PORT_POWER;
        }
    delay(20000);
    controller_ports = ports;
    controller_device = device;
    controller_companions = ((cap[1] >> 12) & 15) != 0;
    periodic_interval = 0;
    return true;
}

static bool claimed(const volatile uint32_t *port)
{
    for (unsigned i = 0; i < BARE_EHCI_STORAGE_TARGETS; ++i)
        if (storage[i].port == port)
            return true;
    return false;
}

static bool scan_storage(Storage *slot, bool floppy)
{
    const uint32_t generation = slot->generation;
    *slot = (Storage){.generation = generation};
    /* Finish or cancel deferred companion resets before issuing address-zero requests. */
    for (unsigned port = 0; port < controller_ports; ++port) {
        if (routing[port].resetting) {
            volatile uint32_t *sc = &REG(PORTSC + port * 4);
            *sc &= ~(PORT_CHANGES | PORT_RESET | PORT_ENABLED);
            routing[port].resetting = false;
        }
    }
    for (unsigned port = 0; port < controller_ports && !controller_failed; ++port) {
        volatile uint32_t *sc = &REG(PORTSC + port * 4);
        uint32_t state = *sc;
        if (claimed(sc) || !(state & PORT_CONNECTED) || (state & PORT_OWNER))
            continue;
        routing[port].visited = true;
        *sc = state & ~PORT_ENABLED;
        if (controller_companions && (state & PORT_LINE_STATE) == PORT_LOW_SPEED) {
            companion_port(sc);
            continue;
        }
        reset_port(sc);
        delay(50000);
        *sc &= ~(PORT_CHANGES | PORT_RESET);
        if (!wait_bits(sc, PORT_RESET, 0, 2000))
            continue;
        state = *sc;
        if (!(state & PORT_ENABLED)) {
            if (controller_companions && (state & PORT_CONNECTED))
                companion_port(sc);
            continue;
        }
        if (!slot->port) {
            delay(10000);
            if (configure_storage(slot, port + 1, floppy)) {
                slot->port = sc;
                slot->generation = generation == UINT32_MAX ? 1 : generation + 1;
                bare_serial("Fenix86: EHCI USB boot storage ready\n");
                continue;
            }
        }
        *sc &= ~(PORT_CHANGES | PORT_ENABLED);
    }
    return slot->port && !controller_failed;
}

bool bare_ehci_storage_start(unsigned target, bool high_mmio, bool floppy)
{
    Storage *slot = &storage[target];
    if (controller_failed || slot->pinned)
        return false;
    if (controller_ports)
        return scan_storage(slot, floppy);
    if ((uint64_t)(uintptr_t)bounce + sizeof(bounce) - 1 > UINT32_MAX ||
        (uint64_t)(uintptr_t)transfers > UINT32_MAX || (uint64_t)(uintptr_t)&head > UINT32_MAX ||
        (uint64_t)(uintptr_t)setup > UINT32_MAX ||
        (uint64_t)(uintptr_t)periodic_frames + sizeof(periodic_frames) - 1 > UINT32_MAX)
        return false;
    BarePci device;
    unsigned cursor = 0;
    while (!controller_failed && bare_pci_next(0x0c03, &cursor, &device)) {
        uintptr_t base = bare_ehci_base(device, high_mmio);
        if (!base || !start_controller(device, base))
            continue;
        if (scan_storage(slot, floppy))
            return true;
        slot->port = NULL;
        controller_ports = 0;
        memset(routing, 0, sizeof(routing));
        REG(CONFIGFLAG) = 0;
        REG(USBCMD) = 0;
        if (!wait_bits(&REG(USBSTS), HALTED, HALTED, 50000))
            controller_failed = true;
        const uint16_t command = (uint16_t)bare_pci_read(device, 4);
        bare_pci_set_command(device, command & ~4u);
    }
    return false;
}

void bare_ehci_poll(void)
{
    if (controller_failed || !controller_ports || !controller_companions)
        return;
    uint64_t now = bare_time_us();
    if (now < next_scan)
        return;
    next_scan = now + 1000;
    for (unsigned port = 0; port < controller_ports; ++port) {
        volatile uint32_t *sc = &REG(PORTSC + port * 4);
        if (claimed(sc))
            continue;
        uint32_t state = *sc;
        if (state & PORT_OWNER)
            continue;
        if ((state & PORT_CONNECTION_CHANGED) || !(state & PORT_CONNECTED)) {
            if (state & (PORT_CHANGES | PORT_RESET))
                *sc = state & ~(PORT_RESET | PORT_ENABLED);
            routing[port].deadline = 0;
            routing[port].resetting = false;
            routing[port].visited = false;
            if (!(state & PORT_CONNECTED))
                continue;
        }
        if (routing[port].visited)
            continue;
        if (!routing[port].deadline)
            routing[port].deadline = now + 100000; /* Wait for a stable attach. */
        if (now < routing[port].deadline)
            continue;
        if (routing[port].resetting) {
            *sc &= ~(PORT_CHANGES | PORT_RESET);
            if (wait_bits(sc, PORT_RESET, 0, 2000)) {
                state = *sc;
                if ((state & (PORT_CONNECTED | PORT_ENABLED)) == PORT_CONNECTED)
                    companion_port(sc);
                else if (state & PORT_ENABLED)
                    *sc = state & ~(PORT_CHANGES | PORT_ENABLED);
            }
            routing[port].visited = true;
            routing[port].resetting = false;
        } else if ((state & PORT_LINE_STATE) == PORT_LOW_SPEED) {
            companion_port(sc);
            routing[port].visited = true;
        } else {
            reset_port(sc);
            routing[port].deadline = now + 50000;
            routing[port].resetting = true;
        }
    }
}

bool bare_ehci_storage_ready(unsigned target)
{
    Storage *slot = &storage[target];
    if (controller_failed || !slot->port || slot->removed || slot->failed)
        return false;
    uint32_t connected = PORT_CONNECTED | PORT_ENABLED;
    slot->removed = (*slot->port & (connected | PORT_CONNECTION_CHANGED)) != connected;
    return !slot->removed;
}

uint32_t bare_ehci_storage_generation(unsigned target)
{
    return storage[target].generation;
}

void bare_ehci_storage_pin(unsigned target)
{
    storage[target].pinned = true;
}

bool bare_ehci_storage_ufi(unsigned target)
{
    return storage[target].bot.ufi;
}

unsigned bare_ehci_storage_max_lun(unsigned target)
{
    return storage[target].max_lun;
}

bool bare_ehci_storage_clear_halt(unsigned target, bool in)
{
    if (!bare_ehci_storage_ready(target))
        return false;
    Storage *slot = &storage[target];
    if (!control(slot->address, 0x02, 1, 0, (in ? 0x80 : 0) | slot->bot.endpoints[in].number, NULL, 0)) {
        slot->failed = true;
        return false;
    }
    slot->toggles[in] = 0;
    return true;
}

bool bare_ehci_storage_cbi(unsigned target)
{
    return storage[target].bot.status_endpoint != 0;
}

BareUsbBulkResult bare_ehci_cbi_command(unsigned target, const uint8_t *command)
{
    if (!bare_ehci_storage_cbi(target) || !bare_ehci_storage_ready(target))
        return BARE_USB_BULK_ERROR;
    const Storage *slot = &storage[target];
    uint8_t packet[12];
    memcpy(packet, command, sizeof(packet));
    if (control(slot->address, 0x21, 0, 0, slot->bot.interface, packet, sizeof(packet)))
        return BARE_USB_BULK_OK;
    return !controller_failed && (head.token & (QTD_ERRORS | QTD_ACTIVE)) == QTD_HALTED ?
           BARE_USB_BULK_STALL : BARE_USB_BULK_ERROR;
}

bool bare_ehci_cbi_status(unsigned target, uint8_t *status)
{
    if (!bare_ehci_storage_cbi(target) || !bare_ehci_storage_ready(target))
        return false;
    Storage *slot = &storage[target];
    unsigned mask = prepare_periodic(1u << (slot->bot.status_interval - 1));
    td(0, TERMINATE, TERMINATE, PID_IN, 2, 0, bounce);
    if (!run(slot->address, slot->bot.status_endpoint, slot->bot.status_packet, false, slot->cbi_toggle, 0, mask) ||
        ((transfers[0].token >> 16) & 0x7fff)) {
        bare_serial("Fenix86: EHCI CBI interrupt completion failed\n");
        slot->failed = true;
        return false;
    }
    slot->cbi_toggle = head.token & (UINT32_C(1) << 31);
    memcpy(status, bounce, 2);
    return true;
}

bool bare_ehci_storage_recover(unsigned target)
{
    if (bare_ehci_storage_cbi(target)) {
        const uint8_t reset[12] = {0x1d, 0x04, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        uint8_t status[2];
        return bare_ehci_cbi_command(target, reset) == BARE_USB_BULK_OK &&
               bare_ehci_cbi_status(target, status) &&
               bare_ehci_storage_clear_halt(target, true) && bare_ehci_storage_clear_halt(target, false);
    }
    const Storage *slot = &storage[target];
    return bare_ehci_storage_ready(target) && control(slot->address, 0x21, 0xff, 0, slot->bot.interface, NULL, 0) &&
           bare_ehci_storage_clear_halt(target, true) && bare_ehci_storage_clear_halt(target, false);
}

BareUsbBulkResult bare_ehci_bulk(unsigned target, bool in, void *data, unsigned length, unsigned *actual)
{
    if (!bare_ehci_storage_ready(target) || !length || length > sizeof(bounce))
        return BARE_USB_BULK_ERROR;
    Storage *slot = &storage[target];
    if (!in)
        memcpy(bounce, data, length);
    td(0, TERMINATE, TERMINATE, in ? PID_IN : PID_OUT, length, 0, bounce);
    const bool success = run(slot->address, slot->bot.endpoints[in].number, slot->bot.endpoints[in].packet,
                             false, slot->toggles[in], 0, 0);
    /* Only a completed STALL with the schedule stopped makes partial data usable. */
    if (!success && (controller_failed || (head.token & (QTD_ERRORS | QTD_ACTIVE)) != QTD_HALTED ||
                     (REG(USBSTS) & ((1u << 4) | HALTED)))) {
        slot->failed = true;
        return BARE_USB_BULK_ERROR;
    }
    if (success)
        slot->toggles[in] = head.token & (UINT32_C(1) << 31);
    unsigned remaining = (transfers[0].token >> 16) & 0x7fff;
    if (remaining > length || (success && remaining && (!in || !actual)))
        return BARE_USB_BULK_ERROR;
    if (in && (success || actual))
        memcpy(data, bounce, length - remaining);
    if (actual)
        *actual = length - remaining;
    return success ? BARE_USB_BULK_OK : BARE_USB_BULK_STALL;
}

/* S3 owns only the EHCI controller used by the native storage driver. */
static struct {
    uintptr_t base;
    uint32_t identity, bar_low, bar_high;
    uint16_t command;
    unsigned port[BARE_EHCI_STORAGE_TARGETS];
    uint16_t companion_ports;
    bool touched;
} suspend_state;

bool bare_s3_ehci_owns(BarePci device)
{
    return controller_ports && !controller_failed && controller_device.address == device.address;
}

bool bare_s3_ehci_identity(unsigned target, uint8_t descriptor[18], uint8_t serial[126],
                          unsigned *length, uint32_t *route)
{
    if (target >= BARE_EHCI_STORAGE_TARGETS || !bare_ehci_storage_ready(target))
        return false;
    const Storage *slot = &storage[target];
    const unsigned address = slot->address;
    if (!control(address, 0x80, 6, 0x0100, 0, descriptor, 18) ||
        descriptor[0] != 18 || descriptor[1] != 1 || !descriptor[16])
        return false;

    uint8_t languages[4], string[128];
    if (!control(address, 0x80, 6, 0x0300, 0, languages, sizeof(languages)) ||
        languages[0] < 4 || languages[1] != 3)
        return false;
    const unsigned language = languages[2] | ((unsigned)languages[3] << 8);
    const unsigned request = 0x0300 | descriptor[16];
    if (!language || !control(address, 0x80, 6, request, language, string, 2))
        return false;
    const unsigned bytes = string[0];
    if (bytes < 4 || bytes > sizeof(string) || (bytes & 1) ||
        !control(address, 0x80, 6, request, language, string, bytes) ||
        string[0] != bytes || string[1] != 3)
        return false;

    *length = bytes - 2;
    memcpy(serial, string + 2, *length);
    *route = address;
    return true;
}

static bool suspend_halt(void)
{
    if (bare_pci_read(controller_device, 0) != suspend_state.identity ||
        bare_ehci_base(controller_device, true) != suspend_state.base)
        return false;
    REG(USBCMD) = 0;
    return wait_bits(&REG(USBSTS), HALTED | ASYNC_ACTIVE | PERIODIC_ACTIVE, HALTED, 50000);
}

static bool suspend_cut_dma(void)
{
    if (bare_pci_read(controller_device, 0) != suspend_state.identity)
        return false;
    bare_pci_set_command(controller_device, (uint16_t)bare_pci_read(controller_device, 4) & ~4u);
    return !(bare_pci_read(controller_device, 4) & 4);
}

void bare_s3_ehci_abort(void)
{
    if (!suspend_state.touched)
        return;
    const bool disabled = suspend_cut_dma();
    const bool halted = suspend_halt();
    controller_failed = true;
    bare_serial(disabled && halted ? "Fenix86: S3 ehci dma cleaned\n" :
                                    "Fenix86: S3 ehci dma cleanup unconfirmed\n");
}

bool bare_s3_ehci_suspend(void)
{
    suspend_state.touched = false;
    if (!controller_ports)
        return true;
    if (controller_failed || (REG(USBSTS) & (ASYNC_ACTIVE | PERIODIC_ACTIVE)))
        return false;

    for (unsigned i = 0; i < BARE_EHCI_STORAGE_TARGETS; ++i) {
        const Storage *slot = &storage[i];
        if (slot->port && !bare_ehci_storage_ready(i))
            return false;
        suspend_state.port[i] = slot->port ? slot->address : 0;
    }
    suspend_state.companion_ports = 0;
    for (unsigned i = 0; i < controller_ports; ++i) {
        if (REG(PORTSC + i * 4) & PORT_OWNER)
            suspend_state.companion_ports |= 1u << i;
    }
    suspend_state.base = bare_ehci_base(controller_device, true);
    suspend_state.identity = bare_pci_read(controller_device, 0);
    suspend_state.bar_low = bare_pci_read(controller_device, 0x10);
    suspend_state.bar_high = bare_pci_read(controller_device, 0x14);
    suspend_state.command = (uint16_t)bare_pci_read(controller_device, 4);
    if (!suspend_state.base || !(suspend_state.command & 2))
        return false;

    suspend_state.touched = true;
    const bool halted = suspend_halt();
    const bool disabled = suspend_cut_dma();
    if (!halted || !disabled) {
        bare_s3_ehci_abort();
        bare_halt();
    }
    bare_serial("Fenix86: S3 ehci dma stopped\n");
    return true;
}

static bool restore_storage(Storage *slot, unsigned port)
{
    if (!port)
        return true;
    if (port > controller_ports)
        return false;
    volatile uint32_t *sc = &REG(PORTSC + (port - 1) * 4);
    if ((*sc & (PORT_CONNECTED | PORT_OWNER)) != PORT_CONNECTED)
        return false;

    reset_port(sc);
    delay(50000);
    *sc &= ~(PORT_CHANGES | PORT_RESET);
    if (!wait_bits(sc, PORT_RESET, 0, 2000) ||
        (*sc & (PORT_CONNECTED | PORT_ENABLED)) != (PORT_CONNECTED | PORT_ENABLED))
        return false;
    delay(10000);
    if (!configure_storage(slot, port, false))
        return false;

    slot->port = sc;
    slot->generation = slot->generation == UINT32_MAX ? 1 : slot->generation + 1;
    return true;
}

bool bare_s3_ehci_resume(void)
{
    if (!suspend_state.touched)
        return true;
    if (bare_pci_read(controller_device, 0) != suspend_state.identity)
        return false;
    bare_pci_set_command(controller_device, 0);
    bare_pci_write(controller_device, 0x10, suspend_state.bar_low);
    if ((suspend_state.bar_low & 7) == 4)
        bare_pci_write(controller_device, 0x14, suspend_state.bar_high);
    bare_pci_set_command(controller_device, suspend_state.command & ~4u);

    if (!suspend_cut_dma() || !suspend_halt())
        return false;
    memset(routing, 0, sizeof(routing));
    for (unsigned i = 0; i < BARE_EHCI_STORAGE_TARGETS; ++i)
        storage[i] = (Storage){.generation = storage[i].generation};
    if (!start_controller(controller_device, suspend_state.base))
        return false;
    for (unsigned i = 0; i < BARE_EHCI_STORAGE_TARGETS; ++i) {
        if (!restore_storage(&storage[i], suspend_state.port[i]))
            return false;
    }
    /* CONFIGFLAG resets routing. Restore saved handoffs before companion storage is scanned. */
    for (unsigned i = 0; i < controller_ports; ++i) {
        volatile uint32_t *sc = &REG(PORTSC + i * 4);
        if ((suspend_state.companion_ports & (1u << i)) && (*sc & PORT_CONNECTED))
            companion_port(sc);
    }
    bare_serial("Fenix86: S3 ehci dma restored\n");
    return true;
}
