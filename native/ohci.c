/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ohci.h"
#include "laptop/suspend.h"
#include "x86.h"
#include <string.h>

enum {
    REVISION = 0x00, CONTROL = 0x04, COMMAND = 0x08, STATUS = 0x0c, INT_ENABLE = 0x10, INT_DISABLE = 0x14,
    HCCA = 0x18, CONTROL_HEAD = 0x20, CONTROL_CURRENT = 0x24,
    BULK_HEAD = 0x28, BULK_CURRENT = 0x2c,
    FRAME_INTERVAL = 0x34, PERIODIC_START = 0x40, LOW_SPEED_THRESHOLD = 0x44,
    ROOT_A = 0x48, ROOT_STATUS = 0x50, PORT_STATUS = 0x54,
    PERIODIC_ENABLE = 1 << 2, CONTROL_ENABLE = 1 << 4, BULK_ENABLE = 1 << 5, FUNCTION_STATE = 3 << 6,
    OPERATIONAL = 2 << 6, INTERRUPT_ROUTING = 1 << 8,
    RESET = 1, CONTROL_FILLED = 2, BULK_FILLED = 4, OWNERSHIP_CHANGE = 8,
    DONE_WRITTEN = 2, UNRECOVERABLE_ERROR = 16, OWNERSHIP_INTERRUPT = 1u << 30,
    INDIVIDUAL_POWER = 1 << 8, NO_POWER_SWITCH = 1 << 9, GLOBAL_POWER_ON = 1 << 16,
    CONNECTED = 1, ENABLED = 2, PORT_RESET = 16, PORT_POWER_ON = 1 << 8, LOW_SPEED = 1 << 9,
    CONNECTION_CHANGE = 1 << 16, RESET_CHANGE = 1 << 20, PORT_CHANGES = 0x1f0000,
    SKIP = 1 << 14, ED_LOW_SPEED = 1 << 13, ED_HALTED = 1, ED_CARRY = 2,
    TD_ROUND = 1 << 18, TD_OUT = 1 << 19, TD_IN = 2 << 19,
    TD_DATA0 = 2 << 24, TD_DATA1 = 3 << 24, TD_CC_SHIFT = 28,
    TD_STALL = 4, TD_DATA_UNDERRUN = 9, TD_PENDING = 14, PACKET_STALL = -2, CONTROLLERS = 4, PORTS = 15, LEVELS = 6, FRAMES = 32,
    KEYBOARD = 1, MOUSE = 2, HID_COUNT = 2,
    HUB_DEPTH = 5, HUB_PORTS = 15, HUB_POWER = 0x100, HUB_RESET = 16,
    HUB_LOW_SPEED = 0x200, HUB_HIGH_SPEED = 0x400, HUB_OVERCURRENT = 8,
    HUB_FEATURE_ENABLE = 1, HUB_FEATURE_RESET = 4, HUB_FEATURE_POWER = 8,
    HUB_FEATURE_C_CONNECTION = 16, HUB_FEATURE_C_ENABLE = 17, HUB_FEATURE_C_RESET = 20,
    HUB_CHANGE_CONNECTION = 1, HUB_CHANGE_ENABLE = 1 << 1, HUB_CHANGE_RESET = 1 << 4,
    STORAGE_PERIODIC_SLOTS = HUB_DEPTH + 1, HUB_BITMAP_BYTES = 64,
    PERIODIC_SLOTS = HID_COUNT + BARE_OHCI_STORAGE_TARGETS * STORAGE_PERIODIC_SLOTS,
    USB_ADDRESSES = 128, PORT_IGNORED = 255, CONFIGURATION_BYTES = 256,
    OHCI_TD_MAX_BYTES = 8192,
};

typedef struct { uint32_t flags, tail, head, next; } Endpoint;
typedef struct { uint32_t flags, cursor, next, end; } Transfer;

typedef struct {
    uint32_t interrupt[FRAMES];
    uint16_t frame, pad;
    volatile uint32_t done;
    uint8_t reserved[120];
} Hcca;

typedef struct {
    _Alignas(16) volatile Endpoint ed;
    _Alignas(16) volatile Transfer td[4];
    _Alignas(16) uint8_t setup[8], data[4];
} HubStatusSlot;

typedef struct {
    _Alignas(256) Hcca area;
    _Alignas(16) volatile Endpoint control, periodic[LEVELS][PERIODIC_SLOTS], bulk[BARE_OHCI_STORAGE_TARGETS];
    _Alignas(16) volatile Endpoint bulk_cbw_ed, bulk_in_ed;
    _Alignas(16) volatile Transfer control_td[4], interrupt_td[PERIODIC_SLOTS][2], bulk_td[2];
    _Alignas(16) volatile Transfer bulk_cbw_td[2], bulk_in_td[2];
    _Alignas(16) uint8_t setup[8], data[256], input[PERIODIC_SLOTS][HUB_BITMAP_BYTES];
    _Alignas(32) uint8_t bulk_cbw[32];
    _Alignas(4096) uint8_t bulk_data[OHCI_TD_MAX_BYTES];
    HubStatusSlot hub_status[2];
} Schedule;

_Static_assert(sizeof(Hcca) == 256, "OHCI HCCA size");
_Static_assert(sizeof(Endpoint) == 16 && sizeof(Transfer) == 16, "OHCI list entry stride");

typedef struct {
    uint64_t since;
    bool visited;
} Port;

typedef struct {
    unsigned port, device, parent, parent_port, level, length, dummy, control_packet;
    BareUsbMouseLayout mouse;
    bool ready, recovered_stall;
} Hid;

typedef struct {
    uint32_t since[HUB_PORTS];
    uint16_t powered;
    uint8_t root, packet, ports, depth, cursor;
    uint8_t child[HUB_PORTS];
    bool optional_storage;
} InputHub;

typedef struct {
    Schedule *dma;
    volatile uint32_t *reg;
    BarePci device;
    Port ports[PORTS];
    InputHub hubs[USB_ADDRESSES];
    bool allocated[USB_ADDRESSES];
    unsigned hub_cursor;
    Hid hid[HID_COUNT];
    uint64_t next_scan;
    unsigned port_count, control_done, input_done[PERIODIC_SLOTS], bulk_chain_done;
    uint32_t hub_done[2][3], hub_epoch;
    bool bulk_done, hub_pair_active, hub_pair_quarantined, control_quarantined;
} Controller;

static Schedule schedules[CONTROLLERS];
static Controller controllers[CONTROLLERS];
static unsigned controller_count;
static bool wanted[HID_COUNT], release[HID_COUNT];

typedef struct {
    unsigned address, packet, port;
} HubPort;

typedef struct {
    unsigned endpoint, packet, level, bytes, dummy;
    uint64_t next_check;
} HubNotify;

typedef struct {
    Controller *host;
    BareUsbBot bot;
    unsigned port, address, packet, max_lun, depth;
    HubPort route[HUB_DEPTH];
    InputHub hubs[HUB_DEPTH];
    HubNotify notify[HUB_DEPTH];
    unsigned cbi_level, cbi_tail;
    uint32_t generation;
    bool toggle[2], failed, pinned, periodic_stopped, shared_hubs;
} Storage;

static Storage storage[BARE_OHCI_STORAGE_TARGETS];

static unsigned storage_periodic_slot(const Storage *disk, unsigned endpoint)
{
    return HID_COUNT + (unsigned)(disk - storage) * STORAGE_PERIODIC_SLOTS + endpoint;
}

static Storage *storage_on_root(const Controller *host, unsigned port)
{
    for (unsigned i = 0; i < BARE_OHCI_STORAGE_TARGETS; ++i)
        if (storage[i].host == host && storage[i].port == port)
            return &storage[i];
    return NULL;
}

static bool shared_root_reserved(const Controller *host, unsigned port)
{
    for (unsigned i = 0; i < BARE_OHCI_STORAGE_TARGETS; ++i)
        if (storage[i].host == host && storage[i].port == port && storage[i].shared_hubs)
            return true;
    return false;
}

typedef struct {
    uint8_t depth, ports[HUB_DEPTH];
} StorageRoute;

typedef struct {
    Controller *host;
    unsigned root;
    StorageRoute route;
} PendingStorage;

static PendingStorage pending_storage[BARE_OHCI_STORAGE_TARGETS];

static Storage *root_owner(const Controller *host, unsigned port)
{
    for (unsigned i = 0; i < BARE_OHCI_STORAGE_TARGETS; ++i)
        if (storage[i].host == host && storage[i].port == port && !storage[i].shared_hubs)
            return &storage[i];
    return NULL;
}

static void save_route(const Storage *disk, StorageRoute *route)
{
    route->depth = disk->depth;
    for (unsigned i = 0; i < disk->depth; ++i)
        route->ports[i] = disk->route[i].port;
}

static void forget_device(Controller *host, unsigned device);
static bool hub_port_present(unsigned status, unsigned change);
static bool storage_root_ready(Storage *disk);
static Storage *storage_owns_port(const Controller *host, HubPort path);

static bool has_cbi_storage(const Controller *host)
{
    for (unsigned i = 0; i < BARE_OHCI_STORAGE_TARGETS; ++i)
        if (storage[i].host == host && storage[i].bot.status_endpoint && !storage[i].failed)
            return true;
    return false;
}

#define REG(host, offset) ((host)->reg[(offset) / 4])

static uint32_t address(const volatile void *ptr)
{
    return (uint32_t)(uintptr_t)ptr;
}

uintptr_t bare_ohci_base(BarePci device, bool high_mmio)
{
    if (((bare_pci_read(device, 8) >> 8) & 255) != 0x10)
        return 0;
    return bare_pci_mmio(device, 0x10, BARE_OHCI_BYTES, high_mmio);
}

static void delay(unsigned us)
{
    uint64_t end = bare_time_us() + us;
    while (bare_time_us() < end)
        cpu_pause();
}

static bool wait_bits(volatile uint32_t *reg, uint32_t mask, uint32_t value, unsigned us)
{
    uint64_t end = bare_time_us() + us;
    do {
        if ((*reg & mask) == value)
            return true;
        cpu_pause();
    } while (bare_time_us() < end);
    return false;
}

