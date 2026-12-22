/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "uhci.h"
#include "laptop/suspend.h"
#include "pci_host.h"
#include "x86.h"
#include <string.h>

enum {
    COMMAND = 0, STATUS = 2, INTERRUPT = 4, FRAME_NUMBER = 6, FRAME_BASE = 8,
    PORTSC = 0x10, PCI_IO_BAR = 0x20, PCI_LEGACY = 0xc0,
    RUN = 1, RESET = 2, CONFIGURED = 0x40, MAX_PACKET = 0x80,
    HALTED = 0x20, HOST_ERRORS = 0x18,
    CONNECTED = 1, CONNECTION_CHANGE = 2, ENABLED = 4, ENABLE_CHANGE = 8,
    PORT_PRESENT = 0x80, LOW_SPEED = 0x100, PORT_RESET = 0x200,
    PORT_CHANGES = CONNECTION_CHANGE | ENABLE_CHANGE,
    IN = 0x69, OUT = 0xe1, SETUP = 0x2d,
    TERMINATE = 1, QH_LINK = 2, TD_DEPTH = 4,
    TD_STALL = 1 << 22, TD_SHORT = 1 << 29,
    PACKET_ERROR = -1, PACKET_STALL = -2,
    HUB_DEPTH = 5, HUB_PORTS = 15, USB_ADDRESSES = 128,
    HUB_CONNECTED = 1, HUB_ENABLED = 2, HUB_RESET = 0x10,
    HUB_POWER = 0x100, HUB_LOW_SPEED = 0x200, HUB_HIGH_SPEED = 0x400,
    HUB_CHANGED = 1, HUB_OVERCURRENT = 8,
    HUB_FEATURE_ENABLE = 1, HUB_FEATURE_RESET = 4, HUB_FEATURE_POWER = 8,
    HUB_FEATURE_C_CONNECTION = 16, HUB_FEATURE_C_RESET = 20,
    NAK = 1 << 19, TD_ERRORS = 0x76 << 16, ACTIVE = 1 << 23, TD_LOW_SPEED = 1 << 26,
    CONTROLLERS = 8, PORTS = 2, LEVELS = 8, FRAMES = 1024,
    KEYBOARD = 1, MOUSE = 2, INPUTS = 2, CBI_SLOT = INPUTS,
};

typedef struct { uint32_t next, element, reserved[2]; } Queue;
typedef struct { uint32_t next, status, token, buffer; } Transfer;

typedef struct {
    _Alignas(4096) uint32_t frame[FRAMES];
    _Alignas(16) volatile Queue periodic[LEVELS][INPUTS + 1];
    _Alignas(16) volatile Queue control;
    _Alignas(16) volatile Transfer control_td, input_td[INPUTS], hub_status_td[3], cbi_td;
    _Alignas(16) uint8_t setup[8], control_data[64], input[INPUTS][64], cbi_status[2];
} Dma;

typedef struct {
    uint32_t since;
    uint8_t child, waiting, retries;
    bool visited, probe_failed;
} Port;

typedef struct {
    unsigned root, packet, ports, depth, cursor;
    uint16_t powered;
    Port port[HUB_PORTS];
} InputHub;

typedef struct {
    BareUsbBootHid hid;
    BareUsbMouseLayout mouse;
    unsigned device, level, toggle, length;
    bool low_speed, ready;
    uint8_t report[BARE_USB_KEYBOARD_BYTES];
} Input;

typedef struct {
    unsigned address, packet, port;
} HubPort;

typedef struct {
    _Alignas(64) uint8_t cbw[31];
    _Alignas(16) uint8_t csw[13];
    _Alignas(16) volatile Transfer csw_td[2];
    _Alignas(16) volatile Queue csw_queue, queue[2];
    _Alignas(4096) uint8_t data[BARE_UHCI_STORAGE_BYTES];
    _Alignas(16) volatile Transfer td[2][BARE_UHCI_STORAGE_BYTES / 8];
} BulkDma;

typedef struct {
    Dma *dma;
    BulkDma *bulk;
    Port ports[PORTS];
    Input input[INPUTS];
    InputHub hubs[USB_ADDRESSES];
    bool allocated[USB_ADDRESSES];
    HubPort blocked;
    uint64_t next_scan;
    unsigned hub_cursor;
    BarePci device;
    uint16_t io;
} Controller;

static Dma schedules[CONTROLLERS];
static BulkDma bulk_schedules[CONTROLLERS];
static Controller controllers[CONTROLLERS];
static unsigned controller_count;
static bool wanted[3], release[3];

typedef struct {
    Controller *host;
    unsigned root, address, packet, max_lun;
    unsigned toggle[2], depth, hub_status_fallback;
    unsigned cbi_level, cbi_toggle;
    BareUsbBot bot;
    HubPort route[HUB_DEPTH];
    InputHub hubs[HUB_DEPTH];
    uint64_t next_check;
    uint32_t generation;
    bool failed, pinned;
} Storage;

static Storage storage[BARE_UHCI_STORAGE_TARGETS];

static Storage *storage_on_root(const Controller *host, unsigned root)
{
    for (unsigned i = 0; i < BARE_UHCI_STORAGE_TARGETS; ++i)
        if (storage[i].host == host && storage[i].root == root)
            return &storage[i];
    return NULL;
}

static void forget_device(Controller *host, unsigned device);

static uint32_t address(const volatile void *ptr)
{
    return (uint32_t)(uintptr_t)ptr;
}

static uint16_t port_reg(Controller *host, unsigned port)
{
    return host->io + PORTSC + 2 * port;
}

static uint64_t delay_until(uint64_t deadline)
{
    uint64_t now;
    while ((now = bare_time_us()) < deadline)
        cpu_pause();
    return now;
}

static bool wait_register(Controller *host, unsigned reg, unsigned mask, unsigned value)
{
    uint64_t end = bare_time_us() + 100000;
    do {
        if ((in16(host->io + reg) & mask) == value)
            return true;
        cpu_pause();
    } while (bare_time_us() < end);
    return false;
}

static volatile Queue *input_queue(Controller *host, unsigned slot)
{
    return &host->dma->periodic[host->input[slot].level][slot];
}

static void submit(volatile Queue *queue, volatile Transfer *td, unsigned pid, unsigned device,
                   unsigned endpoint, unsigned toggle, bool low_speed, unsigned length, void *buffer)
{
    *td = (Transfer){
        .next = TERMINATE,
        .status = 0x7ff | ACTIVE | (3u << 27) | (low_speed ? TD_LOW_SPEED : 0),
        .token = pid | (device << 8) | (endpoint << 15) | (toggle << 19) |
                 (((length - 1) & 0x7ff) << 21),
        .buffer = length ? address(buffer) : 0,
    };
    __atomic_thread_fence(__ATOMIC_RELEASE);
    queue->element = address(td);
}

static int wait_packet(Controller *host, unsigned port, volatile Queue *queue, volatile Transfer *td,
                       unsigned timeout_us)
{
    uint64_t end = bare_time_us() + timeout_us;
    uint32_t status;
    do {
        status = td->status;
        if ((!(status & ACTIVE) &&
             ((status & (TD_ERRORS | NAK)) || (queue->element & TERMINATE))) ||
            !(in16(port_reg(host, port)) & CONNECTED))
            break;
        cpu_pause();
    } while (bare_time_us() < end);
    /* Read the controller before sampling DMA completion and queue ownership. */
    const uint16_t controller_status = in16(host->io + STATUS);
    bool retired = (queue->element & TERMINATE) != 0;
    queue->element = TERMINATE;
    /* Allow a controller that already fetched the old pointer to finish this frame. */
    if (!retired)
        delay_until(bare_time_us() + 2000);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    status = td->status;
    if (controller_status & (HALTED | HOST_ERRORS))
        return PACKET_ERROR;
    if (!(status & ACTIVE) && (status & TD_ERRORS) == TD_STALL)
        return PACKET_STALL;
    if (!retired || (status & (ACTIVE | TD_ERRORS | NAK)))
        return PACKET_ERROR;
    return (status + 1) & 0x7ff;
}

