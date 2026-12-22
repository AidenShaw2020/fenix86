/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "laptop/suspend.h"
#include "xhci.h"
#include "ethernet.h"
#include "usb_audio.h"
#include "usb_storage.h"
#include "usb_ncm.h"
#include "usb_rndis.h"
#include "usb_asix.h"
#include "usb_ax88179.h"
#include "usb_rtl8152.h"
#include "storage_pci.h"
#include "x86.h"
#include <string.h>

enum {
    HCSPARAMS1 = 0x04, HCSPARAMS2 = 0x08, HCCPARAMS1 = 0x10, HCCPARAMS2 = 0x1c,
    DBOFF = 0x14, RTSOFF = 0x18,
    USBCMD = 0, USBSTS = 4, PAGESIZE = 8, CRCR = 0x18,
    DCBAAP = 0x30, CONFIG = 0x38, PORTSC = 0x400, PORT_STRIDE = 16,
    ERSTSZ = 8, ERSTBA = 0x10, ERDP = 0x18,
    CMD_RUN = 1, CMD_RESET = 2, ST_HALTED = 1, ST_NOT_READY = 1 << 11,
    PORT_CONNECTED = 1, PORT_ENABLED = 2, PORT_RESET = 1 << 4,
    PORT_CONNECTION_CHANGED = 1 << 17,
    PORT_POWER = 1 << 9, PORT_PRESERVE = PORT_POWER | (3 << 14) | (7 << 25),
    RING_COUNT = 32, MAX_SCRATCHPADS = 64, MAX_SLOTS = 12, HID_REPORTS = 8,
    HUB_MAX_PORTS = 15, HUB_MAX_DEPTH = 5, HUB_STATUS_FALLBACK_US = 100000,
    HUB_PORT_CONNECTED = 1, HUB_PORT_ENABLED = 2, HUB_PORT_RESET = 0x10,
    HUB_PORT_LOW = 0x200, HUB_PORT_HIGH = 0x400, HUB_PORT_CHANGE = 1,
    HUB_FEATURE_RESET = 4, HUB_FEATURE_POWER = 8, HUB_FEATURE_C_CONNECTION = 16,
    HUB_FEATURE_C_LINK_STATE = 25, HUB_FEATURE_C_CONFIG_ERROR = 26,
    HUB_FEATURE_WARM_RESET = 28, HUB_FEATURE_C_WARM_RESET = 29,
    HUB_SS_LINK_MASK = 0x1e0, HUB_SS_LINK_U2 = 0x40, HUB_SS_LINK_INACTIVE = 0xc0,
    HUB_SS_LINK_COMPLIANCE = 0x140, HUB_SS_POWER = 0x200, HUB_SS_SPEED_MASK = 0x1c00,
    HUB_SS_C_CONFIG_ERROR = 0x80,
    HUB_SS_DESCRIPTOR = 0x2a, HUB_SS_DESCRIPTOR_BYTES = 12,
    SLOT_HUB = 1 << 26, SLOT_MTT = 1 << 25,
    HID_KEYBOARD = 0, HID_MOUSE, HID_COUNT,
    AUDIO_DEPTH = 16, AUDIO_FEEDBACK_DEPTH = 4,
    ECM_MAX_FRAME = 1518, ECM_BUFFER = 2048, ECM_STATUS_BYTES = 64,
    RNDIS_CONTROL_BYTES = 1024, RNDIS_KEEPALIVE_US = 5000000,
    USB_NET_NONE, USB_NET_ECM, USB_NET_NCM, USB_NET_RNDIS, USB_NET_ASIX, USB_NET_RTL8152, USB_NET_AX88179,
    TRB_NORMAL = 1, TRB_SETUP = 2, TRB_DATA = 3, TRB_STATUS = 4, TRB_ISOCH = 5, TRB_LINK = 6,
    TRB_ENABLE_SLOT = 9, TRB_DISABLE_SLOT = 10, TRB_ADDRESS_DEVICE = 11, TRB_CONFIGURE_ENDPOINT = 12,
    TRB_EVALUATE_CONTEXT = 13, TRB_RESET_ENDPOINT = 14, TRB_SET_DEQUEUE = 16, TRB_NOOP = 23,
    XHCI_SUCCESS = 1, XHCI_STALL = 6, XHCI_SHORT_PACKET = 13, XHCI_RING_UNDERRUN = 14, XHCI_RING_OVERRUN = 15,
    XHCI_MISSED_SERVICE = 23,
    TRB_TRANSFER_EVENT = 32, TRB_COMMAND_COMPLETE = 33,
};

typedef struct {
    uint64_t parameter;
    uint32_t status;
    uint32_t control;
} Trb;

typedef struct {
    uint64_t address;
    uint32_t size;
    uint32_t reserved;
} EventSegment;

typedef struct {
    unsigned root, route, depth, parent, port, speed, speed_id, translator;
    bool multi_tt;
} DevicePath;

typedef struct {
    unsigned id, index, cycle;
} Endpoint;

typedef struct {
    _Alignas(64) Trb control[RING_COUNT];
    _Alignas(64) uint32_t input[33 * 16], output[32 * 16];
    _Alignas(1024) uint8_t descriptor[1024];
    DevicePath path;
    unsigned slot, control_index, control_cycle, context_words;
    unsigned hub_ports, hub_next, usb_revision;
    uint8_t hub_sublinks[16];
    uint16_t hub_seen, hub_changes;
    Endpoint hub_status;
    Trb *hub_pending;
    uint64_t hub_poll_at, hub_connected_since[HUB_MAX_PORTS];
    bool hub_multi_tt, hub_extended_status;
} Device;

typedef struct {
    _Alignas(64) uint64_t dcbaa[MAX_SLOTS + 1];
    _Alignas(64) uint64_t scratchpad[MAX_SCRATCHPADS];
    _Alignas(64) Trb command[RING_COUNT];
    _Alignas(64) Trb event[RING_COUNT];
    _Alignas(64) Trb interrupt[HID_COUNT][RING_COUNT];
    _Alignas(64) Trb bulk[BARE_XHCI_STORAGE_TARGETS][2][RING_COUNT];
    _Alignas(64) Trb cbi[BARE_XHCI_STORAGE_TARGETS][RING_COUNT];
    _Alignas(64) Trb net_ring[2][RING_COUNT], net_status[RING_COUNT];
    _Alignas(64) uint8_t net_notification[ECM_STATUS_BYTES];
    _Alignas(4096) uint8_t net_data[3 * BARE_NCM_NTB_BYTES];
    _Alignas(64) Trb audio[RING_COUNT];
    _Alignas(512) int16_t audio_pcm[RING_COUNT - 1][256];
    _Alignas(64) Trb audio_feedback[RING_COUNT];
    _Alignas(1024) uint8_t audio_feedback_data[RING_COUNT - 1][BARE_UAC2_CAPTURE_BYTES];
    _Alignas(64) Trb hub_status[MAX_SLOTS][RING_COUNT];
    _Alignas(64) uint8_t hub_reports[MAX_SLOTS][(HUB_MAX_PORTS + 8) / 8];
    _Alignas(64) EventSegment segment;
    _Alignas(64) uint8_t report[HID_COUNT][BARE_USB_KEYBOARD_BYTES];
    Device devices[MAX_SLOTS];
    _Alignas(4096) uint8_t bounce[BARE_XHCI_STORAGE_TARGETS][2 * BARE_USB_SUPER_READ_BYTES];
    _Alignas(4096) uint8_t pages[MAX_SCRATCHPADS][4096];
} Dma;

_Static_assert(sizeof(Trb) == 16 && sizeof(EventSegment) == 16, "xHCI ring entry size");
static _Alignas(4096) Dma dma;

typedef struct {
    volatile uint32_t *doorbell, *interrupter;
    volatile uint32_t *cap, *op;
    uint32_t hcc;
    unsigned ports, slots;
    unsigned command, command_cycle, event, event_cycle, slot;
    bool wants[HID_COUNT], want_audio, want_network, running, rescan;
    bool visited[256];
    uint64_t next_scan;
} Controller;
static Controller host;
static BarePci host_pci;

typedef struct {
    Trb *pending;
    unsigned slot;
    Endpoint endpoint;
    unsigned length, kind;
    BareUsbMouseLayout mouse;
    bool received, release;
    uint8_t reports[HID_REPORTS][BARE_USB_KEYBOARD_BYTES];
    unsigned read, write;
} Hid;
static Hid hid[HID_COUNT];
typedef struct {
    volatile uint32_t *port;
    unsigned slot, max_lun, transfer_limit;
    Endpoint bulk[2], cbi;
    BareUsbBot bot;
    uint32_t generation;
    bool failed, pinned;
} Storage;
static Storage storage[BARE_XHCI_STORAGE_TARGETS];
static unsigned storage_limit;
static bool storage_hotplug, storage_floppy;
static uint32_t storage_generation;

static struct {
    Endpoint ep[2], status;
    Trb *pending[2], *tx_zero, *status_pending;
    unsigned slot, received, max_frame, packet, control, status_bytes;
    uint8_t mac[6];
    BareNcm ncm;
    BareUsbNetRx rx;
    BareAsixRx asix_rx;
    uint64_t link_poll_at;
    uint16_t asix_medium, ax88179_medium;
    unsigned tx_waiting;
    uint8_t tx_waiting_frame[BARE_ASIX_MAX_FRAME];
    unsigned rx_index, protocol;
    uint32_t rndis_request;
    uint64_t rndis_keepalive;
    bool bound, failed, link_down, speed_payload, rndis_pending, realtek_gigabit;
} net;

typedef struct {
    uint8_t descriptor[18], serial[126];
    unsigned length;
    uint32_t route;
} XhciDeviceIdentity;

static struct {
    XhciDeviceIdentity device;
    unsigned protocol;
    bool valid;
} network_identity;

static struct {
    XhciDeviceIdentity device;
    bool valid;
} audio_identity;

static struct {
    Endpoint endpoint;
    unsigned slot, pending, completed;
    Endpoint feedback;
    unsigned feedback_pending, feedback_completed, phase;
    unsigned version, interval, feedback_payload, sample_bytes, frames, capacity_frames;
    unsigned feedback_frame_bytes, feedback_interval, feedback_samples, feedback_intervals;
    uint32_t feedback_rate;
    uint64_t feedback_deadline;
    bool failed, playing;
} audio;

_Static_assert(sizeof(dma.audio_pcm[0]) >= BARE_UAC1_MAX_FRAMES * 2 * sizeof(int32_t),
               "USB PCM packet capacity");

static void transfer_completion(const Trb *event);
static void hid_completion(const Trb *event);
static void hid_disconnect(Hid *device);
static void hub_delay(unsigned us);

#define REG(base, offset) ((base)[(offset) / 4])

uintptr_t bare_xhci_base(BarePci device, bool high_mmio)
{
    if (((bare_pci_read(device, 8) >> 8) & 255) != 0x30)
        return 0;
    uintptr_t base = bare_pci_mmio(device, 0x10, 4096, high_mmio);
    uintptr_t max = high_mmio && sizeof(uintptr_t) == 8 ?
                    (uintptr_t)((UINT64_C(1) << 47) - 1) : UINT32_MAX;
    return base <= max - (BARE_XHCI_MMIO_BYTES - 1) ? base : 0;
}

static bool wait_bits(volatile uint32_t *reg, uint32_t mask, uint32_t value)
{
    uint64_t end = bare_time_us() + 1000000;
    do {
        if ((*reg & mask) == value)
            return true;
        cpu_pause();
    } while (bare_time_us() < end);
    return false;
}

static void address64(volatile uint32_t *reg, uint64_t value)
{
    reg[0] = (uint32_t)value;
    reg[1] = (uint32_t)(value >> 32);
}

static void publish_trb(volatile Trb *slot, Trb value)
{
    slot->parameter = value.parameter;
    slot->status = value.status;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    slot->control = value.control;
}

static bool legacy_support(volatile uint32_t *cap, uint32_t hcc, unsigned *legacy)
{
    *legacy = 0;
    unsigned offset = (hcc >> 16) * 4;
    while (offset >= 0x20 && offset <= BARE_XHCI_MMIO_BYTES - 8) {
        uint32_t header = REG(cap, offset);
        if ((header & 255) == 1) {
            *legacy = offset;
            return true;
        }
        unsigned next = ((header >> 8) & 255) * 4;
        if (!next)
            return true;
        offset += next;
    }
    return offset == 0;
}

static void request_ownership(volatile uint32_t *cap, unsigned offset)
{
    /* Write only the OS-owned byte. Firmware may concurrently drop BIOS ownership. */
    volatile uint8_t *os = (volatile uint8_t *)cap + offset + 3;
    *os |= 1;
}

volatile uint32_t *bare_xhci_request_early(BarePci device, uintptr_t base)
{
    /* Cherry Trail firmware services the ownership request only before
     * ExitBootServices. Leave legacy SMIs and the running controller alone. */
    if (bare_pci_read(device, 0) != UINT32_C(0x22b58086) ||
        !(bare_pci_read(device, 4) & 2) || !base)
        return NULL;
    volatile uint32_t *cap = (void *)base;
    unsigned offset;
    uint32_t first = REG(cap, 0);
    if ((first >> 16) < 0x0100 || (first >> 16) > 0x0200 ||
        (first & 255) < 0x20 || (first & 3) ||
        !legacy_support(cap, REG(cap, HCCPARAMS1), &offset) ||
        !offset || !(REG(cap, offset) & (1u << 16)))
        return NULL;
    request_ownership(cap, offset);
    return &REG(cap, offset);
}

static bool firmware_handoff(volatile uint32_t *cap, uint32_t hcc)
{
    unsigned offset;
    if (!legacy_support(cap, hcc, &offset))
        return false;
    if (offset) {
        request_ownership(cap, offset);
        if (!wait_bits(&REG(cap, offset), (1u << 16) | (1u << 24), 1u << 24))
            return false;
        REG(cap, offset + 4) = 0; /* Disable legacy USB SMIs. */
    }
    return true;
}

static bool take_event(Controller *hc, Trb *event)
{
    const volatile Trb *entry = &dma.event[hc->event];
    if ((entry->control & 1) != hc->event_cycle)
        return false;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    *event = (Trb){entry->parameter, entry->status, entry->control};
    hc->event = (hc->event + 1) % RING_COUNT;
    if (!hc->event)
        hc->event_cycle ^= 1;
    address64(&REG(hc->interrupter, ERDP), (uintptr_t)&dma.event[hc->event] | 8);
    return true;
}

static bool wait_event(Controller *hc, unsigned type, uintptr_t trb, unsigned control_slot, Trb *event)
{
    uint64_t end = bare_time_us() + 1000000;
    do {
        if (take_event(hc, event)) {
            if ((event->control >> 10 & 63) == type) {
                if (event->parameter == trb)
                    return true;
                if (control_slot && (event->control >> 24) == control_slot &&
                    ((event->control >> 16) & 31) == 1 && (event->status >> 24) != 1)
                    return true; /* EP0 can fail before its Status Stage TRB. */
            }
            transfer_completion(event);
        }
        cpu_pause();
    } while (bare_time_us() < end);
    return false;
}

static bool command(Controller *hc, unsigned type, uintptr_t input, uint32_t bits, Trb *event)
{
    Trb *trb = &dma.command[hc->command++];
    unsigned cycle = hc->command_cycle;
    if (hc->command == RING_COUNT - 1) {
        publish_trb(&dma.command[hc->command],
                    (Trb){(uintptr_t)dma.command, 0, (TRB_LINK << 10) | 2 | cycle});
        hc->command = 0;
        hc->command_cycle ^= 1;
    }
    publish_trb(trb, (Trb){input, 0, (type << 10) | bits | cycle});
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(hc->doorbell, 0) = 0;
    return wait_event(hc, TRB_COMMAND_COMPLETE, (uintptr_t)trb, 0, event) &&
           (event->status >> 24) == 1;
}

typedef struct {
    volatile const uint32_t *psi;
    unsigned count, major, minor, slot_type;
    bool valid;
} PortProtocol;

static PortProtocol port_protocol(const Controller *hc, unsigned port)
{
    volatile const uint32_t *cap = hc->cap;
    unsigned offset = (hc->hcc >> 16) * 4;
    while (offset && offset <= BARE_XHCI_MMIO_BYTES - 4) {
        const uint32_t header = REG(cap, offset);
        const unsigned next = ((header >> 8) & 255) * 4;
        if ((header & 255) == 2 && offset <= BARE_XHCI_MMIO_BYTES - 16 &&
            REG(cap, offset + 4) == UINT32_C(0x20425355)) {
            const uint32_t range = REG(cap, offset + 8);
            const unsigned first = range & 255, ports = (range >> 8) & 255;
            if (first && port >= first && port - first < ports) {
                const unsigned count = range >> 28;
                const unsigned bytes = 16 + 4 * count;
                return (PortProtocol){
                    .psi = cap + (offset + 16) / 4, .count = count,
                    .major = header >> 24, .minor = (header >> 16) & 255,
                    .slot_type = REG(cap, offset + 12) & 31,
                    .valid = bytes <= BARE_XHCI_MMIO_BYTES - offset && (!next || next >= bytes),
                };
            }
        }
        if (!next)
            break;
        offset += next;
    }
    /* Preserve default USB 2.0/3.0 mappings when firmware exposes no table. */
    return (PortProtocol){.valid = true};
}

static uint64_t sublink_rate(uint32_t attribute)
{
    static const uint32_t units[] = {1, 1000, 1000000, 1000000000};
    return (uint64_t)(attribute >> 16) * units[(attribute >> 4) & 3];
}

static unsigned psi_speed(unsigned major, uint32_t psi)
{
    const uint64_t rate = sublink_rate(psi);
    const unsigned link = (psi >> 14) & 3;
    if (major == 3) {
        const uint64_t super = UINT64_C(5000000000);
        return (link == 0 && rate == super) || (link == 1 && rate >= super) ?
               BARE_BOT_SUPER_SPEED : 0;
    }
    if (major != 2 || link)
        return 0;
    switch (rate) {
    case 1500000: return 2;
    case 12000000: return BARE_BOT_FULL_SPEED;
    case 480000000: return BARE_BOT_HIGH_SPEED;
    default: return 0;
    }
}