static uint32_t retired_next(Controller *host, uint32_t pointer, uint32_t stamp)
{
    if (pointer == address(host->dma->bulk_td)) {
        host->bulk_done = true;
        return host->dma->bulk_td[0].next & ~15u;
    }
    if (pointer == address(host->dma->bulk_cbw_td)) {
        host->bulk_chain_done |= 1u;
        return host->dma->bulk_cbw_td[0].next & ~15u;
    }
    if (pointer == address(&host->dma->bulk_in_td[0])) {
        host->bulk_chain_done |= 2u;
        return host->dma->bulk_in_td[0].next & ~15u;
    }
    for (unsigned i = 0; i < 4; ++i) {
        volatile Transfer *td = &host->dma->control_td[i];
        if (pointer == address(td)) {
            host->control_done |= 1u << i;
            return td->next & ~15u;
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t hub_offset = pointer - address(host->dma->hub_status[i].td);
        if (hub_offset < 3 * sizeof(Transfer) && !(hub_offset % sizeof(Transfer))) {
            const unsigned index = hub_offset / sizeof(Transfer);
            if (stamp && !host->hub_done[i][index])
                host->hub_done[i][index] = stamp;
            return host->dma->hub_status[i].td[index].next & ~15u;
        }
    }
    const uint32_t offset = pointer - address(host->dma->interrupt_td);
    if (offset < sizeof(host->dma->interrupt_td) && !(offset % sizeof(Transfer))) {
        const unsigned slot = offset / sizeof(host->dma->interrupt_td[0]);
        const unsigned index = (offset / sizeof(Transfer)) % 2;
        host->input_done[slot] |= 1u << index;
        return host->dma->interrupt_td[slot][index].next & ~15u;
    }
    return 0;
}

static void acknowledge_done(Controller *host)
{
    /* The controller publishes the HCCA DoneHead before completion is
     * acknowledged. Avoid touching MMIO while the DMA list is empty. */
    if (host->dma->area.done && (REG(host, STATUS) & DONE_WRITTEN)) {
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t pointer = host->dma->area.done & ~15u;
        /* HCCA is newest-first within one writeback. Preserve exact
         * retire order across its batches for the paired status witness. */
        const uint32_t epoch = host->hub_pair_active ? ++host->hub_epoch : 0;
        for (unsigned i = 0; i < 14 + 2 * PERIODIC_SLOTS && pointer; ++i)
            pointer = retired_next(host, pointer, epoch ? (epoch << 8) | (255 - i) : 0);
        host->dma->area.done = 0;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        REG(host, STATUS) = DONE_WRITTEN;
    }
}

static void transfer(volatile Transfer *td, uint32_t flags, unsigned size, void *buffer,
                     volatile Transfer *next)
{
    *td = (Transfer){
        .flags = ((uint32_t)TD_PENDING << TD_CC_SHIFT) | flags,
        .cursor = size ? address(buffer) : 0,
        .next = address(next),
        .end = size ? address(buffer) + size - 1 : 0,
    };
}

static unsigned received(uint32_t cursor, const uint8_t *buffer, unsigned requested)
{
    return cursor ? cursor - address(buffer) : requested;
}

static int control(Controller *host, unsigned device, bool low, unsigned max_packet,
                   unsigned request, unsigned value, unsigned index, uint8_t *data, unsigned size)
{
    Schedule *dma = host->dma;
    if (host->control_quarantined || size > sizeof(dma->data))
        return -1;
    const bool in = (request & 0x80) != 0;
    unsigned last = size ? 2 : 1;
    acknowledge_done(host);
    host->control_done = 0;
    dma->setup[0] = request;
    dma->setup[1] = request >> 8;
    dma->setup[2] = value;
    dma->setup[3] = value >> 8;
    dma->setup[4] = index;
    dma->setup[5] = index >> 8;
    dma->setup[6] = size;
    dma->setup[7] = size >> 8;
    transfer(&dma->control_td[0], TD_DATA0, sizeof(dma->setup), dma->setup, &dma->control_td[1]);
    if (size) {
        if (!in)
            memcpy(dma->data, data, size);
        const uint32_t data_pid = in ? TD_IN | TD_ROUND : TD_OUT;
        transfer(&dma->control_td[1], data_pid | TD_DATA1, size, dma->data, &dma->control_td[2]);
    }
    uint32_t status_pid = in ? TD_OUT : TD_IN;
    transfer(&dma->control_td[last], status_pid | TD_DATA1, 0, NULL, &dma->control_td[last + 1]);
    dma->control = (Endpoint){device | (low ? ED_LOW_SPEED : 0) | (max_packet << 16),
                              address(&dma->control_td[last + 1]), address(dma->control_td), 0};
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(host, CONTROL_HEAD) = address(&dma->control);
    REG(host, CONTROL) |= CONTROL_ENABLE;
    REG(host, COMMAND) = CONTROL_FILLED;

    uint64_t end = bare_time_us() + 100000;
    while (bare_time_us() < end) {
        acknowledge_done(host);
        if ((dma->control.head & ED_HALTED) || (host->control_done & (1u << last)))
            break;
        cpu_pause();
    }
    /* An idle CBI control list may stay enabled. Disabling an OHCI
       list can cancel a pending interrupt stream on USB redirection. */
    if (!has_cbi_storage(host) ||
        !(host->control_done & (1u << last)) || (dma->control.head & ED_HALTED))
        REG(host, CONTROL) &= ~(uint32_t)CONTROL_ENABLE;
    /* Retain the frame wait if the tail has not retired or the controller
     * still holds the endpoint. The MMIO read also orders the disable. */
    const bool current = REG(host, CONTROL_CURRENT) == address(&dma->control);
    if (!(host->control_done & (1u << last)) || current) {
        delay(2000);
        acknowledge_done(host);
    }
    REG(host, CONTROL_CURRENT) = 0;
    if (dma->control.head & ED_HALTED) {
        for (unsigned i = 0; i <= last; ++i)
            if ((dma->control_td[i].flags >> TD_CC_SHIFT) == TD_STALL)
                return PACKET_STALL;
    }
    if ((dma->control_td[last].flags >> TD_CC_SHIFT) || !(host->control_done & (1u << last)))
        return -1;
    unsigned length = size ? received(dma->control_td[1].cursor, dma->data, size) : 0;
    if (length > size)
        return -1;
    if (length && in)
        memcpy(data, dma->data, length);
    return (int)length;
}

static volatile Endpoint *input_ed(Controller *host, unsigned kind)
{
    return &host->dma->periodic[host->hid[kind].level][kind];
}

static void arm_periodic(Controller *host, unsigned slot, volatile Endpoint *ed, unsigned *index)
{
    Schedule *dma = host->dma;
    volatile Transfer *td = &dma->interrupt_td[slot][*index];
    host->input_done[slot] &= ~(1u << *index);
    *index ^= 1;
    volatile Transfer *dummy = &dma->interrupt_td[slot][*index];
    transfer(td, TD_IN | TD_ROUND, ed->flags >> 16, dma->input[slot], dummy);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ed->tail = address(dummy);
}

static void arm(Controller *host, unsigned kind)
{
    arm_periodic(host, kind, input_ed(host, kind), &host->hid[kind].dummy);
}

static unsigned periodic_level(unsigned interval)
{
    unsigned level = 0;
    while (level + 1 < LEVELS && (2u << level) <= interval)
        ++level;
    return level;
}

static bool protocol_used(unsigned kind)
{
    for (unsigned i = 0; i < controller_count; ++i)
        if (controllers[i].hid[kind].port)
            return true;
    return false;
}

static bool reset_port(Controller *host, unsigned port)
{
    volatile uint32_t *sc = &REG(host, PORT_STATUS + 4 * (port - 1));
    *sc = PORT_RESET | PORT_CHANGES;
    if (!wait_bits(sc, RESET_CHANGE | PORT_RESET, RESET_CHANGE, 100000) ||
        (*sc & (CONNECTED | ENABLED)) != (CONNECTED | ENABLED))
        return false;
    *sc = PORT_CHANGES;
    delay(10000);
    return true;
}

static unsigned read_configuration(Controller *host, unsigned device, bool low, uint8_t *desc,
                                   unsigned capacity, unsigned *max_packet, unsigned *device_class)
{
    if (control(host, 0, low, 8, 0x0680, 0x0100, 0, desc, 8) != 8 || desc[0] != 18 || desc[1] != 1)
        return 0;
    if (device_class)
        *device_class = desc[4];
    const unsigned packet = desc[7];
    if ((packet != 8 && packet != 16 && packet != 32 && packet != 64) ||
        (low && packet != 8) || control(host, 0, low, packet, 0x0500, device, 0, NULL, 0) != 0)
        return 0;
    delay(2000);
    if (control(host, device, low, packet, 0x0680, 0x0200, 0, desc, 9) != 9 ||
        desc[0] != 9 || desc[1] != 2 || !desc[5])
        return 0;
    const unsigned total = desc[2] | (unsigned)desc[3] << 8;
    if (total < 9 || total > capacity ||
        control(host, device, low, packet, 0x0680, 0x0200, 0, desc, total) != (int)total)
        return 0;
    *max_packet = packet;
    return total;
}

static bool configure_hid(Controller *host, unsigned root, unsigned device, bool low,
                          unsigned packet, unsigned parent, unsigned parent_port,
                          uint8_t desc[CONFIGURATION_BYTES], unsigned total)
{
    for (unsigned kind = 0; kind < HID_COUNT; ++kind) {
        unsigned length = kind == 0 ? BARE_USB_KEYBOARD_BYTES : BARE_USB_MOUSE_BYTES;
        BareUsbBootHid hid;
        if (!wanted[kind] || protocol_used(kind) ||
            !bare_usb_boot_hid(desc, total, kind + KEYBOARD, length, &hid) ||
            (low && hid.packet > 8))
            continue;
        if (control(host, device, low, packet, 0x0900, desc[5], 0, NULL, 0) != 0)
            return false;
        BareUsbMouseLayout mouse = {0};
        const bool report_mode = kind == MOUSE - 1 && hid.report_descriptor &&
            hid.report_descriptor <= CONFIGURATION_BYTES &&
            control(host, device, low, packet, 0x0681, 0x2200, hid.interface,
                    desc, hid.report_descriptor) == (int)hid.report_descriptor &&
            bare_usb_mouse_layout(desc, hid.report_descriptor, hid.packet, &mouse) &&
            control(host, device, low, packet, 0x0b21, 1, hid.interface, NULL, 0) == 0;
        if (report_mode) {
            length = mouse.length;
            bare_serial("Fenix86: OHCI relative mouse wheel enabled\n");
        } else {
            mouse = (BareUsbMouseLayout){0};
            if (control(host, device, low, packet, 0x0b21, 0, hid.interface, NULL, 0) != 0)
                return false;
        }
        const unsigned level = periodic_level(hid.interval);
        host->hid[kind] = (Hid){.port = root, .device = device, .parent = parent, .parent_port = parent_port,
                                .level = level, .length = length, .control_packet = packet, .mouse = mouse};
        volatile Endpoint *ed = input_ed(host, kind);
        uint32_t dummy = address(host->dma->interrupt_td[kind]);
        ed->head = ed->tail = dummy;
        ed->flags = SKIP | device | (hid.endpoint << 7) | (2u << 11) |
                    (low ? ED_LOW_SPEED : 0) | (hid.packet << 16);
        arm(host, kind);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        ed->flags &= ~(uint32_t)SKIP;
        if (parent)
            bare_serial(kind == 0 ? "Fenix86: OHCI keyboard behind hub ready\n" :
                                    "Fenix86: OHCI mouse behind hub ready\n");
        bare_serial(kind == 0 ? "Fenix86: OHCI boot keyboard ready\n" :
                                "Fenix86: OHCI boot mouse ready\n");
        return true;
    }
    return false;
}

static void detach(Controller *host, unsigned kind)
{
    if (host->hid[kind].port) {
        input_ed(host, kind)->flags |= SKIP;
        host->hid[kind] = (Hid){0};
        release[kind] = true;
    }
}

static bool hid_present(Controller *host, const Hid *hid);

static bool recover_hid_stall(Controller *host, unsigned kind, volatile Endpoint *ed)
{
    Hid *hid = &host->hid[kind];
    const unsigned endpoint = 0x80 | ((ed->flags >> 7) & 15u);
    ed->flags |= SKIP;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    if (!hid_present(host, hid) ||
        control(host, hid->device, (ed->flags & ED_LOW_SPEED) != 0, hid->control_packet,
                0x0102, 0, endpoint, NULL, 0) != 0 || !hid_present(host, hid))
        return false;

    /* The stalled TD is retired. Start at its dummy with H and carry clear
     * so the next transfer uses DATA0 after clearing endpoint halt. */
    ed->head = ed->tail;
    arm(host, kind);
    hid->recovered_stall = true;
    release[kind] = true;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ed->flags &= ~(uint32_t)SKIP;
    bare_serial("Fenix86: OHCI HID endpoint recovered from STALL\n");
    return true;
}

static bool start(Controller *host, BarePci device)
{
    bare_pci_enable_dma(device);
    uint32_t revision = REG(host, REVISION) & 0xff;
    if (revision != 0x10 && revision != 0x11)
        return false;
    if (REG(host, CONTROL) & INTERRUPT_ROUTING) {
        REG(host, INT_ENABLE) = OWNERSHIP_INTERRUPT;
        REG(host, COMMAND) = OWNERSHIP_CHANGE;
        if (!wait_bits(&REG(host, CONTROL), INTERRUPT_ROUTING, 0, 1000000))
            return false;
    }
    REG(host, INT_DISABLE) = UINT32_MAX;
    uint32_t interval = REG(host, FRAME_INTERVAL) & 0x3fff;
    if (interval < 10000 || interval > 14000)
        interval = 11999;
    REG(host, CONTROL) = 0;
    delay(10000);
    REG(host, COMMAND) = RESET;
    if (!wait_bits(&REG(host, COMMAND), RESET, 0, 10000))
        return false;
    uint32_t root = REG(host, ROOT_A);
    unsigned ports = root & 255;
    if (!ports || ports > PORTS)
        return false;

    Schedule *dma = host->dma;
    for (unsigned level = 0; level < LEVELS; ++level) {
        for (unsigned slot = 0; slot + 1 < PERIODIC_SLOTS; ++slot)
            dma->periodic[level][slot] = (Endpoint){.flags = SKIP, .next = address(&dma->periodic[level][slot + 1])};
        dma->periodic[level][PERIODIC_SLOTS - 1] =
            (Endpoint){.flags = SKIP, .next = level ? address(&dma->periodic[level - 1][0]) : 0};
    }
    for (unsigned frame = 0; frame < FRAMES; ++frame) {
        unsigned level = 0;
        while (level + 1 < LEVELS && !(frame & (1u << level)))
            ++level;
        dma->area.interrupt[frame] = address(&dma->periodic[level][0]);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(host, HCCA) = address(&dma->area);
    REG(host, FRAME_INTERVAL) = interval | (((interval - 210) * 6 / 7) << 16) |
                                ((REG(host, FRAME_INTERVAL) ^ (1u << 31)) & (1u << 31));
    REG(host, PERIODIC_START) = interval * 9 / 10;
    REG(host, LOW_SPEED_THRESHOLD) = 0x628;
    REG(host, STATUS) = UINT32_MAX;
    REG(host, CONTROL) = OPERATIONAL | PERIODIC_ENABLE;
    if (!(root & NO_POWER_SWITCH)) {
        if (root & INDIVIDUAL_POWER)
            for (unsigned i = 0; i < ports; ++i)
                REG(host, PORT_STATUS + i * 4) = PORT_POWER_ON;
        else
            REG(host, ROOT_STATUS) = GLOBAL_POWER_ON;
        delay((root >> 24) * 2000);
    }
    host->port_count = ports;
    host->device = device;
    return true;
}

static void start_controllers(bool high_mmio)
{
    if (controller_count || (uint64_t)(uintptr_t)schedules + sizeof(schedules) - 1 > UINT32_MAX)
        return;
    unsigned cursor = 0;
    BarePci device;
    while (controller_count < CONTROLLERS && bare_pci_next(0x0c03, &cursor, &device)) {
        uintptr_t base = bare_ohci_base(device, high_mmio);
        if (base) {
            Controller *host = &controllers[controller_count];
            host->reg = (void *)base;
            host->dma = &schedules[controller_count++];
            if (start(host, device))
                bare_serial("Fenix86: OHCI schedule ready\n");
            else
                host->reg = NULL;
        }
    }
}

void bare_ohci_start(bool high_mmio, bool keyboard, bool mouse)
{
    wanted[0] = keyboard;
    wanted[1] = mouse;
    if (keyboard || mouse)
        start_controllers(high_mmio);
}

static bool hub_status(Controller *host, HubPort hub, unsigned *status, unsigned *change)
{
    uint8_t data[4];
    if (control(host, hub.address, false, hub.packet, 0x00a3, 0, hub.port, data, sizeof(data)) != sizeof(data))
        return false;
    *status = data[0] | (unsigned)data[1] << 8;
    *change = data[2] | (unsigned)data[3] << 8;
    return true;
}

static bool hub_feature(Controller *host, HubPort hub, bool set, unsigned feature)
{
    return control(host, hub.address, false, hub.packet, set ? 0x0323 : 0x0123,
                   feature, hub.port, NULL, 0) == 0;
}

static bool reset_hub_port(Controller *host, HubPort hub, bool *low)
{
    unsigned status, change;
    if (!hub_status(host, hub, &status, &change) ||
        (status & (HUB_POWER | CONNECTED | HUB_OVERCURRENT)) != (HUB_POWER | CONNECTED) ||
        !hub_feature(host, hub, false, HUB_FEATURE_C_CONNECTION) ||
        !hub_feature(host, hub, true, HUB_FEATURE_RESET))
        return false;
    const uint64_t limit = bare_time_us() + 150000;
    do {
        delay(10000);
        if (!hub_status(host, hub, &status, &change) || !(status & CONNECTED))
            return false;
        if (!(status & HUB_RESET)) {
            if ((change & HUB_CHANGE_ENABLE) && !hub_feature(host, hub, false, HUB_FEATURE_C_ENABLE))
                return false;
            if ((change & HUB_CHANGE_RESET) && !hub_feature(host, hub, false, HUB_FEATURE_C_RESET))
                return false;
            delay(10000);
            if (low)
                *low = (status & HUB_LOW_SPEED) != 0;
            return (status & (ENABLED | HUB_HIGH_SPEED | HUB_OVERCURRENT)) == ENABLED &&
                   (low || !(status & HUB_LOW_SPEED));
        }
    } while (bare_time_us() < limit);
    return false;
}

static HubNotify hub_notification(const uint8_t *desc, unsigned total, unsigned ports)
{
    const unsigned bytes = (ports + 8) / 8;
    bool hub = false;
    for (unsigned offset = 9; offset + 2 <= total;) {
        const uint8_t *item = desc + offset;
        const unsigned size = item[0];
        if (size < 2 || size > total - offset)
            break;
        if (item[1] == 4)
            hub = size >= 9 && !item[3] && item[5] == 9;
        if (hub && item[1] == 5 && size >= 7 && (item[2] & 0xf0) == 0x80 &&
            (item[2] & 15) && (item[3] & 3) == 3 && item[6]) {
            const unsigned packet = item[4] | (unsigned)item[5] << 8;
            if (packet >= bytes && packet <= HUB_BITMAP_BYTES)
                return (HubNotify){.endpoint = item[2] & 15, .packet = packet,
                                   .level = periodic_level(item[6]), .bytes = bytes};
        }
        offset += size;
    }
    return (HubNotify){0};
}

static bool configure_hub(Controller *host, unsigned root, unsigned device, unsigned packet,
                          unsigned configuration, unsigned depth, InputHub *hub)
{
    uint8_t hub_desc[7];
    if (control(host, device, false, packet, 0x0900, configuration, 0, NULL, 0) != 0 ||
        control(host, device, false, packet, 0x06a0, 0x2900, 0, hub_desc, sizeof(hub_desc)) != sizeof(hub_desc) ||
        hub_desc[0] < sizeof(hub_desc) || hub_desc[1] != 0x29 || !hub_desc[2] || hub_desc[2] > HUB_PORTS)
        return false;
    const unsigned ports = hub_desc[2];
    const unsigned power_delay = (unsigned)hub_desc[5] * 2000;
    unsigned powered = 0;
    for (unsigned port = 1; port <= ports; ++port)
        if (hub_feature(host, (HubPort){device, packet, port}, true, HUB_FEATURE_POWER))
            powered |= 1u << port;
    delay(power_delay + 100000);
    *hub = (InputHub){.root = root, .packet = packet, .ports = ports, .depth = depth, .powered = powered};
    return true;
}

static bool configure_storage(Storage *disk, Controller *host, unsigned root, unsigned device,
                              unsigned packet, unsigned depth, unsigned configuration, BareUsbBot bot)
{
    uint8_t lun = 0;
    if (control(host, device, false, packet, 0x0900, configuration, 0, NULL, 0) != 0)
        return false;
    if (!bot.status_endpoint) {
        const int result = control(host, device, false, packet, 0xfea1, 0, bot.interface, &lun, 1);
        if ((result != 1 && result != PACKET_STALL) || lun > 15)
            return false;
    }
    disk->host = host;
    disk->bot = bot;
    disk->port = root;
    disk->address = device;
    disk->packet = packet;
    disk->max_lun = lun;
    disk->depth = depth;
    return true;
}

static bool scan_disk(Storage *disk, Controller *host, unsigned root, unsigned device,
                      unsigned *next, unsigned depth, bool floppy, const StorageRoute *route)
{
    unsigned packet, device_class;
    uint8_t desc[256];
    BareUsbBot bot;
    const unsigned total = read_configuration(host, device, false, desc, sizeof(desc), &packet, &device_class);
    if (!total)
        return false;
    if (bare_usb_bot_endpoints(desc, total, BARE_BOT_FULL_SPEED, floppy, &bot))
        return (!route || route->depth == depth) &&
               configure_storage(disk, host, root, device, packet, depth, desc[5], bot);
    InputHub hub;
    if (device_class != 9 || depth == HUB_DEPTH || (route && depth >= route->depth) ||
        !configure_hub(host, root, device, packet, desc[5], depth, &hub))
        return false;
    const unsigned first = route ? route->ports[depth] : 1;
    const unsigned last = route ? route->ports[depth] : hub.ports;
    if (!first || last > hub.ports)
        return false;
    for (unsigned port = first; port <= last && *next < USB_ADDRESSES; ++port) {
        const HubPort path = {device, packet, port};
        bool low;
        if (!(hub.powered & (1u << port)) || !reset_hub_port(host, path, &low))
            continue;
        if (low) {
            if (!hub_feature(host, path, false, HUB_FEATURE_ENABLE))
                return false;
            continue;
        }
        while (*next < USB_ADDRESSES && host->allocated[*next])
            ++*next;
        if (*next == USB_ADDRESSES) {
            hub_feature(host, path, false, HUB_FEATURE_ENABLE);
            break;
        }
        const unsigned child = (*next)++;
        if (scan_disk(disk, host, root, child, next, depth + 1, floppy, route)) {
            disk->route[depth] = path;
            disk->notify[depth] = hub_notification(desc, total, hub.ports);
            hub.child[port - 1] = child;
            disk->hubs[depth] = hub;
            return true;
        }
        if (!hub_feature(host, path, false, HUB_FEATURE_ENABLE))
            return false;
    }
    return false;
}

static bool retire_spare_port(Controller *host, HubPort path)
{
    unsigned status, change;
    return hub_feature(host, path, false, HUB_FEATURE_ENABLE) &&
           hub_status(host, path, &status, &change) && !(status & (ENABLED | HUB_RESET));
}

static bool open_optional_hub(Storage *owner, const HubPort *route, unsigned depth, unsigned child,
                              unsigned packet, unsigned configuration);
static bool discover_nested_leaf(Storage *disk, Storage *owner, HubPort route[HUB_DEPTH],
                                 unsigned parent_address, unsigned depth, unsigned *remaining);
static bool search_configured_optional_hub(Storage *disk, Storage *owner, HubPort route[HUB_DEPTH],
                                          unsigned depth, unsigned *remaining);

static bool scan_shared_root(Storage *disk, Storage *owner, const StorageRoute *route)
{
    Controller *host = owner->host;
    const unsigned owner_target = (unsigned)(owner - storage);
    if (owner->bot.ufi || owner->bot.status_endpoint || !owner->depth ||
        !bare_ohci_storage_revalidate(owner_target))
        return false;
    if (route) {
        if (!route->depth || route->depth > owner->depth)
            return false;
        for (unsigned i = 0; i + 1 < route->depth; ++i)
            if (route->ports[i] != owner->route[i].port)
                return false;
    }
    unsigned remaining = 15;
    for (unsigned depth = owner->depth; depth-- > 0;) {
        if (route && depth + 1 != route->depth)
            continue;
        const unsigned hub_address = owner->route[depth].address;
        InputHub *hub = &host->hubs[hub_address];
        if (!host->allocated[hub_address] || !hub->ports || hub->root != owner->port ||
            hub->depth != depth || hub->packet != owner->route[depth].packet)
            return false;
        const unsigned first = route ? route->ports[depth] : 1;
        const unsigned last = route ? route->ports[depth] : hub->ports;
        if (!first || last > hub->ports)
            return false;
        for (unsigned port = first; port <= last; ++port) {
            const HubPort path = {hub_address, hub->packet, port};
            unsigned status, change;
            const unsigned idle = HUB_POWER | CONNECTED;
            if (!(hub->powered & (1u << port)) || storage_owns_port(host, path))
                continue;
            if (hub->child[port - 1]) {
                if (!route && remaining && depth + 1 < HUB_DEPTH) {
                    HubPort branch[HUB_DEPTH];
                    for (unsigned i = 0; i < depth; ++i)
                        branch[i] = owner->route[i];
                    branch[depth] = path;
                    if (search_configured_optional_hub(disk, owner, branch, depth + 1, &remaining))
                        return true;
                    if (owner->failed || host->control_quarantined)
                        return false;
                }
                continue;
            }
            if (!hub_status(host, path, &status, &change) ||
                (status & (idle | ENABLED | HUB_RESET | HUB_LOW_SPEED | HUB_HIGH_SPEED | HUB_OVERCURRENT)) != idle)
                continue;

            unsigned child = host->port_count + 1;
            while (child < USB_ADDRESSES && host->allocated[child])
                ++child;
            if (child == USB_ADDRESSES || !bare_ohci_storage_revalidate(owner_target))
                return false;

            uint8_t desc[256];
            unsigned packet, kind;
            BareUsbBot bot;
            unsigned total = reset_hub_port(host, path, NULL) ?
                             read_configuration(host, child, false, desc, sizeof(desc), &packet, &kind) : 0;
            if (!route && total && kind == 9 && depth + 1 < HUB_DEPTH && remaining) {
                HubPort branch[HUB_DEPTH];
                for (unsigned i = 0; i < depth; ++i)
                    branch[i] = owner->route[i];
                branch[depth] = path;
                --remaining;
                if (!open_optional_hub(owner, branch, depth + 1, child, packet, desc[5]))
                    return false;
                if (discover_nested_leaf(disk, owner, branch, child, depth + 1, &remaining))
                    return true;
                if (owner->failed || host->control_quarantined)
                    return false;
                continue;
            }
            Storage found = {.generation = disk->generation};
            if (total && bare_usb_bot_endpoints(desc, total, BARE_BOT_FULL_SPEED, false, &bot) &&
                !bot.ufi && !bot.status_endpoint &&
                configure_storage(&found, host, owner->port, child, packet, depth + 1, desc[5], bot) &&
                bare_ohci_storage_revalidate(owner_target) &&
                hub_status(host, path, &status, &change) && hub_port_present(status, change)) {
                for (unsigned i = 0; i < depth; ++i)
                    found.route[i] = owner->route[i];
                found.route[depth] = path;
                found.shared_hubs = true;
                /* The original route owns every common hub's interrupt ED.
                 * This leaf only uses authoritative port-status polling. */
                hub->child[port - 1] = child;
                host->allocated[child] = true;
                *disk = found;
                return true;
            }
            if (!bare_ohci_storage_revalidate(owner_target) || !retire_spare_port(host, path)) {
                /* Do not reuse address zero or the attempted address without
                 * proof that the isolated port is disabled. */
                hub->child[port - 1] = child;
                host->allocated[child] = true;
                host->control_quarantined = true;
                bare_serial("Fenix86: OHCI spare port could not be retired\n");
                return false;
            }
            if (owner->failed)
                return false;
        }
    }
    return false;
}

static void start_hub_notifications(Storage *disk)
{
    Controller *host = disk->host;
    for (unsigned i = 0; i < disk->depth; ++i) {
        const unsigned device = disk->route[i].address;
        host->hubs[device] = disk->hubs[i];
        host->allocated[device] = true;
        HubNotify *notify = &disk->notify[i];
        if (!notify->endpoint)
            continue;
        const unsigned slot = storage_periodic_slot(disk, i);
        volatile Endpoint *ed = &host->dma->periodic[notify->level][slot];
        ed->head = ed->tail = address(host->dma->interrupt_td[slot]);
        ed->flags = SKIP | disk->route[i].address | (notify->endpoint << 7) | (2u << 11) | (notify->packet << 16);
        arm_periodic(host, slot, ed, &notify->dummy);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        ed->flags &= ~(uint32_t)SKIP;
        bare_serial("Fenix86: OHCI hub status notifications armed\n");
    }
}

static void start_cbi_status(Storage *disk)
{
    if (!disk->bot.status_endpoint)
        return;
    Controller *host = disk->host;
    const unsigned cbi_slot = storage_periodic_slot(disk, HUB_DEPTH);
    disk->cbi_level = periodic_level(disk->bot.status_interval);
    volatile Endpoint *ed = &host->dma->periodic[disk->cbi_level][cbi_slot];
    ed->head = ed->tail = address(host->dma->interrupt_td[cbi_slot]);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ed->flags = disk->address | (disk->bot.status_endpoint << 7) | (2u << 11) |
                (disk->bot.status_packet << 16);
}

static void stop_storage_periodic(Storage *disk)
{
    Controller *host = disk->host;
    if (disk->periodic_stopped || !host->reg)
        return;
    disk->periodic_stopped = true;
    /* Retire this route's periodic descriptors before they are reused. */
    for (unsigned i = 0; i < disk->depth; ++i) {
        if (disk->notify[i].endpoint)
            host->dma->periodic[disk->notify[i].level][storage_periodic_slot(disk, i)].flags |= SKIP;
    }
    if (disk->bot.status_endpoint)
        host->dma->periodic[disk->cbi_level][storage_periodic_slot(disk, HUB_DEPTH)].flags |= SKIP;
    delay(2000);
    acknowledge_done(host);
}

static void release_storage(Storage *disk)
{
    Controller *host = disk->host;
    stop_storage_periodic(disk);
    if (host->reg)
        REG(host, PORT_STATUS + 4 * (disk->port - 1)) = CONNECTED;
    forget_device(host, disk->port);
    *disk = (Storage){.generation = disk->generation};
}

typedef enum { ROUTE_UNCERTAIN, ROUTE_ABSENT, ROUTE_READY } RecordedRoute;

static bool ready_prefix_port(Controller *host, HubPort path)
{
    unsigned status, change;
    return hub_status(host, path, &status, &change) && hub_port_present(status, change) &&
           !(status & (HUB_RESET | HUB_LOW_SPEED | HUB_HIGH_SPEED));
}

static bool prefix_is_live(Controller *host, const HubPort *route, unsigned depth)
{
    for (unsigned i = 0; i < depth; ++i)
        if (!ready_prefix_port(host, route[i]))
            return false;
    return true;
}

static bool idle_spare_port(unsigned status)
{
    const unsigned present = HUB_POWER | CONNECTED;
    return (status & (present | ENABLED | HUB_RESET | HUB_LOW_SPEED | HUB_HIGH_SPEED | HUB_OVERCURRENT)) == present;
}

static bool physically_absent_port(unsigned status)
{
    return (status & (HUB_POWER | CONNECTED | ENABLED | HUB_RESET | HUB_OVERCURRENT)) == HUB_POWER;
}

static unsigned spare_address(const Controller *host)
{
    unsigned child = host->port_count + 1;
    while (child < USB_ADDRESSES && host->allocated[child])
        ++child;
    return child;
}

static bool unresolved_spare_port(Storage *owner, const HubPort *route, unsigned depth, unsigned child)
{
    Controller *host = owner->host;
    const HubPort path = route[depth - 1];
    if (!bare_ohci_storage_revalidate((unsigned)(owner - storage)) || !prefix_is_live(host, route, depth - 1) ||
        !retire_spare_port(host, path)) {
        host->hubs[path.address].child[path.port - 1] = child;
        host->allocated[child] = true;
        host->control_quarantined = true;
        bare_serial("Fenix86: OHCI recorded spare route could not be retired\n");
    }
    return false;
}

static bool open_optional_hub(Storage *owner, const HubPort *route, unsigned depth, unsigned child,
                              unsigned packet, unsigned configuration)
{
    Controller *host = owner->host;
    const HubPort path = route[depth - 1];
    InputHub *parent = &host->hubs[path.address];
    InputHub hub;
    if (host->allocated[child] || parent->child[path.port - 1] || storage_owns_port(host, path)) {
        host->control_quarantined = true;
        return false;
    }
    if (!bare_ohci_storage_revalidate((unsigned)(owner - storage)) || !prefix_is_live(host, route, depth) ||
        !configure_hub(host, owner->port, child, packet, configuration, depth, &hub) ||
        !bare_ohci_storage_revalidate((unsigned)(owner - storage)) || !prefix_is_live(host, route, depth))
        return unresolved_spare_port(owner, route, depth, child);
    hub.optional_storage = true;
    host->hubs[child] = hub;
    parent->child[path.port - 1] = child;
    host->allocated[child] = true;
    return true;
}

static bool configure_recorded_hub(Storage *owner, const HubPort *route, unsigned depth, unsigned child)
{
    Controller *host = owner->host;
    const HubPort path = route[depth - 1];
    uint8_t desc[256];
    unsigned packet, kind, status, change;
    if (!bare_ohci_storage_revalidate((unsigned)(owner - storage)) || !prefix_is_live(host, route, depth - 1) ||
        !hub_status(host, path, &status, &change) || !idle_spare_port(status))
        return false;
    const unsigned total = reset_hub_port(host, path, NULL) ?
                           read_configuration(host, child, false, desc, sizeof(desc), &packet, &kind) : 0;
    if (!total || kind != 9)
        return unresolved_spare_port(owner, route, depth, child);
    if (!open_optional_hub(owner, route, depth, child, packet, desc[5]))
        return false;
    bare_serial("Fenix86: OHCI restored recorded optional-branch hub\n");
    return true;
}

static bool search_configured_optional_hub(Storage *disk, Storage *owner, HubPort route[HUB_DEPTH],
                                          unsigned depth, unsigned *remaining)
{
    Controller *host = owner->host;
    const HubPort path = route[depth - 1];
    const uint8_t child = host->hubs[path.address].child[path.port - 1];
    if (!child || child >= USB_ADDRESSES || !host->allocated[child])
        return false;
    const InputHub *hub = &host->hubs[child];
    if (!hub->optional_storage || !hub->ports || hub->root != owner->port || hub->depth != depth ||
        !bare_ohci_storage_revalidate((unsigned)(owner - storage)) || !prefix_is_live(host, route, depth))
        return false;
    /* A live, assigned hub keeps its address, power and USB toggle state.
     * The bounded descent can reset only an unused port below it. */
    return discover_nested_leaf(disk, owner, route, child, depth, remaining);
}

static bool discover_nested_leaf(Storage *disk, Storage *owner, HubPort route[HUB_DEPTH],
                                 unsigned parent_address, unsigned depth, unsigned *remaining)
{
    Controller *host = owner->host;
    InputHub *parent = &host->hubs[parent_address];
    for (unsigned port = 1; port <= parent->ports && *remaining; ++port) {
        const HubPort path = {parent_address, parent->packet, port};
        route[depth] = path;
        unsigned status, change;
        if (!(parent->powered & (1u << port)) || storage_owns_port(host, path))
            continue;
        if (parent->child[port - 1]) {
            if (depth + 1 < HUB_DEPTH && search_configured_optional_hub(disk, owner, route, depth + 1, remaining))
                return true;
            if (owner->failed || host->control_quarantined)
                return false;
            continue;
        }
        if (!hub_status(host, path, &status, &change) || !idle_spare_port(status))
            continue;
        const unsigned child = spare_address(host);
        if (child == USB_ADDRESSES || !bare_ohci_storage_revalidate((unsigned)(owner - storage)) ||
            !prefix_is_live(host, route, depth) || !hub_status(host, path, &status, &change) || !idle_spare_port(status))
            return false;
        --*remaining;
        uint8_t desc[256];
        unsigned packet, kind;
        const unsigned total = reset_hub_port(host, path, NULL) ?
                               read_configuration(host, child, false, desc, sizeof(desc), &packet, &kind) : 0;
        if (total && kind == 9 && depth + 1 < HUB_DEPTH && *remaining) {
            if (!open_optional_hub(owner, route, depth + 1, child, packet, desc[5]))
                return false;
            if (discover_nested_leaf(disk, owner, route, child, depth + 1, remaining))
                return true;
            if (owner->failed || host->control_quarantined)
                return false;
            continue;
        }
        BareUsbBot bot;
        Storage found = {.generation = disk->generation};
        if (total && bare_usb_bot_endpoints(desc, total, BARE_BOT_FULL_SPEED, false, &bot) &&
            !bot.ufi && !bot.status_endpoint &&
            configure_storage(&found, host, owner->port, child, packet, depth + 1, desc[5], bot) &&
            bare_ohci_storage_revalidate((unsigned)(owner - storage)) && prefix_is_live(host, route, depth + 1)) {
            for (unsigned i = 0; i <= depth; ++i)
                found.route[i] = route[i];
            found.shared_hubs = true;
            parent->child[port - 1] = child;
            host->allocated[child] = true;
            *disk = found;
            bare_serial("Fenix86: OHCI optional storage discovered beyond an unused hub port\n");
            return true;
        }
        unresolved_spare_port(owner, route, depth + 1, child);
        if (owner->failed || host->control_quarantined)
            return false;
    }
    return false;
}

static RecordedRoute recorded_hubs(Storage *owner, const StorageRoute *saved, HubPort route[HUB_DEPTH])
{
    Controller *host = owner->host;
    unsigned address = owner->port;
    if (!saved->depth || saved->depth > HUB_DEPTH ||
        !bare_ohci_storage_revalidate((unsigned)(owner - storage)))
        return ROUTE_UNCERTAIN;
    for (unsigned depth = 0; depth < saved->depth; ++depth) {
        if (!address || address >= USB_ADDRESSES || !host->allocated[address])
            return ROUTE_UNCERTAIN;
        InputHub *hub = &host->hubs[address];
        const unsigned port = saved->ports[depth];
        if (hub->root != owner->port || hub->depth != depth || !port || port > hub->ports ||
            !(hub->powered & (1u << port)))
            return ROUTE_UNCERTAIN;
        const HubPort path = {address, hub->packet, port};
        route[depth] = path;
        const bool leaf = depth + 1 == saved->depth;
        unsigned child = hub->child[port - 1];
        if (!leaf && child) {
            if (!ready_prefix_port(host, path))
                return ROUTE_UNCERTAIN;
            address = child;
            continue;
        }
        if (child || storage_owns_port(host, path))
            return ROUTE_UNCERTAIN;
        unsigned status, change;
        if (!hub_status(host, path, &status, &change))
            return ROUTE_UNCERTAIN;
        if (physically_absent_port(status)) {
            const bool valid = bare_ohci_storage_revalidate((unsigned)(owner - storage)) &&
                               prefix_is_live(host, route, depth);
            return valid ? ROUTE_ABSENT : ROUTE_UNCERTAIN;
        }
        if (!idle_spare_port(status))
            return ROUTE_UNCERTAIN;
        if (leaf)
            return ROUTE_READY;
        child = spare_address(host);
        if (child == USB_ADDRESSES || !configure_recorded_hub(owner, route, depth + 1, child))
            return ROUTE_UNCERTAIN;
        address = child;
    }
    return ROUTE_UNCERTAIN;
}

static RecordedRoute reopen_recorded_leaf(Storage *disk, Storage *owner, const StorageRoute *saved)
{
    HubPort route[HUB_DEPTH];
    const RecordedRoute result = recorded_hubs(owner, saved, route);
    if (result != ROUTE_READY)
        return result;

    Controller *host = owner->host;
    const HubPort leaf = route[saved->depth - 1];
    const unsigned child = spare_address(host);
    unsigned status, change;
    if (child == USB_ADDRESSES || !bare_ohci_storage_revalidate((unsigned)(owner - storage)) ||
        !prefix_is_live(host, route, saved->depth - 1) ||
        !hub_status(host, leaf, &status, &change) || !idle_spare_port(status))
        return ROUTE_UNCERTAIN;
    uint8_t desc[256];
    unsigned packet;
    BareUsbBot bot;
    const unsigned total = reset_hub_port(host, leaf, NULL) ?
                           read_configuration(host, child, false, desc, sizeof(desc), &packet, NULL) : 0;
    Storage found = {.generation = disk->generation};
    if (!total || !bare_usb_bot_endpoints(desc, total, BARE_BOT_FULL_SPEED, false, &bot) ||
        bot.ufi || bot.status_endpoint ||
        !configure_storage(&found, host, owner->port, child, packet, saved->depth, desc[5], bot) ||
        !bare_ohci_storage_revalidate((unsigned)(owner - storage))) {
        unresolved_spare_port(owner, route, saved->depth, child);
        return ROUTE_UNCERTAIN;
    }
    for (unsigned depth = 0; depth < saved->depth; ++depth) {
        if (!ready_prefix_port(host, route[depth])) {
            /* A changed prefix cannot authorize a reset or cleanup below it. */
            host->allocated[child] = true;
            host->control_quarantined = true;
            return ROUTE_UNCERTAIN;
        }
        found.route[depth] = route[depth];
    }
    found.shared_hubs = true;
    host->hubs[leaf.address].child[leaf.port - 1] = child;
    host->allocated[child] = true;
    *disk = found;
    return ROUTE_READY;
}

static bool route_uses_owner_hubs(const Storage *owner, const StorageRoute *route)
{
    if (!route->depth || route->depth > owner->depth)
        return false;
    for (unsigned i = 0; i + 1 < route->depth; ++i)
        if (route->ports[i] != owner->route[i].port)
            return false;
    return true;
}

static bool stale_optional_edge(unsigned status, unsigned change)
{
    const unsigned unavailable = ENABLED | HUB_RESET | HUB_OVERCURRENT | HUB_LOW_SPEED | HUB_HIGH_SPEED;
    return (status & (HUB_POWER | unavailable)) == HUB_POWER &&
           (!(status & CONNECTED) || (change & HUB_CHANGE_CONNECTION));
}

static bool other_storage_uses_edge(const Storage *disk, HubPort edge)
{
    for (unsigned target = 0; target < BARE_OHCI_STORAGE_TARGETS; ++target) {
        const Storage *peer = &storage[target];
        if (peer == disk || peer->host != disk->host || peer->port != disk->port)
            continue;
        for (unsigned i = 0; i < peer->depth; ++i)
            if (peer->route[i].address == edge.address && peer->route[i].port == edge.port)
                return true;
    }
    return false;
}

static bool retire_lost_optional_subtree(Storage *disk, Storage *owner, unsigned depth,
                                         unsigned status, unsigned change)
{
    Controller *host = disk->host;
    const HubPort edge = disk->route[depth];
    InputHub *parent = &host->hubs[edge.address];
    const unsigned child = parent->child[edge.port - 1];
    if (!disk->shared_hubs || disk->pinned || !owner->pinned || !child || child >= USB_ADDRESSES ||
        !host->allocated[child] || other_storage_uses_edge(disk, edge) || !stale_optional_edge(status, change))
        return false;
    const InputHub *old_hub = &host->hubs[child];
    if (!old_hub->optional_storage || !old_hub->ports || old_hub->root != owner->port || old_hub->depth != depth + 1)
        return false;

    /* Check the prefix and pinned disk again before discarding the old
     * address tree. Do not clear the port event or touch a replacement here. */
    if (!bare_ohci_storage_revalidate((unsigned)(owner - storage)) ||
        !prefix_is_live(host, disk->route, depth) || !hub_status(host, edge, &status, &change) ||
        !stale_optional_edge(status, change) || !storage_root_ready(owner) ||
        REG(host, CONTROL_CURRENT) || REG(host, BULK_CURRENT))
        return false;

    stop_storage_periodic(disk);
    parent->child[edge.port - 1] = 0;
    parent->since[edge.port - 1] = 0;
    forget_device(host, child);
    *disk = (Storage){.generation = disk->generation};
    bare_serial("Fenix86: OHCI lost exclusive optional hub subtree retired locally\n");
    return true;
}

static bool release_shared_leaf(Storage *disk, Storage *owner)
{
    Controller *host = disk->host;
    if (disk->pinned || !disk->depth || !owner || disk->route[0].address != owner->port ||
        !bare_ohci_storage_revalidate((unsigned)(owner - storage)))
        return false;
    /* The releasing leaf can use an extra configured hub beyond the HDD.
     * Verify every live edge using the common controller's device registry. */
    for (unsigned i = 0; i + 1 < disk->depth; ++i) {
        const HubPort route = disk->route[i];
        const InputHub *parent = &host->hubs[route.address];
        unsigned status, change;
        if (parent->root != owner->port || parent->depth != i || !route.port || route.port > parent->ports ||
            parent->child[route.port - 1] != disk->route[i + 1].address || !hub_status(host, route, &status, &change))
            return false;
        if (!hub_port_present(status, change) || (status & (HUB_RESET | HUB_LOW_SPEED | HUB_HIGH_SPEED)))
            return retire_lost_optional_subtree(disk, owner, i, status, change);
    }
    const unsigned depth = disk->depth - 1;
    const HubPort path = disk->route[depth];
    InputHub *hub = &host->hubs[path.address];
    if (hub->root != owner->port || hub->depth != depth || !path.port || path.port > hub->ports ||
        hub->child[path.port - 1] != disk->address || host->hubs[disk->address].ports)
        return false;
    unsigned status, change;
    if (!hub_status(host, path, &status, &change) || (status & HUB_RESET) ||
        ((status & ENABLED) && !retire_spare_port(host, path)))
        return false;
    stop_storage_periodic(disk);
    hub->child[path.port - 1] = 0;
    hub->since[path.port - 1] = 0;
    forget_device(host, disk->address);
    *disk = (Storage){.generation = disk->generation};
    bare_serial("Fenix86: OHCI shared hub leaf retired without root reset\n");
    return true;
}

static void storage_generation_advance(Storage *disk)
{
    disk->generation = disk->generation == UINT32_MAX ? 1 : disk->generation + 1;
}

static void start_shared_leaf(Storage *disk)
{
    storage_generation_advance(disk);
    bare_serial("Fenix86: OHCI spare hub leaf ready with polled status\n");
}

bool bare_ohci_storage_start(unsigned target, bool high_mmio, bool floppy)
{
    Storage *disk = &storage[target];
    if (disk->host) {
        if (bare_ohci_storage_ready(target))
            return true;
        if (disk->shared_hubs) {
            Storage *owner = root_owner(disk->host, disk->port);
            StorageRoute route;
            save_route(disk, &route);
            if (!release_shared_leaf(disk, owner))
                return false;
            if (!floppy && !route_uses_owner_hubs(owner, &route)) {
                pending_storage[target] = (PendingStorage){.host = owner->host, .root = owner->port, .route = route};
            } else if (!floppy && scan_shared_root(disk, owner, &route)) {
                start_shared_leaf(disk);
                return true;
            }
        } else {
            if (disk->pinned || shared_root_reserved(disk->host, disk->port))
                return false;
            release_storage(disk);
        }
    }
    PendingStorage *pending = &pending_storage[target];
    if (pending->host && !floppy) {
        Storage *owner = root_owner(pending->host, pending->root);
        if (!owner || reopen_recorded_leaf(disk, owner, &pending->route) != ROUTE_READY)
            return false;
        *pending = (PendingStorage){0};
        start_shared_leaf(disk);
        return true;
    }
    start_controllers(high_mmio);
    for (unsigned i = 0; i < controller_count; ++i) {
        Controller *host = &controllers[i];
        if (!host->reg)
            continue;
        for (unsigned port = 1; port <= host->port_count; ++port) {
            volatile uint32_t *sc = &REG(host, PORT_STATUS + 4 * (port - 1));
            if ((*sc & (CONNECTED | LOW_SPEED)) != CONNECTED ||
                storage_on_root(host, port) || host->hid[0].port == port || host->hid[1].port == port)
                continue;
            unsigned next = host->port_count + 1;
            forget_device(host, port);
            if (reset_port(host, port) && scan_disk(disk, host, port, port, &next, 0, floppy, NULL)) {
                host->allocated[disk->address] = true;
                start_hub_notifications(disk);
                start_cbi_status(disk);
                storage_generation_advance(disk);
                bare_serial(disk->depth ? "Fenix86: OHCI USB disk behind hub ready\n" :
                                          "Fenix86: OHCI USB disk ready\n");
                return true;
            }
            *sc = CONNECTED;
        }
    }
    if (!floppy) {
        for (unsigned i = 0; i < BARE_OHCI_STORAGE_TARGETS; ++i) {
            Storage *owner = &storage[i];
            if (owner == disk || !owner->host || owner->shared_hubs || !scan_shared_root(disk, owner, NULL))
                continue;
            start_shared_leaf(disk);
            return true;
        }
    }
    return false;
}

uint32_t bare_ohci_storage_generation(unsigned target)
{
    return storage[target].generation;
}

static bool same_owned_root(const Storage *a, const Storage *b)
{
    return a->host == b->host && a->port == b->port && a->address != b->address && a->depth && b->depth &&
           a->route[0].address == a->port && b->route[0].address == b->port;
}

void bare_ohci_storage_pin(unsigned target)
{
    Storage *disk = &storage[target];
    disk->pinned = true;
    if (!disk->shared_hubs)
        return;
    Storage *owner = root_owner(disk->host, disk->port);
    if (!owner || owner->pinned || !same_owned_root(disk, owner) ||
        !bare_ohci_storage_revalidate(target) || !bare_ohci_storage_revalidate((unsigned)(owner - storage)))
        return;

    /* A hub's interrupt toggle belongs to the existing ED. Retire that
     * schedule and poll from both leaves until a real controller restart
     * resets the USB configuration and can arm a fresh interrupt ED. */
    stop_storage_periodic(owner);
    memset(owner->notify, 0, sizeof(owner->notify));
    memset(disk->notify, 0, sizeof(disk->notify));
    for (unsigned i = 0; i < disk->depth; ++i)
        disk->hubs[i] = disk->host->hubs[disk->route[i].address];
    owner->shared_hubs = true;
    disk->shared_hubs = false;
    bare_serial("Fenix86: pinned OHCI disk retains shared hub with control polling\n");
}

static bool storage_root_ready(Storage *disk)
{
    Controller *host = disk->host;
    if (!host || disk->failed)
        return false;
    if (host->control_quarantined || !host->reg || (REG(host, STATUS) & UNRECOVERABLE_ERROR) ||
        (REG(host, CONTROL) & FUNCTION_STATE) != OPERATIONAL ||
        (REG(host, PORT_STATUS + 4 * (disk->port - 1)) & (CONNECTED | ENABLED | CONNECTION_CHANGE)) !=
        (CONNECTED | ENABLED)) {
        stop_storage_periodic(disk);
        disk->failed = true;
        bare_serial("Fenix86: OHCI storage root port or controller unavailable\n");
        return false;
    }
    return true;
}

static bool hub_changed(Storage *disk, unsigned index)
{
    Controller *host = disk->host;
    HubNotify *notify = &disk->notify[index];
    if (!notify->endpoint)
        return false;
    const unsigned slot = storage_periodic_slot(disk, index);
    volatile Endpoint *ed = &host->dma->periodic[notify->level][slot];
    if (!(ed->head & ED_HALTED)) {
        const unsigned retired = notify->dummy ^ 1;
        if ((ed->head & ~15u) != ed->tail || !(host->input_done[slot] & (1u << retired)))
            return false;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const volatile Transfer *td = &host->dma->interrupt_td[slot][retired];
        const uint8_t *data = host->dma->input[slot];
        const unsigned count = received(td->cursor, data, notify->packet);
        if (!(td->flags >> TD_CC_SHIFT) && count >= notify->bytes && count <= notify->packet) {
            const unsigned port = disk->route[index].port;
            const bool changed = (data[0] & 1u) || (data[port / 8] & (1u << (port % 8)));
            arm_periodic(host, slot, ed, &notify->dummy);
            return changed;
        }
    }
    ed->flags |= SKIP;
    notify->endpoint = 0;
    bare_serial("Fenix86: OHCI hub notification stopped, using control polling\n");
    return true;
}

typedef enum { PAIR_UNAVAILABLE, PAIR_DRAINED, PAIR_UNSAFE } HubPairResult;

typedef struct {
    unsigned status[2], change[2];
    bool valid[2], ancestor_before_leaf;
} HubPairStatus;

static void hub_pair_slot(HubStatusSlot *slot, HubPort hub, uint32_t next)
{
    const uint8_t setup[8] = {0xa3, 0, 0, 0, (uint8_t)hub.port, 0, 4, 0};
    memcpy(slot->setup, setup, sizeof(setup));
    transfer(&slot->td[0], TD_DATA0, sizeof(slot->setup), slot->setup, &slot->td[1]);
    transfer(&slot->td[1], TD_IN | TD_ROUND | TD_DATA1, sizeof(slot->data), slot->data, &slot->td[2]);
    transfer(&slot->td[2], TD_OUT | TD_DATA1, 0, NULL, &slot->td[3]);
    slot->ed = (Endpoint){hub.address | (hub.packet << 16),
                          address(&slot->td[3]), address(slot->td), next};
}

static bool hub_pair_terminal(const Controller *host, unsigned index)
{
    return (host->dma->hub_status[index].ed.head & ED_HALTED) || host->hub_done[index][2];
}

static bool hub_pair_dma_idle(Controller *host)
{
    REG(host, CONTROL) &= ~(uint32_t)CONTROL_ENABLE;
    if (REG(host, CONTROL) & CONTROL_ENABLE)
        return false;
    const volatile Hcca *hcca = &host->dma->area;
    const uint16_t start = hcca->frame;
    const uint64_t deadline = bare_time_us() + 10000;
    while ((uint16_t)(hcca->frame - start) < 2) {
        acknowledge_done(host);
        if (bare_time_us() >= deadline || (REG(host, STATUS) & UNRECOVERABLE_ERROR))
            return false;
        cpu_pause();
    }
    return !(REG(host, CONTROL) & CONTROL_ENABLE) && !(REG(host, STATUS) & UNRECOVERABLE_ERROR);
}

static HubPairResult hub_status_pair(Controller *host, const HubPort *route, HubPairStatus *result)
{
    if (host->hub_pair_quarantined || REG(host, CONTROL_CURRENT) || !route[0].address ||
        !route[1].address || route[0].address == route[1].address)
        return PAIR_UNAVAILABLE;

    acknowledge_done(host);
    memset(host->hub_done, 0, sizeof(host->hub_done));
    host->hub_epoch = 0;
    host->hub_pair_active = true;
    HubStatusSlot *slot = host->dma->hub_status;
    hub_pair_slot(&slot[1], route[1], 0);
    hub_pair_slot(&slot[0], route[0], address(&slot[1].ed));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(host, CONTROL_HEAD) = address(&slot[0].ed);
    REG(host, CONTROL) |= CONTROL_ENABLE;
    REG(host, COMMAND) = CONTROL_FILLED;

    const uint64_t deadline = bare_time_us() + 100000;
    while (bare_time_us() < deadline) {
        acknowledge_done(host);
        if (hub_pair_terminal(host, 0) && hub_pair_terminal(host, 1))
            break;
        if (REG(host, STATUS) & UNRECOVERABLE_ERROR)
            break;
        cpu_pause();
    }

    bool both_retired = true;
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t head = slot[i].ed.head;
        const bool finished = host->hub_done[i][0] && host->hub_done[i][1] &&
                              host->hub_done[i][2] && (head & ~15u) == slot[i].ed.tail &&
                              !(head & ED_HALTED);
        both_retired &= finished;
        result->valid[i] = finished && !(slot[i].td[0].flags >> TD_CC_SHIFT) &&
                           !(slot[i].td[1].flags >> TD_CC_SHIFT) &&
                           !(slot[i].td[2].flags >> TD_CC_SHIFT) && !slot[i].td[1].cursor;
        if (result->valid[i]) {
            result->status[i] = slot[i].data[0] | (unsigned)slot[i].data[1] << 8;
            result->change[i] = slot[i].data[2] | (unsigned)slot[i].data[3] << 8;
        }
    }

    const bool ordered = !REG(host, CONTROL_CURRENT) && both_retired &&
                         !(REG(host, STATUS) & UNRECOVERABLE_ERROR);
    if (!ordered) {
        /* Never recycle slots that may have outstanding or late writeback. */
        host->hub_pair_quarantined = true;
        slot[0].ed.flags |= SKIP;
        slot[1].ed.flags |= SKIP;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        if (!hub_pair_dma_idle(host)) {
            host->hub_pair_active = false;
            return PAIR_UNSAFE;
        }
    } else if (!has_cbi_storage(host)) {
        REG(host, CONTROL) &= ~(uint32_t)CONTROL_ENABLE;
    }
    REG(host, CONTROL_HEAD) = 0;
    REG(host, CONTROL_CURRENT) = 0;
    result->ancestor_before_leaf = host->hub_done[0][2] < host->hub_done[1][1];
    host->hub_pair_active = false;
    return PAIR_DRAINED;
}

static bool read_hub_refresh_pair(Storage *disk, const HubPairStatus *states)
{
    bool reuse_leaf = states->valid[0] && states->ancestor_before_leaf;
    for (unsigned i = 0; i < 2; ++i) {
        unsigned status, change;
        if (states->valid[i] && (i == 0 || reuse_leaf)) {
            status = states->status[i];
            change = states->change[i];
        } else {
            bool received = hub_status(disk->host, disk->route[i], &status, &change);
            /* A leaf sampled out of order did not get a valid first
             * attempt. Its new serial query retains the original retry. */
            if (!received && i == 1 && !reuse_leaf)
                received = hub_status(disk->host, disk->route[i], &status, &change);
            if (!received) {
                stop_storage_periodic(disk);
                disk->failed = true;
                bare_serial("Fenix86: OHCI hub port status transfer failed\n");
                return false;
            }
        }
        if ((status & (HUB_POWER | CONNECTED | ENABLED | HUB_OVERCURRENT)) !=
            (HUB_POWER | CONNECTED | ENABLED) || (change & HUB_CHANGE_CONNECTION)) {
            stop_storage_periodic(disk);
            disk->failed = true;
            bare_serial("Fenix86: OHCI storage hub path disconnected\n");
            return false;
        }
    }
    return storage_root_ready(disk);
}

static bool storage_ready(unsigned target, bool refresh)
{
    Storage *disk = &storage[target];
    if (!storage_root_ready(disk))
        return false;
    if (!disk->depth)
        return true;
    acknowledge_done(disk->host);
    const uint64_t now = bare_time_us();
    if (refresh && disk->depth == 2 && !disk->bot.status_endpoint && !disk->host->hub_pair_quarantined) {
        /* Process notifications before sampling either hub, as in the
         * serial refresh. Leave any later changes pending for the next poll. */
        for (unsigned i = 0; i < 2; ++i) {
            HubNotify *notify = &disk->notify[i];
            hub_changed(disk, i);
            notify->next_check = now + (notify->endpoint ? 500000 : 50000);
        }
        HubPairStatus status = {0};
        const HubPairResult paired = hub_status_pair(disk->host, disk->route, &status);
        if (paired != PAIR_UNAVAILABLE) {
            if (paired == PAIR_UNSAFE) {
                disk->host->control_quarantined = true;
                stop_storage_periodic(disk);
                disk->failed = true;
                bare_serial("Fenix86: OHCI paired control DMA did not quiesce\n");
                return false;
            }
            const bool valid = read_hub_refresh_pair(disk, &status);
            static bool reported;
            if (valid && status.valid[0] && status.valid[1] && status.ancestor_before_leaf && !reported) {
                bare_serial("Fenix86: OHCI ordered paired hub status retired\n");
                reported = true;
            }
            return valid;
        }
    }
    for (unsigned i = 0; i < disk->depth; ++i) {
        HubNotify *notify = &disk->notify[i];
        const bool changed = hub_changed(disk, i);
        if (!refresh && !changed && now < notify->next_check)
            continue;
        notify->next_check = now + (notify->endpoint ? 500000 : 50000);
        unsigned status, change;
        if (!hub_status(disk->host, disk->route[i], &status, &change) &&
            !hub_status(disk->host, disk->route[i], &status, &change)) {
            stop_storage_periodic(disk);
            disk->failed = true;
            bare_serial("Fenix86: OHCI hub port status transfer failed\n");
            return false;
        }
        if ((status & (HUB_POWER | CONNECTED | ENABLED | HUB_OVERCURRENT)) !=
            (HUB_POWER | CONNECTED | ENABLED) || (change & HUB_CHANGE_CONNECTION)) {
            stop_storage_periodic(disk);
            disk->failed = true;
            bare_serial("Fenix86: OHCI storage hub path disconnected\n");
            return false;
        }
    }
    return true;
}

bool bare_ohci_storage_ready(unsigned target)
{
    return storage_ready(target, false);
}

bool bare_ohci_storage_revalidate(unsigned target)
{
    return storage_ready(target, true);
}

bool bare_ohci_storage_ufi(unsigned target)
{
    return storage[target].bot.ufi;
}

unsigned bare_ohci_storage_max_lun(unsigned target)
{
    return storage[target].max_lun;
}

bool bare_ohci_storage_clear_halt(unsigned target, bool in)
{
    Storage *disk = &storage[target];
    unsigned endpoint = disk->bot.endpoints[in].number | (in ? 0x80 : 0);
    if (!bare_ohci_storage_ready(target) ||
        control(disk->host, disk->address, false, disk->packet, 0x0102, 0, endpoint, NULL, 0) != 0)
        return false;
    disk->toggle[in] = false;
    return true;
}

bool bare_ohci_storage_cbi(unsigned target)
{
    return storage[target].bot.status_endpoint != 0;
}

BareUsbBulkResult bare_ohci_cbi_command(unsigned target, const uint8_t *command)
{
    Storage *disk = &storage[target];
    if (!bare_ohci_storage_cbi(target) || !bare_ohci_storage_ready(target))
        return BARE_USB_BULK_ERROR;
    uint8_t packet[12];
    memcpy(packet, command, sizeof(packet));
    const int result = control(disk->host, disk->address, false, disk->packet, 0x0021, 0,
                               disk->bot.interface, packet, sizeof(packet));
    if (result == PACKET_STALL)
        return BARE_USB_BULK_STALL;
    if (result != (int)sizeof(packet)) {
        bare_serial("Fenix86: OHCI CBI command transfer failed, opcode ");
        bare_serial_hex(packet[0]);
        bare_serial(" result ");
        bare_serial_hex((uint32_t)result);
        bare_serial("\n");
        return BARE_USB_BULK_ERROR;
    }
    return BARE_USB_BULK_OK;
}

bool bare_ohci_cbi_status(unsigned target, uint8_t *status)
{
    Storage *disk = &storage[target];
    if (!bare_ohci_storage_cbi(target) || !bare_ohci_storage_ready(target))
        return false;
    Controller *host = disk->host;
    Schedule *dma = host->dma;
    const unsigned cbi_slot = storage_periodic_slot(disk, HUB_DEPTH);
    volatile Endpoint *ed = &dma->periodic[disk->cbi_level][cbi_slot];
    const unsigned index = disk->cbi_tail;
    arm_periodic(host, cbi_slot, ed, &disk->cbi_tail);
    const uint64_t deadline = bare_time_us() + 250000;
    do {
        acknowledge_done(host);
        if (host->input_done[cbi_slot] & (1u << index)) {
            volatile Transfer *td = &dma->interrupt_td[cbi_slot][index];
            uint8_t *data = dma->input[cbi_slot];
            if (!(td->flags >> TD_CC_SHIFT) && received(td->cursor, data, disk->bot.status_packet) == 2) {
                memcpy(status, data, 2);
                return true;
            }
            bare_serial("Fenix86: OHCI CBI status transfer invalid, TD ");
            bare_serial_hex(td->flags);
            bare_serial(" size ");
            bare_serial_hex(received(td->cursor, data, disk->bot.status_packet));
            bare_serial("\n");
            break;
        }
        cpu_pause();
    } while (storage_root_ready(disk) && bare_time_us() < deadline);
    if (!(host->input_done[cbi_slot] & (1u << index))) {
        bare_serial("Fenix86: OHCI CBI status completion missing, TD ");
        bare_serial_hex(dma->interrupt_td[cbi_slot][index].flags);
        bare_serial(" done mask ");
        bare_serial_hex(host->input_done[cbi_slot]);
        bare_serial("\n");
    }
    ed->flags |= SKIP;
    delay(2000);
    acknowledge_done(host);
    disk->failed = true;
    return false;
}

bool bare_ohci_storage_recover(unsigned target)
{
    Storage *disk = &storage[target];
    if (bare_ohci_storage_cbi(target)) {
        const uint8_t reset[12] = {0x1d, 0x04, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        uint8_t status[2];
        return bare_ohci_cbi_command(target, reset) == BARE_USB_BULK_OK &&
               bare_ohci_cbi_status(target, status) &&
               bare_ohci_storage_clear_halt(target, true) && bare_ohci_storage_clear_halt(target, false);
    }
    return bare_ohci_storage_ready(target) &&
           control(disk->host, disk->address, false, disk->packet, 0xff21, 0, disk->bot.interface, NULL, 0) == 0 &&
           bare_ohci_storage_clear_halt(target, true) && bare_ohci_storage_clear_halt(target, false);
}

static BareUsbBulkResult ohci_bulk_chunk(unsigned target, bool in, void *data, unsigned length, unsigned *actual)
{
    Storage *disk = &storage[target];
    if (!length || length > OHCI_TD_MAX_BYTES || !bare_ohci_storage_ready(target))
        return BARE_USB_BULK_ERROR;
    Controller *host = disk->host;
    Schedule *dma = host->dma;
    const BareUsbBulkEndpoint ep = disk->bot.endpoints[in];
    acknowledge_done(host);
    host->bulk_done = false;
    if (!in)
        memcpy(dma->bulk_data, data, length);
    transfer(dma->bulk_td, in ? TD_IN | TD_ROUND : TD_OUT, length, dma->bulk_data, &dma->bulk_td[1]);
    volatile Endpoint *bulk = &dma->bulk[target];
    *bulk = (Endpoint){disk->address | ((unsigned)ep.number << 7) | ((unsigned)ep.packet << 16),
                           address(&dma->bulk_td[1]), address(dma->bulk_td) | (disk->toggle[in] ? ED_CARRY : 0), 0};
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(host, BULK_HEAD) = address(bulk);
    REG(host, CONTROL) |= BULK_ENABLE;
    REG(host, COMMAND) = BULK_FILLED;
    uint64_t now = bare_time_us();
    const uint64_t limit = now + 250000;
    uint64_t next_root = now + 1000;
    do {
        acknowledge_done(host);
        if (host->bulk_done)
            break;
        now = bare_time_us();
        if (now >= next_root) {
            if (!storage_root_ready(disk))
                break;
            next_root = now + 1000;
        }
        cpu_pause();
    } while (now < limit);
    if (!has_cbi_storage(host) || !host->bulk_done || disk->failed ||
        (dma->bulk_td[0].flags >> TD_CC_SHIFT))
        REG(host, CONTROL) &= ~(uint32_t)BULK_ENABLE;
    if (!host->bulk_done) {
        /* Stop an outstanding fetch before reusing the endpoint and descriptors. */
        delay(2000);
        acknowledge_done(host);
    }
    REG(host, BULK_CURRENT) = 0;
    if (!host->bulk_done || disk->failed) {
        disk->failed = true;
        return BARE_USB_BULK_ERROR;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const unsigned code = dma->bulk_td[0].flags >> TD_CC_SHIFT;
    const unsigned bytes = received(dma->bulk_td[0].cursor, dma->bulk_data, length);
    if ((code && code != TD_STALL) || bytes > length || (!code && bytes != length && (!in || !actual)))
        return BARE_USB_BULK_ERROR;
    disk->toggle[in] = (bulk->head & ED_CARRY) != 0;
    if (actual)
        *actual = bytes;
    if (in && bytes)
        memcpy(data, dma->bulk_data, bytes);
    return code == TD_STALL ? BARE_USB_BULK_STALL : BARE_USB_BULK_OK;
}

BareUsbBulkResult bare_ohci_bulk(unsigned target, bool in, void *data, unsigned length, unsigned *actual)
{
    if (actual)
        *actual = 0;
    if (!length || length > BARE_OHCI_STORAGE_BYTES)
        return BARE_USB_BULK_ERROR;
    if (length <= OHCI_TD_MAX_BYTES)
        return ohci_bulk_chunk(target, in, data, length, actual);
    uint8_t *cursor = (uint8_t *)data;
    unsigned total = 0;
    while (total < length) {
        unsigned chunk = length - total;
        if (chunk > OHCI_TD_MAX_BYTES)
            chunk = OHCI_TD_MAX_BYTES;
        unsigned got = 0;
        BareUsbBulkResult res = ohci_bulk_chunk(target, in, cursor + total, chunk, actual ? &got : NULL);
        if (res != BARE_USB_BULK_OK) {
            if (actual)
                *actual = total + got;
            return res;
        }
        total += actual ? got : chunk;
        if (actual && got < chunk)
            break;
    }
    if (actual)
        *actual = total;
    return BARE_USB_BULK_OK;
}

/* OHCI 1.0a pipelined BOT READ(10): link CBW OUT ED -> DATA IN ED (up to 8 KiB
 * per OHCI TD) in one 1 ms frame, then fetch any remaining 8 KiB chunk and CSW
 * via bare_ohci_bulk(). DATA IN omits TD_ROUND so short reads raise DataUnderrun. */
BareUsbBulkResult bare_ohci_read(unsigned target, const uint8_t cbw[31], void *data, unsigned length,
                                 unsigned *actual, uint8_t csw[13], BareUsbBulkResult *csw_result)
{
    if (actual)
        *actual = 0;
    if (csw_result)
        *csw_result = BARE_USB_BULK_ERROR;
    Storage *disk = &storage[target];
    if (!cbw || !data || !actual || !csw || !csw_result || !length ||
        length > BARE_OHCI_STORAGE_BYTES || !bare_ohci_storage_ready(target))
        return BARE_USB_BULK_ERROR;

    const unsigned first = length > OHCI_TD_MAX_BYTES ? OHCI_TD_MAX_BYTES : length;
    Controller *host = disk->host;
    Schedule *dma = host->dma;
    const BareUsbBulkEndpoint ep_out = disk->bot.endpoints[0];
    const BareUsbBulkEndpoint ep_in  = disk->bot.endpoints[1];
    acknowledge_done(host);
    host->bulk_chain_done = 0;

    memcpy(dma->bulk_cbw, cbw, 31);
    transfer(&dma->bulk_cbw_td[0], TD_OUT, 31, dma->bulk_cbw, &dma->bulk_cbw_td[1]);
    transfer(&dma->bulk_in_td[0], TD_IN, first, dma->bulk_data, &dma->bulk_in_td[1]);

    dma->bulk_in_ed = (Endpoint){
        disk->address | ((unsigned)ep_in.number << 7) | ((unsigned)ep_in.packet << 16),
        address(&dma->bulk_in_td[1]),
        address(&dma->bulk_in_td[0]) | (disk->toggle[1] ? ED_CARRY : 0),
        0
    };
    dma->bulk_cbw_ed = (Endpoint){
        disk->address | ((unsigned)ep_out.number << 7) | ((unsigned)ep_out.packet << 16),
        address(&dma->bulk_cbw_td[1]),
        address(&dma->bulk_cbw_td[0]) | (disk->toggle[0] ? ED_CARRY : 0),
        address(&dma->bulk_in_ed)
    };
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(host, BULK_HEAD) = address(&dma->bulk_cbw_ed);
    REG(host, CONTROL) |= BULK_ENABLE;
    REG(host, COMMAND) = BULK_FILLED;

    uint64_t now = bare_time_us();
    const uint64_t limit = now + 250000;
    uint64_t next_root = now + 1000;
    do {
        acknowledge_done(host);
        if (host->bulk_chain_done == 3u)
            break;
        if ((host->bulk_chain_done & 1u) && (dma->bulk_cbw_td[0].flags >> TD_CC_SHIFT))
            break;
        if ((host->bulk_chain_done & 2u) && (dma->bulk_in_td[0].flags >> TD_CC_SHIFT))
            break;
        now = bare_time_us();
        if (now >= next_root) {
            if (!storage_root_ready(disk))
                break;
            next_root = now + 1000;
        }
        cpu_pause();
    } while (now < limit);

    const bool full_clean = (host->bulk_chain_done == 3u) && !disk->failed &&
                            !(dma->bulk_cbw_td[0].flags >> TD_CC_SHIFT) &&
                            !(dma->bulk_in_td[0].flags >> TD_CC_SHIFT);
    if (!has_cbi_storage(host) || !full_clean)
        REG(host, CONTROL) &= ~(uint32_t)BULK_ENABLE;
    if (host->bulk_chain_done != 3u) {
        /* Quiesce any remaining ED/TD before reusing DMA structures. */
        dma->bulk_cbw_ed.flags |= SKIP;
        dma->bulk_in_ed.flags |= SKIP;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        delay(2000);
        acknowledge_done(host);
    }
    REG(host, BULK_HEAD) = 0;
    REG(host, BULK_CURRENT) = 0;
    if (disk->failed || !(host->bulk_chain_done & 1u)) {
        disk->failed = true;
        return BARE_USB_BULK_ERROR;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if ((dma->bulk_cbw_td[0].flags >> TD_CC_SHIFT) != 0)
        return BARE_USB_BULK_ERROR;
    disk->toggle[0] = (dma->bulk_cbw_ed.head & ED_CARRY) != 0;

    if (!(host->bulk_chain_done & 2u)) {
        disk->failed = true;
        return BARE_USB_BULK_ERROR;
    }
    disk->toggle[1] = (dma->bulk_in_ed.head & ED_CARRY) != 0;
    const unsigned data_code = dma->bulk_in_td[0].flags >> TD_CC_SHIFT;
    const unsigned data_bytes = received(dma->bulk_in_td[0].cursor, dma->bulk_data, first);
    if (data_code == TD_STALL)
        return BARE_USB_BULK_STALL;
    if ((data_code && data_code != TD_DATA_UNDERRUN) || data_bytes > first)
        return BARE_USB_BULK_ERROR;
    if (data_bytes)
        memcpy(data, dma->bulk_data, data_bytes);
    *actual = data_bytes;
    if (data_code == TD_DATA_UNDERRUN || data_bytes != first)
        return BARE_USB_BULK_OK;

    if (length > first) {
        unsigned done = first;
        while (done < length) {
            unsigned chunk = length - done;
            if (chunk > OHCI_TD_MAX_BYTES)
                chunk = OHCI_TD_MAX_BYTES;
            unsigned tail_bytes = 0;
            const BareUsbBulkResult tail_res =
                ohci_bulk_chunk(target, true, (uint8_t *)data + done, chunk, &tail_bytes);
            done += tail_bytes;
            *actual = done;
            if (tail_res != BARE_USB_BULK_OK)
                return tail_res;
            if (tail_bytes != chunk)
                return BARE_USB_BULK_OK;
        }
    }

    *csw_result = ohci_bulk_chunk(target, true, csw, 13, NULL);
    return BARE_USB_BULK_OK;
}

static bool hub_port_present(unsigned status, unsigned change)
{
    const unsigned live = HUB_POWER | CONNECTED | ENABLED;
    return (status & (live | HUB_OVERCURRENT)) == live && !(change & HUB_CHANGE_CONNECTION);
}

static bool hid_present(Controller *host, const Hid *hid)
{
    const unsigned live = CONNECTED | ENABLED;
    if ((REG(host, PORT_STATUS + 4 * (hid->port - 1)) & (live | CONNECTION_CHANGE)) != live)
        return false;
    if (!hid->parent)
        return true;
    const InputHub *hub = &host->hubs[hid->parent];
    unsigned status, change;
    return hub->ports &&
           hub_status(host, (HubPort){hid->parent, hub->packet, hid->parent_port}, &status, &change) &&
           hub_port_present(status, change);
}

static void forget_device(Controller *host, unsigned device)
{
    if (!device || device >= USB_ADDRESSES)
        return;
    for (unsigned kind = 0; kind < HID_COUNT; ++kind)
        if (host->hid[kind].device == device)
            detach(host, kind);
    InputHub *hub = &host->hubs[device];
    for (unsigned port = 0; port < hub->ports; ++port)
        forget_device(host, hub->child[port]);
    *hub = (InputHub){0};
    host->allocated[device] = false;
}

static bool configure_input(Controller *host, unsigned root, unsigned device, bool low,
                            unsigned parent, unsigned parent_port, unsigned depth)
{
    unsigned packet, device_class;
    uint8_t desc[256];
    const unsigned total = read_configuration(host, device, low, desc, sizeof(desc), &packet, &device_class);
    if (!total)
        return false;
    if (!low && device_class == 9 && depth < HUB_DEPTH)
        return configure_hub(host, root, device, packet, desc[5], depth, &host->hubs[device]);
    return configure_hid(host, root, device, low, packet, parent, parent_port, desc, total);
}

static Storage *storage_owns_port(const Controller *host, HubPort path)
{
    for (unsigned target = 0; target < BARE_OHCI_STORAGE_TARGETS; ++target) {
        Storage *disk = &storage[target];
        if (disk->host != host)
            continue;
        for (unsigned i = 0; i < disk->depth; ++i)
            if (disk->route[i].address == path.address && disk->route[i].port == path.port)
                return disk;
    }
    return NULL;
}

static void detach_branch_input(Controller *host, unsigned device)
{
    if (!device || device >= USB_ADDRESSES)
        return;
    for (unsigned kind = 0; kind < HID_COUNT; ++kind)
        if (host->hid[kind].device == device)
            detach(host, kind);
    const InputHub *hub = &host->hubs[device];
    for (unsigned port = 0; port < hub->ports; ++port)
        detach_branch_input(host, hub->child[port]);
}

static void storage_detached(Storage *disk, unsigned device)
{
    stop_storage_periodic(disk);
    disk->failed = true;
    detach_branch_input(disk->host, device);
}

static void poll_hub_port(Controller *host, unsigned device, uint32_t now)
{
    InputHub *hub = &host->hubs[device];
    const unsigned port = hub->cursor;
    hub->cursor = (port + 1) % hub->ports;
    if (!(hub->powered & (1u << (port + 1))))
        return;
    const HubPort path = {device, hub->packet, port + 1};
    uint8_t *child = &hub->child[port];
    Storage *owned = storage_owns_port(host, path);
    if (owned && (!*child || *child == owned->address))
        return;
    unsigned status, change;
    if (!hub_status(host, path, &status, &change))
        return;
    if (owned) {
        /* Do not acknowledge a connection change or reset a live disk route. */
        if (!hub_port_present(status, change))
            storage_detached(owned, *child);
        return;
    }
    if ((change & HUB_CHANGE_CONNECTION) || !(status & CONNECTED)) {
        if (change & HUB_CHANGE_CONNECTION) {
            if ((status & ENABLED) && !hub_feature(host, path, false, HUB_FEATURE_ENABLE))
                return;
            if (!hub_feature(host, path, false, HUB_FEATURE_C_CONNECTION))
                return;
        }
        forget_device(host, *child);
        *child = 0;
        hub->since[port] = 0;
    }
    if (*child && *child != PORT_IGNORED && !(status & ENABLED)) {
        forget_device(host, *child);
        *child = 0;
        hub->since[port] = 0;
    }
    if (!(status & CONNECTED) || *child)
        return;
    if (!hub->since[port])
        hub->since[port] = now;
    if (now - hub->since[port] < 100000)
        return;

    unsigned address = host->port_count + 1;
    while (address < USB_ADDRESSES && host->allocated[address])
        ++address;
    if (address == USB_ADDRESSES)
        return;
    bool low;
    *child = PORT_IGNORED;
    if (reset_hub_port(host, path, &low) &&
        configure_input(host, hub->root, address, low, device, port + 1, hub->depth + 1)) {
        *child = address;
        host->allocated[address] = true;
    } else {
        /* Keep the address reserved if the hub cannot disable this port. */
        if (!hub_feature(host, path, false, HUB_FEATURE_ENABLE)) {
            *child = address;
            host->allocated[address] = true;
        }
    }
}

static void poll_input_hubs(Controller *host, uint32_t now)
{
    /* Service one downstream port per scan to bound work in the guest loop. */
    for (unsigned i = 0; i < USB_ADDRESSES - 1; ++i) {
        host->hub_cursor = host->hub_cursor % (USB_ADDRESSES - 1) + 1;
        if (host->hubs[host->hub_cursor].ports) {
            poll_hub_port(host, host->hub_cursor, now);
            return;
        }
    }
}

static void poll_controller(Controller *host)
{
    if (!host->reg)
        return;
    if ((REG(host, STATUS) & UNRECOVERABLE_ERROR) ||
        (REG(host, CONTROL) & FUNCTION_STATE) != OPERATIONAL) {
        REG(host, CONTROL) = 0;
        for (unsigned kind = 0; kind < HID_COUNT; ++kind)
            detach(host, kind);
        host->reg = NULL;
        return;
    }
    acknowledge_done(host);
    uint64_t now = bare_time_us();
    if (now >= host->next_scan) {
        host->next_scan = now + 10000;
        for (unsigned port = 1; port <= host->port_count; ++port) {
            Port *state = &host->ports[port - 1];
            volatile uint32_t *sc = &REG(host, PORT_STATUS + 4 * (port - 1));
            uint32_t status = *sc;
            Storage *disk = storage_on_root(host, port);
            if (disk) {
                if ((status & (CONNECTED | ENABLED | CONNECTION_CHANGE)) != (CONNECTED | ENABLED))
                    storage_detached(disk, port);
                continue;
            }
            if (status & PORT_CHANGES)
                *sc = status & PORT_CHANGES;
            if ((status & (CONNECTED | ENABLED | CONNECTION_CHANGE)) != (CONNECTED | ENABLED))
                forget_device(host, port);
            if (status & CONNECTION_CHANGE || !(status & CONNECTED))
                *state = (Port){0};
            if (!(status & CONNECTED))
                continue;
            if (!state->since)
                state->since = now;
            if (!state->visited && now - state->since >= 100000) {
                state->visited = true;
                if (!reset_port(host, port) ||
                    !configure_input(host, port, port, (*sc & LOW_SPEED) != 0, 0, 0, 0))
                    *sc = CONNECTED; /* Clear port enable. */
            }
        }
        poll_input_hubs(host, (uint32_t)now);
    }
    for (unsigned kind = 0; kind < HID_COUNT; ++kind) {
        Hid *hid = &host->hid[kind];
        if (!hid->port || hid->ready)
            continue;
        volatile Endpoint *ed = input_ed(host, kind);
        /* Both retired TD status and ED halt state are controller-owned. */
        if (!(host->input_done[kind] & (1u << (hid->dummy ^ 1))))
            continue;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        volatile Transfer *td = &host->dma->interrupt_td[kind][hid->dummy ^ 1];
        const unsigned completion = td->flags >> TD_CC_SHIFT;
        if (ed->head & ED_HALTED) {
            if (completion != TD_STALL || hid->recovered_stall || !recover_hid_stall(host, kind, ed))
                detach(host, kind);
            continue;
        }
        if ((ed->head & ~15u) != ed->tail)
            continue;
        unsigned packet = ed->flags >> 16;
        unsigned count = received(td->cursor, host->dma->input[kind], packet);
        if (!completion && count >= hid->length && count <= packet) {
            hid->recovered_stall = false;
            hid->ready = true;
        } else {
            arm(host, kind);
        }
    }
}

void bare_ohci_poll(void)
{
    if (!wanted[0] && !wanted[1])
        return;
    for (unsigned i = 0; i < controller_count; ++i)
        poll_controller(&controllers[i]);
}

static bool report(unsigned kind, uint8_t *dst, BareUsbMouse *mouse)
{
    if (release[kind]) {
        release[kind] = false;
        if (mouse)
            *mouse = (BareUsbMouse){0};
        else
            memset(dst, 0, BARE_USB_KEYBOARD_BYTES);
        return true;
    }
    for (unsigned i = 0; i < controller_count; ++i) {
        Controller *host = &controllers[i];
        Hid *hid = &host->hid[kind];
        if (hid->ready) {
            bool valid = true;
            if (mouse)
                valid = bare_usb_decode_mouse(&hid->mouse, host->dma->input[kind], hid->length, mouse);
            else
                memcpy(dst, host->dma->input[kind], BARE_USB_KEYBOARD_BYTES);
            hid->ready = false;
            arm(host, kind);
            return valid;
        }
    }
    return false;
}

bool bare_ohci_keyboard(uint8_t dst[BARE_USB_KEYBOARD_BYTES])
{
    return report(KEYBOARD - 1, dst, NULL);
}

bool bare_ohci_mouse(BareUsbMouse *mouse)
{
    return report(MOUSE - 1, NULL, mouse);
}



typedef struct {
    uint32_t identity, bar_low, bar_high;
    uint16_t command;
    bool touched;
} OhciSuspend;

static OhciSuspend suspended[CONTROLLERS];
typedef struct {
    Controller *host;
    unsigned root;
    StorageRoute route;
    bool shared, pinned;
} SavedStorage;

static SavedStorage storage_path[BARE_OHCI_STORAGE_TARGETS];

bool bare_s3_ohci_owns(BarePci device)
{
    for (unsigned i = 0; i < controller_count; ++i) {
        if (controllers[i].reg && controllers[i].device.address == device.address)
            return true;
    }
    return false;
}

bool bare_s3_ohci_identity(unsigned target, uint8_t descriptor[18], uint8_t serial[126],
                          unsigned *length, uint32_t *route)
{
    if (target >= BARE_OHCI_STORAGE_TARGETS || !bare_ohci_storage_revalidate(target))
        return false;
    const Storage *disk = &storage[target];
    Controller *host = disk->host;
    const unsigned address = disk->address, packet = disk->packet;
    if (control(host, address, false, packet, 0x0680, 0x0100, 0, descriptor, 18) != 18 ||
        descriptor[0] != 18 || descriptor[1] != 1 || !descriptor[16])
        return false;
    uint8_t languages[4], string[128];
    if (control(host, address, false, packet, 0x0680, 0x0300, 0, languages, 4) != 4 ||
        languages[0] < 4 || languages[1] != 3)
        return false;
    const unsigned language = languages[2] | ((unsigned)languages[3] << 8);
    const unsigned value = 0x0300 | descriptor[16];
    if (!language || control(host, address, false, packet, 0x0680, value, language, string, 2) != 2)
        return false;
    const unsigned bytes = string[0];
    if (bytes < 4 || bytes > sizeof(string) || (bytes & 1) ||
        control(host, address, false, packet, 0x0680, value, language, string, bytes) != (int)bytes ||
        string[0] != bytes || string[1] != 3)
        return false;

    *length = bytes - 2;
    memcpy(serial, string + 2, *length);
    *route = ((unsigned)(host - controllers) << 24) | (disk->port << 20);
    for (unsigned i = 0; i < disk->depth; ++i)
        *route |= disk->route[i].port << (4 * i);
    return true;
}

static bool suspend_halt(Controller *host, const OhciSuspend *saved)
{
    if (bare_pci_read(host->device, 0) != saved->identity ||
        bare_ohci_base(host->device, true) != (uintptr_t)host->reg)
        return false;
    REG(host, INT_DISABLE) = UINT32_MAX;
    REG(host, CONTROL) = 0;
    return wait_bits(&REG(host, CONTROL), FUNCTION_STATE | PERIODIC_ENABLE | CONTROL_ENABLE | BULK_ENABLE,
                     0, 50000);
}

static bool suspend_dma_off(const Controller *host, const OhciSuspend *saved)
{
    if (bare_pci_read(host->device, 0) != saved->identity)
        return false;
    bare_pci_set_command(host->device, (uint16_t)bare_pci_read(host->device, 4) & ~4u);
    return !(bare_pci_read(host->device, 4) & 4);
}

void bare_s3_ohci_abort(void)
{
    bool clean = true, touched = false;
    for (unsigned i = 0; i < controller_count; ++i) {
        if (!suspended[i].touched)
            continue;
        touched = true;
        clean &= suspend_dma_off(&controllers[i], &suspended[i]);
        clean &= suspend_halt(&controllers[i], &suspended[i]);
    }
    if (touched)
        bare_serial(clean ? "Fenix86: S3 ohci dma cleaned\n" :
                            "Fenix86: S3 ohci dma cleanup unconfirmed\n");
}

bool bare_s3_ohci_suspend(void)
{
    memset(suspended, 0, sizeof(suspended));
    for (unsigned i = 0; i < BARE_OHCI_STORAGE_TARGETS; ++i) {
        Storage *disk = &storage[i];
        if (disk->host && (disk->bot.status_endpoint || !bare_ohci_storage_revalidate(i)))
            return false;
        storage_path[i] = (SavedStorage){.host = disk->host, .root = disk->port,
                                         .shared = disk->shared_hubs, .pinned = disk->pinned};
        save_route(disk, &storage_path[i].route);
    }
    for (unsigned i = 0; i < controller_count; ++i) {
        Controller *host = &controllers[i];
        if (!host->reg)
            continue;
        const BarePci device = host->device;
        if ((REG(host, CONTROL) & FUNCTION_STATE) != OPERATIONAL ||
            (REG(host, STATUS) & UNRECOVERABLE_ERROR) ||
            bare_ohci_base(device, true) != (uintptr_t)host->reg)
            return false;
        suspended[i] = (OhciSuspend){.identity = bare_pci_read(device, 0),
            .bar_low = bare_pci_read(device, 0x10), .bar_high = bare_pci_read(device, 0x14),
            .command = (uint16_t)bare_pci_read(device, 4)};
    }
    for (unsigned i = 0; i < controller_count; ++i) {
        Controller *host = &controllers[i];
        if (!host->reg)
            continue;
        OhciSuspend *saved = &suspended[i];
        saved->touched = true;
        const bool halted = suspend_halt(host, saved);
        const bool disabled = suspend_dma_off(host, saved);
        if (!halted || !disabled) {
            bare_s3_ohci_abort();
            bare_halt();
        }
        bare_serial("Fenix86: S3 ohci dma stopped\n");
    }
    return true;
}

static bool restore_host(Controller *host, const OhciSuspend *saved)
{
    const BarePci device = host->device;
    if (bare_pci_read(device, 0) != saved->identity)
        return false;
    bare_pci_set_command(device, 0);
    bare_pci_write(device, 0x10, saved->bar_low);
    if ((saved->bar_low & 7) == 4)
        bare_pci_write(device, 0x14, saved->bar_high);
    bare_pci_set_command(device, saved->command & ~4u);
    if (!suspend_dma_off(host, saved) || !suspend_halt(host, saved))
        return false;
    for (unsigned i = 0; i < HID_COUNT; ++i)
        release[i] |= host->hid[i].port != 0;
    Schedule *schedule = host->dma;
    volatile uint32_t *registers = host->reg;
    memset(schedule, 0, sizeof(*schedule));
    *host = (Controller){.dma = schedule, .reg = registers, .device = device};
    return start(host, device);
}

static bool absent_shared_leaf(Storage *owner, const StorageRoute *route)
{
    if (!route->depth || route->depth > owner->depth ||
        !bare_ohci_storage_revalidate((unsigned)(owner - storage)))
        return false;
    const unsigned depth = route->depth - 1;
    for (unsigned i = 0; i < depth; ++i)
        if (route->ports[i] != owner->route[i].port)
            return false;
    const HubPort active = owner->route[depth];
    Controller *host = owner->host;
    const InputHub *hub = &host->hubs[active.address];
    const unsigned port = route->ports[depth];
    const HubPort leaf = {active.address, active.packet, port};
    if (!port || port > hub->ports || !(hub->powered & (1u << port)) ||
        hub->child[port - 1] || storage_owns_port(host, leaf))
        return false;
    unsigned status, change;
    const unsigned absent = HUB_POWER | CONNECTED | ENABLED | HUB_RESET | HUB_OVERCURRENT;
    if (!hub_status(host, leaf, &status, &change) || (status & absent) != HUB_POWER)
        return false;
    return bare_ohci_storage_revalidate((unsigned)(owner - storage));
}

bool bare_s3_ohci_resume(void)
{
    for (unsigned i = 0; i < controller_count; ++i) {
        if (suspended[i].touched && !restore_host(&controllers[i], &suspended[i]))
            return false;
    }
    for (unsigned i = 0; i < BARE_OHCI_STORAGE_TARGETS; ++i) {
        if (storage_path[i].host)
            storage[i] = (Storage){.generation = storage[i].generation};
    }
    /* The owner restores each physical root and its notification schedule
     * once, before any peer is assigned its distinct leaf address. */
    for (unsigned i = 0; i < BARE_OHCI_STORAGE_TARGETS; ++i) {
        const SavedStorage *saved = &storage_path[i];
        Controller *host = saved->host;
        if (!host || saved->shared)
            continue;
        const unsigned port = saved->root;
        if (!port || port > host->port_count || storage_on_root(host, port))
            return false;
        Storage *disk = &storage[i];
        unsigned next = host->port_count + 1;
        if (!reset_port(host, port) || !scan_disk(disk, host, port, port, &next, 0, false, &saved->route))
            return false;
        host->allocated[disk->address] = true;
        start_hub_notifications(disk);
        storage_generation_advance(disk);
    }
    for (unsigned i = 0; i < BARE_OHCI_STORAGE_TARGETS; ++i) {
        const SavedStorage *saved = &storage_path[i];
        if (!saved->host || !saved->shared)
            continue;
        Storage *owner = root_owner(saved->host, saved->root);
        if (!owner)
            return false;
        if (!route_uses_owner_hubs(owner, &saved->route)) {
            const RecordedRoute result = reopen_recorded_leaf(&storage[i], owner, &saved->route);
            if (result == ROUTE_ABSENT && !saved->pinned) {
                pending_storage[i] = (PendingStorage){.host = owner->host, .root = owner->port, .route = saved->route};
                bare_serial("Fenix86: S3 optional OHCI shared hub leaf absent\n");
                continue;
            }
            if (result != ROUTE_READY)
                return false;
            pending_storage[i] = (PendingStorage){0};
            start_shared_leaf(&storage[i]);
            continue;
        }
        if (!saved->pinned && absent_shared_leaf(owner, &saved->route)) {
            bare_serial("Fenix86: S3 optional OHCI shared hub leaf absent\n");
            continue;
        }
        if (!scan_shared_root(&storage[i], owner, &saved->route))
            return false;
        start_shared_leaf(&storage[i]);
    }
    for (unsigned i = 0; i < controller_count; ++i) {
        if (suspended[i].touched)
            bare_serial("Fenix86: S3 ohci dma restored\n");
    }
    return true;
}