static int packet(Controller *host, unsigned port, unsigned device, bool low_speed,
                  unsigned pid, unsigned toggle, unsigned length, void *buf)
{
    volatile Queue *queue = &host->dma->control;
    volatile Transfer *td = &host->dma->control_td;
    submit(queue, td, pid, device, 0, toggle, low_speed, length, buf);
    return wait_packet(host, port, queue, td, 100000);
}

static int control_speed(Controller *host, unsigned port, unsigned device, bool low_speed,
                         unsigned limit, unsigned request, unsigned value, unsigned index,
                         uint8_t *data, unsigned length)
{
    host->dma->setup[0] = request;
    host->dma->setup[1] = request >> 8;
    host->dma->setup[2] = value;
    host->dma->setup[3] = value >> 8;
    host->dma->setup[4] = index;
    host->dma->setup[5] = index >> 8;
    host->dma->setup[6] = length;
    host->dma->setup[7] = length >> 8;
    int result = packet(host, port, device, low_speed, SETUP, 0, 8, host->dma->setup);
    if (result != 8)
        return result < 0 ? result : PACKET_ERROR;
    const bool in = (request & 0x80) != 0;
    unsigned done = 0, toggle = 1;
    while (done < length) {
        unsigned bytes = length - done < limit ? length - done : limit;
        if (!in)
            memcpy(host->dma->control_data, data + done, bytes);
        const int transferred = packet(host, port, device, low_speed, in ? IN : OUT,
                                       toggle, bytes, host->dma->control_data);
        if (transferred < 0 || (unsigned)transferred > bytes || (!in && (unsigned)transferred != bytes))
            return transferred < 0 ? transferred : PACKET_ERROR;
        if (in)
            memcpy(data + done, host->dma->control_data, transferred);
        done += transferred;
        toggle ^= 1;
        if ((unsigned)transferred < bytes)
            break;
    }
    result = packet(host, port, device, low_speed, in ? OUT : IN, 1, 0, NULL);
    return result < 0 ? result : result == 0 ? (int)done : PACKET_ERROR;
}

static int control(Controller *host, unsigned port, unsigned device, unsigned limit,
                   unsigned request, unsigned value, unsigned index, uint8_t *data, unsigned length)
{
    return control_speed(host, port, device, false, limit, request, value, index, data, length);
}

static void arm(Controller *host, unsigned slot)
{
    Input *input = &host->input[slot];
    submit(input_queue(host, slot), &host->dma->input_td[slot], IN, input->device, input->hid.endpoint,
           input->toggle, input->low_speed, input->hid.packet, host->dma->input[slot]);
}

static bool in_use(unsigned protocol)
{
    for (unsigned i = 0; i < controller_count; ++i)
        if (controllers[i].input[protocol - 1].device)
            return true;
    return false;
}

static bool reset_root(Controller *host, unsigned port)
{
    uint16_t reg = port_reg(host, port);
    out16(reg, PORT_RESET | PORT_CHANGES);
    delay_until(bare_time_us() + 50000);
    out16(reg, PORT_CHANGES);
    delay_until(bare_time_us() + 10000);
    out16(reg, ENABLED | PORT_CHANGES);
    return (in16(reg) & (CONNECTED | ENABLED)) == (CONNECTED | ENABLED);
}

static unsigned read_configuration(Controller *host, unsigned root, unsigned device, bool low,
                                   uint8_t *desc, unsigned capacity, unsigned *packet_size,
                                   unsigned *device_class)
{
    if (control_speed(host, root, 0, low, 8, 0x0680, 0x0100, 0, desc, 8) != 8 ||
        desc[0] != 18 || desc[1] != 1)
        return 0;
    *device_class = desc[4];
    const unsigned packet = desc[7];
    if ((packet != 8 && packet != 16 && packet != 32 && packet != 64) ||
        (low && packet != 8) ||
        control_speed(host, root, 0, low, packet, 0x0500, device, 0, NULL, 0) != 0)
        return 0;
    delay_until(bare_time_us() + 2000);
    if (control_speed(host, root, device, low, packet, 0x0680, 0x0200, 0, desc, 9) != 9 ||
        desc[0] != 9 || desc[1] != 2 || !desc[5])
        return 0;
    unsigned total = desc[2] | (unsigned)desc[3] << 8;
    if (total < 9 || total > capacity ||
        control_speed(host, root, device, low, packet, 0x0680, 0x0200, 0, desc, total) != (int)total)
        return 0;
    *packet_size = packet;
    return total;
}

static bool configure_hid(Controller *host, unsigned root, unsigned device, bool low,
                          unsigned packet, Port *port, uint8_t desc[256], unsigned total,
                          unsigned depth)
{
    const unsigned configuration = desc[5];
    uint8_t report_descriptor[256];
    bool configured = false;
    for (unsigned protocol = KEYBOARD; protocol <= MOUSE; ++protocol) {
        unsigned length = protocol == KEYBOARD ? BARE_USB_KEYBOARD_BYTES : BARE_USB_MOUSE_BYTES;
        BareUsbBootHid hid;
        if (!wanted[protocol] ||
            !bare_usb_boot_hid(desc, total, protocol, length, &hid) || (low && hid.packet > 8))
            continue;
        if (in_use(protocol)) {
            port->waiting = protocol;
            continue;
        }
        if (!configured && control_speed(host, root, device, low, packet, 0x0900,
                                         configuration, 0, NULL, 0) != 0) {
            port->probe_failed = true;
            return false;
        }
        configured = true;
        BareUsbMouseLayout mouse = {0};
        const bool report_mode = protocol == MOUSE && hid.report_descriptor &&
            hid.report_descriptor <= sizeof(report_descriptor) &&
            control_speed(host, root, device, low, packet, 0x0681, 0x2200, hid.interface,
                          report_descriptor, hid.report_descriptor) == (int)hid.report_descriptor &&
            bare_usb_mouse_layout(report_descriptor, hid.report_descriptor, hid.packet, &mouse) &&
            control_speed(host, root, device, low, packet, 0x0b21, 1, hid.interface, NULL, 0) == 0;
        if (report_mode) {
            length = mouse.length;
            bare_serial("Fenix86: UHCI relative mouse wheel enabled\n");
        } else {
            mouse = (BareUsbMouseLayout){0};
            if (control_speed(host, root, device, low, packet, 0x0b21, 0, hid.interface, NULL, 0) != 0)
                continue;
        }
        unsigned slot = protocol - 1;
        Input *input = &host->input[slot];
        *input = (Input){.hid = hid, .mouse = mouse, .device = device,
                         .length = length, .low_speed = low};
        for (unsigned period = hid.interval; period > 1; period >>= 1)
            ++input->level;
        arm(host, slot);
        if (depth)
            bare_serial(protocol == KEYBOARD ? "Fenix86: UHCI keyboard behind hub ready\n" :
                                               "Fenix86: UHCI mouse behind hub ready\n");
        bare_serial(protocol == KEYBOARD ? "Fenix86: UHCI boot keyboard ready\n" :
                                           "Fenix86: UHCI boot mouse ready\n");
    }
    const bool active = host->input[0].device == device || host->input[1].device == device;
    if (active)
        port->waiting = 0;
    return active;
}