static unsigned protocol_speed(PortProtocol protocol, unsigned id)
{
    if (!protocol.valid || !id || id > 15)
        return 0;
    if (!protocol.count) {
        if (!protocol.major)
            return id <= BARE_BOT_SUPER_SPEED ? id : 0;
        if (protocol.major == 2)
            return id <= BARE_BOT_HIGH_SPEED ? id : 0;
        if (protocol.major != 3)
            return 0;
        if (id == 4 || (id == 5 && protocol.minor >= 0x10) ||
            ((id == 6 || id == 7) && protocol.minor >= 0x20))
            return BARE_BOT_SUPER_SPEED;
        return 0;
    }
    for (unsigned i = 0; i < protocol.count; ++i) {
        const uint32_t rx = protocol.psi[i];
        if ((rx & 15) != id)
            continue;
        const unsigned type = (rx >> 6) & 3;
        const unsigned speed = psi_speed(protocol.major, rx);
        if (!type)
            return speed;
        if (type != 2 || protocol.major != 3 || i + 1 == protocol.count)
            return 0;
        const uint32_t tx = protocol.psi[i + 1];
        return (tx & 0xcf) == (0xc0 | id) && psi_speed(protocol.major, tx) == speed ?
               speed : 0;
    }
    return 0;
}

static unsigned legacy_speed_id(PortProtocol protocol, unsigned speed)
{
    if (!protocol.valid)
        return 0;
    if (!protocol.count)
        return protocol_speed(protocol, speed) == speed ? speed : 0;
    for (unsigned i = 0; i < protocol.count; ++i) {
        const uint32_t psi = protocol.psi[i];
        /* A standard downstream status names a USB speed, not a local PSI ID. */
        if (!(psi & 0xc0c0) && (psi & 15) && psi_speed(protocol.major, psi) == speed)
            return psi & 15;
    }
    return 0;
}

static Trb *control_cell(Device *dev, unsigned *cycle)
{
    *cycle = dev->control_cycle;
    Trb *cell = &dev->control[dev->control_index++];
    if (dev->control_index == RING_COUNT - 1) {
        publish_trb(&dev->control[dev->control_index],
                    (Trb){(uintptr_t)dev->control, 0, (TRB_LINK << 10) | 2 | *cycle});
        dev->control_index = 0;
        dev->control_cycle ^= 1;
    }
    return cell;
}

static unsigned control_result(Controller *hc, Device *dev, uint32_t request, unsigned index,
                               unsigned length, unsigned *actual)
{
    if (length > sizeof(dev->descriptor))
        return 0;
    const bool in = (request & 0x80) != 0;
    unsigned setup_cycle, cycle;
    Trb *setup = control_cell(dev, &setup_cycle);
    Trb *data = NULL;
    if (length) {
        data = control_cell(dev, &cycle);
        publish_trb(data, (Trb){(uintptr_t)dev->descriptor, length,
                                ((unsigned)in << 16) | (TRB_DATA << 10) | cycle |
                                (actual ? (1u << 5) | (1u << 2) : 0)});
    }
    Trb *status = control_cell(dev, &cycle);
    publish_trb(status, (Trb){0, 0, (!length || !in ? (1u << 16) : 0) |
                              (1u << 5) | (TRB_STATUS << 10) | cycle});
    publish_trb(setup, (Trb){request | ((uint64_t)index << 32) | ((uint64_t)length << 48),
                            8, ((length ? (in ? 3u : 2u) : 0u) << 16) | (1u << 6) |
                            (TRB_SETUP << 10) | setup_cycle});
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(hc->doorbell, dev->slot * 4) = 1;
    Trb event;
    if (actual && data) {
        if (!wait_event(hc, TRB_TRANSFER_EVENT, (uintptr_t)data, dev->slot, &event))
            return 0;
        const unsigned code = event.status >> 24, residue = event.status & 0xffffffu;
        if (event.parameter != (uintptr_t)data || (code != XHCI_SUCCESS && code != XHCI_SHORT_PACKET))
            return code;
        *actual = residue <= length ? length - residue : 0;
    }
    return wait_event(hc, TRB_TRANSFER_EVENT, (uintptr_t)status, dev->slot, &event) ?
           event.status >> 24 : 0;
}

static bool control_transfer(Controller *hc, Device *dev, uint32_t request, unsigned index,
                             unsigned length)
{
    return control_result(hc, dev, request, index, length, NULL) == XHCI_SUCCESS;
}

static bool recover_control_stall(Controller *hc, Device *dev)
{
    /* EP0's next Setup clears the device-side stall. Recover its host ring. */
    const unsigned target = (dev->slot << 24) | (1u << 16);
    const uintptr_t next = (uintptr_t)&dev->control[dev->control_index] | dev->control_cycle;
    Trb event;
    return command(hc, TRB_RESET_ENDPOINT, 0, target, &event) &&
           command(hc, TRB_SET_DEQUEUE, next, target, &event);
}

static bool optional_control(Controller *hc, Device *dev, uint32_t request, unsigned index,
                             unsigned length, bool *accepted)
{
    const unsigned result = control_result(hc, dev, request, index, length, NULL);
    *accepted = result == XHCI_SUCCESS;
    return *accepted || (result == XHCI_STALL && recover_control_stall(hc, dev));
}

static Device *endpoint_zero(Controller *hc, DevicePath path, PortProtocol protocol, unsigned context_words,
                             bool *address_failed)
{
    *address_failed = false;
    Trb event;
    if (!command(hc, TRB_ENABLE_SLOT, 0, protocol.slot_type << 16, &event))
        return NULL;
    unsigned slot = hc->slot = event.control >> 24;
    if (!slot || slot > hc->slots)
        return NULL;

    Device *dev = &dma.devices[slot - 1];
    memset(dev, 0, sizeof(*dev));
    dev->slot = slot;
    dev->path = path;
    dev->context_words = context_words;
    dev->control_cycle = 1;
    dma.dcbaa[slot] = (uintptr_t)dev->output;
    dev->input[1] = 3; /* Add Slot and EP0 contexts. */
    uint32_t *slot_context = dev->input + context_words;
    unsigned speed = path.speed;
    slot_context[0] = (1u << 27) | (path.speed_id << 20) | path.route | (path.multi_tt ? SLOT_MTT : 0);
    slot_context[1] = path.root << 16;
    slot_context[2] = path.translator;
    uint32_t *ep = slot_context + context_words;
    unsigned packet = speed >= 4 ? 512 : (speed == 3 ? 64 : 8);
    uint64_t dequeue = (uintptr_t)dev->control | 1;
    ep[1] = (packet << 16) | (4u << 3) | (3u << 1);
    ep[2] = (uint32_t)dequeue;
    ep[3] = (uint32_t)(dequeue >> 32);
    ep[4] = 8;
    if (!command(hc, TRB_ADDRESS_DEVICE, (uintptr_t)dev->input, slot << 24, &event)) {
        *address_failed = true;
        return NULL;
    }
    /* An enhanced-speed notification may update the reported ID at address time. */
    const unsigned actual_speed_id = (dev->output[0] >> 20) & 15;
    if (protocol_speed(protocol, actual_speed_id) != speed)
        return NULL;
    dev->path.speed_id = actual_speed_id;
    /* At full speed only the first eight bytes fit the initial EP0
     * context. Learn bMaxPacketSize0 before fetching the whole descriptor. */
    if (!control_transfer(hc, dev, 0x01000680, 0, speed == 1 ? 8 : 18) || dev->descriptor[0] != 18 ||
        dev->descriptor[1] != 1)
        return NULL;
    dev->usb_revision = dev->descriptor[2] | (unsigned)dev->descriptor[3] << 8;
    if (speed == 1 && dev->descriptor[7] != 8) {
        packet = dev->descriptor[7];
        if (packet != 16 && packet != 32 && packet != 64)
            return NULL;
        dev->input[1] = 2;
        ep[1] = (ep[1] & 0xffff) | (packet << 16);
        if (!command(hc, TRB_EVALUATE_CONTEXT, (uintptr_t)dev->input, slot << 24, &event))
            return NULL;
    }
    if (speed == 1 && (!control_transfer(hc, dev, 0x01000680, 0, 18) ||
                       dev->descriptor[0] != 18 || dev->descriptor[1] != 1 ||
                       dev->descriptor[7] != packet))
        return NULL;
    return dev;
}

static unsigned port_speed(volatile uint32_t *sc)
{
    uint32_t state = *sc;
    if (!(state & PORT_ENABLED)) {
        *sc = (state & PORT_PRESERVE) | PORT_RESET;
        if (!wait_bits(sc, PORT_RESET | PORT_ENABLED, PORT_ENABLED))
            return 0;
        state = *sc;
    }
    /* Allow reset recovery before the first control transaction. */
    if (((state >> 10) & 15) == 1) {
        const uint64_t start = bare_time_us();
        while (bare_time_us() - start < 15000)
            cpu_pause();
        state = *sc;
        if (!(state & PORT_ENABLED))
            return 0;
    }
    return (state >> 10) & 15;
}

static Trb *queue_transfer(Endpoint *ep, Trb ring[RING_COUNT], void *buffer, unsigned length,
                           uint32_t control)
{
    Trb *trb = &ring[ep->index++];
    unsigned cycle = ep->cycle;
    if (ep->index == RING_COUNT - 1) {
        publish_trb(&ring[ep->index], (Trb){(uintptr_t)ring, 0, (TRB_LINK << 10) | 2 | cycle});
        ep->index = 0;
        ep->cycle ^= 1;
    }
    publish_trb(trb, (Trb){(uintptr_t)buffer, length, control | (1u << 5) | cycle});
    return trb;
}

static void queue_report(Hid *device)
{
    unsigned kind = device->kind;
    device->pending = queue_transfer(&device->endpoint, dma.interrupt[kind],
                                     dma.report[kind], device->length, (TRB_NORMAL << 10) | (1u << 2));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(host.doorbell, device->slot * 4) = device->endpoint.id;
}

static unsigned get_configuration(Controller *hc, Device *dev, unsigned index)
{
    const unsigned request = 0x02000680 | (index << 16);
    if (!control_transfer(hc, dev, request, 0, 9) ||
        dev->descriptor[0] != 9 || dev->descriptor[1] != 2)
        return 0;
    unsigned total = dev->descriptor[2] | (unsigned)dev->descriptor[3] << 8;
    if (total < 9 || total > sizeof(dev->descriptor) ||
        !control_transfer(hc, dev, request, 0, total))
        return 0;
    return dev->descriptor[5] ? total : 0;
}

static void prepare_endpoint(Device *dev, Trb *ring, unsigned id, unsigned type,
                             unsigned packet, unsigned interval, unsigned periodic_bytes)
{
    dev->input[1] |= 1 | (UINT32_C(1) << id);
    uint32_t *slot = dev->input + dev->context_words;
    if ((slot[0] >> 27) < id)
        slot[0] = (slot[0] & ((UINT32_C(1) << 27) - 1)) | (id << 27);
    uint32_t *ep = slot + id * dev->context_words;
    uint64_t dequeue = (uintptr_t)ring | 1;
    ep[0] = interval << 16;
    ep[1] = (packet << 16) | (type << 3) | (3u << 1);
    ep[2] = (uint32_t)dequeue;
    ep[3] = (uint32_t)(dequeue >> 32);
    ep[4] = (periodic_bytes << 16) | (periodic_bytes ? periodic_bytes : packet);
}

typedef struct {
    unsigned control, data, alternate, mac_string, max_frame;
    unsigned status_number, status_packet, status_interval, status_bytes, status_burst, ncm_capabilities;
    BareUsbBulkEndpoint bulk[2];
    unsigned protocol;
    bool ncm_descriptor, realtek_gigabit;
} UsbNetworkDescription;

static bool vendor_network_description(const uint8_t *config, unsigned total, unsigned speed,
                                       unsigned protocol, bool gigabit, UsbNetworkDescription *out)
{
    const bool super = speed >= BARE_BOT_SUPER_SPEED;
    if (super ? !gigabit && protocol != USB_NET_AX88179 : (speed != BARE_BOT_FULL_SPEED && speed != BARE_BOT_HIGH_SPEED))
        return false;
    bool vendor = false;
    UsbNetworkDescription candidate = {
        .protocol = protocol,
        .realtek_gigabit = gigabit,
        .max_frame = protocol == USB_NET_ASIX ? BARE_ASIX_MAX_FRAME :
                     protocol == USB_NET_AX88179 ? BARE_AX88179_MAX_FRAME : BARE_RTL8152_MAX_FRAME,
    };
    for (unsigned offset = 9; offset + 2 <= total;) {
        const uint8_t *d = config + offset;
        if (d[0] < 2 || d[0] > total - offset)
            return false;
        if (d[1] == 4) {
            if (d[0] < 9)
                return false;
            vendor = !d[3] && d[5] == 0xff &&
                     (protocol != USB_NET_AX88179 || (d[6] == 0xff && d[7] == 0));
            memset(candidate.bulk, 0, sizeof(candidate.bulk));
        } else if (vendor && d[1] == 5) {
            if (d[0] < 7)
                return false;
            if ((d[3] & 3) == 2) {
                const unsigned number = d[2] & 15, packet = d[4] | (unsigned)d[5] << 8;
                BareUsbBulkEndpoint *ep = &candidate.bulk[d[2] >> 7];
                if (!number || (d[2] & 0x70) || ep->number ||
                    packet != (super ? 1024u : speed == BARE_BOT_HIGH_SPEED ? 512u : 64u))
                    return false;
                *ep = (BareUsbBulkEndpoint){.number = number, .packet = packet};
                if (super) {
                    const uint8_t *companion = d + d[0];
                    if (total - offset - d[0] < 6 || companion[0] != 6 || companion[1] != 0x30 ||
                        companion[2] > 15 || companion[3] > 16 || companion[4] || companion[5])
                        return false;
                    ep->burst = companion[2];
                }
                if (candidate.bulk[0].number && candidate.bulk[1].number) {
                    *out = candidate;
                    return true;
                }
            }
        }
        offset += d[0];
    }
    return false;
}

static bool network_description(const uint8_t *config, unsigned total, unsigned speed,
                            UsbNetworkDescription *ecm)
{
    const bool super = speed >= BARE_BOT_SUPER_SPEED;
    if (!super && speed != BARE_BOT_FULL_SPEED && speed != BARE_BOT_HIGH_SPEED)
        return false;
    UsbNetworkDescription match = {.data = 256};
    bool control = false;
    for (unsigned offset = 9; offset + 2 <= total;) {
        const uint8_t *d = config + offset;
        unsigned length = d[0];
        if (length < 2 || length > total - offset)
            return false;
        if (d[1] == 4) {
            if (length < 9)
                return false;
            if (match.data != 256 && (match.mac_string || match.protocol == USB_NET_RNDIS))
                break;
            const bool cdc = d[5] == 2 && (d[6] == 6 || d[6] == 0x0d) && !d[7];
            const bool rndis = (d[5] == 0xe0 && d[6] == 1 && d[7] == 3) ||
                               (d[5] == 2 && d[6] == 2 && d[7] == 0xff);
            control = !d[3] && (cdc || rndis);
            match = (UsbNetworkDescription){.control = d[2], .data = 256,
                        .protocol = rndis ? USB_NET_RNDIS : d[6] == 0x0d ? USB_NET_NCM : USB_NET_ECM};
        } else if (control && d[1] == 0x24 && length >= 3) {
            if (d[2] == 6 && length == 5 && d[3] == match.control && d[4] != d[3])
                match.data = d[4];
            if (d[2] == 15 && length == 13) {
                match.mac_string = d[3];
                match.max_frame = d[8] | (unsigned)d[9] << 8;
            }
            if (d[2] == 0x1a && length == 6 && d[4] == 1) {
                match.ncm_descriptor = true;
                match.ncm_capabilities = d[5];
            }
        } else if (control && d[1] == 5 && length >= 7 && (d[2] & 0xf0) == 0x80 &&
                   (d[2] & 15) && (d[3] & 3) == 3 && d[6]) {
            const unsigned packet = d[4] | (unsigned)d[5] << 8;
            unsigned interval_bytes = packet, burst = 0;
            if (super) {
                const uint8_t *companion = d + length;
                if (packet > 1024 || d[6] > 16 || total - offset - length < 6 ||
                    companion[0] != 6 || companion[1] != 0x30 || companion[2] > 15 ||
                    companion[3])
                    return false;
                burst = companion[2];
                interval_bytes = companion[4] | (unsigned)companion[5] << 8;
                if (interval_bytes < 8 || interval_bytes > ECM_STATUS_BYTES ||
                    interval_bytes > packet * (burst + 1))
                    return false;
            }
            if (packet >= 8 && interval_bytes <= ECM_STATUS_BYTES &&
                (speed == BARE_BOT_FULL_SPEED || d[6] <= 16)) {
                match.status_number = d[2] & 15;
                match.status_packet = packet;
                match.status_bytes = interval_bytes;
                match.status_burst = burst;
                if (speed != BARE_BOT_FULL_SPEED)
                    match.status_interval = d[6] - 1;
                else {
                    unsigned exponent = 0;
                    for (unsigned frames = d[6]; frames > 1; frames >>= 1)
                        ++exponent;
                    match.status_interval = exponent + 3;
                }
            }
        }
        offset += length;
    }
    if (match.data == 256)
        return false;
    if (match.protocol == USB_NET_RNDIS) {
        if (!match.status_number)
            return false;
        match.max_frame = ECM_MAX_FRAME;
    } else {
        if (!match.mac_string || match.max_frame < 1514 ||
            (match.protocol == USB_NET_NCM && !match.ncm_descriptor))
            return false;
        if (match.max_frame > ECM_MAX_FRAME)
            match.max_frame = ECM_MAX_FRAME;
    }

    bool data = false;
    for (unsigned offset = 9; offset + 2 <= total;) {
        const uint8_t *d = config + offset;
        const unsigned length = d[0];
        if (length < 2 || length > total - offset)
            return false;
        if (d[1] == 4) {
            if (length < 9)
                return false;
            data = d[2] == match.data && (d[3] || match.protocol == USB_NET_RNDIS) &&
                   d[4] == 2 && d[5] == 10 && !d[6] && d[7] == (match.protocol == USB_NET_NCM);
            match.alternate = d[3];
            memset(match.bulk, 0, sizeof(match.bulk));
        } else if (data && d[1] == 5) {
            if (length < 7 || (d[3] & 3) != 2 || (d[2] & 0x70) || !(d[2] & 15))
                return false;
            BareUsbBulkEndpoint *ep = &match.bulk[d[2] >> 7];
            unsigned packet = d[4] | (unsigned)d[5] << 8;
            if (ep->number || (super ? packet != 1024 :
                               speed == BARE_BOT_HIGH_SPEED ? packet != 512 :
                               (packet != 8 && packet != 16 && packet != 32 && packet != 64)))
                return false;
            ep->number = d[2] & 15;
            ep->packet = packet;
            if (super) {
                const uint8_t *companion = d + length;
                if (total - offset - length < 6 || companion[0] != 6 ||
                    companion[1] != 0x30 || companion[2] > 15 || companion[3] > 16 ||
                    companion[4] || companion[5])
                    return false;
                ep->burst = companion[2];
            }
            if (match.bulk[0].number && match.bulk[1].number) {
                *ecm = match;
                return true;
            }
        }
        offset += length;
    }
    return false;
}

static unsigned hex_digit(unsigned c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    c |= 0x20;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : 16;
}

static bool network_address(Controller *hc, Device *dev, unsigned string, uint8_t mac[6])
{
    unsigned actual;
    if (control_result(hc, dev, 0x03000680, 0, 4, &actual) != XHCI_SUCCESS || actual != 4 ||
        dev->descriptor[0] < 4 || dev->descriptor[1] != 3)
        return false;
    const unsigned lang = dev->descriptor[2] | (unsigned)dev->descriptor[3] << 8;
    if (control_result(hc, dev, 0x03000680 | (string << 16), lang, 26, &actual) != XHCI_SUCCESS ||
        actual != 26 || dev->descriptor[0] != 26 || dev->descriptor[1] != 3)
        return false;
    unsigned nonzero = 0;
    for (unsigned i = 0; i < 6; ++i) {
        const uint8_t *d = dev->descriptor + 2 + i * 4;
        const unsigned hi = hex_digit(d[0]), lo = hex_digit(d[2]);
        if (d[1] || d[3] || hi > 15 || lo > 15)
            return false;
        nonzero |= mac[i] = (uint8_t)((hi << 4) | lo);
    }
    return nonzero && !(mac[0] & 1);
}

static bool configure_ncm(Controller *hc, Device *dev, const UsbNetworkDescription *usb, BareNcm *ncm)
{
    unsigned actual;
    if (control_result(hc, dev, 0x80a1, usb->control, 28, &actual) != XHCI_SUCCESS ||
        actual != 28 || !bare_ncm_parameters(ncm, dev->descriptor, usb->max_frame))
        return false;
    const unsigned cap = usb->ncm_capabilities;
    if ((ncm->select_ntb16 && !control_transfer(hc, dev, 0x8421, usb->control, 0)) ||
        ((cap & 0x10) && !control_transfer(hc, dev, 0x8a21, usb->control, 0)))
        return false;

    const unsigned bytes = ncm->in_bytes;
    const bool count = (cap & 0x20) != 0;
    memset(dev->descriptor, 0, 8);
    dev->descriptor[0] = (uint8_t)bytes;
    dev->descriptor[1] = (uint8_t)(bytes >> 8);
    if (count) {
        dev->descriptor[4] = (uint8_t)BARE_USB_NET_RX_FRAMES;
        dev->descriptor[5] = (uint8_t)(BARE_USB_NET_RX_FRAMES >> 8);
    }
    return control_transfer(hc, dev, 0x8621, usb->control, count ? 8 : 4);
}

static void network_carrier(bool down)
{
    if (net.link_down == down)
        return;
    net.link_down = down;
    if (down) {
        net.received = 0;
        net.tx_waiting = 0;
    }
    if (net.protocol == USB_NET_ASIX) {
        if (down)
            net.asix_rx.tail = net.asix_rx.tail_bytes = 0;
        bare_serial(down ? "Fenix86: USB AX88772 link down\n" : "Fenix86: USB AX88772 link up\n");
    } else if (net.protocol == USB_NET_RTL8152) {
        if (net.realtek_gigabit)
            bare_serial(down ? "Fenix86: USB RTL8153 link down\n" : "Fenix86: USB RTL8153 link up\n");
        else
            bare_serial(down ? "Fenix86: USB RTL8152 link down\n" : "Fenix86: USB RTL8152 link up\n");
    } else if (net.protocol == USB_NET_AX88179)
        bare_serial(down ? "Fenix86: USB AX88179 link down\n" : "Fenix86: USB AX88179 link up\n");
    else if (net.protocol == USB_NET_RNDIS)
        bare_serial(down ? "Fenix86: USB RNDIS link down\n" : "Fenix86: USB RNDIS link up\n");
    else if (net.protocol == USB_NET_NCM)
        bare_serial(down ? "Fenix86: USB CDC NCM link down\n" : "Fenix86: USB CDC NCM link up\n");
    else
        bare_serial(down ? "Fenix86: USB CDC ECM link down\n" : "Fenix86: USB CDC ECM link up\n");
}

static unsigned rndis_get(Controller *hc, Device *dev, unsigned control)
{
    unsigned actual = 0;
    unsigned code = control_result(hc, dev, 0x01a1, control, RNDIS_CONTROL_BYTES, &actual);
    if (code == XHCI_STALL)
        recover_control_stall(hc, dev);
    return code == XHCI_SUCCESS ? actual : 0;
}

static bool rndis_indication(const uint8_t *data, unsigned bytes)
{
    if (bytes < 20 || bare_rndis_read(data) != BARE_RNDIS_INDICATE ||
        bare_rndis_read(data + 4) < 20 || bare_rndis_read(data + 4) > bytes)
        return false;
    const unsigned status = bare_rndis_read(data + 8);
    if (net.slot && net.protocol == USB_NET_RNDIS && (status == 0x4001000b || status == 0x4001000c))
        network_carrier(status == 0x4001000c);
    return true;
}

static bool rndis_exchange(Controller *hc, Device *dev, unsigned control,
                           unsigned type, unsigned length, unsigned minimum)
{
    uint8_t *data = dev->descriptor;
    uint32_t request = ++net.rndis_request;
    bare_rndis_write(data, type);
    bare_rndis_write(data + 4, length);
    bare_rndis_write(data + 8, request);
    if (!control_transfer(hc, dev, 0x0021, control, length))
        return false;

    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        unsigned actual = rndis_get(hc, dev, control);
        if (!actual)
            return false;
        if (bare_rndis_response(data, actual, minimum, request, type))
            return true;
        if (!rndis_indication(data, actual) && (actual != 1 || data[0]))
            return false;
        const uint64_t next = bare_time_us() + 1000;
        while (bare_time_us() < next)
            cpu_pause();
    }
    return false;
}

static bool configure_rndis(Controller *hc, Device *dev, unsigned control,
                            unsigned packet, unsigned *max_frame, uint8_t mac[6])
{
    uint8_t *data = dev->descriptor;
    net.rndis_request = 0;
    memset(data, 0, 24);
    bare_rndis_write(data + 12, 1);
    bare_rndis_write(data + 20, BARE_RNDIS_RX_BYTES);
    if (!rndis_exchange(hc, dev, control, BARE_RNDIS_INITIALIZE, 24, 52) ||
        bare_rndis_read(data + 16) != 1 || bare_rndis_read(data + 20) != 0 ||
        !(bare_rndis_read(data + 24) & 1) || bare_rndis_read(data + 28) ||
        !bare_rndis_read(data + 32) || bare_rndis_read(data + 40) > 7)
        return false;
    const unsigned limit = bare_rndis_read(data + 36);
    if (limit < BARE_RNDIS_HEADER + 1514 + !((BARE_RNDIS_HEADER + 1514) % packet))
        return false;
    while (*max_frame + BARE_RNDIS_HEADER +
           !((*max_frame + BARE_RNDIS_HEADER) % packet) > limit)
        --*max_frame;

    memset(data, 0, 28);
    bare_rndis_write(data + 12, 0x01010102); /* OID_802_3_CURRENT_ADDRESS */
    if (!rndis_exchange(hc, dev, control, BARE_RNDIS_QUERY, 28, 24) ||
        bare_rndis_read(data + 16) != 6)
        return false;
    const unsigned offset = bare_rndis_read(data + 20);
    const unsigned response = bare_rndis_read(data + 4);
    if (offset < 16 || offset > response - 8 - 6)
        return false;
    memcpy(mac, data + 8 + offset, 6);
    if ((mac[0] & 1) || !(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) ||
        (net.bound && memcmp(mac, net.mac, 6)))
        return false;

    memset(data, 0, 32);
    bare_rndis_write(data + 12, 0x0001010e); /* OID_GEN_CURRENT_PACKET_FILTER */
    bare_rndis_write(data + 16, 4);
    bare_rndis_write(data + 20, 20);
    bare_rndis_write(data + 28, 0x0d); /* Directed, all multicast and broadcast. */
    return rndis_exchange(hc, dev, control, BARE_RNDIS_SET, 32, 16);
}

enum {
    ASIX_PHY = 0x10, USB_NETWORK_LINK_POLL_US = 250000,
    ASIX_SW_MII = 0x06, ASIX_MII_READ = 0x07, ASIX_MII_WRITE = 0x08,
    ASIX_MII_STATUS = 0x09, ASIX_HW_MII = 0x0a, ASIX_RX_CONTROL = 0x10,
    ASIX_IPG = 0x12, ASIX_MAC_READ = 0x13, ASIX_MAC_WRITE = 0x14,
    ASIX_PHY_READ = 0x19, ASIX_MEDIUM = 0x1b, ASIX_GPIO = 0x1f,
    ASIX_RESET = 0x20, ASIX_PHY_SELECT = 0x22,
    ASIX_BMSR_LINK = 1u << 2, ASIX_BMSR_NEGOTIATED = 1u << 5,
    ASIX_ADV_10_HALF = 1u << 5, ASIX_ADV_10_FULL = 1u << 6,
    ASIX_ADV_100_HALF = 1u << 7, ASIX_ADV_100_FULL = 1u << 8,
    ASIX_ADV = 1u | ASIX_ADV_10_HALF | ASIX_ADV_10_FULL | ASIX_ADV_100_HALF | ASIX_ADV_100_FULL,
};

static bool network_vendor_control(Controller *hc, Device *dev, bool in, unsigned op,
                         unsigned value, unsigned index, unsigned length)
{
    unsigned actual = 0;
    const unsigned request = (in ? 0xc0u : 0x40u) | op << 8 | value << 16;
    const unsigned code = control_result(hc, dev, request, index, length, in ? &actual : NULL);
    if (code == XHCI_STALL)
        recover_control_stall(hc, dev);
    return code == XHCI_SUCCESS && (!in || actual == length);
}

static bool asix_write(Controller *hc, Device *dev, unsigned op, unsigned value)
{
    return network_vendor_control(hc, dev, false, op, value, 0, 0);
}

static bool asix_sw_mii(Controller *hc, Device *dev)
{
    if (!asix_write(hc, dev, ASIX_SW_MII, 0))
        return false;
    for (unsigned i = 0; i < 10; ++i) {
        if (!network_vendor_control(hc, dev, true, ASIX_MII_STATUS, 0, 0, 1))
            break;
        if (dev->descriptor[0] & 1)
            return true;
        hub_delay(1000);
    }
    asix_write(hc, dev, ASIX_HW_MII, 0);
    return false;
}

static bool asix_mii_read(Controller *hc, Device *dev, unsigned reg, uint16_t *value)
{
    if (!network_vendor_control(hc, dev, true, ASIX_MII_READ, ASIX_PHY, reg, 2))
        return false;
    *value = dev->descriptor[0] | (unsigned)dev->descriptor[1] << 8;
    return *value != UINT16_MAX;
}

static bool asix_mii_write(Controller *hc, Device *dev, unsigned reg, uint16_t value)
{
    dev->descriptor[0] = (uint8_t)value;
    dev->descriptor[1] = value >> 8;
    return network_vendor_control(hc, dev, false, ASIX_MII_WRITE, ASIX_PHY, reg, 2);
}

static bool configure_asix(Controller *hc, Device *dev, uint8_t mac[6])
{
    if (!network_vendor_control(hc, dev, true, ASIX_MII_STATUS, 0, 0, 1) || (dev->descriptor[0] & 0x70) ||
        !network_vendor_control(hc, dev, true, ASIX_MAC_READ, 0, 0, 6))
        return false;
    memcpy(mac, dev->descriptor, 6);
    if ((mac[0] & 1) || !memcmp(mac, (uint8_t[6]){0}, 6) ||
        (net.bound && memcmp(mac, net.mac, 6)) ||
        !asix_write(hc, dev, ASIX_GPIO, 0xb0))
        return false;
    hub_delay(5000);
    if (!network_vendor_control(hc, dev, true, ASIX_PHY_READ, 0, 0, 2) ||
        (dev->descriptor[1] & 31) != ASIX_PHY ||
        !asix_write(hc, dev, ASIX_PHY_SELECT, 1) || !asix_write(hc, dev, ASIX_RESET, 0x40))
        return false;
    hub_delay(10000);
    if (!asix_write(hc, dev, ASIX_RESET, 0))
        return false;
    hub_delay(60000);
    if (!asix_write(hc, dev, ASIX_RESET, 0x28))
        return false;
    hub_delay(150000);
    if (!asix_write(hc, dev, ASIX_RX_CONTROL, 0) || !asix_sw_mii(hc, dev))
        return false;
    const bool ready = asix_mii_write(hc, dev, 4, ASIX_ADV) &&
                       asix_mii_write(hc, dev, 0, 0x1200);
    if (!asix_write(hc, dev, ASIX_HW_MII, 0) || !ready ||
        !network_vendor_control(hc, dev, false, ASIX_IPG, 0x0c15, 0x12, 0))
        return false;
    memcpy(dev->descriptor, mac, 6);
    return network_vendor_control(hc, dev, false, ASIX_MAC_WRITE, 0, 0, 6) &&
           asix_write(hc, dev, ASIX_MEDIUM, 0) &&
           asix_write(hc, dev, ASIX_RX_CONTROL, 0x8a);
}

static void asix_check_link(void)
{
    Device *dev = &dma.devices[net.slot - 1];
    const unsigned ready = ASIX_BMSR_LINK | ASIX_BMSR_NEGOTIATED;
    uint16_t status, partner = 0;
    if (asix_sw_mii(&host, dev)) {
        /* The first BMSR read clears a latched loss of link. */
        const bool negotiated = asix_mii_read(&host, dev, 1, &status) &&
                                asix_mii_read(&host, dev, 1, &status) &&
                                (status & ready) == ready &&
                                asix_mii_read(&host, dev, 5, &partner);
        if (!asix_write(&host, dev, ASIX_HW_MII, 0) || !negotiated)
            partner = 0;
    }
    const unsigned mode = partner & ASIX_ADV & ~1u;
    uint16_t medium = 0;
    if (mode) {
        medium = 0x0104;
        if (mode & (ASIX_ADV_100_FULL | ASIX_ADV_100_HALF)) {
            medium |= 0x0200;
            if (mode & ASIX_ADV_100_FULL)
                medium |= 2;
        } else if (mode & ASIX_ADV_10_FULL) {
            medium |= 2;
        }
    }
    if (medium != net.asix_medium) {
        if (!asix_write(&host, dev, ASIX_MEDIUM, medium)) {
            network_carrier(true);
            return;
        }
        net.asix_medium = medium;
    }
    network_carrier(!medium);
}

typedef struct { Controller *hc; Device *dev; } UsbNetworkContext;

static bool rtl8152_transfer(void *context, bool read, uint16_t address, uint16_t index,
                             uint8_t *data, unsigned length)
{
    const UsbNetworkContext *usb = context;
    const unsigned request = (read ? 0x05c0u : 0x0540u) | (uint32_t)address << 16;
    if (!read)
        memcpy(usb->dev->descriptor, data, length);
    unsigned actual = 0;
    if (control_result(usb->hc, usb->dev, request, index, length, read ? &actual : NULL) != XHCI_SUCCESS ||
        (read && actual != length))
        return false;
    if (read)
        memcpy(data, usb->dev->descriptor, length);
    return true;
}

static void network_delay_ms(unsigned milliseconds)
{
    hub_delay(milliseconds * 1000);
}

static bool ax88179_transfer(void *context, bool read, unsigned op, unsigned value,
                             unsigned index, uint8_t *data, unsigned length)
{
    const UsbNetworkContext *usb = context;
    if (!read)
        memcpy(usb->dev->descriptor, data, length);
    if (!network_vendor_control(usb->hc, usb->dev, read, op, value, index, length))
        return false;
    if (read)
        memcpy(data, usb->dev->descriptor, length);
    return true;
}

static bool network_vendor_protocol(unsigned protocol)
{
    return protocol == USB_NET_ASIX || protocol == USB_NET_AX88179 || protocol == USB_NET_RTL8152;
}

static void network_check_polled_link(void)
{
    if (net.protocol == USB_NET_ASIX) {
        asix_check_link();
    } else if (net.protocol == USB_NET_AX88179) {
        UsbNetworkContext context = {&host, &dma.devices[net.slot - 1]};
        const BareAx88179Io io = {&context, ax88179_transfer, network_delay_ms};
        network_carrier(!bare_ax88179_link(&io, &net.ax88179_medium));
    } else {
        UsbNetworkContext context = {&host, &dma.devices[net.slot - 1]};
        const BareRtl8152Io io = {&context, rtl8152_transfer, network_delay_ms};
        network_carrier(!bare_rtl8152_link(&io, net.realtek_gigabit));
    }
}