static void detach(Controller *host, unsigned slot)
{
    Input *input = &host->input[slot];
    if (!input->device)
        return;
    volatile Queue *queue = input_queue(host, slot);
    const bool retired = (queue->element & TERMINATE) != 0;
    queue->element = TERMINATE;
    if (!retired)
        delay_until(bare_time_us() + 2000);
    release[slot + 1] = true;
    *input = (Input){0};
}

static bool start_controller(Controller *host, BarePci pci, unsigned base)
{
    host->io = base;
    host->device = pci;
    bare_pci_enable_io_dma(pci);
    out32(0xcf8, pci.address | PCI_LEGACY);
    out16(0xcfc, 0x8f00); /* Disable firmware legacy traps and acknowledge stale events. */
    out16(host->io + COMMAND, 0);
    out16(host->io + INTERRUPT, 0);
    if (!wait_register(host, STATUS, HALTED, HALTED))
        return false;
    out16(host->io + COMMAND, RESET);
    if (!wait_register(host, COMMAND, RESET, 0))
        return false;

    BulkDma *bulk = host->bulk;
    bulk->queue[0] = (Queue){.next = address(&bulk->queue[1]) | QH_LINK, .element = TERMINATE};
    bulk->queue[1] = (Queue){.next = TERMINATE, .element = TERMINATE};
    host->dma->control = (Queue){.next = address(bulk->queue) | QH_LINK, .element = TERMINATE};
    for (unsigned level = 0; level < LEVELS; ++level) {
        for (unsigned slot = 0; slot < CBI_SLOT; ++slot)
            host->dma->periodic[level][slot] = (Queue){.next = address(&host->dma->periodic[level][slot + 1]) | QH_LINK,
                                                     .element = TERMINATE};
        volatile Queue *next = level ? &host->dma->periodic[level - 1][0] : &host->dma->control;
        host->dma->periodic[level][CBI_SLOT] = (Queue){.next = address(next) | QH_LINK, .element = TERMINATE};
    }
    for (unsigned frame = 0; frame < FRAMES; ++frame) {
        unsigned level = 0;
        while (level + 1 < LEVELS && !(frame & (1u << level)))
            ++level;
        host->dma->frame[frame] = address(&host->dma->periodic[level][0]) | QH_LINK;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    out32(host->io + FRAME_BASE, address(host->dma->frame));
    out16(host->io + FRAME_NUMBER, 0);
    out16(host->io + STATUS, 0x1f);
    out16(host->io + COMMAND, RUN | CONFIGURED | MAX_PACKET);
    if (wait_register(host, STATUS, HALTED, 0))
        return true;
    out16(host->io + COMMAND, 0);
    return false;
}

static void start_controllers(void)
{
    if (controller_count || (uint64_t)(uintptr_t)schedules + sizeof(schedules) - 1 > UINT32_MAX ||
        (uint64_t)(uintptr_t)bulk_schedules + sizeof(bulk_schedules) - 1 > UINT32_MAX)
        return;
    unsigned cursor = 0;
    BarePci pci;
    while (controller_count < CONTROLLERS && bare_pci_next(0x0c03, &cursor, &pci)) {
        if (((bare_pci_read(pci, 8) >> 8) & 255) != 0)
            continue;
        uint32_t bar = bare_pci_read(pci, PCI_IO_BAR);
        unsigned base = bar & ~31u;
        if (!(bar & 1) || base < 0x100 || base > 0xffe0)
            continue;
        Controller *host = &controllers[controller_count];
        host->dma = &schedules[controller_count];
        host->bulk = &bulk_schedules[controller_count++];
        if (start_controller(host, pci, base))
            bare_serial("Fenix86: UHCI frame schedule ready\n");
        else
            host->io = 0;
    }
}

void bare_uhci_start(bool keyboard, bool mouse)
{
    wanted[KEYBOARD] = keyboard;
    wanted[MOUSE] = mouse;
    if (keyboard || mouse)
        start_controllers();
}

/* Some BIOSes clear RUN on entry to ACPI. Resume only our unchanged
 * schedule, once at handoff, without a port reset or any transfer replay. */
static uint32_t handoff_id[CONTROLLERS];

static bool handoff_schedule(Controller *host)
{
    /* UHCI 1.1 section 2.1.5: only bits 31:12 are the list base. */
    return host->io &&
           (bare_pci_read(host->device, PCI_IO_BAR) & ~2u) == ((unsigned)host->io | 1u) &&
           (bare_pci_read(host->device, 4) & 5) == 5 &&
           (in32(host->io + FRAME_BASE) & ~0xfffu) == address(host->dma->frame);
}

void bare_uhci_before_acpi(void)
{
    for (unsigned i = 0; i < controller_count; ++i) {
        Controller *host = &controllers[i];
        handoff_id[i] = 0;
        if (!handoff_schedule(host) ||
            in16(host->io + COMMAND) != (RUN | CONFIGURED | MAX_PACKET) ||
            (in16(host->io + STATUS) & (HALTED | HOST_ERRORS)))
            continue;
        handoff_id[i] = bare_pci_read(host->device, 0);
    }
}

void bare_uhci_after_acpi(void)
{
    for (unsigned i = 0; i < controller_count; ++i) {
        Controller *host = &controllers[i];
        const uint32_t id = handoff_id[i];
        handoff_id[i] = 0;
        if (!id || id == UINT32_MAX || bare_pci_read(host->device, 0) != id ||
            !handoff_schedule(host) ||
            in16(host->io + COMMAND) != (CONFIGURED | MAX_PACKET) ||
            !wait_register(host, STATUS, HALTED, HALTED) ||
            (in16(host->io + STATUS) & HOST_ERRORS))
            continue;
        out16(host->io + COMMAND, RUN | CONFIGURED | MAX_PACKET);
        if (!wait_register(host, STATUS, HALTED, 0))
            out16(host->io + COMMAND, 0);
    }
}

static bool hub_status(Controller *host, unsigned root, HubPort hub, unsigned *status, unsigned *change)
{
    uint8_t data[4];
    if (control(host, root, hub.address, hub.packet, 0x00a3, 0, hub.port, data, 4) != 4)
        return false;
    *status = data[0] | (unsigned)data[1] << 8;
    *change = data[2] | (unsigned)data[3] << 8;
    return true;
}

static bool hub_status_queued(Controller *host, unsigned root, HubPort hub, unsigned *status, unsigned *change)
{
    Dma *dma = host->dma;
    volatile Transfer *td = dma->hub_status_td;
    const uint8_t request[8] = {0xa3, 0, 0, 0, hub.port, 0, 4, 0};
    memcpy(dma->setup, request, sizeof(request));
    const uint32_t target = hub.address << 8;
    td[0] = (Transfer){ address(&td[1]) | TD_DEPTH, 0x7ff | ACTIVE | (3u << 27),
                        SETUP | target | (7u << 21), address(dma->setup) };
    td[1] = (Transfer){ address(&td[2]) | TD_DEPTH, 0x7ff | ACTIVE | TD_SHORT | (3u << 27),
                        IN | target | (1u << 19) | (3u << 21), address(dma->control_data) };
    td[2] = (Transfer){ TERMINATE, 0x7ff | ACTIVE | (3u << 27),
                        OUT | target | (1u << 19) | (0x7ffu << 21), 0 };
    __atomic_thread_fence(__ATOMIC_RELEASE);
    dma->control.element = address(td);
    const uint64_t limit = bare_time_us() + 100000;
    const unsigned sizes[3] = {8, 4, 0};
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t completion;
        while ((completion = td[i].status) & ACTIVE) {
            if (!(in16(port_reg(host, root)) & CONNECTED) || bare_time_us() >= limit)
                goto pending;
            cpu_pause();
        }
        if ((completion & (TD_ERRORS | NAK)) || ((completion + 1) & 0x7ff) != sizes[i]) {
            if (in16(host->io + STATUS) & (HALTED | HOST_ERRORS))
                goto pending;
            completion = td[i].status;
            if ((completion & (ACTIVE | TD_ERRORS | NAK)) || ((completion + 1) & 0x7ff) != sizes[i])
                goto pending;
        }
    }
    while (!(dma->control.element & TERMINATE)) {
        if (bare_time_us() >= limit)
            goto pending;
        cpu_pause();
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    *status = dma->control_data[0] | (unsigned)dma->control_data[1] << 8;
    *change = dma->control_data[2] | (unsigned)dma->control_data[3] << 8;
    return true;

pending:
    /* The fallback starts a new SETUP after the old queue is detached. */
    if (!(dma->control.element & TERMINATE)) {
        dma->control.element = TERMINATE;
        delay_until(bare_time_us() + 2000);
    }
    return false;
}

static bool hub_feature(Controller *host, unsigned root, HubPort port, bool set, unsigned feature)
{
    return control(host, root, port.address, port.packet, set ? 0x0323 : 0x0123,
                   feature, port.port, NULL, 0) == 0;
}

static bool hub_port_present(unsigned status, unsigned change)
{
    return (status & (HUB_POWER | HUB_CONNECTED | HUB_ENABLED | HUB_OVERCURRENT)) ==
           (HUB_POWER | HUB_CONNECTED | HUB_ENABLED) && !(change & HUB_CHANGED);
}

typedef enum { HUB_NO_CHILD, HUB_PORT_FAILED, HUB_CHILD_FULL, HUB_CHILD_LOW } HubReset;

static HubReset reset_hub_port(Controller *host, unsigned root, HubPort port)
{
    unsigned status, change;
    if (!hub_status(host, root, port, &status, &change))
        return HUB_PORT_FAILED;
    if (!(status & HUB_CONNECTED))
        return HUB_NO_CHILD;
    if ((status & (HUB_POWER | HUB_OVERCURRENT)) != HUB_POWER ||
        !hub_feature(host, root, port, false, HUB_FEATURE_C_CONNECTION) ||
        !hub_feature(host, root, port, true, HUB_FEATURE_RESET))
        return HUB_PORT_FAILED;
    uint64_t deadline = bare_time_us() + 150000;
    do {
        delay_until(bare_time_us() + 10000);
        if (!hub_status(host, root, port, &status, &change))
            return HUB_PORT_FAILED;
        if (!(status & HUB_CONNECTED))
            return HUB_NO_CHILD;
        if (!(status & HUB_RESET)) {
            if ((change & (1u << 4)) && !hub_feature(host, root, port, false, HUB_FEATURE_C_RESET))
                return HUB_PORT_FAILED;
            delay_until(bare_time_us() + 10000);
            if (!hub_port_present(status, change) || (status & HUB_HIGH_SPEED))
                return HUB_PORT_FAILED;
            return status & HUB_LOW_SPEED ? HUB_CHILD_LOW : HUB_CHILD_FULL;
        }
    } while (bare_time_us() < deadline);
    return HUB_PORT_FAILED;
}

static bool configure_hub(Controller *host, unsigned root, unsigned device, unsigned packet,
                          unsigned configuration, unsigned depth, InputHub *hub)
{
    uint8_t data[7];
    if (control(host, root, device, packet, 0x0900, configuration, 0, NULL, 0) != 0 ||
        control(host, root, device, packet, 0x06a0, 0x2900, 0, data, sizeof(data)) != sizeof(data) ||
        data[0] < sizeof(data) || data[1] != 0x29 || !data[2] || data[2] > HUB_PORTS)
        return false;
    const unsigned count = data[2];
    const unsigned power = (unsigned)data[5] * 2000;
    uint16_t powered = 0;
    for (unsigned port = 1; port <= count; ++port)
        if (hub_feature(host, root, (HubPort){device, packet, port}, true, HUB_FEATURE_POWER))
            powered |= (uint16_t)(1u << port);
    if (!powered)
        return false;
    delay_until(bare_time_us() + (power > 100000 ? power : 100000));
    *hub = (InputHub){.root = root, .packet = packet, .ports = count, .depth = depth, .powered = powered};
    return true;
}

static bool scan_disk(Storage *disk, Controller *host, unsigned root, unsigned device, unsigned *next, unsigned depth, bool floppy)
{
    uint8_t data[512];
    unsigned device_class, packet;
    const unsigned total = read_configuration(host, root, device, false, data, sizeof(data),
                                              &packet, &device_class);
    if (!total)
        return false;

    BareUsbBot bot;
    if (bare_usb_bot_endpoints(data, total, BARE_BOT_FULL_SPEED, floppy, &bot)) {
        if (control(host, root, device, packet, 0x0900, data[5], 0, NULL, 0) != 0)
            return false;
        uint8_t lun = 0;
        if (!bot.status_endpoint) {
            const int result = control(host, root, device, packet, 0xfea1, 0, bot.interface, &lun, 1);
            if ((result != 1 && result != PACKET_STALL) || lun > 15)
                return false;
        }
        disk->host = host;
        disk->root = root;
        disk->address = device;
        disk->packet = packet;
        disk->max_lun = lun;
        disk->bot = bot;
        disk->cbi_level = 0;
        disk->cbi_toggle = 0;
        while (disk->cbi_level + 1 < LEVELS && (2u << disk->cbi_level) <= bot.status_interval)
            ++disk->cbi_level;
        disk->depth = depth;
        disk->hub_status_fallback = 0;
        return true;
    }

    InputHub hub;
    if (device_class != 9 || depth == HUB_DEPTH ||
        !configure_hub(host, root, device, packet, data[5], depth, &hub))
        return false;
    for (unsigned port = 1; port <= hub.ports && *next < USB_ADDRESSES; ++port) {
        if (!(hub.powered & (1u << port)))
            continue;
        const HubPort path = {device, packet, port};
        const HubReset reset = reset_hub_port(host, root, path);
        if (reset == HUB_NO_CHILD)
            continue;
        if (reset == HUB_CHILD_FULL) {
            while (*next < USB_ADDRESSES && host->allocated[*next])
                ++*next;
            if (*next == USB_ADDRESSES) {
                hub_feature(host, root, path, false, HUB_FEATURE_ENABLE);
                break;
            }
            const unsigned child = (*next)++;
            if (scan_disk(disk, host, root, child, next, depth + 1, floppy)) {
                disk->route[depth] = path;
                hub.port[port - 1].child = child;
                disk->hubs[depth] = hub;
                return true;
            }
        }
        /* Do not reset another port while this child can still use address zero. */
        if (!hub_feature(host, root, path, false, HUB_FEATURE_ENABLE))
            return false;
    }
    return false;
}

static void release_storage(Storage *disk)
{
    Controller *host = disk->host;
    if (host->io)
        out16(port_reg(host, disk->root), PORT_CHANGES);
    forget_device(host, disk->root + 1);
    host->ports[disk->root] = (Port){0};
    *disk = (Storage){.generation = disk->generation};
}

static bool attach_storage(Storage *disk, Controller *host, unsigned root, bool floppy)
{
    unsigned next = PORTS + 1;
    if (!reset_root(host, root) || !scan_disk(disk, host, root, root + 1, &next, 0, floppy))
        return false;
    host->allocated[disk->address] = true;
    for (unsigned hop = 0; hop < disk->depth; ++hop) {
        const unsigned device = disk->route[hop].address;
        host->hubs[device] = disk->hubs[hop];
        host->allocated[device] = true;
    }
    disk->generation = disk->generation == UINT32_MAX ? 1 : disk->generation + 1;
    return true;
}

bool bare_uhci_storage_start(unsigned target, bool floppy)
{
    Storage *disk = &storage[target];
    if (disk->host) {
        if (bare_uhci_storage_ready(target))
            return true;
        if (disk->pinned)
            return false;
        release_storage(disk);
    }
    start_controllers();
    for (unsigned i = 0; i < controller_count; ++i) {
        Controller *host = &controllers[i];
        if (!host->io)
            continue;
        for (unsigned root = 0; root < PORTS; ++root) {
            uint16_t reg = port_reg(host, root);
            if ((in16(reg) & (PORT_PRESENT | CONNECTED | LOW_SPEED)) != (PORT_PRESENT | CONNECTED) ||
                storage_on_root(host, root) || host->ports[root].child)
                continue;
            if (attach_storage(disk, host, root, floppy)) {
                bare_serial(disk->depth ? "Fenix86: UHCI USB disk behind hub ready\n" :
                                          "Fenix86: UHCI USB disk ready\n");
                return true;
            }
            out16(reg, PORT_CHANGES);
        }
    }
    return false;
}

uint32_t bare_uhci_storage_generation(unsigned target)
{
    return storage[target].generation;
}

void bare_uhci_storage_pin(unsigned target)
{
    storage[target].pinned = true;
}

static bool storage_ready(unsigned target, bool refresh)
{
    Storage *disk = &storage[target];
    if (!disk->host || disk->failed)
        return false;
    Controller *host = disk->host;
    if (!host->io || in16(host->io + STATUS) & (HALTED | HOST_ERRORS) ||
        (in16(port_reg(host, disk->root)) & (ENABLED | CONNECTED | CONNECTION_CHANGE)) != (ENABLED | CONNECTED)) {
        bare_serial("Fenix86: UHCI storage root port or controller unavailable\n");
        disk->failed = true;
        return false;
    }
    const uint64_t now = bare_time_us();
    if (disk->depth && (refresh || now >= disk->next_check)) {
        disk->next_check = now + 50000;
        for (unsigned i = 0; i < disk->depth; ++i) {
            unsigned status, change;
            const HubPort hub = disk->route[i];
            const unsigned fallback = 1u << i;
            if (!(disk->hub_status_fallback & fallback) &&
                !hub_status_queued(host, disk->root, hub, &status, &change))
                disk->hub_status_fallback |= fallback;
            if ((disk->hub_status_fallback & fallback) &&
                !hub_status(host, disk->root, hub, &status, &change) &&
                !hub_status(host, disk->root, hub, &status, &change)) {
                bare_serial("Fenix86: UHCI hub port status transfer failed\n");
                disk->failed = true;
                return false;
            }
            if (!hub_port_present(status, change)) {
                bare_serial("Fenix86: UHCI storage hub path disconnected\n");
                disk->failed = true;
                return false;
            }
        }
    }
    return true;
}

bool bare_uhci_storage_ready(unsigned target)
{
    return storage_ready(target, false);
}

bool bare_uhci_storage_revalidate(unsigned target)
{
    return storage_ready(target, true);
}

bool bare_uhci_storage_ufi(unsigned target)
{
    return storage[target].bot.ufi;
}

unsigned bare_uhci_storage_max_lun(unsigned target)
{
    return storage[target].max_lun;
}

bool bare_uhci_storage_clear_halt(unsigned target, bool in)
{
    Storage *disk = &storage[target];
    if (!bare_uhci_storage_ready(target))
        return false;
    const unsigned ep = disk->bot.endpoints[in].number | (in ? 0x80 : 0);
    if (control(disk->host, disk->root, disk->address, disk->packet, 0x0102, 0, ep, NULL, 0) != 0) {
        disk->failed = true;
        return false;
    }
    disk->toggle[in] = 0;
    return true;
}

bool bare_uhci_storage_cbi(unsigned target)
{
    return storage[target].bot.status_endpoint != 0;
}

BareUsbBulkResult bare_uhci_cbi_command(unsigned target, const uint8_t *command)
{
    Storage *disk = &storage[target];
    if (!bare_uhci_storage_cbi(target) || !bare_uhci_storage_ready(target))
        return BARE_USB_BULK_ERROR;
    uint8_t packet[12];
    memcpy(packet, command, sizeof(packet));
    const int result = control(disk->host, disk->root, disk->address, disk->packet, 0x0021, 0,
                               disk->bot.interface, packet, sizeof(packet));
    if (result == PACKET_STALL)
        return BARE_USB_BULK_STALL;
    return result == (int)sizeof(packet) ? BARE_USB_BULK_OK : BARE_USB_BULK_ERROR;
}

bool bare_uhci_cbi_status(unsigned target, uint8_t *status)
{
    Storage *disk = &storage[target];
    if (!bare_uhci_storage_cbi(target) || !bare_uhci_storage_ready(target))
        return false;
    Controller *host = disk->host;
    Dma *dma = host->dma;
    volatile Queue *queue = &dma->periodic[disk->cbi_level][CBI_SLOT];
    submit(queue, &dma->cbi_td, IN, disk->address, disk->bot.status_endpoint, disk->cbi_toggle,
           false, sizeof(dma->cbi_status), dma->cbi_status);
    const int result = wait_packet(host, disk->root, queue, &dma->cbi_td, 250000);
    if (result != (int)sizeof(dma->cbi_status)) {
        bare_serial("Fenix86: UHCI CBI interrupt completion failed\n");
        disk->failed = true;
        return false;
    }
    disk->cbi_toggle ^= 1;
    memcpy(status, dma->cbi_status, sizeof(dma->cbi_status));
    return true;
}

bool bare_uhci_storage_recover(unsigned target)
{
    Storage *disk = &storage[target];
    if (bare_uhci_storage_cbi(target)) {
        const uint8_t reset[12] = {0x1d, 0x04, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        uint8_t status[2];
        return bare_uhci_cbi_command(target, reset) == BARE_USB_BULK_OK &&
               bare_uhci_cbi_status(target, status) &&
               bare_uhci_storage_clear_halt(target, true) && bare_uhci_storage_clear_halt(target, false);
    }
    return bare_uhci_storage_ready(target) &&
           control(disk->host, disk->root, disk->address, disk->packet, 0xff21, 0,
                   disk->bot.interface, NULL, 0) == 0 &&
           bare_uhci_storage_clear_halt(target, true) && bare_uhci_storage_clear_halt(target, false);
}

static unsigned prepare_bulk(const Storage *disk, bool in, volatile Transfer *td, const uint8_t *buffer, unsigned length,
                             unsigned toggle, uint32_t tail)
{
    const BareUsbBulkEndpoint ep = disk->bot.endpoints[in];
    const unsigned count = (length + ep.packet - 1) / ep.packet;
    for (unsigned i = 0, offset = 0; i < count; ++i) {
        const unsigned bytes = length - offset < ep.packet ? length - offset : ep.packet;
        td[i] = (Transfer){
            .next = i + 1 == count ? tail : address(&td[i + 1]) | TD_DEPTH,
            .status = 0x7ff | ACTIVE | (3u << 27) | (in ? TD_SHORT : 0),
            .token = (in ? IN : OUT) | (disk->address << 8) | ((unsigned)ep.number << 15) |
                     (toggle << 19) | ((bytes - 1) << 21),
            .buffer = address(buffer + offset),
        };
        offset += bytes;
        toggle ^= 1;
    }
    return count;
}

static BareUsbBulkResult run_bulk(unsigned target, bool in, void *data, unsigned length, unsigned *actual,
                                  const uint8_t *cbw, uint8_t *csw, BareUsbBulkResult *csw_result)
{
    Storage *disk = &storage[target];
    if (!length || length > BARE_UHCI_STORAGE_BYTES || !bare_uhci_storage_ready(target))
        return BARE_USB_BULK_ERROR;
    Controller *host = disk->host;
    BulkDma *bulk = host->bulk;
    const bool schedule_in = in && !cbw;
    volatile Queue *queue = &bulk->queue[schedule_in];
    if (!in)
        memcpy(bulk->data, data, length);
    const uint32_t tail = csw ? address(&bulk->csw_queue) | QH_LINK | TD_DEPTH : TERMINATE;
    const unsigned count = prepare_bulk(disk, in, bulk->td[in], bulk->data, length, disk->toggle[in], tail);
    unsigned status_packets = 0;
    if (csw) {
        /* Switch queue contexts after data so status remains a separate USB transfer. */
        status_packets = prepare_bulk(disk, true, bulk->csw_td, bulk->csw, sizeof(bulk->csw),
                                      disk->toggle[true] ^ (count & 1), TERMINATE);
        bulk->csw_queue = (Queue){.next = TERMINATE, .element = address(bulk->csw_td)};
    }
    unsigned command_packets = 0;
    if (cbw) {
        /* The queue advances to Bulk IN only after the CBW TDs complete. */
        memcpy(bulk->cbw, cbw, sizeof(bulk->cbw));
        command_packets = prepare_bulk(disk, false, bulk->td[false], bulk->cbw, sizeof(bulk->cbw),
                                       disk->toggle[false], address(bulk->td[true]) | TD_DEPTH);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    queue->element = address(bulk->td[schedule_in]);
    uint64_t limit = bare_time_us() + 250000;
    uint64_t next_status = 0;
    BareUsbBulkResult result = BARE_USB_BULK_OK;
    unsigned bytes = 0;
    bool invalid_length = false;
    bool timed_out = false;
    uint32_t status = 0;
    bool receiving = in && !command_packets;
    bool reading_status = false;
    const unsigned status_index = command_packets + count;
    for (unsigned i = 0; i < status_index + status_packets; ++i) {
        if (command_packets && i == command_packets) {
            receiving = true;
            bytes = 0;
        }
        if (i == status_index) {
            reading_status = true;
            bytes = 0;
            limit = bare_time_us() + 250000;
        }
        const volatile Transfer *td = reading_status ? &bulk->csw_td[i - status_index] :
            &bulk->td[receiving][receiving ? i - command_packets : i];
        const unsigned expected = ((td->token >> 21) + 1) & 0x7ff;
        for (;;) {
            status = td->status;
            if (!(status & ACTIVE)) {
                if (!(status & (TD_ERRORS | NAK)) && ((status + 1) & 0x7ff) == expected)
                    break;
                /* Re-read an exceptional completion after synchronizing with
                 * the controller. DMA may still be writing the byte count. */
                if (in16(host->io + STATUS) & (HALTED | HOST_ERRORS))
                    goto error;
                status = td->status;
                if (!(status & ACTIVE))
                    break;
            }
            const uint64_t now = bare_time_us();
            if (now >= limit) {
                timed_out = true;
                goto error;
            }
            if (now >= next_status) {
                if ((in16(host->io + STATUS) & (HALTED | HOST_ERRORS)) ||
                    !(in16(port_reg(host, disk->root)) & CONNECTED))
                    goto error;
                next_status = now + 100;
            }
            cpu_pause();
        }
        if (status & (TD_ERRORS | NAK)) {
            if ((status & (TD_ERRORS | NAK)) != TD_STALL)
                goto error;
            result = BARE_USB_BULK_STALL;
            break;
        }
        const unsigned received = (status + 1) & 0x7ff;
        if (received > expected || (!receiving && received != expected)) {
            invalid_length = true;
            goto error;
        }
        disk->toggle[receiving] ^= 1;
        bytes += received;
        if (received != expected)
            break;
    }
    const unsigned expected_length = reading_status ? sizeof(bulk->csw) : length;
    const bool complete = result == BARE_USB_BULK_OK && bytes == expected_length;
    if (complete) {
        const volatile Queue *completion = reading_status ? &bulk->csw_queue : queue;
        while (!(completion->element & TERMINATE)) {
            if (bare_time_us() >= limit) {
                timed_out = true;
                goto error;
            }
            cpu_pause();
        }
    }
    /* Detach a nested queue, a short packet or a stalled TD before reuse. */
    if (csw || !complete)
        queue->element = TERMINATE;
    if (csw)
        bulk->csw_queue.element = TERMINATE;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (command_packets && !receiving)
        return BARE_USB_BULK_ERROR;
    if (reading_status) {
        memcpy(data, bulk->data, length);
        *actual = length;
        *csw_result = result;
        if (result == BARE_USB_BULK_OK) {
            if (bytes != sizeof(bulk->csw))
                *csw_result = BARE_USB_BULK_ERROR;
            else
                memcpy(csw, bulk->csw, sizeof(bulk->csw));
        }
        return BARE_USB_BULK_OK;
    }
    if (actual)
        *actual = bytes;
    else if (result == BARE_USB_BULK_OK && bytes != length)
        return BARE_USB_BULK_ERROR;
    if (in)
        memcpy(data, bulk->data, bytes);
    return result;

error:
    /* Stop DMA before sharing the queue with USB input or another control transfer. */
    out16(host->io + COMMAND, 0);
    const bool stopped = wait_register(host, STATUS, HALTED, HALTED);
    if (stopped) {
        queue->element = TERMINATE;
        if (csw)
            bulk->csw_queue.element = TERMINATE;
    } else {
        /* Retire this controller without reusing DMA still visible to it. */
        for (unsigned slot = 0; slot < INPUTS; ++slot) {
            release[slot + 1] |= host->input[slot].device != 0;
            host->input[slot] = (Input){0};
        }
        host->io = 0;
    }
    const bool reusable = stopped && !(in16(host->io + STATUS) & HOST_ERRORS);
    if (reusable)
        out16(host->io + COMMAND, RUN | CONFIGURED | MAX_PACKET);
    bare_serial("Fenix86: UHCI bulk TD did not complete, status=");
    bare_serial_hex(status);
    bare_serial(receiving ? " IN bytes=" : " OUT bytes=");
    bare_serial_hex(bytes);
    bare_serial("\n");
    /* The BOT layer resets the transport before it can replay a read.
     * An ambiguous write still returns failure to its caller. */
    const bool can_reset = invalid_length || (timed_out && !bare_uhci_storage_cbi(target));
    disk->failed = !reusable || !can_reset;
    if (!disk->failed && timed_out &&
        (!wait_register(host, STATUS, HALTED, 0) || !bare_uhci_storage_revalidate(target)))
        disk->failed = true;
    return BARE_USB_BULK_ERROR;
}

BareUsbBulkResult bare_uhci_bulk(unsigned target, bool in, void *data, unsigned length, unsigned *actual)
{
    return run_bulk(target, in, data, length, actual, NULL, NULL, NULL);
}

BareUsbBulkResult bare_uhci_read(unsigned target, const uint8_t cbw[31], void *data, unsigned length, unsigned *actual,
                               uint8_t csw[13], BareUsbBulkResult *csw_result)
{
    return run_bulk(target, true, data, length, actual, cbw, csw, csw_result);
}

static void forget_device(Controller *host, unsigned device)
{
    if (!device || device >= USB_ADDRESSES)
        return;
    for (unsigned slot = 0; slot < INPUTS; ++slot)
        if (host->input[slot].device == device)
            detach(host, slot);
    InputHub *hub = &host->hubs[device];
    for (unsigned i = 0; i < hub->ports; ++i)
        forget_device(host, hub->port[i].child);
    if (host->blocked.address == device)
        host->blocked = (HubPort){0};
    *hub = (InputHub){0};
    host->allocated[device] = false;
}

static bool configure_input(Controller *host, unsigned root, unsigned device, Port *port,
                            bool low, unsigned depth)
{
    uint8_t desc[256];
    unsigned packet, device_class;
    unsigned total = read_configuration(host, root, device, low, desc, sizeof(desc),
                                        &packet, &device_class);
    if (!total) {
        port->probe_failed = true;
        return false;
    }
    if (!low && device_class == 9 && depth < HUB_DEPTH)
        return configure_hub(host, root, device, packet, desc[5], depth, &host->hubs[device]);
    return configure_hid(host, root, device, low, packet, port, desc, total, depth);
}

static Storage *storage_owns_port(const Controller *host, HubPort path)
{
    for (unsigned target = 0; target < BARE_UHCI_STORAGE_TARGETS; ++target) {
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
    for (unsigned i = 0; i < INPUTS; ++i)
        if (host->input[i].device == device)
            detach(host, i);
    const InputHub *hub = &host->hubs[device];
    for (unsigned i = 0; i < hub->ports; ++i)
        detach_branch_input(host, hub->port[i].child);
}

static bool should_visit(Controller *host, Port *port, uint32_t now)
{
    if (!port->since)
        port->since = now;
    const uint32_t settle_us = port->retries ? 250000u << (port->retries - 1) : 100000u;
    if (host->blocked.address || now - port->since < settle_us ||
        (port->visited && (!port->waiting || in_use(port->waiting))))
        return false;
    port->visited = true;
    port->waiting = 0;
    return true;
}

static void poll_hub_port(Controller *host, unsigned device, uint32_t now)
{
    InputHub *hub = &host->hubs[device];
    unsigned index = hub->cursor;
    hub->cursor = (index + 1) % hub->ports;
    if (!(hub->powered & (1u << (index + 1))))
        return;
    const HubPort path = {device, hub->packet, index + 1};
    Port *port = &hub->port[index];
    Storage *owned = storage_owns_port(host, path);
    if (owned && (!port->child || port->child == owned->address))
        return;

    unsigned status, change;
    if (!hub_status_queued(host, hub->root, path, &status, &change) &&
        !hub_status(host, hub->root, path, &status, &change))
        return;
    if (owned) {
        /* Leave port changes on the selected disk route to the storage monitor. */
        if (!hub_port_present(status, change)) {
            owned->failed = true;
            detach_branch_input(host, port->child);
        }
        return;
    }

    const bool blocked = path.address == host->blocked.address && path.port == host->blocked.port;
    if (blocked || !(status & HUB_CONNECTED) || (change & HUB_CHANGED)) {
        if ((status & HUB_ENABLED) && !hub_feature(host, hub->root, path, false, HUB_FEATURE_ENABLE))
            return;
        if ((change & HUB_CHANGED) &&
            !hub_feature(host, hub->root, path, false, HUB_FEATURE_C_CONNECTION))
            return;
        forget_device(host, port->child);
        *port = (Port){.visited = blocked && !(change & HUB_CHANGED)};
        if (blocked)
            host->blocked = (HubPort){0};
    }
    if ((status & HUB_CONNECTED) && port->child && !(status & HUB_ENABLED)) {
        forget_device(host, port->child);
        *port = (Port){0};
    }
    if (!(status & HUB_CONNECTED) || !should_visit(host, port, now))
        return;

    unsigned child = PORTS + 1;
    while (child < USB_ADDRESSES && host->allocated[child])
        ++child;
    if (child == USB_ADDRESSES) {
        port->visited = false;
        return;
    }
    const HubReset reset = reset_hub_port(host, hub->root, path);
    if ((reset == HUB_CHILD_FULL || reset == HUB_CHILD_LOW) &&
        configure_input(host, hub->root, child, port, reset == HUB_CHILD_LOW, hub->depth + 1)) {
        port->child = child;
        host->allocated[child] = true;
    } else if (reset == HUB_NO_CHILD) {
        *port = (Port){0};
    } else if (!hub_feature(host, hub->root, path, false, HUB_FEATURE_ENABLE)) {
        port->child = child;
        host->allocated[child] = true;
        host->blocked = path;
    }
}

static void poll_root(Controller *host, unsigned root, uint32_t now)
{
    const uint16_t reg = port_reg(host, root), status = in16(reg);
    if (!(status & PORT_PRESENT))
        return;
    Port *port = &host->ports[root];
    const bool present = (status & (CONNECTED | ENABLED | CONNECTION_CHANGE)) == (CONNECTED | ENABLED);
    Storage *disk = storage_on_root(host, root);
    if (disk) {
        if (!present) {
            disk->failed = true;
            detach_branch_input(host, root + 1);
        }
        return;
    }
    if (!(status & CONNECTED) || (status & CONNECTION_CHANGE) || (port->child && !present)) {
        forget_device(host, root + 1);
        *port = (Port){0};
        out16(reg, status & PORT_CHANGES);
    }
    if (!(status & CONNECTED) || !should_visit(host, port, now))
        return;

    port->probe_failed = !reset_root(host, root);
    if (!port->probe_failed &&
        configure_input(host, root, root + 1, port, (in16(reg) & LOW_SPEED) != 0, 0)) {
        port->child = root + 1;
        port->retries = 0;
        return;
    }
    out16(reg, PORT_CHANGES);
    /* A device may still be starting when the firmware releases the port.
     * Retry transient control failures only. Leave unsupported devices,
     * standby input and roots owned by storage alone. */
    if (port->probe_failed && !port->waiting && port->retries < 3 &&
        (in16(reg) & (CONNECTED | CONNECTION_CHANGE)) == CONNECTED) {
        ++port->retries;
        port->visited = false;
        port->since = (uint32_t)bare_time_us();
        bare_serial("Fenix86: retrying UHCI root enumeration\n");
    }
}

static void poll_hubs(Controller *host, uint32_t now)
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
    if (!host->io)
        return;
    if (in16(host->io + STATUS) & (HALTED | HOST_ERRORS)) {
        out16(host->io + COMMAND, 0);
        for (unsigned slot = 0; slot < INPUTS; ++slot)
            detach(host, slot);
        host->io = 0;
        bare_serial("Fenix86: UHCI controller halted\n");
        return;
    }
    uint64_t now = bare_time_us();
    if (now >= host->next_scan) {
        host->next_scan = now + 10000;
        for (unsigned root = 0; root < PORTS; ++root)
            poll_root(host, root, now);
        poll_hubs(host, now);
    }
    for (unsigned slot = 0; slot < INPUTS; ++slot) {
        Input *input = &host->input[slot];
        if (!input->device || input->ready)
            continue;
        uint32_t status = host->dma->input_td[slot].status;
        if (status & ACTIVE)
            continue;
        if (status & (TD_ERRORS | NAK)) {
            detach(host, slot);
            continue;
        }
        if (!(input_queue(host, slot)->element & TERMINATE))
            continue;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        input->toggle ^= 1;
        if (((status + 1) & 0x7ff) >= input->length) {
            memcpy(input->report, host->dma->input[slot], input->length);
            input->ready = true;
        } else {
            arm(host, slot);
        }
    }
}

void bare_uhci_poll(void)
{
    /* The synchronous storage path checks its own controller and port. */
    if (!wanted[KEYBOARD] && !wanted[MOUSE])
        return;
    /* UHCI posts an interrupt transfer at most once per 1 ms frame.
     * Sample status up to four times a frame instead of doing port I/O
     * on every interpreter step. Storage completions are synchronous. */
    if (bare_timer_fast()) {
        static uint64_t previous;
        uint64_t now = bare_time_us();
        if (now - previous < 250) return;
        previous = now;
    }
    for (unsigned i = 0; i < controller_count; ++i)
        poll_controller(&controllers[i]);
}

static bool report(unsigned protocol, uint8_t *out, BareUsbMouse *mouse)
{
    if (release[protocol]) {
        if (mouse)
            *mouse = (BareUsbMouse){0};
        else
            memset(out, 0, BARE_USB_KEYBOARD_BYTES);
        release[protocol] = false;
        return true;
    }
    const unsigned slot = protocol - 1;
    for (unsigned i = 0; i < controller_count; ++i) {
        Controller *host = &controllers[i];
        Input *input = &host->input[slot];
        if (!input->ready)
            continue;
        bool valid = true;
        if (mouse)
            valid = bare_usb_decode_mouse(&input->mouse, input->report, input->length, mouse);
        else
            memcpy(out, input->report, BARE_USB_KEYBOARD_BYTES);
        input->ready = false;
        arm(host, slot);
        return valid;
    }
    return false;
}

bool bare_uhci_keyboard(uint8_t report_bytes[BARE_USB_KEYBOARD_BYTES])
{
    return report(KEYBOARD, report_bytes, NULL);
}

bool bare_uhci_mouse(BareUsbMouse *mouse)
{
    return report(MOUSE, NULL, mouse);
}

typedef struct {
    uint32_t identity, bar;
    uint16_t command;
    bool touched;
} UhciSuspend;

static UhciSuspend suspended[CONTROLLERS];

bool bare_s3_uhci_owns(BarePci device)
{
    for (unsigned i = 0; i < controller_count; ++i) {
        if (controllers[i].io && controllers[i].device.address == device.address)
            return true;
    }
    return false;
}

bool bare_s3_uhci_identity(unsigned target, uint8_t descriptor[18], uint8_t serial[126],
                          unsigned *length, uint32_t *route)
{
    if (target >= BARE_UHCI_STORAGE_TARGETS || !bare_uhci_storage_revalidate(target))
        return false;
    const Storage *disk = &storage[target];
    Controller *host = disk->host;
    const unsigned port = disk->root, device = disk->address, packet = disk->packet;
    if (control(host, port, device, packet, 0x0680, 0x0100, 0, descriptor, 18) != 18 ||
        descriptor[0] != 18 || descriptor[1] != 1 || !descriptor[16])
        return false;

    uint8_t languages[4], string[128];
    if (control(host, port, device, packet, 0x0680, 0x0300, 0, languages, 4) != 4 ||
        languages[0] < 4 || languages[1] != 3)
        return false;
    const unsigned language = languages[2] | ((unsigned)languages[3] << 8);
    const unsigned value = 0x0300 | descriptor[16];
    if (!language || control(host, port, device, packet, 0x0680, value, language, string, 2) != 2)
        return false;
    const unsigned bytes = string[0];
    if (bytes < 4 || bytes > sizeof(string) || (bytes & 1) ||
        control(host, port, device, packet, 0x0680, value, language, string, bytes) != (int)bytes ||
        string[0] != bytes || string[1] != 3)
        return false;

    *length = bytes - 2;
    memcpy(serial, string + 2, *length);
    *route = ((unsigned)(host - controllers) << 24) | (port << 20);
    for (unsigned i = 0; i < disk->depth; ++i)
        *route |= disk->route[i].port << (4 * i);
    return true;
}

static bool suspend_halt(Controller *host, const UhciSuspend *saved)
{
    const BarePci device = host->device;
    if (bare_pci_read(device, 0) != saved->identity ||
        bare_pci_read(device, PCI_IO_BAR) != saved->bar || !(bare_pci_read(device, 4) & 1))
        return false;
    out16(host->io + COMMAND, 0);
    out16(host->io + INTERRUPT, 0);
    return wait_register(host, STATUS, HALTED, HALTED);
}

static bool suspend_dma_off(const Controller *host, const UhciSuspend *saved)
{
    if (bare_pci_read(host->device, 0) != saved->identity)
        return false;
    bare_pci_set_command(host->device, (uint16_t)bare_pci_read(host->device, 4) & ~4u);
    return !(bare_pci_read(host->device, 4) & 4);
}

void bare_s3_uhci_abort(void)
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
        bare_serial(clean ? "Fenix86: S3 uhci dma cleaned\n" :
                            "Fenix86: S3 uhci dma cleanup unconfirmed\n");
}

bool bare_s3_uhci_suspend(void)
{
    memset(suspended, 0, sizeof(suspended));
    for (unsigned i = 0; i < BARE_UHCI_STORAGE_TARGETS; ++i) {
        if (storage[i].host &&
            (storage[i].bot.status_endpoint || !bare_uhci_storage_revalidate(i)))
            return false;
    }
    for (unsigned i = 0; i < controller_count; ++i) {
        Controller *host = &controllers[i];
        if (!host->io)
            continue;
        const BarePci device = host->device;
        UhciSuspend *saved = &suspended[i];
        saved->identity = bare_pci_read(device, 0);
        saved->bar = bare_pci_read(device, PCI_IO_BAR);
        saved->command = (uint16_t)bare_pci_read(device, 4);
        if (!(saved->bar & 1) || (saved->bar & ~31u) != host->io ||
            !(saved->command & 1) || (in16(host->io + STATUS) & (HALTED | HOST_ERRORS)))
            return false;
    }
    for (unsigned i = 0; i < controller_count; ++i) {
        Controller *host = &controllers[i];
        if (!host->io)
            continue;
        UhciSuspend *saved = &suspended[i];
        saved->touched = true;
        const bool halted = suspend_halt(host, saved);
        const bool disabled = suspend_dma_off(host, saved);
        if (!halted || !disabled) {
            bare_s3_uhci_abort();
            bare_halt();
        }
        bare_serial("Fenix86: S3 uhci dma stopped\n");
    }
    return true;
}

static bool restore_host(Controller *host, const UhciSuspend *saved)
{
    const BarePci device = host->device;
    const unsigned base = host->io;
    if (bare_pci_read(device, 0) != saved->identity)
        return false;
    bare_pci_set_command(device, 0);
    bare_pci_write(device, PCI_IO_BAR, saved->bar);
    bare_pci_set_command(device, saved->command & ~4u);
    if (!suspend_dma_off(host, saved) || !suspend_halt(host, saved))
        return false;

    for (unsigned slot = 0; slot < INPUTS; ++slot)
        release[slot + 1] |= host->input[slot].device != 0;
    Dma *dma = host->dma;
    BulkDma *bulk = host->bulk;
    memset(dma, 0, sizeof(*dma));
    memset(bulk, 0, sizeof(*bulk));
    *host = (Controller){.dma = dma, .bulk = bulk};
    return start_controller(host, device, base);
}

bool bare_s3_uhci_resume(void)
{
    for (unsigned i = 0; i < controller_count; ++i) {
        if (suspended[i].touched && !restore_host(&controllers[i], &suspended[i]))
            return false;
    }
    for (unsigned i = 0; i < BARE_UHCI_STORAGE_TARGETS; ++i) {
        Storage *disk = &storage[i];
        if (!disk->host)
            continue;
        Controller *host = disk->host;
        const unsigned port = disk->root;
        *disk = (Storage){.generation = disk->generation, .pinned = disk->pinned};
        if ((in16(port_reg(host, port)) & (PORT_PRESENT | CONNECTED | LOW_SPEED)) !=
            (PORT_PRESENT | CONNECTED) || !attach_storage(disk, host, port, false))
            return false;
    }
    for (unsigned i = 0; i < controller_count; ++i) {
        if (suspended[i].touched)
            bare_serial("Fenix86: S3 uhci dma restored\n");
    }
    return true;
}