static bool configure_network(Controller *hc, Device *dev, const UsbNetworkDescription *ecm)
{
    if (network_identity.valid && ecm->protocol != network_identity.protocol)
        return false;
    const unsigned config = dev->descriptor[5];
    uint8_t mac[6];
    const bool ncm_mode = ecm->protocol == USB_NET_NCM;
    const bool rndis = ecm->protocol == USB_NET_RNDIS;
    const bool asix = ecm->protocol == USB_NET_ASIX;
    const bool realtek = ecm->protocol == USB_NET_RTL8152;
    if (!rndis && !network_vendor_protocol(ecm->protocol) && (!network_address(hc, dev, ecm->mac_string, mac) ||
        (net.bound && memcmp(mac, net.mac, sizeof(mac)))))
        return false;
    memset(dma.net_ring, 0, sizeof(dma.net_ring));
    dev->input[1] = 0;
    unsigned ids[2] = {ecm->bulk[0].number * 2, ecm->bulk[1].number * 2 + 1};
    for (unsigned i = 0; i < 2; ++i) {
        prepare_endpoint(dev, dma.net_ring[i], ids[i], i ? 6 : 2, ecm->bulk[i].packet, 0, 0);
        uint32_t *context = dev->input + (ids[i] + 1) * dev->context_words;
        context[1] |= (unsigned)ecm->bulk[i].burst << 8;
    }
    unsigned status_id = ecm->status_number ? ecm->status_number * 2 + 1 : 0;
    if (status_id && status_id != ids[1]) {
        memset(dma.net_status, 0, sizeof(dma.net_status));
        prepare_endpoint(dev, dma.net_status, status_id, 7, ecm->status_packet,
                         ecm->status_interval, ecm->status_bytes);
        uint32_t *context = dev->input + (status_id + 1) * dev->context_words;
        context[1] |= ecm->status_burst << 8;
    } else {
        status_id = 0;
    }
    Trb event;
    bool filter;
    unsigned max_frame = ecm->max_frame;
    BareNcm ncm = {0};
    if ((rndis && !status_id) ||
        !command(hc, TRB_CONFIGURE_ENDPOINT, (uintptr_t)dev->input, dev->slot << 24, &event) ||
        !control_transfer(hc, dev, 0x0900 | (config << 16), 0, 0) ||
        (ncm_mode && !configure_ncm(hc, dev, ecm, &ncm)) ||
        (ecm->alternate && !control_transfer(hc, dev, 0x0b01 | (ecm->alternate << 16), ecm->data, 0)))
        return false;
    if (rndis) {
        if (!configure_rndis(hc, dev, ecm->control, ecm->bulk[0].packet, &max_frame, mac))
            return false;
    } else if (asix) {
        if (!configure_asix(hc, dev, mac))
            return false;
    } else if (ecm->protocol == USB_NET_AX88179) {
        UsbNetworkContext context = {hc, dev};
        const BareAx88179Io io = {&context, ax88179_transfer, network_delay_ms};
        if (!bare_ax88179_start(&io, ecm->bulk[0].packet, mac) ||
            (net.bound && memcmp(mac, net.mac, sizeof(mac))))
            return false;
        net.ax88179_medium = 0;
    } else if (realtek) {
        UsbNetworkContext context = {hc, dev};
        const BareRtl8152Io io = {&context, rtl8152_transfer, network_delay_ms};
        if (!bare_rtl8152_start(&io, ecm->realtek_gigabit, ecm->bulk[0].packet,
                               mac, net.bound ? net.mac : NULL))
            return false;
    } else if ((!ncm_mode || (ecm->ncm_capabilities & 1)) &&
               !optional_control(hc, dev, 0x000e4321, ecm->control, 0, &filter)) {
        return false;
    }

    net.slot = dev->slot;
    net.realtek_gigabit = ecm->realtek_gigabit;
    net.failed = net.speed_payload = false;
    net.link_down = network_vendor_protocol(ecm->protocol);
    net.link_poll_at = 0;
    net.tx_waiting = 0;
    if (asix) {
        net.asix_medium = 0;
        net.asix_rx.tail = net.asix_rx.tail_bytes = 0;
    }
    net.control = ecm->control;
    net.status = (Endpoint){.id = status_id, .cycle = 1};
    net.status_pending = NULL;
    net.status_bytes = ecm->status_bytes;
    net.max_frame = max_frame;
    net.protocol = ecm->protocol;
    net.ncm = ncm;
    net.rx_index = 0;
    net.rndis_pending = false;
    net.rndis_keepalive = bare_time_us() + RNDIS_KEEPALIVE_US;
    net.packet = ecm->bulk[0].packet;
    net.pending[0] = net.pending[1] = net.tx_zero = NULL;
    net.received = 0;
    memcpy(net.mac, mac, sizeof(mac));
    for (unsigned i = 0; i < 2; ++i)
        net.ep[i] = (Endpoint){.id = ids[i], .cycle = 1};
    /* A successful rebind ends the wake identity check. Normal hotplug can
     * then move the same MAC to another port, as it could before sleep. */
    network_identity.valid = false;
    return true;
}

static void network_kick(unsigned id)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(host.doorbell, net.slot * 4) = id;
}

static uint8_t *network_buffer(bool in)
{
    /* A Normal TRB cannot cross a 64 KiB boundary. */
    const uintptr_t mask = BARE_NCM_NTB_BYTES - 1;
    const uintptr_t base = ((uintptr_t)dma.net_data + mask) & ~mask;
    return (uint8_t *)(base + (in ? BARE_NCM_NTB_BYTES : 0));
}

static unsigned network_rx_capacity(void)
{
    if (net.protocol == USB_NET_RNDIS)
        return BARE_RNDIS_RX_BYTES;
    if (net.protocol == USB_NET_ASIX)
        return BARE_ASIX_RX_BYTES;
    if (net.protocol == USB_NET_RTL8152)
        return BARE_RTL8152_RX_BYTES;
    if (net.protocol == USB_NET_AX88179)
        return BARE_AX88179_RX_BYTES;
    return net.protocol == USB_NET_NCM ? net.ncm.in_bytes : ECM_BUFFER;
}

static void network_queue_rx(void)
{
    if (!net.slot || net.failed || net.pending[1] || net.received)
        return;
    net.pending[1] = queue_transfer(&net.ep[1], dma.net_ring[1], network_buffer(true),
                                    network_rx_capacity(), (TRB_NORMAL << 10) | (1u << 2));
    network_kick(net.ep[1].id);
}

static void network_queue_notification(void)
{
    if (!net.slot || net.failed || !net.status.id || net.status_pending)
        return;
    net.status_pending = queue_transfer(&net.status, dma.net_status, dma.net_notification,
                                        net.status_bytes, (TRB_NORMAL << 10) | (1u << 2));
    network_kick(net.status.id);
}

static void network_notification(unsigned code, unsigned remaining)
{
    net.status_pending = NULL;
    if ((code != XHCI_SUCCESS && code != XHCI_SHORT_PACKET) || remaining > net.status_bytes) {
        net.status.id = 0;
        return;
    }
    const unsigned size = net.status_bytes - remaining;
    const uint8_t *d = dma.net_notification;
    if (net.protocol == USB_NET_RNDIS) {
        if (size == 8 && ((bare_rndis_read(d) == 1 && !bare_rndis_read(d + 4)) ||
            (bare_rndis_read(d) == 0x01a1 && bare_rndis_read(d + 4) == net.control)))
            net.rndis_pending = true;
        return;
    }
    if (net.speed_payload) {
        net.speed_payload = false; /* The second 8-byte packet is speed data, not a header. */
        return;
    }
    if (size != 8 || d[0] != 0xa1 || (d[4] | (unsigned)d[5] << 8) != net.control)
        return;
    const unsigned value = d[2] | (unsigned)d[3] << 8;
    const unsigned length = d[6] | (unsigned)d[7] << 8;
    if (d[1] == 0x2a && !value && length == 8 && net.status_bytes == 8) {
        net.speed_payload = true;
        return;
    }
    if (!d[1] && value <= 1 && !length)
        network_carrier(!value);
}

static bool network_completion(const Trb *event)
{
    if (!net.slot || (event->control >> 24) != net.slot ||
        ((event->control >> 10) & 63) != TRB_TRANSFER_EVENT)
        return false;
    const unsigned id = (event->control >> 16) & 31;
    const unsigned code = event->status >> 24;
    const unsigned remaining = event->status & 0xffffffu;
    if (id == net.status.id && net.status_pending && event->parameter == (uintptr_t)net.status_pending) {
        network_notification(code, remaining);
        return true;
    }
    if (id == net.ep[1].id && net.pending[1] && event->parameter == (uintptr_t)net.pending[1]) {
        net.pending[1] = NULL;
        const unsigned capacity = network_rx_capacity();
        if ((code != XHCI_SUCCESS && code != XHCI_SHORT_PACKET) || remaining > capacity)
            net.failed = true;
        else if (!net.link_down) {
            const unsigned bytes = capacity - remaining;
            net.rx_index = 0;
            if (net.protocol == USB_NET_RNDIS) {
                if (bare_rndis_receive(&net.rx, network_buffer(true), bytes, net.max_frame))
                    net.received = net.rx.count;
            } else if (net.protocol == USB_NET_ASIX) {
                if (bare_asix_receive(&net.asix_rx, &net.rx, network_buffer(true), bytes))
                    net.received = net.rx.count;
            } else if (net.protocol == USB_NET_RTL8152) {
                if (bare_rtl8152_receive(&net.rx, network_buffer(true), bytes))
                    net.received = net.rx.count;
            } else if (net.protocol == USB_NET_AX88179) {
                if (bare_ax88179_receive(&net.rx, network_buffer(true), bytes))
                    net.received = net.rx.count;
            } else if (net.protocol == USB_NET_NCM) {
                if (bare_ncm_receive(&net.ncm, &net.rx, network_buffer(true), bytes, net.max_frame))
                    net.received = net.rx.count;
            } else if (bytes >= 14 && bytes <= net.max_frame) {
                net.rx.frame[0] = (BareUsbNetRange){0, (uint16_t)bytes};
                net.received = 1;
            }
        }
        return true;
    }
    if (id == net.ep[0].id) {
        if (net.pending[0] && event->parameter == (uintptr_t)net.pending[0])
            net.pending[0] = NULL;
        else if (net.tx_zero && event->parameter == (uintptr_t)net.tx_zero)
            net.tx_zero = NULL;
        else
            return false;
        if (code != XHCI_SUCCESS || remaining)
            net.failed = true;
        return true;
    }
    return false;
}

static int network_submit_frame(const uint8_t *frame, unsigned bytes)
{
    uint8_t *data = network_buffer(false);
    if (net.protocol == USB_NET_RNDIS) {
        bytes = bare_rndis_transmit(data, frame, bytes, net.packet);
    } else if (net.protocol == USB_NET_ASIX) {
        bytes = bare_asix_transmit(data, frame, bytes, net.packet);
        if (!bytes)
            return NE2000_TX_REJECTED;
    } else if (net.protocol == USB_NET_RTL8152) {
        bytes = bare_rtl8152_transmit(data, frame, bytes);
        if (!bytes)
            return NE2000_TX_REJECTED;
    } else if (net.protocol == USB_NET_AX88179) {
        bytes = bare_ax88179_transmit(data, frame, bytes, net.packet);
        if (!bytes)
            return NE2000_TX_REJECTED;
    } else if (net.protocol == USB_NET_NCM) {
        bytes = bare_ncm_transmit(&net.ncm, data, frame, bytes);
        if (!bytes)
            return NE2000_TX_REJECTED;
    } else {
        memcpy(data, frame, bytes);
        if (bytes < 60) {
            memset(data + bytes, 0, 60 - bytes);
            bytes = 60;
        }
    }
    net.pending[0] = queue_transfer(&net.ep[0], dma.net_ring[0], data, bytes, TRB_NORMAL << 10);
    if (!(bytes % net.packet) &&
        (net.protocol == USB_NET_ECM || (net.protocol == USB_NET_NCM && bytes < net.ncm.out_device_bytes)))
        net.tx_zero = queue_transfer(&net.ep[0], dma.net_ring[0], data, 0, TRB_NORMAL << 10);
    network_kick(net.ep[0].id);
    return NE2000_TX_ACCEPTED;
}

static void network_submit_waiting_frame(void)
{
    if (!net.tx_waiting || net.pending[0])
        return;
    if (net.slot && !net.failed && !net.link_down)
        network_submit_frame(net.tx_waiting_frame, net.tx_waiting);
    net.tx_waiting = 0;
}

static int network_send(void *ctx, const uint8_t *frame, int length)
{
    (void)ctx;
    if (!net.slot || net.failed || net.link_down)
        return NE2000_TX_NO_CARRIER;
    if (length < 14 || (unsigned)length > net.max_frame)
        return NE2000_TX_REJECTED;
    if (network_vendor_protocol(net.protocol)) {
        network_submit_waiting_frame();
        if (net.pending[0] && !net.tx_waiting) {
            /* The guest can send another short frame before the USB event. */
            memcpy(net.tx_waiting_frame, frame, (unsigned)length);
            net.tx_waiting = (unsigned)length;
            static bool reported;
            if (!reported) {
                bare_serial(net.protocol == USB_NET_ASIX ?
                            "Fenix86: USB AX88772 queued a second transmit frame\n" :
                            net.protocol == USB_NET_AX88179 ?
                            "Fenix86: USB AX88179 queued a second transmit frame\n" :
                            "Fenix86: USB Realtek queued a second transmit frame\n");
                reported = true;
            }
            return NE2000_TX_ACCEPTED;
        }
    }
    if (net.pending[0] || net.tx_zero)
        return NE2000_TX_REJECTED;
    return network_submit_frame(frame, (unsigned)length);
}

static int network_poll(void *ctx, uint8_t *frame, int capacity)
{
    (void)ctx;
    int bytes = 0;
    if (!net.slot || net.failed || net.link_down)
        net.received = 0;
    while (net.received && !bytes) {
        const BareUsbNetRange range = net.rx.frame[net.rx_index++];
        --net.received;
        if (range.length <= capacity) {
            const uint8_t *input = net.protocol == USB_NET_ASIX ? net.asix_rx.bytes : network_buffer(true);
            memcpy(frame, input + range.offset, range.length);
            bytes = range.length;
        }
    }
    network_queue_rx();
    return bytes;
}

bool bare_xhci_network_attach(NE2000State *card)
{
    if (!net.slot || net.failed)
        return false;
    const NE2000Host adapter = {.send = network_send, .poll = network_poll};
    ne2000_set_mac(card, net.mac);
    ne2000_set_host(&adapter);
    net.bound = true;
    if (net.protocol == USB_NET_ASIX) {
        network_check_polled_link();
        bare_serial("Fenix86: USB AX88772 Ethernet attached\n");
    } else if (net.protocol == USB_NET_RTL8152) {
        network_check_polled_link();
        bare_serial(net.realtek_gigabit ? "Fenix86: USB RTL8153 Ethernet attached\n" :
                                        "Fenix86: USB RTL8152 Ethernet attached\n");
    } else if (net.protocol == USB_NET_AX88179) {
        network_check_polled_link();
        bare_serial("Fenix86: USB AX88179 Ethernet attached\n");
    } else if (net.protocol == USB_NET_RNDIS)
        bare_serial("Fenix86: USB RNDIS Ethernet attached\n");
    else
        bare_serial(net.protocol == USB_NET_NCM ? "Fenix86: USB CDC NCM Ethernet attached\n" :
                                                 "Fenix86: USB CDC ECM Ethernet attached\n");
    return true;
}

static bool set_configuration(Controller *hc, Device *dev)
{
    Trb event;
    return command(hc, TRB_CONFIGURE_ENDPOINT, (uintptr_t)dev->input, dev->slot << 24, &event) &&
           control_transfer(hc, dev, 0x0900 | ((uint32_t)dev->descriptor[5] << 16), 0, 0);
}

static bool configure_hid(Controller *hc, Device *dev,
                          unsigned speed, unsigned total, unsigned kind)
{
    BareUsbBootHid endpoint;
    unsigned report_length = kind == HID_KEYBOARD ? BARE_USB_KEYBOARD_BYTES : BARE_USB_MOUSE_BYTES;
    if (!bare_usb_boot_hid(dev->descriptor, total, kind + 1, report_length, &endpoint))
        return false;
    unsigned dci = endpoint.endpoint * 2 + 1;
    unsigned interval = endpoint.interval;
    if (speed < 3) {
        unsigned exponent = 0;
        for (unsigned n = interval; n > 1; n >>= 1)
            ++exponent;
        interval = exponent + 3;
    } else if (interval <= 16) {
        --interval;
    } else {
        return false;
    }
    dev->input[1] = 0;
    prepare_endpoint(dev, dma.interrupt[kind], dci, 7, endpoint.packet, interval, endpoint.packet);
    if (!set_configuration(hc, dev))
        return false;
    BareUsbMouseLayout mouse = {0};
    bool report_mode = false;
    if (kind == HID_MOUSE && endpoint.report_descriptor &&
        endpoint.report_descriptor <= sizeof(dev->descriptor)) {
        uint8_t configuration[sizeof(dev->descriptor)];
        bool descriptor_read;
        memcpy(configuration, dev->descriptor, total);
        memset(dev->descriptor, 0, endpoint.report_descriptor);
        const bool ready = optional_control(hc, dev, 0x22000681, endpoint.interface,
                                            endpoint.report_descriptor, &descriptor_read);
        const bool usable = ready && descriptor_read &&
            bare_usb_mouse_layout(dev->descriptor, endpoint.report_descriptor, endpoint.packet, &mouse);
        memcpy(dev->descriptor, configuration, total);
        if (!ready || (usable && !optional_control(hc, dev, 0x00010b21, endpoint.interface, 0, &report_mode)))
            return false;
    }
    if (report_mode) {
        report_length = mouse.length;
        bare_serial("Fenix86: xHCI relative mouse wheel enabled\n");
    } else {
        mouse = (BareUsbMouseLayout){0};
        if (!control_transfer(hc, dev, 0x0b21, endpoint.interface, 0))
            return false;
    }
    hid[kind] = (Hid){.slot = dev->slot, .length = report_length, .kind = kind, .mouse = mouse,
                     .endpoint = {.id = dci, .cycle = 1}, .release = hid[kind].release};
    return true;
}

enum { UAC2_CLOCK_DEPTH = 16, UAC2_CLOCK_LIMIT = 32 };

typedef struct {
    uint16_t index;
    uint8_t pin;
} Uac2ClockChange;

typedef struct {
    uint16_t numerator, denominator;
} Uac2ClockRatio;

typedef struct {
    Controller *host;
    Device *device;
    const uint8_t *descriptors;
    unsigned length, attempts, changed;
    uint64_t deadline;
    uint16_t rate_index;
    uint8_t previous_rate[4];
    uint8_t parents[UAC2_CLOCK_DEPTH];
    Uac2ClockRatio ratios[UAC2_CLOCK_DEPTH];
    Uac2ClockChange restore[UAC2_CLOCK_DEPTH];
    bool unusable;
} Uac2ClockRoute;

static bool uac2_request(Uac2ClockRoute *route, uint32_t request, unsigned index, unsigned length)
{
    const bool read = (request & 0x80) != 0;
    unsigned actual = 0;
    const unsigned result = control_result(route->host, route->device, request, index, length,
                                           read ? &actual : NULL);
    if (result == XHCI_SUCCESS)
        return !read || actual == length;
    route->unusable = result != XHCI_STALL || !recover_control_stall(route->host, route->device);
    return false;
}

static bool uac2_set_rate(Uac2ClockRoute *route, unsigned index, const uint8_t rate[4])
{
    uint8_t *data = route->device->descriptor;
    memcpy(data, rate, 4);
    return uac2_request(route, 0x01000121, index, 4) &&
           uac2_request(route, 0x010001a1, index, 4) && !memcmp(data, rate, 4);
}

static void uac2_restore_rate(Uac2ClockRoute *route)
{
    if (route->rate_index && !route->unusable && !uac2_set_rate(route, route->rate_index, route->previous_rate))
        route->unusable = true;
    route->rate_index = 0;
}

static bool uac2_valid_clock(Uac2ClockRoute *route, unsigned index, unsigned controls)
{
    if (!(controls & (1u << 2)))
        return true;
    const uint64_t deadline = bare_time_us() + 100000;
    do {
        if (!uac2_request(route, 0x020001a1, index, 1))
            return false;
        if (route->device->descriptor[0] == 1)
            return true;
        const uint64_t next = bare_time_us() + 10000;
        while (bare_time_us() < next)
            cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static bool uac2_source_ready(Uac2ClockRoute *route, unsigned index, unsigned controls,
                              uint32_t hz)
{
    uint8_t *data = route->device->descriptor;
    if (!uac2_request(route, 0x010001a1, index, 4))
        return false;
    const uint8_t rate[] = {hz, hz >> 8, hz >> 16, hz >> 24};
    if (memcmp(data, rate, sizeof(rate))) {
        memcpy(route->previous_rate, data, sizeof(route->previous_rate));
        if ((controls & 3) != 3 || !uac2_request(route, 0x010002a1, index, 2))
            return false;
        const unsigned count = data[0] | (unsigned)data[1] << 8;
        const unsigned length = 2 + count * 12;
        if (!count || length > sizeof(route->device->descriptor) ||
            !uac2_request(route, 0x010002a1, index, length) || !bare_uac2_supports_rate(data, length, hz))
            return false;
        route->rate_index = index;
        if (!uac2_set_rate(route, index, rate)) {
            uac2_restore_rate(route);
            return false;
        }
    }
    if (uac2_valid_clock(route, index, controls))
        return true;
    uac2_restore_rate(route);
    return false;
}

static bool uac2_select_pin(Uac2ClockRoute *route, unsigned index, unsigned pin)
{
    route->device->descriptor[0] = pin;
    return uac2_request(route, 0x01000121, index, 1) &&
           uac2_request(route, 0x010001a1, index, 1) && route->device->descriptor[0] == pin;
}

static uint32_t uac2_gcd(uint32_t a, uint32_t b)
{
    while (b) {
        const uint32_t remainder = a % b;
        a = b;
        b = remainder;
    }
    return a;
}

static uint32_t uac2_source_rate(const Uac2ClockRoute *route, unsigned depth)
{
    /* Work backwards from 48 kHz. Cancel every divisor before multiplying,
       so even a long chain of ratios can reduce to an exact 32-bit rate. */
    uint32_t factors[UAC2_CLOCK_DEPTH + 1] = {BARE_UAC1_RATE};
    for (unsigned i = 0; i < depth; ++i)
        factors[i + 1] = route->ratios[i].denominator;

    for (unsigned i = 0; i < depth; ++i) {
        uint32_t divisor = route->ratios[i].numerator;
        for (unsigned j = 0; j <= depth && divisor > 1; ++j) {
            const uint32_t common = uac2_gcd(factors[j], divisor);
            factors[j] /= common;
            divisor /= common;
        }
        if (divisor != 1)
            return 0;
    }
    uint32_t hz = 1;
    for (unsigned i = 0; i <= depth; ++i) {
        if (hz > UINT32_MAX / factors[i])
            return 0;
        hz *= factors[i];
    }
    return hz;
}

static uint16_t uac2_multiplier_factor(Uac2ClockRoute *route, unsigned index, uint32_t request)
{
    if (!uac2_request(route, request, index, 2))
        return 0;
    const uint8_t *data = route->device->descriptor;
    return data[0] | (unsigned)data[1] << 8;
}

static bool uac2_clock_ready(Uac2ClockRoute *route, unsigned index, unsigned depth)
{
    if (depth == UAC2_CLOCK_DEPTH || route->attempts == UAC2_CLOCK_LIMIT ||
        route->unusable || bare_time_us() >= route->deadline)
        return false;
    ++route->attempts;
    const unsigned id = index >> 8, control = index & 255;
    for (unsigned i = 0; i < depth; ++i) {
        if (route->parents[i] == id)
            return false;
    }
    BareUac2Clock clock;
    if (!bare_uac2_clock_entity(route->descriptors, route->length, id, &clock))
        return false;
    if (clock.kind == BARE_UAC2_SOURCE) {
        uint32_t hz = uac2_source_rate(route, depth);
        return hz && uac2_source_ready(route, index, clock.controls, hz);
    }
    if (depth + 1 == UAC2_CLOCK_DEPTH)
        return false;
    route->parents[depth] = id;

    if (clock.kind == BARE_UAC2_MULTIPLIER) {
        uint16_t numerator = uac2_multiplier_factor(route, index, 0x010001a1);
        if (!numerator)
            return false;
        uint16_t denominator = uac2_multiplier_factor(route, index, 0x020001a1);
        if (!denominator)
            return false;
        route->ratios[depth] = (Uac2ClockRatio){numerator, denominator};
        return uac2_clock_ready(route, (unsigned)clock.inputs[0] << 8 | control, depth + 1);
    }
    route->ratios[depth] = (Uac2ClockRatio){1, 1};

    unsigned original = 1;
    if (clock.controls & 1) {
        if (!uac2_request(route, 0x010001a1, index, 1))
            return false;
        original = route->device->descriptor[0];
        if (!original || original > clock.pin_count)
            return false;
    }
    if (uac2_clock_ready(route, (unsigned)clock.inputs[original - 1] << 8 | control, depth + 1))
        return true;
    if (clock.controls != 3)
        return false;

    bool touched = false;
    for (unsigned pin = 1; pin <= clock.pin_count && !route->unusable &&
         route->attempts < UAC2_CLOCK_LIMIT && bare_time_us() < route->deadline; ++pin) {
        if (pin == original)
            continue;
        touched = true;
        if (!uac2_select_pin(route, index, pin)) {
            ++route->attempts;
            continue;
        }
        if (uac2_clock_ready(route, (unsigned)clock.inputs[pin - 1] << 8 | control, depth + 1)) {
            route->restore[route->changed++] = (Uac2ClockChange){index, original};
            return true;
        }
    }
    if (touched && !route->unusable && !uac2_select_pin(route, index, original))
        route->unusable = true;
    return false;
}

static bool uac2_enable_stream(Controller *hc, Device *dev, const BareUac2Playback *playback,
                               const uint8_t *descriptors, uint32_t select_alternate)
{
    Uac2ClockRoute route = {.host = hc, .device = dev, .descriptors = descriptors,
                           .length = playback->clock_length, .deadline = bare_time_us() + 500000};
    if (!uac2_clock_ready(&route, playback->clock_index, 0))
        return false;
    bool capture_active = false;
    if (playback->feedback_frame_bytes)
        capture_active = uac2_request(&route, 0x0b01 | ((unsigned)playback->feedback_alternate << 16),
                                      playback->feedback_interface, 0);
    if ((!playback->feedback_frame_bytes || capture_active) &&
        uac2_request(&route, select_alternate, playback->interface, 0))
        return true;
    if (capture_active && !route.unusable)
        uac2_request(&route, 0x0b01, playback->feedback_interface, 0);
    uac2_restore_rate(&route);
    for (unsigned i = 0; i < route.changed && !route.unusable; ++i)
        uac2_select_pin(&route, route.restore[i].index, route.restore[i].pin);
    return false;
}

static bool configure_audio(Controller *hc, Device *dev, unsigned total)
{
    BareUac2Playback playback;
    BareUac1Playback legacy = {0};
    const unsigned speed = dev->path.speed;
    const bool superspeed = speed == BARE_USB_AUDIO_SUPER;
    unsigned version = 2;
    if (!bare_uac2_playback(dev->descriptor, total, speed, &playback)) {
        if (speed != BARE_USB_AUDIO_FULL || !bare_uac1_playback(dev->descriptor, total, &legacy))
            return false;
        version = 1;
        playback = (BareUac2Playback){
            .max_packet = legacy.max_packet, .max_payload = legacy.max_packet, .interface = legacy.interface, .alternate = legacy.alternate,
            .endpoint = legacy.endpoint, .interval = 3, .feedback_endpoint = legacy.feedback_endpoint,
            .feedback_interval = legacy.feedback_refresh + 3,
            .feedback_packet = BARE_UAC1_FEEDBACK_BYTES, .feedback_payload = BARE_UAC1_FEEDBACK_BYTES,
            .sample_bytes = sizeof(int16_t), .frames = BARE_UAC1_FRAMES
        };
    }
    const unsigned frame_bytes = playback.sample_bytes * 2;
    const unsigned id = playback.endpoint * 2;
    memset(dma.audio, 0, sizeof(dma.audio));
    dev->input[1] = 0;
    prepare_endpoint(dev, dma.audio, id, 1, playback.max_packet, playback.interval, playback.max_payload);
    uint32_t *context = dev->input + (id + 1) * dev->context_words;
    /* With Large ESIT Payload Capability the controller derives Mult. */
    const bool set_mult = superspeed && ((REG(hc->cap, 0) >> 16) < 0x0110 ||
                                        !(REG(hc->cap, HCCPARAMS2) & (1u << 4)));
    if (set_mult)
        context[0] |= (unsigned)playback.mult << 8;
    context[1] = (context[1] & ~(3u << 1)) | ((unsigned)playback.max_burst << 8);
    context[4] = (context[4] & 0xffff0000u) | (playback.frames * frame_bytes);
    unsigned feedback_id = 0;
    if (playback.feedback_endpoint) {
        feedback_id = (playback.feedback_endpoint & 15) * 2 + 1;
        memset(dma.audio_feedback, 0, sizeof(dma.audio_feedback));
        prepare_endpoint(dev, dma.audio_feedback, feedback_id, 5, playback.feedback_packet,
                         playback.feedback_interval, playback.feedback_payload);
        context = dev->input + (feedback_id + 1) * dev->context_words;
        if (set_mult)
            context[0] |= (unsigned)playback.feedback_mult << 8;
        context[1] = (context[1] & ~(3u << 1)) | ((unsigned)playback.feedback_burst << 8);
    }
    uint8_t clock_descriptors[sizeof(dev->descriptor)];
    if (version == 2)
        memcpy(clock_descriptors, dev->descriptor + playback.clock_offset, playback.clock_length);
    const uint32_t select_alternate = 0x0b01 | ((unsigned)playback.alternate << 16);
    if (!set_configuration(hc, dev))
        return false;
    const bool enabled = version == 2 ? uac2_enable_stream(hc, dev, &playback, clock_descriptors, select_alternate) :
        control_transfer(hc, dev, select_alternate, playback.interface, 0);
    if (!enabled)
        return false;
    if (legacy.set_rate) {
        dev->descriptor[0] = BARE_UAC1_RATE & 255;
        dev->descriptor[1] = (BARE_UAC1_RATE >> 8) & 255;
        dev->descriptor[2] = BARE_UAC1_RATE >> 16;
        if (!control_transfer(hc, dev, 0x01000122, playback.endpoint, 3))
            return false;
    }
    audio = (__typeof__(audio)){
        .endpoint = {.id = id, .cycle = 1},
        .feedback = {.id = feedback_id, .cycle = 1},
        .slot = dev->slot, .version = version, .interval = playback.interval,
        .feedback_payload = playback.feedback_payload, .sample_bytes = playback.sample_bytes,
        .feedback_frame_bytes = playback.feedback_frame_bytes, .feedback_interval = playback.feedback_interval,
        .frames = playback.frames, .capacity_frames = playback.max_payload / frame_bytes
    };
    return true;
}

static unsigned free_storage_target(void)
{
    for (unsigned i = 0; i < storage_limit; ++i)
        if (!storage[i].slot && !storage[i].pinned)
            return i;
    return storage_limit;
}

static bool configure_storage(Controller *hc, Device *dev, unsigned total, unsigned target)
{
    Storage *device = &storage[target];
    BareUsbBot bot;
    if (!bare_usb_bot_endpoints(dev->descriptor, total, dev->path.speed, storage_floppy, &bot))
        return false;
    unsigned ids[2] = {bot.endpoints[0].number * 2, bot.endpoints[1].number * 2 + 1};

    memset(dma.bulk[target], 0, sizeof(dma.bulk[target]));
    dev->input[1] = 0;
    for (unsigned i = 0; i < 2; ++i) {
        prepare_endpoint(dev, dma.bulk[target][i], ids[i], i ? 6 : 2, bot.endpoints[i].packet, 0, 0);
        uint32_t *context = dev->input + (ids[i] + 1) * dev->context_words;
        context[1] |= (unsigned)bot.endpoints[i].burst << 8;
    }
    unsigned cbi_dci = 0;
    if (bot.status_endpoint) {
        unsigned interval = bot.status_interval - 1;
        if (dev->path.speed == BARE_BOT_FULL_SPEED) {
            interval = 3;
            for (unsigned n = bot.status_interval; n > 1; n >>= 1)
                ++interval;
        }
        cbi_dci = bot.status_endpoint * 2 + 1;
        memset(dma.cbi[target], 0, sizeof(dma.cbi[target]));
        prepare_endpoint(dev, dma.cbi[target], cbi_dci, 7, bot.status_packet, interval, bot.status_packet);
    }
    if (!set_configuration(hc, dev))
        return false;
    bool accepted = false;
    if (!cbi_dci) {
        dev->descriptor[0] = 0xff;
        if (!optional_control(hc, dev, 0xfea1, bot.interface, 1, &accepted) ||
            (accepted && dev->descriptor[0] > 15))
            return false;
    }
    device->cbi = (Endpoint){.id = cbi_dci, .cycle = 1};
    device->bot = bot;
    device->generation = ++storage_generation;
    device->max_lun = accepted ? dev->descriptor[0] : 0;
    device->transfer_limit = dev->path.speed >= BARE_BOT_SUPER_SPEED ?
                             BARE_USB_SUPER_READ_BYTES : BARE_STORAGE_PAGE_BYTES;
    device->slot = dev->slot;
    device->port = &REG(hc->op, PORTSC + (dev->path.root - 1) * PORT_STRIDE);
    for (unsigned i = 0; i < 2; ++i)
        device->bulk[i] = (Endpoint){.id = ids[i], .cycle = 1};
    return true;
}

static volatile uint32_t *root_port(Controller *hc, unsigned index)
{
    return &REG(hc->op, PORTSC + index * PORT_STRIDE);
}

static bool disable_slot(Controller *hc, unsigned slot)
{
    Trb event;
    if (!command(hc, TRB_DISABLE_SLOT, 0, slot << 24, &event)) {
        hc->rescan = false;
        bare_serial("Fenix86: xHCI slot could not be retired\n");
        return false;
    }
    if (slot <= hc->slots) {
        dma.dcbaa[slot] = 0;
        dma.devices[slot - 1].slot = 0;
    }
    return true;
}

static bool missing_device(const Controller *hc, bool want_storage)
{
    return (hc->wants[HID_KEYBOARD] && !hid[HID_KEYBOARD].slot) ||
           (hc->wants[HID_MOUSE] && !hid[HID_MOUSE].slot) ||
           (hc->want_audio && !audio.slot) || (want_storage && free_storage_target() < storage_limit) ||
           (hc->want_network && !net.slot);
}

static void hub_delay(unsigned us)
{
    uint64_t deadline = bare_time_us() + us;
    while (bare_time_us() < deadline)
        cpu_pause();
}

static uint32_t read_le32(const uint8_t *bytes)
{
    return bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static bool hub_sublinks(const uint8_t *bos, unsigned total, uint8_t rates[16])
{
    uint8_t sublinks[16] = {0}; /* Per-lane rates in Gb/s, indexed by the hub's SSID. */
    bool found = false;
    unsigned offset = 5;
    unsigned seen = 0;
    for (unsigned cap = 0; cap < bos[4]; ++cap) {
        const uint8_t *d = bos + offset;
        if (total - offset < 3 || d[0] < 3 || d[0] > total - offset || d[1] != 0x10)
            return false;
        offset += d[0];
        if (d[2] != 0x0a)
            continue;
        if (found || d[0] < 20)
            return false;
        found = true;
        const unsigned count = (d[4] & 31) + 1;
        if ((count & 1) || d[0] != 12 + count * 4)
            return false;
        for (unsigned i = 0; i < count; i += 2) {
            const uint32_t rx = read_le32(d + 12 + i * 4);
            const uint32_t tx = read_le32(d + 16 + i * 4);
            const unsigned id = rx & 15;
            const unsigned link = (rx >> 14) & 3;
            const uint64_t rate = sublink_rate(rx);
            if ((rx & 0x3fc0) || (tx & 0xffcf) != ((rx & 0xff0f) | 0x80) ||
                rate != sublink_rate(tx) || (seen & (1u << id)))
                return false;
            seen |= 1u << id;
            if (link == 1 && rate == UINT64_C(5000000000))
                sublinks[id] = 5;
            else if (link == 1 && rate == UINT64_C(10000000000))
                sublinks[id] = 10;
        }
    }
    if (!found || offset != total)
        return false;
    memcpy(rates, sublinks, sizeof(sublinks));
    return true;
}

static bool read_hub_sublinks(Controller *hc, Device *hub)
{
    const uint32_t request = 0x0f000680; /* GET_DESCRIPTOR(BOS). */
    unsigned actual = 0;
    unsigned code = control_result(hc, hub, request, 0, 5, &actual);
    if (code != XHCI_SUCCESS)
        return code == XHCI_STALL && recover_control_stall(hc, hub);
    const uint8_t *bos = hub->descriptor;
    const unsigned total = bos[2] | (unsigned)bos[3] << 8;
    if (actual != 5 || bos[0] != 5 || bos[1] != 0x0f || total < 5 || total > sizeof(hub->descriptor))
        return true;
    code = control_result(hc, hub, request, 0, total, &actual);
    if (code != XHCI_SUCCESS)
        return code == XHCI_STALL && recover_control_stall(hc, hub);
    if (actual == total && bos[0] == 5 && bos[1] == 0x0f &&
        (bos[2] | (unsigned)bos[3] << 8) == total)
        hub->hub_extended_status = hub_sublinks(bos, total, hub->hub_sublinks);
    return true;
}

static unsigned enhanced_speed_id(PortProtocol protocol, const uint8_t rates[16], uint32_t status)
{
    const unsigned rx = rates[status & 15], tx = rates[(status >> 4) & 15];
    const unsigned rx_lanes = 1 + ((status >> 8) & 15), tx_lanes = 1 + ((status >> 12) & 15);
    if (rx != tx || rx_lanes != tx_lanes || !protocol.valid || protocol.major != 3)
        return 0;
    unsigned standard = 0;
    if (rx == 10 && rx_lanes == 1)
        standard = 5;
    else if (rx == 5 && rx_lanes == 2)
        standard = 6;
    else if (rx == 10 && rx_lanes == 2)
        standard = 7;
    if (!standard)
        return 0;
    if (!protocol.count)
        return protocol_speed(protocol, standard) ? standard : 0;
    const uint64_t rate = (uint64_t)(rx * rx_lanes) * UINT64_C(1000000000);
    unsigned id = 0;
    for (unsigned i = 0; i < protocol.count; ++i) {
        const uint32_t psi = protocol.psi[i];
        if ((psi & 0xc0c0) != 0x4000 || !(psi & 15) || sublink_rate(psi) != rate)
            continue;
        if (id)
            return 0; /* Ambiguous PSI entries: let xHC resolve the link after address. */
        id = psi & 15;
    }
    return id;
}

static bool hub_port_status(Controller *hc, Device *hub, unsigned port, unsigned *state, unsigned *changed)
{
    unsigned actual;
    if (control_result(hc, hub, 0x00a3, port, 4, &actual) != XHCI_SUCCESS || actual != 4)
        return false;
    *state = hub->descriptor[0] | (unsigned)hub->descriptor[1] << 8;
    *changed = hub->descriptor[2] | (unsigned)hub->descriptor[3] << 8;
    return true;
}

static bool hub_port_feature(Controller *hc, Device *hub, unsigned port, unsigned feature, bool set)
{
    return control_transfer(hc, hub, 0x23 | ((set ? 3u : 1u) << 8) | (feature << 16), port, 0);
}

static bool acknowledge_hub_changes(Controller *hc, Device *hub, unsigned port, unsigned changed)
{
    const bool super = hub->path.speed >= BARE_BOT_SUPER_SPEED;
    static const uint8_t super_features[] = {
        HUB_FEATURE_C_CONNECTION, 0, 0, HUB_FEATURE_C_CONNECTION + 3,
        HUB_FEATURE_C_CONNECTION + 4, HUB_FEATURE_C_WARM_RESET,
        HUB_FEATURE_C_LINK_STATE, HUB_FEATURE_C_CONFIG_ERROR,
    };
    for (unsigned bit = 0; bit < (super ? sizeof(super_features) : 5); ++bit) {
        const unsigned feature = super ? super_features[bit] : HUB_FEATURE_C_CONNECTION + bit;
        if (feature && (changed & (1u << bit)) && !hub_port_feature(hc, hub, port, feature, false))
            return false;
    }
    return true;
}

static bool configure_hub(Controller *hc, Device *dev, unsigned total)
{
    const bool super = dev->path.speed >= BARE_BOT_SUPER_SPEED;
    unsigned config = dev->descriptor[5], endpoint = 0, packet = 0, interval = 0;
    unsigned burst = 0, periodic_bytes = 0;
    bool hub_interface = false, multi = false;
    for (unsigned offset = 0; offset + 2 <= total;) {
        const uint8_t *d = dev->descriptor + offset;
        unsigned size = d[0];
        if (size < 2 || size > total - offset)
            return false;
        if (d[1] == 4 && size >= 9) {
            hub_interface = !d[3] && d[5] == 9;
            multi = d[7] == 2;
        }
        if (hub_interface && d[1] == 5 && size >= 7 && (d[2] & 0x80) && (d[3] & 3) == 3) {
            endpoint = d[2] & 15;
            packet = d[4] | (unsigned)d[5] << 8;
            interval = d[6];
            periodic_bytes = packet;
            if (super) {
                const uint8_t *companion = d + size;
                if (total - offset - size < 6 || companion[0] != 6 || companion[1] != 0x30 ||
                    companion[2] > 15 || companion[3])
                    return false;
                burst = companion[2];
                periodic_bytes = companion[4] | (unsigned)companion[5] << 8;
            }
            break;
        }
        offset += size;
    }
    if (!endpoint || !packet || packet > 64 || !interval || !periodic_bytes ||
        periodic_bytes > packet * (burst + 1))
        return false;
    if (dev->path.speed >= BARE_BOT_HIGH_SPEED) {
        if (interval > 16)
            return false;
        --interval;
    } else {
        unsigned exponent = 0;
        for (; interval > 1; interval >>= 1)
            ++exponent;
        interval = exponent + 3;
    }
    const unsigned descriptor = super ? HUB_SS_DESCRIPTOR : 0x29;
    const unsigned length = super ? HUB_SS_DESCRIPTOR_BYTES : 7;
    unsigned actual;
    if (!control_transfer(hc, dev, 0x0900 | (config << 16), 0, 0) ||
        control_result(hc, dev, 0x06a0 | (descriptor << 24), 0, length, &actual) != XHCI_SUCCESS ||
        actual != length || dev->descriptor[1] != descriptor ||
        (super && dev->descriptor[0] != length))
        return false;
    unsigned ports = dev->descriptor[2];
    unsigned characteristics = dev->descriptor[3] | (unsigned)dev->descriptor[4] << 8;
    unsigned power_delay = 2000u * dev->descriptor[5];
    if (!ports || ports > HUB_MAX_PORTS || periodic_bytes < (ports + 8) / 8)
        return false;
    /* The first external hub has depth zero, matching the first route nibble. */
    if (super && !control_transfer(hc, dev, 0x0c20 | (dev->path.depth << 16), 0, 0))
        return false;
    /* Hub fields are latched by the first Configure Endpoint command. */
    dev->input[1] = 0;
    const unsigned id = endpoint * 2 + 1;
    prepare_endpoint(dev, dma.hub_status[dev->slot - 1], id, 7, packet, interval, periodic_bytes);
    dev->input[(id + 1) * dev->context_words + 1] |= burst << 8;
    uint32_t *slot = dev->input + dev->context_words;
    slot[0] |= SLOT_HUB;
    slot[1] |= ports << 24;
    if (dev->path.speed == 3) {
        if (multi)
            slot[0] |= SLOT_MTT;
        slot[2] |= ((characteristics >> 5) & 3) << 16;
    }
    Trb event;
    if (!command(hc, TRB_CONFIGURE_ENDPOINT, (uintptr_t)dev->input, dev->slot << 24, &event))
        return false;
    if ((characteristics & 3) < 2) {
        for (unsigned p = 1; p <= ports; ++p)
            if (!hub_port_feature(hc, dev, p, HUB_FEATURE_POWER, true))
                return false;
        hub_delay(power_delay);
    }
    if (super && dev->usb_revision >= 0x0310 && !read_hub_sublinks(hc, dev))
        return false;
    dev->hub_ports = ports;
    dev->hub_status = (Endpoint){.id = id, .cycle = 1};
    dev->hub_multi_tt = multi;
    bare_serial(super ? "Fenix86: xHCI SuperSpeed hub ready\n" : "Fenix86: xHCI USB 2 hub ready\n");
    return true;
}

static Device *child_at(Controller *hc, unsigned root, unsigned parent, unsigned port)
{
    for (unsigned i = 0; i < hc->slots; ++i) {
        Device *dev = &dma.devices[i];
        if (dev->slot && dev->path.root == root && dev->path.parent == parent && dev->path.port == port)
            return dev;
    }
    return NULL;
}

static void retire_device(Controller *hc, Device *dev)
{
    const unsigned slot = dev->slot;
    for (unsigned i = 0; i < hc->slots; ++i) {
        Device *child = &dma.devices[i];
        if (child->slot && child->path.parent == dev->slot)
            retire_device(hc, child);
    }
    for (unsigned i = 0; i < HID_COUNT; ++i) {
        if (hid[i].slot == dev->slot) {
            hid_disconnect(&hid[i]);
            hid[i].slot = 0;
        }
    }
    for (unsigned i = 0; i < storage_limit; ++i)
        if (storage[i].slot == dev->slot)
            storage[i].failed = true;
    bool was_audio = audio.slot == dev->slot;
    if (was_audio)
        audio.failed = true;
    const bool was_network = net.slot == dev->slot;
    if (was_network)
        net.failed = true;
    if (hc->rescan && disable_slot(hc, slot)) {
        for (unsigned i = 0; i < storage_limit; ++i) {
            if (storage[i].slot == slot)
                storage[i] = (Storage){.pinned = storage[i].pinned};
        }
        if (was_audio)
            audio.slot = 0;
        if (was_network)
            net.slot = 0;
    }
}

static void scan_hub_port(Controller *hc, Device *hub, unsigned port, bool want_storage, bool initial);

static bool probe_network_configurations(Controller *hc, Device *dev, unsigned total,
                                         unsigned configs, unsigned vendor_protocol, bool gigabit)
{
    unsigned vendor_index = configs;
    for (unsigned index = 0; index < configs && total; ++index) {
        UsbNetworkDescription desc;
        if (network_description(dev->descriptor, total, dev->path.speed, &desc))
            return configure_network(hc, dev, &desc);
        if (vendor_index == configs && vendor_protocol != USB_NET_NONE &&
            vendor_network_description(dev->descriptor, total, dev->path.speed,
                                        vendor_protocol, gigabit, &desc)) {
            if (index + 1 == configs)
                return configure_network(hc, dev, &desc);
            vendor_index = index;
        }
        if (index + 1 < configs)
            total = get_configuration(hc, dev, index + 1);
    }

    /* A vendor configuration can precede a usable standard one. Only
       commit to it once the standard configurations have been checked. */
    if (vendor_index == configs)
        return false;
    total = get_configuration(hc, dev, vendor_index);
    UsbNetworkDescription desc;
    return total && vendor_network_description(dev->descriptor, total, dev->path.speed,
                                               vendor_protocol, gigabit, &desc) &&
           configure_network(hc, dev, &desc);
}

static bool ax88179_device(uint32_t usb_id)
{
    switch (usb_id) {
    case 0x17900b95u: /* ASIX AX88179 */
    case 0x178a0b95u: /* ASIX AX88178A */
    case 0x361004b4u: /* Cypress GX3 */
    case 0x4a002001u: /* D-Link DUB-1312 */
    case 0x00720df6u: /* Sitecom */
    case 0xa10004e8u: /* Samsung */
    case 0x304b17efu: /* Lenovo OneLink Dock */
    case 0x0128050du: /* Belkin B2B128 */
    case 0x0a130930u: /* Toshiba */
    case 0x01790711u: /* MCT U3-A9003 */
    case 0x000e07c9u: /* Allied Telesis AT-UMC2000 */
    case 0x000f07c9u: /* Allied Telesis AT-UMC200 */
    case 0x001007c9u: /* Allied Telesis AT-UMC2000/SP */
        return true;
    default:
        return false;
    }
}

static uint32_t xhci_device_route(const Device *dev)
{
    return dev->path.root << 20 | dev->path.route;
}

/* The route and device descriptor also identify devices without a serial.
 * Storage requires a serial, and Ethernet additionally checks its MAC. */
static bool xhci_read_identity(Controller *hc, Device *dev, XhciDeviceIdentity *identity)
{
    unsigned actual;
    if (control_result(hc, dev, 0x01000680, 0, 18, &actual) != XHCI_SUCCESS || actual != 18 ||
        dev->descriptor[0] != 18 || dev->descriptor[1] != 1)
        return false;
    memcpy(identity->descriptor, dev->descriptor, 18);
    identity->route = xhci_device_route(dev);
    identity->length = 0;
    const unsigned index = identity->descriptor[16];
    if (!index)
        return true;
    if (!control_transfer(hc, dev, 0x03000680, 0, 4))
        return false;
    const unsigned language = dev->descriptor[2] | ((unsigned)dev->descriptor[3] << 8);
    const uint32_t request = 0x03000680 | (index << 16);
    if (!language || !control_transfer(hc, dev, request, language, 2))
        return false;
    const unsigned bytes = dev->descriptor[0];
    if (bytes < 4 || bytes > 128 || (bytes & 1) ||
        !control_transfer(hc, dev, request, language, bytes) ||
        dev->descriptor[0] != bytes || dev->descriptor[1] != 3)
        return false;
    identity->length = bytes - 2;
    memcpy(identity->serial, dev->descriptor + 2, identity->length);
    return true;
}

static bool xhci_device_matches(Controller *hc, Device *dev, const XhciDeviceIdentity *saved)
{
    XhciDeviceIdentity current;
    return xhci_device_route(dev) == saved->route && xhci_read_identity(hc, dev, &current) &&
           current.length == saved->length && !memcmp(current.descriptor, saved->descriptor, 18) &&
           !memcmp(current.serial, saved->serial, current.length);
}

static void probe_device(Controller *hc, DevicePath path, PortProtocol protocol, bool want_storage)
{
    if (!path.speed_id || !path.speed)
        return;
    bool address_failed;
    const unsigned words = (hc->hcc & 4) ? 16 : 8;
    Device *dev = endpoint_zero(hc, path, protocol, words, &address_failed);
    /* A full-speed root device can still be recovering from firmware
     * handoff. Retry only after releasing its old slot, never a hub or
     * a storage transfer, and never retry a second time. */
    if (!dev && address_failed && hc->rescan && !path.route && path.speed == 1 &&
        path.root && hc->slot && disable_slot(hc, hc->slot)) {
        hc->slot = 0;
        volatile uint32_t *sc = root_port(hc, path.root - 1u);
        const uint32_t state = *sc;
        if (!(state & PORT_CONNECTED)) return;
        *sc = (state & PORT_PRESERVE) | PORT_RESET;
        if (!wait_bits(sc, PORT_RESET | PORT_ENABLED, PORT_ENABLED)) return;
        const uint64_t start = bare_time_us();
        while (bare_time_us() - start < 50000u) cpu_pause();
        if (!(*sc & PORT_CONNECTED) || !(*sc & PORT_ENABLED) ||
            ((*sc >> 10) & 15u) != path.speed_id) return;
        dev = endpoint_zero(hc, path, protocol, words, &address_failed);
    }
    if (dev) {
        bare_serial("Fenix86: xHCI USB device descriptor read\n");
        const unsigned device_class = dev->descriptor[4];
        const unsigned configs = dev->descriptor[17];
        const uint32_t usb_id = bare_rndis_read(dev->descriptor + 8);
        const bool rtl8153 = usb_id == 0x81530bdau;
        const unsigned vendor_protocol =
            usb_id == 0x77200b95u ? USB_NET_ASIX :
            ax88179_device(usb_id) ? USB_NET_AX88179 :
            usb_id == 0x81520bdau || rtl8153 ? USB_NET_RTL8152 : USB_NET_NONE;
        const bool hub = device_class == 9;
        const bool probe_network = !hub && hc->want_network && !net.slot &&
            (vendor_protocol != USB_NET_NONE || device_class == 2 || !device_class || device_class == 0xef) &&
            (!network_identity.valid || xhci_device_matches(hc, dev, &network_identity.device));
        const bool probe_audio = !hub && hc->want_audio && !audio.slot &&
            (!audio_identity.valid || xhci_device_matches(hc, dev, &audio_identity.device));
        unsigned total = get_configuration(hc, dev, 0);
        if (hub && total && path.depth < HUB_MAX_DEPTH &&
            configure_hub(hc, dev, total)) {
            hc->slot = 0;
            hub_delay(100000); /* Allow already connected devices to settle after power-on. */
            for (unsigned port = 1; dev->slot && port <= dev->hub_ports && hc->rescan; ++port)
                scan_hub_port(hc, dev, port, want_storage, true);
            dev->hub_poll_at = bare_time_us() + HUB_STATUS_FALLBACK_US;
            return;
        }
        if (!hub) {
            for (unsigned i = 0; i < HID_COUNT; ++i) {
                if (hc->wants[i] && !hid[i].slot && configure_hid(hc, dev, path.speed, total, i)) {
                    hc->slot = 0;
                    queue_report(&hid[i]);
                    bare_serial(i == HID_KEYBOARD ? "Fenix86: xHCI boot keyboard ready\n" :
                                                    "Fenix86: xHCI boot mouse ready\n");
                    return;
                }
            }
            if (probe_audio && configure_audio(hc, dev, total)) {
                hc->slot = 0;
                bare_serial("Fenix86: xHCI USB audio endpoint ready\n");
                if (audio_identity.valid) {
                    audio_identity.valid = false;
                    bare_serial("Fenix86: S3 USB audio rebound\n");
                }
                return;
            }
            const unsigned target = free_storage_target();
            if (want_storage && target < storage_limit && configure_storage(hc, dev, total, target)) {
                hc->slot = 0;
                bare_serial("Fenix86: xHCI USB bulk endpoints ready\n");
                return;
            }
            if (probe_network &&
                probe_network_configurations(hc, dev, total, configs, vendor_protocol, rtl8153)) {
                hc->slot = 0;
                return;
            }
        }
    } else {
        bare_serial("Fenix86: xHCI USB device enumeration failed\n");
    }
    if (hc->slot && disable_slot(hc, hc->slot))
        hc->slot = 0;
}

static void scan_hub_port(Controller *hc, Device *hub, unsigned port, bool want_storage, bool initial)
{
    unsigned state, changed;
    if (!hub_port_status(hc, hub, port, &state, &changed)) {
        retire_device(hc, hub);
        return;
    }
    const bool super = hub->path.speed >= BARE_BOT_SUPER_SPEED;
    const unsigned link = state & HUB_SS_LINK_MASK;
    const bool warm_reset = super && (link == HUB_SS_LINK_INACTIVE || link == HUB_SS_LINK_COMPLIANCE);
    const unsigned connection_changes = HUB_PORT_CHANGE | (super ? HUB_SS_C_CONFIG_ERROR : 0);
    unsigned bit = 1u << (port - 1);
    Device *child = child_at(hc, hub->path.root, hub->slot, port);
    if (!(state & HUB_PORT_CONNECTED) || (changed & connection_changes) || (warm_reset && child)) {
        hub->hub_seen &= (uint16_t)~bit;
        hub->hub_connected_since[port - 1] = 0;
        if (child) {
            retire_device(hc, child);
            child = NULL;
        }
    }
    if (!acknowledge_hub_changes(hc, hub, port, changed)) {
        retire_device(hc, hub);
        return;
    }
    if (!hc->rescan || !(state & HUB_PORT_CONNECTED) || child || (hub->hub_seen & bit) ||
        (super && !(state & HUB_SS_POWER)) || !missing_device(hc, want_storage))
        return;
    uint64_t now = bare_time_us();
    uint64_t *since = &hub->hub_connected_since[port - 1];
    if (!*since)
        *since = now;
    if (!initial && now - *since < 100000)
        return;
    hub->hub_seen |= bit;
    if (!hub_port_feature(hc, hub, port, warm_reset ? HUB_FEATURE_WARM_RESET : HUB_FEATURE_RESET, true))
        return;
    uint64_t deadline = bare_time_us() + 100000;
    do {
        hub_delay(10000);
        if (!hub_port_status(hc, hub, port, &state, &changed) || !(state & HUB_PORT_CONNECTED))
            return;
    } while (((state & HUB_PORT_RESET) || (super && (state & HUB_SS_LINK_MASK) > HUB_SS_LINK_U2)) &&
             bare_time_us() < deadline);
    if (!acknowledge_hub_changes(hc, hub, port, changed) ||
        (state & (HUB_PORT_RESET | HUB_PORT_ENABLED)) != HUB_PORT_ENABLED ||
        (super && (!(state & HUB_SS_POWER) || (state & HUB_SS_SPEED_MASK) ||
                   (state & HUB_SS_LINK_MASK) > HUB_SS_LINK_U2)))
        return;

    DevicePath path = {
        .root = hub->path.root, .route = hub->path.route | (port << (4 * hub->path.depth)),
        .depth = hub->path.depth + 1, .parent = hub->slot, .port = port,
        .speed = super ? BARE_BOT_SUPER_SPEED :
                 (state & HUB_PORT_HIGH ? 3u : (state & HUB_PORT_LOW ? 2u : 1u)),
    };
    const PortProtocol protocol = port_protocol(hc, path.root);
    path.speed_id = legacy_speed_id(protocol, path.speed);
    if (super && hub->hub_extended_status) {
        unsigned actual = 0;
        const unsigned code = control_result(hc, hub, 0x000200a3, port, 8, &actual);
        if (code != XHCI_SUCCESS && (code != XHCI_STALL || !recover_control_stall(hc, hub))) {
            retire_device(hc, hub);
            return;
        }
        if (code == XHCI_SUCCESS && actual == 8) {
            const unsigned latest = hub->descriptor[0] | (unsigned)hub->descriptor[1] << 8;
            const unsigned changes = hub->descriptor[2] | (unsigned)hub->descriptor[3] << 8;
            if ((latest & (HUB_PORT_CONNECTED | HUB_PORT_ENABLED | HUB_PORT_RESET)) !=
                (HUB_PORT_CONNECTED | HUB_PORT_ENABLED) || !(latest & HUB_SS_POWER) ||
                (latest & HUB_SS_LINK_MASK) > HUB_SS_LINK_U2 || (changes & connection_changes))
                return;
            const unsigned id = enhanced_speed_id(protocol, hub->hub_sublinks, read_le32(hub->descriptor + 4));
            if (id)
                path.speed_id = id;
        }
    }
    if (path.speed < 3) {
        path.translator = hub->path.speed == 3 ? (hub->slot | (port << 8)) : hub->path.translator;
        path.multi_tt = hub->path.speed == 3 ? hub->hub_multi_tt : hub->path.multi_tt;
    }
    probe_device(hc, path, protocol, want_storage);
}

static void probe_port(Controller *hc, unsigned index, bool want_storage)
{
    volatile uint32_t *sc = root_port(hc, index);
    if (!hc->rescan || hc->visited[index] || !(*sc & PORT_CONNECTED))
        return;
    hc->visited[index] = true;
    bare_serial("Fenix86: xHCI root port device detected\n");
    const unsigned id = port_speed(sc);
    const PortProtocol protocol = port_protocol(hc, index + 1);
    const DevicePath path = {.root = index + 1, .speed_id = id, .speed = protocol_speed(protocol, id)};
    probe_device(hc, path, protocol, want_storage);
}

static bool initialize(uintptr_t base, bool want_keyboard, bool want_mouse, bool want_storage,
                       bool want_audio, bool want_network)
{
    volatile uint32_t *cap = (void *)base;
    uint32_t first = REG(cap, 0), hcc = REG(cap, HCCPARAMS1);
    uint32_t hcs1 = REG(cap, HCSPARAMS1), hcs2 = REG(cap, HCSPARAMS2);
    unsigned op_offset = first & 255, ports = hcs1 >> 24;
    unsigned scratchpads = (hcs2 >> 27) | (((hcs2 >> 21) & 31) << 5);
    unsigned doorbell = REG(cap, DBOFF) & ~3u;
    unsigned runtime = REG(cap, RTSOFF) & ~31u;
    if ((first >> 16) < 0x0100 || (first >> 16) > 0x0200 || op_offset < 0x20 ||
        (op_offset & 3) || !(hcs1 & 255) || !ports || scratchpads > MAX_SCRATCHPADS ||
        doorbell < 0x20 || doorbell > BARE_XHCI_MMIO_BYTES - (MAX_SLOTS + 1) * 4 ||
        runtime < 0x20 || runtime > BARE_XHCI_MMIO_BYTES - 0x40 ||
        (!(hcc & 1) && (uint64_t)(uintptr_t)&dma + sizeof(dma) - 1 > UINT32_MAX) ||
        !firmware_handoff(cap, hcc))
        return false;

    volatile uint32_t *op = cap + op_offset / 4;
    if (!wait_bits(&REG(op, USBSTS), ST_NOT_READY, 0))
        return false;
    REG(op, USBCMD) &= ~(uint32_t)CMD_RUN;
    if (!wait_bits(&REG(op, USBSTS), ST_HALTED, ST_HALTED))
        return false;
    REG(op, USBCMD) = CMD_RESET;
    if (!wait_bits(&REG(op, USBCMD), CMD_RESET, 0) ||
        !wait_bits(&REG(op, USBSTS), ST_NOT_READY, 0) || !(REG(op, PAGESIZE) & 1))
        return false;

    memset(&dma, 0, sizeof(dma));
    if (scratchpads) {
        dma.dcbaa[0] = (uintptr_t)dma.scratchpad;
        for (unsigned i = 0; i < scratchpads; ++i)
            dma.scratchpad[i] = (uintptr_t)dma.pages[i];
    }
    dma.segment = (EventSegment){(uintptr_t)dma.event, RING_COUNT, 0};

    volatile uint32_t *interrupter = cap + (runtime + 0x20) / 4;
    address64(&REG(op, DCBAAP), (uintptr_t)dma.dcbaa);
    address64(&REG(op, CRCR), (uintptr_t)dma.command | 1);
    unsigned slots = hcs1 & 255;
    REG(op, CONFIG) = slots >= MAX_SLOTS ? MAX_SLOTS : slots;
    REG(interrupter, ERSTSZ) = 1;
    address64(&REG(interrupter, ERDP), (uintptr_t)dma.event);
    address64(&REG(interrupter, ERSTBA), (uintptr_t)&dma.segment);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(op, USBCMD) = CMD_RUN;
    host = (Controller){.doorbell = cap + doorbell / 4, .interrupter = interrupter,
                        .cap = cap, .op = op, .hcc = hcc, .ports = ports,
                        .slots = slots >= MAX_SLOTS ? MAX_SLOTS : slots,
                        .command_cycle = 1, .event_cycle = 1,
                        .wants = {want_keyboard, want_mouse}, .want_audio = want_audio, .want_network = want_network, .rescan = true};
    Trb event;
    bool ok = wait_bits(&REG(op, USBSTS), ST_HALTED, 0) &&
              command(&host, TRB_NOOP, 0, 0, &event);
    if (ok) {
        bare_serial("Fenix86: xHCI command ring ready\n");
        if (hcc & 8) {
            for (unsigned i = 0; i < ports; ++i) {
                volatile uint32_t *sc = &REG(op, PORTSC + i * PORT_STRIDE);
                uint32_t state = *sc;
                if (!(state & PORT_POWER)) {
                    *sc = (state & PORT_PRESERVE) | PORT_POWER;
                }
            }
        }
        /* A controller reset can delay connection status even for ports
         * already powered by firmware. Debounce once across all root ports
         * before the initial scan, including fixed-power controllers. */
        hub_delay(100000);
        for (unsigned i = 0; i < ports && host.rescan; ++i) {
            volatile uint32_t *sc = root_port(&host, i);
            uint32_t state = *sc;
            if (state & PORT_CONNECTION_CHANGED)
                *sc = (state & PORT_PRESERVE) | PORT_CONNECTION_CHANGED;
            if (missing_device(&host, want_storage))
                probe_port(&host, i, want_storage);
        }
        if (want_keyboard || want_mouse || want_audio || storage[0].slot || storage_hotplug || want_network) {
            host.running = true;
            return true;
        }
    }
    REG(op, USBCMD) = 0;
    return wait_bits(&REG(op, USBSTS), ST_HALTED, ST_HALTED) && ok;
}

void bare_xhci_start(bool high_mmio, bool want_keyboard, bool want_mouse, unsigned storage_targets,
                     bool removable_hotplug, bool want_floppy, bool want_audio, bool want_network)
{
    storage_hotplug = removable_hotplug;
    storage_floppy = want_floppy;
    storage_limit = storage_targets < BARE_XHCI_STORAGE_TARGETS ? storage_targets : BARE_XHCI_STORAGE_TARGETS;
    unsigned cursor = 0;
    BarePci device;
    while (bare_pci_next(0x0c03, &cursor, &device)) {
        uintptr_t base = bare_xhci_base(device, high_mmio);
        if (base) {
            bare_pci_enable_dma(device);
            host_pci = device;
            if (!initialize(base, want_keyboard, want_mouse, storage_limit != 0, want_audio, want_network))
                bare_serial("Fenix86: xHCI initialization failed\n");
            return;
        }
    }
    bare_serial("Fenix86: xHCI controller unavailable\n");
}

static void push_report(Hid *device, const uint8_t *report)
{
    if (device->write - device->read == HID_REPORTS)
        ++device->read;
    memcpy(device->reports[device->write++ % HID_REPORTS], report, device->length);
}

static void hid_disconnect(Hid *device)
{
    if (!device->pending)
        return;
    device->pending = NULL;
    device->read = device->write = 0;
    device->release = true;
    bare_serial(device->kind == HID_KEYBOARD ?
                "Fenix86: xHCI keyboard disconnected or transfer failed\n" :
                "Fenix86: xHCI mouse disconnected or transfer failed\n");
}

static void hid_completion(const Trb *event)
{
    if ((event->control >> 10 & 63) != TRB_TRANSFER_EVENT)
        return;
    for (unsigned i = 0; i < HID_COUNT; ++i) {
        Hid *device = &hid[i];
        if (!device->pending || event->parameter != (uintptr_t)device->pending ||
            (event->control >> 24) != device->slot ||
            ((event->control >> 16) & 31) != device->endpoint.id)
            continue;
        if ((event->status >> 24) != 1 || (event->status & 0xffffffu)) {
            hid_disconnect(device);
            return;
        }
        push_report(device, dma.report[i]);
        queue_report(device);
        if (!device->received) {
            device->received = true;
            bare_serial(i == HID_KEYBOARD ? "Fenix86: xHCI keyboard report received\n" :
                                             "Fenix86: xHCI mouse report received\n");
        }
        return;
    }
}

static uint32_t implicit_feedback_rate(unsigned bytes)
{
    const unsigned nominal = 6u << audio.feedback_interval;
    const unsigned count = bytes / audio.feedback_frame_bytes;
    if (bytes % audio.feedback_frame_bytes || count + 2 < nominal || count > nominal + 2) {
        audio.feedback_intervals = audio.feedback_samples = 0;
        return 0;
    }
    audio.feedback_samples += count;
    if (++audio.feedback_intervals < 8)
        return 0;
    const uint32_t rate = ((audio.feedback_samples << audio.interval) * BARE_UAC1_FEEDBACK_ONE) /
                          (8u << audio.feedback_interval);
    audio.feedback_samples = audio.feedback_intervals = 0;
    const unsigned target = audio.frames * BARE_UAC1_FEEDBACK_ONE;
    const unsigned tolerance = target / 24;
    const unsigned capacity = audio.capacity_frames < audio.frames + 2 ? audio.capacity_frames : audio.frames + 2;
    return rate >= target - tolerance && rate <= target + tolerance &&
           rate <= capacity * BARE_UAC1_FEEDBACK_ONE ? rate : 0;
}

static bool hub_completion(const Trb *event)
{
    const unsigned slot = event->control >> 24;
    if (!slot || slot > host.slots || (event->control >> 10 & 63) != TRB_TRANSFER_EVENT)
        return false;
    Device *hub = &dma.devices[slot - 1];
    if (!hub->slot || !hub->hub_pending || event->parameter != (uintptr_t)hub->hub_pending ||
        ((event->control >> 16) & 31) != hub->hub_status.id)
        return false;
    hub->hub_pending = NULL;
    if ((event->status >> 24) != XHCI_SUCCESS || (event->status & 0xffffffu)) {
        hub->hub_status.id = 0;
        hub->hub_poll_at = 0;
        return true;
    }
    const uint8_t *report = dma.hub_reports[slot - 1];
    unsigned changes = report[0];
    if (hub->hub_ports >= 8)
        changes |= (unsigned)report[1] << 8;
    hub->hub_changes |= changes & ((1u << (hub->hub_ports + 1)) - 1);
    return true;
}

static void transfer_completion(const Trb *event)
{
    if (hub_completion(event) || network_completion(event))
        return;
    if (audio.slot && audio.feedback_pending &&
        (event->control >> 10 & 63) == TRB_TRANSFER_EVENT &&
        (event->control >> 24) == audio.slot && ((event->control >> 16) & 31) == audio.feedback.id &&
        event->parameter == (uintptr_t)&dma.audio_feedback[audio.feedback_completed]) {
        const unsigned code = event->status >> 24;
        if (code == XHCI_RING_UNDERRUN || code == XHCI_RING_OVERRUN)
            return;
        const unsigned remaining = event->status & 0xffffffu;
        uint32_t rate = 0;
        if (audio.feedback_frame_bytes) {
            if ((code == XHCI_SUCCESS || code == XHCI_SHORT_PACKET) && remaining <= audio.feedback_payload)
                rate = implicit_feedback_rate(audio.feedback_payload - remaining);
            else
                audio.feedback_intervals = audio.feedback_samples = 0;
        } else if (code == XHCI_SUCCESS && !remaining) {
            rate = bare_usb_audio_feedback_rate(dma.audio_feedback_data[audio.feedback_completed],
                audio.feedback_payload, audio.interval, audio.frames, audio.capacity_frames);
        }
        if (rate) {
            if (!audio.feedback_deadline)
                bare_serial(audio.feedback_frame_bytes ? "Fenix86: xHCI USB audio implicit feedback received\n" :
                                                         "Fenix86: xHCI USB audio feedback received\n");
            audio.feedback_rate = rate;
            audio.feedback_deadline = bare_time_us() + 3000000;
        }
        audio.feedback_completed = (audio.feedback_completed + 1) % (RING_COUNT - 1);
        --audio.feedback_pending;
        return;
    }
    if (audio.slot && audio.pending &&
        (event->control >> 10 & 63) == TRB_TRANSFER_EVENT &&
        (event->control >> 24) == audio.slot && ((event->control >> 16) & 31) == audio.endpoint.id &&
        event->parameter == (uintptr_t)&dma.audio[audio.completed]) {
        const unsigned code = event->status >> 24;
        if (code == XHCI_RING_UNDERRUN)
            return; /* This event names the empty ring cell, not a completed transfer. */
        audio.completed = (audio.completed + 1) % (RING_COUNT - 1);
        --audio.pending;
        if (code == XHCI_SUCCESS) {
            if (!audio.playing) {
                audio.playing = true;
                bare_serial("Fenix86: xHCI USB audio packet delivered\n");
            }
        } else if (code != XHCI_MISSED_SERVICE) {
            audio.failed = true;
            bare_serial("Fenix86: xHCI USB audio transfer failed\n");
        }
        return;
    }
    hid_completion(event);
}

unsigned bare_xhci_audio_class(void)
{
    return audio.slot && !audio.failed ? audio.version : 0;
}

bool bare_xhci_audio_playing(void)
{
    return bare_xhci_audio_class() && audio.playing;
}

void bare_xhci_audio_pump(void (*fill)(int16_t *dst, int frames))
{
    if (!bare_xhci_audio_class())
        return;
    const uint32_t isoch_asap = (TRB_ISOCH << 10) | (UINT32_C(1) << 31);
    if (audio.feedback.id && audio.feedback_pending < AUDIO_FEEDBACK_DEPTH) {
        do {
            queue_transfer(&audio.feedback, dma.audio_feedback,
                           dma.audio_feedback_data[audio.feedback.index], audio.feedback_payload,
                           isoch_asap | (audio.feedback_frame_bytes ? 1u << 2 : 0));
            ++audio.feedback_pending;
        } while (audio.feedback_pending < AUDIO_FEEDBACK_DEPTH);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        REG(host.doorbell, audio.slot * 4) = audio.feedback.id;
    }
    if (audio.feedback_rate && bare_time_us() >= audio.feedback_deadline)
        audio.feedback_rate = 0;
    const unsigned pending = audio.pending;
    const unsigned rate = audio.feedback_rate ? audio.feedback_rate : audio.frames * BARE_UAC1_FEEDBACK_ONE;
    while (audio.pending < AUDIO_DEPTH) {
        int16_t *pcm = dma.audio_pcm[audio.endpoint.index];
        const unsigned frames = bare_uac1_packet_frames(rate, &audio.phase);
        fill(pcm, frames);
        bare_usb_audio_expand(pcm, frames, audio.sample_bytes);
        queue_transfer(&audio.endpoint, dma.audio, pcm, frames * audio.sample_bytes * 2, isoch_asap);
        ++audio.pending;
    }
    if (audio.pending != pending) {
        __atomic_thread_fence(__ATOMIC_RELEASE);
        REG(host.doorbell, audio.slot * 4) = audio.endpoint.id;
    }
}

static bool acknowledge_hub_status(Device *hub)
{
    unsigned actual;
    if (control_result(&host, hub, 0x00a0, 0, 4, &actual) != XHCI_SUCCESS || actual != 4)
        return false;
    unsigned changed = hub->descriptor[2];
    for (unsigned bit = 0; bit < 2; ++bit)
        if ((changed & (1u << bit)) && !control_transfer(&host, hub, 0x0120 | (bit << 16), 0, 0))
            return false;
    return true;
}

static void service_hub(Device *hub, uint64_t now)
{
    if (hub->hub_changes & 1) {
        hub->hub_changes &= ~1u;
        if (!acknowledge_hub_status(hub)) {
            retire_device(&host, hub);
            return;
        }
    }

    /* A debounce deadline still needs service when the link sends no second report. */
    unsigned ports = hub->hub_changes >> 1;
    if (missing_device(&host, storage_hotplug)) {
        for (unsigned i = 0; i < hub->hub_ports; ++i) {
            uint64_t since = hub->hub_connected_since[i];
            if (since && now >= since + 100000 && !(hub->hub_seen & (1u << i)))
                ports |= 1u << i;
        }
    }
    unsigned port = 0;
    if (ports) {
        port = (unsigned)__builtin_ctz(ports) + 1;
        hub->hub_changes &= ~(1u << port);
    } else if (now >= hub->hub_poll_at) {
        if (++hub->hub_next > hub->hub_ports)
            hub->hub_next = 1;
        port = hub->hub_next;
        hub->hub_poll_at = now + (hub->hub_status.id ? HUB_STATUS_FALLBACK_US : 20000);
    }
    if (port)
        scan_hub_port(&host, hub, port, storage_hotplug, false);
    if (!hub->slot || !host.rescan || !hub->hub_status.id || hub->hub_pending || hub->hub_changes)
        return;

    const unsigned slot = hub->slot;
    const unsigned bytes = (hub->hub_ports + 8) / 8;
    hub->hub_pending = queue_transfer(&hub->hub_status, dma.hub_status[slot - 1],
                                      dma.hub_reports[slot - 1], bytes, TRB_NORMAL << 10);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(host.doorbell, slot * 4) = hub->hub_status.id;
}

void bare_xhci_poll(void)
{
    if (!host.running)
        return;
    Trb event;
    for (unsigned i = 0; i < RING_COUNT && take_event(&host, &event); ++i)
        transfer_completion(&event);
    if (net.bound) {
        network_submit_waiting_frame();
        network_queue_rx();
        network_queue_notification();
        if (net.slot && !net.failed && network_vendor_protocol(net.protocol) &&
            bare_time_us() >= net.link_poll_at) {
            net.link_poll_at = bare_time_us() + USB_NETWORK_LINK_POLL_US;
            network_check_polled_link();
        }
        if (net.slot && !net.failed && net.protocol == USB_NET_RNDIS) {
            Device *dev = &dma.devices[net.slot - 1];
            if (net.rndis_pending) {
                net.rndis_pending = false;
                const unsigned received = rndis_get(&host, dev, net.control);
                rndis_indication(dev->descriptor, received);
            }
            if (bare_time_us() >= net.rndis_keepalive) {
                net.rndis_keepalive = bare_time_us() + RNDIS_KEEPALIVE_US;
                rndis_exchange(&host, dev, net.control, BARE_RNDIS_KEEPALIVE, 12, 16);
            }
        }
    }
    uint64_t now = bare_time_us();
    if (now < host.next_scan)
        return;
    host.next_scan = now + 20000;
    for (unsigned index = 0; index < host.ports; ++index) {
        volatile uint32_t *sc = root_port(&host, index);
        uint32_t state = *sc;
        bool changed = (state & PORT_CONNECTION_CHANGED) != 0;
        bool disconnected = !(state & PORT_CONNECTED);
        if (changed)
            *sc = (state & PORT_PRESERVE) | PORT_CONNECTION_CHANGED;
        if (changed || disconnected) {
            host.visited[index] = false;
            Device *dev = child_at(&host, index + 1, 0, 0);
            if (dev)
                retire_device(&host, dev);
        }
        if (missing_device(&host, storage_hotplug))
            probe_port(&host, index, storage_hotplug);
    }
    for (unsigned i = 0; i < host.slots && host.rescan; ++i) {
        Device *hub = &dma.devices[i];
        if (!hub->slot || !hub->hub_ports)
            continue;
        service_hub(hub, now);
    }
    for (unsigned i = 0; i < HID_COUNT; ++i) {
        if (hid[i].slot && !hid[i].pending)
            retire_device(&host, &dma.devices[hid[i].slot - 1]);
    }
}

static bool hid_report(Hid *device, uint8_t *report, unsigned length)
{
    if (device->release) {
        device->release = false;
        memset(report, 0, length);
        return true;
    }
    if (device->read == device->write)
        return false;
    memcpy(report, device->reports[device->read++ % HID_REPORTS], device->length);
    return true;
}

bool bare_xhci_keyboard(uint8_t report[BARE_USB_KEYBOARD_BYTES])
{
    return hid_report(&hid[HID_KEYBOARD], report, BARE_USB_KEYBOARD_BYTES);
}

bool bare_xhci_mouse(BareUsbMouse *mouse)
{
    Hid *device = &hid[HID_MOUSE];
    uint8_t report[BARE_USB_KEYBOARD_BYTES];
    const bool release = device->release;
    if (!hid_report(device, report, sizeof(report)))
        return false;
    if (release) {
        *mouse = (BareUsbMouse){0};
        return true;
    }
    return bare_usb_decode_mouse(&device->mouse, report, device->length, mouse);
}

bool bare_xhci_storage_ready(unsigned target)
{
    if (target >= storage_limit)
        return false;
    Storage *device = &storage[target];
    if (!device->slot || device->failed)
        return false;
    if ((*device->port & (PORT_CONNECTED | PORT_CONNECTION_CHANGED)) != PORT_CONNECTED)
        device->failed = true;
    return !device->failed;
}

uint32_t bare_xhci_storage_generation(unsigned target)
{
    return target < storage_limit ? storage[target].generation : 0;
}

void bare_xhci_storage_pin(unsigned target)
{
    if (target < storage_limit && storage[target].slot)
        storage[target].pinned = true;
}

bool bare_xhci_storage_ufi(unsigned target)
{
    return target < storage_limit && storage[target].bot.ufi;
}

unsigned bare_xhci_storage_max_lun(unsigned target)
{
    return target < storage_limit ? storage[target].max_lun : 0;
}

unsigned bare_xhci_storage_transfer_limit(unsigned target)
{
    return target < storage_limit ? storage[target].transfer_limit : 0;
}

static bool clear_bulk_tt(Controller *hc, Device *dev, unsigned endpoint, bool in)
{
    if (!dev->path.translator)
        return true;
    const unsigned slot = dev->path.translator & 0xff;
    const unsigned port = dev->path.translator >> 8;
    if (!slot || slot > hc->slots || !port)
        return false;
    Device *hub = &dma.devices[slot - 1];
    const volatile uint32_t *output = dev->output;
    const unsigned address = output[3] & 0x7f;
    if (hub->slot != slot || hub->path.speed != BARE_BOT_HIGH_SPEED ||
        hub->path.root != dev->path.root || port > hub->hub_ports || !address)
        return false;

    /* USB 2.0 Clear TT Buffer addresses the child by USB address, not xHCI slot. */
    const unsigned value = endpoint | (address << 4) | (2u << 11) | ((unsigned)in << 15);
    const unsigned index = dev->path.multi_tt ? port : 1;
    bool accepted;
    return optional_control(hc, hub, 0x0823 | (value << 16), index, 0, &accepted) && accepted;
}

bool bare_xhci_storage_clear_halt(unsigned index, bool in)
{
    enum { EP_RUNNING = 1, EP_HALTED = 2, EP_STOPPED = 3 };
    if (!bare_xhci_storage_ready(index))
        return false;
    Storage *device = &storage[index];
    Device *dev = &dma.devices[device->slot - 1];
    Endpoint *ep = &device->bulk[in];
    const BareUsbBulkEndpoint *usb = &device->bot.endpoints[in];
    const volatile uint32_t *output = dev->output + ep->id * dev->context_words;
    const unsigned state = output[0] & 7;
    const unsigned target = (dev->slot << 24) | (ep->id << 16);
    const uint64_t dequeue = (uintptr_t)&dma.bulk[index][in][ep->index] | ep->cycle;
    Trb event;

    if (state == EP_HALTED) {
        if (command(&host, TRB_RESET_ENDPOINT, 0, target, &event) &&
            clear_bulk_tt(&host, dev, usb->number, in) &&
            control_transfer(&host, dev, 0x0102, (in << 7) | usb->number, 0) &&
            command(&host, TRB_SET_DEQUEUE, dequeue, target, &event))
            return true;
        goto failed;
    }
    if ((state != EP_RUNNING && state != EP_STOPPED) ||
        !control_transfer(&host, dev, 0x0102, (in << 7) | usb->number, 0))
        goto failed;

    /* Reset the host toggle or sequence number on a non-halted idle endpoint. */
    dev->input[0] = UINT32_C(1) << ep->id;
    dev->input[1] = 0;
    prepare_endpoint(dev, dma.bulk[index][in], ep->id, in ? 6 : 2, usb->packet, 0, 0);
    uint32_t *input = dev->input + (ep->id + 1) * dev->context_words;
    input[1] |= (unsigned)usb->burst << 8;
    input[2] = (uint32_t)dequeue;
    input[3] = (uint32_t)(dequeue >> 32);
    bool configured = command(&host, TRB_CONFIGURE_ENDPOINT, (uintptr_t)dev->input,
                              dev->slot << 24, &event);
    dev->input[0] = 0;
    if (configured)
        return true;
failed:
    device->failed = true;
    return false;
}

bool bare_xhci_storage_cbi(unsigned index)
{
    return index < storage_limit && storage[index].cbi.id;
}

BareUsbBulkResult bare_xhci_cbi_command(unsigned index, const uint8_t *packet)
{
    if (!bare_xhci_storage_cbi(index) || !bare_xhci_storage_ready(index))
        return BARE_USB_BULK_ERROR;
    Storage *device = &storage[index];
    Device *dev = &dma.devices[device->slot - 1];
    bool accepted;
    memcpy(dev->descriptor, packet, 12);
    if (!optional_control(&host, dev, 0x0021, device->bot.interface, 12, &accepted))
        return BARE_USB_BULK_ERROR;
    return accepted ? BARE_USB_BULK_OK : BARE_USB_BULK_STALL;
}

bool bare_xhci_cbi_status(unsigned index, uint8_t *status)
{
    if (!bare_xhci_storage_cbi(index) || !bare_xhci_storage_ready(index))
        return false;
    Storage *device = &storage[index];
    uint8_t *bounce = dma.bounce[index];
    Trb *trb = queue_transfer(&device->cbi, dma.cbi[index], bounce, 2, (TRB_NORMAL << 10) | (1u << 2));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(host.doorbell, device->slot * 4) = device->cbi.id;
    Trb event;
    if (!wait_event(&host, TRB_TRANSFER_EVENT, (uintptr_t)trb, device->slot, &event) ||
        event.status != (XHCI_SUCCESS << 24)) {
        device->failed = true;
        return false;
    }
    memcpy(status, bounce, 2);
    return true;
}

bool bare_xhci_storage_recover(unsigned index)
{
    if (!bare_xhci_storage_ready(index))
        return false;
    Storage *device = &storage[index];
    Device *dev = &dma.devices[device->slot - 1];
    if (device->cbi.id) {
        const uint8_t reset[12] = {0x1d, 0x04, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        uint8_t status[2];
        return bare_xhci_cbi_command(index, reset) == BARE_USB_BULK_OK &&
               bare_xhci_cbi_status(index, status) &&
               bare_xhci_storage_clear_halt(index, true) && bare_xhci_storage_clear_halt(index, false);
    }
    return control_transfer(&host, dev, 0xff21, device->bot.interface, 0) &&
           bare_xhci_storage_clear_halt(index, true) && bare_xhci_storage_clear_halt(index, false);
}

BareUsbBulkResult bare_xhci_bulk(unsigned index, bool in, void *data, unsigned length, unsigned *actual)
{
    if (!bare_xhci_storage_ready(index) || !data || !length || length > storage[index].transfer_limit)
        return BARE_USB_BULK_ERROR;
    Storage *device = &storage[index];
    /* Align the DMA window at runtime. A single TRB cannot cross a 64 KiB boundary. */
    const uintptr_t mask = BARE_USB_SUPER_READ_BYTES - 1;
    void *bounce = (void *)(((uintptr_t)dma.bounce[index] + mask) & ~mask);
    if (!in)
        memcpy(bounce, data, length);
    Endpoint *ep = &device->bulk[in];
    Trb *trb = queue_transfer(ep, dma.bulk[index][in], bounce, length, (TRB_NORMAL << 10) | (1u << 2));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(host.doorbell, device->slot * 4) = ep->id;
    Trb event;
    if (!wait_event(&host, TRB_TRANSFER_EVENT, (uintptr_t)trb, 0, &event)) {
        device->failed = true;
        return BARE_USB_BULK_ERROR;
    }
    unsigned completion = event.status >> 24, remaining = event.status & 0xffffffu;
    const bool stalled = completion == XHCI_STALL;
    if ((!stalled && completion != XHCI_SUCCESS && completion != XHCI_SHORT_PACKET) ||
        remaining > length) {
        device->failed = true;
        return BARE_USB_BULK_ERROR;
    }
    if (!stalled && remaining && (!in || !actual))
        return BARE_USB_BULK_ERROR;
    if (in && (!stalled || actual))
        memcpy(data, bounce, length - remaining);
    if (actual)
        *actual = length - remaining;
    return stalled ? BARE_USB_BULK_STALL : BARE_USB_BULK_OK;
}

/* Host S3 for xHCI storage, HID, audio and networking. */
static struct {
    uint32_t pci_id, bar_low, bar_high;
    uint16_t command;
    bool touched, wanted[HID_COUNT], present[HID_COUNT], want_network, want_audio;
} s3;

bool bare_s3_xhci_identity(unsigned target, uint8_t descriptor[18], uint8_t serial[126],
                        unsigned *length, uint32_t *route)
{
    if (!bare_xhci_storage_ready(target))
        return false;
    Device *dev = &dma.devices[storage[target].slot - 1];
    XhciDeviceIdentity identity;
    if (!xhci_read_identity(&host, dev, &identity) || !identity.length)
        return false;
    memcpy(descriptor, identity.descriptor, 18);
    memcpy(serial, identity.serial, identity.length);
    *length = identity.length;
    *route = identity.route;
    return true;
}

bool bare_s3_xhci_network_ready(void)
{
    return host.running && host.want_network && net.bound &&
           ((net.slot && !net.failed) || network_identity.valid);
}

bool bare_s3_xhci_network_suspended(void)
{
    return s3.touched && !host.running && s3.want_network && net.bound && network_identity.valid;
}

static bool s3_save_network(void)
{
    if (!net.bound)
        return true;
    if (!net.slot || net.failed)
        return network_identity.valid;
    const uint64_t deadline = bare_time_us() + 20000;
    while (net.pending[0] || net.tx_zero || net.tx_waiting) {
        Trb event;
        if (take_event(&host, &event))
            transfer_completion(&event);
        network_submit_waiting_frame();
        if (net.failed || bare_time_us() >= deadline) {
            bare_serial("Fenix86: S3 USB Ethernet transmit did not drain\n");
            return false;
        }
        cpu_pause();
    }
    Device *dev = &dma.devices[net.slot - 1];
    XhciDeviceIdentity saved;
    if (!xhci_read_identity(&host, dev, &saved))
        return false;
    network_identity.device = saved;
    network_identity.protocol = net.protocol;
    network_identity.valid = true;
    return true;
}

static bool s3_save_audio(void)
{
    if (!audio.slot)
        return true;
    Device *dev = &dma.devices[audio.slot - 1];
    XhciDeviceIdentity saved;
    if (!xhci_read_identity(&host, dev, &saved))
        return false;
    audio_identity.device = saved;
    audio_identity.valid = true;
    return true;
}

static bool s3_xhci_mmio(void)
{
    return bare_pci_read(host_pci, 0) == s3.pci_id &&
           bare_xhci_base(host_pci, true) == (uintptr_t)host.cap;
}

static bool s3_xhci_halt(void)
{
    if (!s3_xhci_mmio())
        return false;
    REG(host.op, USBCMD) &= ~(uint32_t)CMD_RUN;
    return wait_bits(&REG(host.op, USBSTS), ST_HALTED, ST_HALTED);
}

static bool s3_xhci_cut_dma(void)
{
    if (bare_pci_read(host_pci, 0) != s3.pci_id)
        return false;
    bare_pci_set_command(host_pci, (uint16_t)bare_pci_read(host_pci, 4) & ~4u);
    return !(bare_pci_read(host_pci, 4) & 4);
}

void bare_s3_xhci_abort(void)
{
    if (!s3.touched)
        return;
    const bool disabled = s3_xhci_cut_dma();
    const bool halted = s3_xhci_halt();
    host.running = false;
    bare_serial(disabled && halted ? "Fenix86: S3 xhci dma cleaned\n" :
                                    "Fenix86: S3 xhci dma cleanup unconfirmed\n");
}

bool bare_s3_xhci_resume(void)
{
    if (!s3.touched)
        return true;
    if (bare_pci_read(host_pci, 0) != s3.pci_id)
        return false;
    bare_pci_set_command(host_pci, 0);
    bare_pci_write(host_pci, 0x10, s3.bar_low);
    if ((s3.bar_low & 7) == 4)
        bare_pci_write(host_pci, 0x14, s3.bar_high);
    bare_pci_set_command(host_pci, s3.command & ~4u);
    if (!s3_xhci_cut_dma() || !s3_xhci_halt())
        return false;

    const uintptr_t base = (uintptr_t)host.cap;
    memset(storage, 0, sizeof(storage));
    memset(hid, 0, sizeof(hid));
    /* Audio is serviced on the BSP. The stopped controller and cleared bus
     * mastering let us discard its queued PCM and stale feedback state. */
    memset(&audio, 0, sizeof(audio));
    /* No ring pointers or partial packets survive the controller reset. Keep
     * the guest binding and MAC so enumeration cannot replace the adapter. */
    const bool bound = net.bound;
    uint8_t mac[6];
    memcpy(mac, net.mac, sizeof(mac));
    memset(&net, 0, sizeof(net));
    net.bound = bound;
    memcpy(net.mac, mac, sizeof(mac));
    bare_pci_enable_dma(host_pci);
    if (!initialize(base, s3.wanted[HID_KEYBOARD], s3.wanted[HID_MOUSE],
                    storage_limit != 0, s3.want_audio, s3.want_network) || !host.running) {
        s3_xhci_cut_dma();
        return false;
    }
    for (unsigned i = 0; i < HID_COUNT; ++i) {
        if (s3.present[i] && !hid[i].slot) {
            s3_xhci_cut_dma();
            host.running = false;
            return false;
        }
        hid[i].release = s3.present[i];
    }
    s3.touched = false;
    if (bound)
        bare_serial(net.slot ? "Fenix86: S3 USB Ethernet rebound\n" :
                               "Fenix86: S3 USB Ethernet awaiting original adapter\n");
    if (audio_identity.valid)
        bare_serial("Fenix86: S3 USB audio awaiting original device\n");
    bare_serial("Fenix86: S3 xhci rings restored\n");
    return true;
}

bool bare_s3_xhci_suspend(void)
{
    s3.touched = false;
    if (!host.running)
        return true;
    if (!s3_save_network() || !s3_save_audio())
        return false;
    s3.want_network = host.want_network;
    s3.want_audio = host.want_audio;
    s3.pci_id = bare_pci_read(host_pci, 0);
    s3.bar_low = bare_pci_read(host_pci, 0x10);
    s3.bar_high = bare_pci_read(host_pci, 0x14);
    s3.command = (uint16_t)bare_pci_read(host_pci, 4);
    for (unsigned i = 0; i < HID_COUNT; ++i) {
        s3.wanted[i] = host.wants[i];
        s3.present[i] = hid[i].slot != 0;
    }
    s3.touched = true;
    const bool halted = s3_xhci_halt();
    const bool disabled = s3_xhci_cut_dma();
    host.running = false;
    if (halted && disabled) {
        bare_serial("Fenix86: S3 xhci dma stopped\n");
        return true;
    }
    /* An unsuccessful stop cannot be returned as an ordinary cancellation
     * because the controller and guest's storage binding may have changed. */
    bare_s3_xhci_abort();
    bare_halt();
}
