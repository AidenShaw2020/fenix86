/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "laptop/suspend.h"
#include "boot.h"
#include "ehci.h"
#include "ohci.h"
#include "storage_pci.h"
#include "uhci.h"
#include "upgrade-hash.h"
#include "usb_storage.h"
#include "floppy_geometry.h"
#include "xhci.h"
#include <stdlib.h>
#include <string.h>

typedef enum { BOT_SUCCESS, BOT_SHORT, BOT_CHECK_CONDITION, BOT_ERROR } Result;

typedef struct {
    BareUsbBulkResult (*bulk)(bool in, void *data, unsigned length, unsigned *actual);
    bool (*ready)(void);
    bool (*start)(bool high_mmio, bool floppy);
    bool (*recover)(void);
    bool (*clear_halt)(bool in);
    unsigned (*max_lun)(void);
    unsigned (*buffer_bytes)(void);
    unsigned fixed_buffer_bytes;
    uint32_t (*generation)(void);
    void (*pin)(void);
    uint32_t last_generation;
    bool failed;
    bool (*ufi)(void);
    bool (*cbi)(void);
    BareUsbBulkResult (*cbi_command)(const uint8_t *command);
    bool (*cbi_status)(uint8_t *status);
} BotTransport;

typedef struct {
    BotTransport *transport;
    unsigned lun;
    unsigned block_bytes;
    uint32_t generation;
    uint64_t size;
    bool ufi, cbi;
} BotTarget;

static uint8_t block[BARE_OHCI_STORAGE_BYTES > BARE_USB_SUPER_READ_BYTES
                     ? BARE_OHCI_STORAGE_BYTES : BARE_USB_SUPER_READ_BYTES];
static uint8_t write_block[4096];
static uint32_t next_tag;
static BareStoragePage read_page;
typedef enum { BOT_DISK, BOT_OPTICAL, BOT_FLOPPY, BOT_IMAGES } BotMedia;
static BotTarget disk, optical_disc, floppy_disk;
typedef enum {
    OPTICAL_CURRENT,
    OPTICAL_MEDIUM_CHANGED,
    OPTICAL_MEDIUM_ABSENT,
    OPTICAL_MEDIUM_UNCERTAIN,
} OpticalMediumState;
static OpticalMediumState optical_medium_state;
static bool reserve_floppy;
static bool disk_media_invalid;
enum { USB_OPTICAL_BLOCK_BYTES = 2048, USB_FLOPPY_BATCH = 8 };
static uint8_t floppy_original_digest[32];
enum { OHCI_CACHE_SECTORS = 8192 };
typedef struct {
    uint32_t tag;
    uint8_t bytes[512];
} OhciCacheSector;
static OhciCacheSector *ohci_cache;

static OhciCacheSector *cache_slot(uint32_t lba)
{
    return &ohci_cache[lba % OHCI_CACHE_SECTORS];
}

static void cache_invalidate(void)
{
    if (ohci_cache)
        for (unsigned i = 0; i < OHCI_CACHE_SECTORS; ++i)
            ohci_cache[i].tag = 0;
}

static void cache_store(uint32_t lba, unsigned sectors, const uint8_t *input)
{
    if (!ohci_cache)
        return;
    for (unsigned i = 0; i < sectors; ++i) {
        OhciCacheSector *entry = cache_slot(lba + i);
        memcpy(entry->bytes, input + 512 * i, 512);
        entry->tag = lba + i + 1;
    }
}

static bool cache_contains(uint32_t lba, unsigned sectors)
{
    if (!ohci_cache)
        return false;
    for (unsigned i = 0; i < sectors; ++i)
        if (cache_slot(lba + i)->tag != lba + i + 1)
            return false;
    return true;
}
static uint64_t next_read_lba;
static unsigned consecutive_reads;
static bool read_ahead_disabled;
static bool no_xhci_start(bool high_mmio, bool floppy)
{
    (void)high_mmio;
    (void)floppy;
    return false;
}

#define XHCI_BOT_ADAPTER(index) \
    static BareUsbBulkResult xhci_bulk_##index(bool in, void *data, unsigned length, unsigned *actual) \
    { return bare_xhci_bulk(index, in, data, length, actual); } \
    static bool xhci_ready_##index(void) { return bare_xhci_storage_ready(index); } \
    static bool xhci_recover_##index(void) { return bare_xhci_storage_recover(index); } \
    static bool xhci_clear_##index(bool in) { return bare_xhci_storage_clear_halt(index, in); } \
    static unsigned xhci_luns_##index(void) { return bare_xhci_storage_max_lun(index); } \
    static unsigned xhci_limit_##index(void) { return bare_xhci_storage_transfer_limit(index); } \
    static uint32_t xhci_generation_##index(void) { return bare_xhci_storage_generation(index); } \
    static bool xhci_ufi_##index(void) { return bare_xhci_storage_ufi(index); } \
    static bool xhci_cbi_##index(void) { return bare_xhci_storage_cbi(index); } \
    static BareUsbBulkResult xhci_cbi_command_##index(const uint8_t *cmd) \
    { return bare_xhci_cbi_command(index, cmd); } \
    static bool xhci_cbi_status_##index(uint8_t *status) \
    { return bare_xhci_cbi_status(index, status); } \
    static void xhci_pin_##index(void) { bare_xhci_storage_pin(index); }

XHCI_BOT_ADAPTER(0)
XHCI_BOT_ADAPTER(1)
XHCI_BOT_ADAPTER(2)
#undef XHCI_BOT_ADAPTER

#define EHCI_BOT_ADAPTER(index) \
    static BareUsbBulkResult ehci_bulk_##index(bool in, void *data, unsigned length, unsigned *actual) \
    { return bare_ehci_bulk(index, in, data, length, actual); } \
    static bool ehci_ready_##index(void) { return bare_ehci_storage_ready(index); } \
    static bool ehci_recover_##index(void) { return bare_ehci_storage_recover(index); } \
    static bool ehci_clear_##index(bool in) { return bare_ehci_storage_clear_halt(index, in); } \
    static unsigned ehci_luns_##index(void) { return bare_ehci_storage_max_lun(index); } \
    static bool ehci_start_##index(bool high_mmio, bool floppy) \
    { return bare_ehci_storage_start(index, high_mmio, floppy); } \
    static uint32_t ehci_generation_##index(void) { return bare_ehci_storage_generation(index); } \
    static bool ehci_ufi_##index(void) { return bare_ehci_storage_ufi(index); } \
    static bool ehci_cbi_##index(void) { return bare_ehci_storage_cbi(index); } \
    static BareUsbBulkResult ehci_cbi_command_##index(const uint8_t *cmd) \
    { return bare_ehci_cbi_command(index, cmd); } \
    static bool ehci_cbi_status_##index(uint8_t *status) \
    { return bare_ehci_cbi_status(index, status); } \
    static void ehci_pin_##index(void) { bare_ehci_storage_pin(index); }

EHCI_BOT_ADAPTER(0)
EHCI_BOT_ADAPTER(1)
EHCI_BOT_ADAPTER(2)
#undef EHCI_BOT_ADAPTER

#define UHCI_BOT_ADAPTER(index) \
    static BareUsbBulkResult uhci_bulk_##index(bool in, void *data, unsigned length, unsigned *actual) \
    { return bare_uhci_bulk(index, in, data, length, actual); } \
    static bool uhci_ready_##index(void) { return bare_uhci_storage_ready(index); } \
    static bool uhci_recover_##index(void) { return bare_uhci_storage_recover(index); } \
    static bool uhci_clear_##index(bool in) { return bare_uhci_storage_clear_halt(index, in); } \
    static unsigned uhci_luns_##index(void) { return bare_uhci_storage_max_lun(index); } \
    static bool uhci_start_##index(bool high_mmio, bool floppy) \
    { (void)high_mmio; return bare_uhci_storage_start(index, floppy); } \
    static uint32_t uhci_generation_##index(void) { return bare_uhci_storage_generation(index); } \
    static bool uhci_ufi_##index(void) { return bare_uhci_storage_ufi(index); } \
    static bool uhci_cbi_##index(void) { return bare_uhci_storage_cbi(index); } \
    static BareUsbBulkResult uhci_cbi_command_##index(const uint8_t *cmd) \
    { return bare_uhci_cbi_command(index, cmd); } \
    static bool uhci_cbi_status_##index(uint8_t *status) \
    { return bare_uhci_cbi_status(index, status); } \
    static void uhci_pin_##index(void) { bare_uhci_storage_pin(index); }

UHCI_BOT_ADAPTER(0)
UHCI_BOT_ADAPTER(1)
UHCI_BOT_ADAPTER(2)
#undef UHCI_BOT_ADAPTER

#define OHCI_BOT_ADAPTER(index) \
    static BareUsbBulkResult ohci_bulk_##index(bool in, void *data, unsigned length, unsigned *actual) \
    { return bare_ohci_bulk(index, in, data, length, actual); } \
    static bool ohci_ready_##index(void) { return bare_ohci_storage_ready(index); } \
    static bool ohci_recover_##index(void) { return bare_ohci_storage_recover(index); } \
    static bool ohci_clear_##index(bool in) { return bare_ohci_storage_clear_halt(index, in); } \
    static unsigned ohci_luns_##index(void) { return bare_ohci_storage_max_lun(index); } \
    static bool ohci_start_##index(bool high_mmio, bool floppy) \
    { return bare_ohci_storage_start(index, high_mmio, floppy); } \
    static uint32_t ohci_generation_##index(void) { return bare_ohci_storage_generation(index); } \
    static bool ohci_ufi_##index(void) { return bare_ohci_storage_ufi(index); } \
    static bool ohci_cbi_##index(void) { return bare_ohci_storage_cbi(index); } \
    static BareUsbBulkResult ohci_cbi_command_##index(const uint8_t *cmd) \
    { return bare_ohci_cbi_command(index, cmd); } \
    static bool ohci_cbi_status_##index(uint8_t *status) \
    { return bare_ohci_cbi_status(index, status); } \
    static void ohci_pin_##index(void) { bare_ohci_storage_pin(index); }

OHCI_BOT_ADAPTER(0)
OHCI_BOT_ADAPTER(1)
OHCI_BOT_ADAPTER(2)
#undef OHCI_BOT_ADAPTER

static BotTransport transports[] = {
    {xhci_bulk_0, xhci_ready_0, no_xhci_start, xhci_recover_0, xhci_clear_0, xhci_luns_0, xhci_limit_0, 0,
     xhci_generation_0, xhci_pin_0, 0, false, xhci_ufi_0, xhci_cbi_0, xhci_cbi_command_0, xhci_cbi_status_0},
    {xhci_bulk_1, xhci_ready_1, no_xhci_start, xhci_recover_1, xhci_clear_1, xhci_luns_1, xhci_limit_1, 0,
     xhci_generation_1, xhci_pin_1, 0, false, xhci_ufi_1, xhci_cbi_1, xhci_cbi_command_1, xhci_cbi_status_1},
    {xhci_bulk_2, xhci_ready_2, no_xhci_start, xhci_recover_2, xhci_clear_2, xhci_luns_2, xhci_limit_2, 0,
     xhci_generation_2, xhci_pin_2, 0, false, xhci_ufi_2, xhci_cbi_2, xhci_cbi_command_2, xhci_cbi_status_2},
    {ehci_bulk_0, ehci_ready_0, ehci_start_0, ehci_recover_0, ehci_clear_0, ehci_luns_0,
     NULL, BARE_STORAGE_PAGE_BYTES, ehci_generation_0, ehci_pin_0, 0, false, ehci_ufi_0,
     ehci_cbi_0, ehci_cbi_command_0, ehci_cbi_status_0},
    {ehci_bulk_1, ehci_ready_1, ehci_start_1, ehci_recover_1, ehci_clear_1, ehci_luns_1,
     NULL, BARE_STORAGE_PAGE_BYTES, ehci_generation_1, ehci_pin_1, 0, false, ehci_ufi_1,
     ehci_cbi_1, ehci_cbi_command_1, ehci_cbi_status_1},
    {ehci_bulk_2, ehci_ready_2, ehci_start_2, ehci_recover_2, ehci_clear_2, ehci_luns_2,
     NULL, BARE_STORAGE_PAGE_BYTES, ehci_generation_2, ehci_pin_2, 0, false, ehci_ufi_2,
     ehci_cbi_2, ehci_cbi_command_2, ehci_cbi_status_2},
    {uhci_bulk_0, uhci_ready_0, uhci_start_0, uhci_recover_0, uhci_clear_0, uhci_luns_0,
     NULL, BARE_UHCI_STORAGE_BYTES, uhci_generation_0, uhci_pin_0, 0, false, uhci_ufi_0,
     uhci_cbi_0, uhci_cbi_command_0, uhci_cbi_status_0},
    {uhci_bulk_1, uhci_ready_1, uhci_start_1, uhci_recover_1, uhci_clear_1, uhci_luns_1,
     NULL, BARE_UHCI_STORAGE_BYTES, uhci_generation_1, uhci_pin_1, 0, false, uhci_ufi_1,
     uhci_cbi_1, uhci_cbi_command_1, uhci_cbi_status_1},
    {uhci_bulk_2, uhci_ready_2, uhci_start_2, uhci_recover_2, uhci_clear_2, uhci_luns_2,
     NULL, BARE_UHCI_STORAGE_BYTES, uhci_generation_2, uhci_pin_2, 0, false, uhci_ufi_2,
     uhci_cbi_2, uhci_cbi_command_2, uhci_cbi_status_2},
    {ohci_bulk_0, ohci_ready_0, ohci_start_0, ohci_recover_0, ohci_clear_0, ohci_luns_0,
     NULL, BARE_OHCI_STORAGE_BYTES, ohci_generation_0, ohci_pin_0, 0, false, ohci_ufi_0,
     ohci_cbi_0, ohci_cbi_command_0, ohci_cbi_status_0},
    {ohci_bulk_1, ohci_ready_1, ohci_start_1, ohci_recover_1, ohci_clear_1, ohci_luns_1,
     NULL, BARE_OHCI_STORAGE_BYTES, ohci_generation_1, ohci_pin_1, 0, false, ohci_ufi_1,
     ohci_cbi_1, ohci_cbi_command_1, ohci_cbi_status_1},
    {ohci_bulk_2, ohci_ready_2, ohci_start_2, ohci_recover_2, ohci_clear_2, ohci_luns_2,
     NULL, BARE_OHCI_STORAGE_BYTES, ohci_generation_2, ohci_pin_2, 0, false, ohci_ufi_2,
     ohci_cbi_2, ohci_cbi_command_2, ohci_cbi_status_2},
};

static int uhci_target(const BotTransport *transport)
{
    static BareUsbBulkResult (*const transfers[])(bool, void *, unsigned, unsigned *) = {
        uhci_bulk_0, uhci_bulk_1, uhci_bulk_2,
    };
    for (unsigned i = 0; i < sizeof(transfers) / sizeof(transfers[0]); ++i)
        if (transport->bulk == transfers[i])
            return (int)i;
    return -1;
}

static int ohci_target(const BotTransport *transport)
{
    static BareUsbBulkResult (*const transfers[])(bool, void *, unsigned, unsigned *) = {
        ohci_bulk_0, ohci_bulk_1, ohci_bulk_2,
    };
    for (unsigned i = 0; i < sizeof(transfers) / sizeof(transfers[0]); ++i)
        if (transport->bulk == transfers[i])
            return (int)i;
    return -1;
}

static bool bulk_packet_valid(unsigned packet, unsigned speed)
{
    if (speed >= BARE_BOT_SUPER_SPEED)
        return packet == 1024;
    if (speed == BARE_BOT_HIGH_SPEED)
        return packet == 512;
    return speed == BARE_BOT_FULL_SPEED &&
           (packet == 8 || packet == 16 || packet == 32 || packet == 64);
}

bool bare_usb_bot_endpoints(const uint8_t *configuration, unsigned total, unsigned speed, bool allow_cbi,
                            BareUsbBot *bot)
{
    if (!configuration || !bot || total < 9 || configuration[0] != 9 || configuration[1] != 2 ||
        (configuration[2] | (unsigned)configuration[3] << 8) != total)
        return false;
    BareUsbBot match = {0};
    bool mass_storage = false, cbi = false;
    for (unsigned offset = 9; offset < total;) {
        const unsigned remaining = total - offset;
        if (remaining < 2)
            return false;
        const uint8_t *desc = configuration + offset;
        unsigned size = desc[0];
        if (size < 2 || size > remaining)
            return false;
        if (desc[1] == 4) {
            if (size < 9)
                return false;
            match = (BareUsbBot){.interface = desc[2], .ufi = desc[6] == 4};
            cbi = allow_cbi && match.ufi && !desc[7] &&
                  (speed == BARE_BOT_FULL_SPEED || speed == BARE_BOT_HIGH_SPEED);
            mass_storage = !desc[3] && desc[5] == 8 &&
                           (cbi ? desc[4] == 3 : desc[4] == 2 &&
                            (desc[6] == 6 || match.ufi) && desc[7] == 0x50);
        } else if (mass_storage && desc[1] == 5) {
            if (size < 7 || !(desc[2] & 15) || (desc[2] & 0x70))
                return false;
            if (cbi && (desc[3] & 3) == 3) {
                if (!(desc[2] & 0x80) || match.status_endpoint || desc[4] < 2 || desc[4] > 64 ||
                    desc[5] || !desc[6] || (speed == BARE_BOT_HIGH_SPEED && desc[6] > 16))
                    return false;
                match.status_endpoint = desc[2] & 15;
                match.status_packet = desc[4];
                match.status_interval = desc[6];
            } else {
                if ((desc[3] & 3) != 2)
                    return false;
                BareUsbBulkEndpoint *endpoint = &match.endpoints[desc[2] >> 7];
                unsigned packet = desc[4] | (unsigned)desc[5] << 8;
                if (endpoint->number || !bulk_packet_valid(packet, speed))
                    return false;
                endpoint->number = desc[2] & 15;
                endpoint->packet = packet;
                if (speed >= BARE_BOT_SUPER_SPEED) {
                    const uint8_t *companion = desc + size;
                    if (remaining - size < 6 || companion[0] != 6 || companion[1] != 0x30 ||
                        companion[2] > 15 || companion[3] > 16 || companion[4] || companion[5])
                        return false;
                    /* Bulk-Only Transport uses the normal transfer ring even if
                       the hardware advertises USB streams. */
                    endpoint->burst = companion[2];
                    size += 6;
                }
            }
            if (match.endpoints[0].number && match.endpoints[1].number && (!cbi || match.status_endpoint)) {
                if (match.status_endpoint == match.endpoints[1].number)
                    return false;
                *bot = match;
                return true;
            }
        }
        offset += size;
    }
    return false;
}

static void put_le32(uint8_t *bytes, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        bytes[i] = (uint8_t)(value >> (i * 8));
}

static uint32_t get_le32(const uint8_t *bytes)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= (uint32_t)bytes[i] << (i * 8);
    return value;
}

static uint32_t get_be32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 |
           (uint32_t)bytes[2] << 8 | bytes[3];
}

static Result bot_attempt(const BotTarget *target, const uint8_t *command, unsigned command_bytes, void *data, unsigned bytes, bool in, bool pipeline, unsigned *verified_bytes)
{
    BotTransport *transport = target->transport;
    uint8_t cbw[31] = {'U', 'S', 'B', 'C'};
    uint8_t csw[13];
    uint32_t tag = ++next_tag;
    put_le32(cbw + 4, tag);
    put_le32(cbw + 8, bytes);
    cbw[12] = bytes && in ? 0x80 : 0;
    cbw[13] = (uint8_t)target->lun;
    if (command_bytes > (target->ufi ? 12 : 16))
        return BOT_ERROR;
    cbw[14] = (uint8_t)(target->ufi ? 12 : command_bytes);
    memcpy(cbw + 15, command, command_bytes);
    if (target->ufi)
        cbw[16] |= (uint8_t)(target->lun << 5);
    const int uhci_index = in && pipeline && command[0] == 0x28 && bytes ? uhci_target(transport) : -1;
    const int ohci_index = uhci_index < 0 && in && pipeline && command[0] == 0x28 && bytes ? ohci_target(transport) : -1;
    const bool chain = uhci_index >= 0 || ohci_index >= 0;
    if (!chain && transport->bulk(false, cbw, sizeof(cbw), NULL) != BARE_USB_BULK_OK)
        return BOT_ERROR;

    unsigned actual = 0;
    BareUsbBulkResult status = BARE_USB_BULK_ERROR;
    if (bytes) {
        BareUsbBulkResult transfer =
            uhci_index >= 0 ? bare_uhci_read((unsigned)uhci_index, cbw, data, bytes, &actual, csw, &status) :
            ohci_index >= 0 ? bare_ohci_read((unsigned)ohci_index, cbw, data, bytes, &actual, csw, &status) :
                              transport->bulk(in, data, bytes, &actual);
        if (transfer == BARE_USB_BULK_ERROR ||
            (transfer == BARE_USB_BULK_STALL && !transport->clear_halt(in)))
            return BOT_ERROR;
    }
    if (!chain || actual != bytes)
        status = transport->bulk(true, csw, sizeof(csw), NULL);
    if (status == BARE_USB_BULK_STALL && transport->clear_halt(true))
        status = transport->bulk(true, csw, sizeof(csw), NULL);
    if (status != BARE_USB_BULK_OK || memcmp(csw, "USBS", 4) || get_le32(csw + 4) != tag)
        return BOT_ERROR;

    unsigned residue = get_le32(csw + 8);
    if (csw[12] > 1 || residue > bytes || residue < bytes - actual)
        return BOT_ERROR;
    if (csw[12] == 1)
        return BOT_CHECK_CONDITION;
    if (verified_bytes)
        *verified_bytes = bytes - residue;
    return residue ? BOT_SHORT : BOT_SUCCESS;
}

static Result cbi_attempt(const BotTarget *target, const uint8_t *command, unsigned command_bytes,
                          void *data, unsigned bytes)
{
    BotTransport *transport = target->transport;
    uint8_t packet[12] = {0};
    uint8_t status[2];
    if (command_bytes > sizeof(packet))
        return BOT_ERROR;
    memcpy(packet, command, command_bytes);
    packet[1] |= (uint8_t)(target->lun << 5);
    BareUsbBulkResult result = transport->cbi_command(packet);
    if (result != BARE_USB_BULK_OK)
        return result == BARE_USB_BULK_STALL ? BOT_CHECK_CONDITION : BOT_ERROR;
    unsigned actual = 0;
    if (bytes) {
        result = transport->bulk(true, data, bytes, &actual);
        if (result == BARE_USB_BULK_ERROR ||
            (result == BARE_USB_BULK_STALL && !transport->clear_halt(true)))
            return BOT_ERROR;
    }
    if (!transport->cbi_status(status))
        return BOT_ERROR;
    /* REQUEST SENSE reports sense in its data block. INQUIRY may report a
       previous condition and still return valid identification data. */
    if (result == BARE_USB_BULK_STALL ||
        ((status[0] || status[1]) && command[0] != 3 && command[0] != 0x12))
        return BOT_CHECK_CONDITION;
    return actual == bytes ? BOT_SUCCESS : BOT_SHORT;
}

static Result storage_attempt(const BotTarget *target, const uint8_t *command, unsigned command_bytes,
                              void *data, unsigned bytes, bool in, bool pipeline)
{
    if (target->cbi)
        return bytes && !in ? BOT_ERROR : cbi_attempt(target, command, command_bytes, data, bytes);
    return bot_attempt(target, command, command_bytes, data, bytes, in, pipeline, NULL);
}

static Result bot_transfer(const BotTarget *target, const uint8_t *command, unsigned command_bytes, void *data,
                           unsigned bytes, bool in, bool retry)
{
    BotTransport *transport = target->transport;
    if (transport->failed)
        return BOT_ERROR;
    Result result = storage_attempt(target, command, command_bytes, data, bytes, in, true);
    if (result != BOT_SUCCESS && (target == &disk ||
        (result == BOT_ERROR && transport == disk.transport))) {
        read_page.blocks = 0;
        cache_invalidate();
    }
    if (result != BOT_ERROR)
        return result;
    /* Only reads may request one replay with a fresh tag. */
    if (transport->recover()) {
        bare_serial("Fenix86: USB mass storage transport reset completed\n");
        if (!retry || !in)
            return BOT_ERROR;
        result = storage_attempt(target, command, command_bytes, data, bytes, in, false);
        if (result != BOT_ERROR)
            return result;
    }
    transport->failed = true;
    bare_serial("Fenix86: USB mass storage transport failed\n");
    return BOT_ERROR;
}

static Result bot_command(const BotTarget *target, const uint8_t *command, unsigned command_bytes, void *data,
                          unsigned bytes, bool retry)
{
    return bot_transfer(target, command, command_bytes, data, bytes, true, retry);
}

static Result read_blocks(const BotTarget *target, uint32_t index, unsigned blocks, void *output, bool retry)
{
    if (!blocks || blocks > 0xFFFFu || !target->block_bytes || blocks > UINT32_MAX / target->block_bytes)
        return BOT_ERROR;
    uint8_t read[10] = {
        0x28, 0, (uint8_t)(index >> 24), (uint8_t)(index >> 16), (uint8_t)(index >> 8),
        (uint8_t)index, 0, (uint8_t)(blocks >> 8), (uint8_t)blocks, 0,
    };
    return bot_command(target, read, sizeof(read), output, blocks * target->block_bytes, retry);
}

static bool fetch_blocks(uint32_t index, unsigned blocks, void *output)
{
    static bool reported_batch, reported_wide;
    if (read_blocks(&disk, index, blocks, output, true) != BOT_SUCCESS)
        return false;
    cache_store(index, blocks, output);
    if (blocks * disk.block_bytes > BARE_STORAGE_PAGE_BYTES && !reported_wide) {
        reported_wide = true;
        bare_serial("Fenix86: USB mass storage read exceeded 4 KiB\n");
    }
    if (blocks > 1 && !reported_batch) {
        reported_batch = true;
        bare_serial("Fenix86: USB mass storage multi-block read completed\n");
    }
    return true;
}

static bool diskette_capacity(unsigned block_bytes, uint64_t last)
{
    return block_bytes == 512 && last < 5760 && floppy_image_geometry((last + 1) * 512).cylinders;
}

static bool removable_medium_changed(const uint8_t *sense)
{
    const unsigned format = sense[0] & 0x7f;
    unsigned asc;
    if (format == 0x70 || format == 0x71)
        asc = sense[12];
    else if (format == 0x72 || format == 0x73)
        asc = sense[2];
    else
        return false;
    /* Power-on/reset unit attention (29h) is expected after a USB reset. */
    return asc == 0x28 || asc == 0x3a;
}

static uint64_t probe_lun(BotTarget *target, BotMedia media, bool restoring)
{
    const bool optical = media == BOT_OPTICAL;
    bool removable = false;
    static const uint8_t unit_ready[6] = {0};
    static const uint8_t request_sense[6] = {3, 0, 0, 0, 18};
    static const uint8_t capacity[10] = {0x25};
    static const uint8_t capacity16[16] = {0x9e, 0x10, [13] = 32};
    uint8_t response[36];
    if (media != BOT_DISK || reserve_floppy) {
        const uint8_t inquiry[6] = {0x12, 0, 0, 0, sizeof(response), 0};
        if (bot_command(target, inquiry, sizeof(inquiry), response, sizeof(response), true) != BOT_SUCCESS ||
            (response[0] & 0x7f) != (optical ? 5 : 0))
            return 0;
        removable = (response[1] & 0x80) != 0;
        if (media == BOT_FLOPPY && !removable)
            return 0;
    }
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        Result result = bot_command(target, unit_ready, sizeof(unit_ready), NULL, 0, true);
        if (result == BOT_SUCCESS)
            break;
        if (result == BOT_ERROR || attempt == 2)
            return 0;
        memset(response, 0, sizeof(response));
        result = bot_command(target, request_sense, sizeof(request_sense), response, 18, true);
        if (result != BOT_SUCCESS && result != BOT_SHORT)
            return 0;
        if (restoring && media != BOT_DISK && removable_medium_changed(response)) {
            bare_serial(optical ? "Fenix86: S3 usb optical medium change reported\n" :
                                  "Fenix86: S3 usb floppy medium change reported\n");
            return 0;
        }
    }
    if (bot_command(target, capacity, sizeof(capacity), response, 8, true) != BOT_SUCCESS)
        return 0;
    uint64_t last = get_be32(response);
    unsigned block_bytes = get_be32(response + 4);
    if (last == UINT32_MAX) {
        if (target->ufi)
            return 0;
        if (bot_command(target, capacity16, sizeof(capacity16), response, 32, true) != BOT_SUCCESS)
            return 0;
        last = (uint64_t)get_be32(response) << 32 | get_be32(response + 4);
        block_bytes = get_be32(response + 8);
    }
    if (optical ? block_bytes != USB_OPTICAL_BLOCK_BYTES : (block_bytes != 512 && block_bytes != 4096))
        return 0;
    if ((media == BOT_IMAGES && (block_bytes != 512 || diskette_capacity(block_bytes, last))) ||
        (media == BOT_FLOPPY && !diskette_capacity(block_bytes, last)) ||
        (media == BOT_DISK && reserve_floppy && removable && diskette_capacity(block_bytes, last)))
        return 0;
    uint64_t max_blocks = optical ? (UINT64_C(1) << 32) : BARE_GUEST_DISK_MAX / block_bytes;
    if (last >= max_blocks)
        return 0;
    target->block_bytes = block_bytes;
    return (last + 1) * block_bytes;
}

static bool select_target(BotTarget *target, bool high_mmio, BotMedia media)
{
    const bool removable = media != BOT_DISK;
    target->size = 0;
    for (unsigned i = 0; i < sizeof(transports) / sizeof(transports[0]); ++i) {
        BotTransport *transport = &transports[i];
        uint32_t generation = transport->generation ? transport->generation() : 0;
        if (generation && transport->last_generation != generation) {
            transport->last_generation = generation;
            transport->failed = false;
        }
        if (!transport->ready()) {
            /* The live guest disk is pinned even after a disconnect. */
            if ((removable && transport == disk.transport) || !transport->start(high_mmio, media == BOT_FLOPPY))
                continue;
            if (transport->generation)
                generation = transport->last_generation = transport->generation();
            transport->failed = false;
        } else if (transport->failed) {
            if (!removable || transport == disk.transport || !transport->recover())
                continue;
            transport->failed = false;
        }
        const bool ufi = transport->ufi();
        if (ufi && media != BOT_FLOPPY)
            continue;
        const bool cbi = transport->cbi && transport->cbi();
        const unsigned max_lun = transport->max_lun();
        const unsigned lun_count = ufi ? 8 : 16;
        for (unsigned lun = 0; lun <= max_lun && lun < lun_count && !transport->failed; ++lun) {
            if (removable && transport == disk.transport && lun == disk.lun)
                continue;
            BotTarget found = {.transport = transport, .lun = lun, .generation = generation, .ufi = ufi, .cbi = cbi};
            found.size = probe_lun(&found, media, false);
            if (!found.size)
                continue;
            *target = found;
            return true;
        }
    }
    return false;
}

static const BotTarget *esp_usb_target;
static bool usb_esp_fetch(uint32_t block_lba, unsigned blocks, void *output)
{
    return esp_usb_target && read_blocks(esp_usb_target, block_lba, blocks, output, false) == BOT_SUCCESS;
}

static bool usb_esp_read(void *ctx, uint32_t lba, unsigned sectors, uint8_t *buf)
{
    return bare_storage_read_page((BareStoragePage *)ctx, lba, sectors, buf);
}

bool bare_usb_storage_probe_esp(bool high_mmio, BareEspDiskVisitor visitor, void *user_ctx)
{
    if (!visitor)
        return false;
    {
        BarePci any_usb;
        unsigned any_cur = 0;
        if (!bare_pci_next(0x0c03, &any_cur, &any_usb))
            return false;
    }
    if (!bare_xhci_storage_ready(0)) {
        BarePci xdev;
        unsigned xcur = 0;
        while (bare_pci_next(0x0c03, &xcur, &xdev)) {
            if (bare_xhci_base(xdev, high_mmio)) {
                bare_xhci_start(high_mmio, false, false, 2, false, false, false, false);
                break;
            }
        }
    }
    for (unsigned i = 0; i < sizeof(transports) / sizeof(transports[0]); ++i) {
        BotTransport *transport = &transports[i];
        uint32_t generation = transport->generation ? transport->generation() : 0;
        if (generation && transport->last_generation != generation) {
            transport->last_generation = generation;
            transport->failed = false;
        }
        if (!transport->ready()) {
            if (!transport->start(high_mmio, false))
                continue;
            if (transport->generation)
                generation = transport->last_generation = transport->generation();
            transport->failed = false;
        } else if (transport->failed) {
            if (!transport->recover())
                continue;
            transport->failed = false;
        }
        if (transport->ufi())
            continue;
        const bool cbi = transport->cbi && transport->cbi();
        const unsigned max_lun = transport->max_lun();
        const unsigned buffer_bytes = transport->buffer_bytes ? transport->buffer_bytes() :
                                      transport->fixed_buffer_bytes;
        for (unsigned lun = 0; lun <= max_lun && lun < 16u && !transport->failed; ++lun) {
            BotTarget found = {.transport = transport, .lun = lun, .generation = generation, .ufi = false, .cbi = cbi};
            found.size = probe_lun(&found, BOT_DISK, false);
            if (!found.size || !found.block_bytes)
                continue;
            esp_usb_target = &found;
            BareStoragePage page = {
                .size = found.size, .data = block,
                .block_bytes = found.block_bytes, .buffer_bytes = buffer_bytes,
                .fetch = usb_esp_fetch,
            };
            const bool done = visitor(usb_esp_read, &page, user_ctx);
            esp_usb_target = NULL;
            if (done)
                return true;
        }
    }
    return false;
}

uint64_t bare_usb_storage_open(bool high_mmio, bool separate_floppy)
{
    reserve_floppy = separate_floppy;
    free(ohci_cache);
    ohci_cache = NULL;
    if (!select_target(&disk, high_mmio, BOT_DISK))
        return 0;

    if (disk.transport->pin)
        disk.transport->pin();
    disk_media_invalid = false;
    const unsigned buffer_bytes = disk.transport->buffer_bytes ? disk.transport->buffer_bytes() :
                                  disk.transport->fixed_buffer_bytes;
    if (ohci_target(disk.transport) >= 0 && disk.block_bytes == 512)
        ohci_cache = calloc(OHCI_CACHE_SECTORS, sizeof(*ohci_cache));
    next_read_lba = UINT64_MAX;
    consecutive_reads = 0;
    read_ahead_disabled = false;
    read_page = (BareStoragePage){.size = disk.size, .data = block,
                                  .block_bytes = disk.block_bytes, .buffer_bytes = buffer_bytes, .fetch = fetch_blocks};
    bare_serial("Fenix86: USB mass storage companion attached\n");
    if (disk.lun)
        bare_serial("Fenix86: USB mass storage selected a nonzero LUN\n");
    return disk.size;
}

uint64_t bare_usb_optical_open(bool high_mmio)
{
    if (!select_target(&optical_disc, high_mmio, BOT_OPTICAL))
        return 0;
    optical_medium_state = OPTICAL_CURRENT;
    if (optical_disc.lun)
        bare_serial("Fenix86: USB optical selected a nonzero LUN\n");
    return optical_disc.size;
}

static bool target_ready(const BotTarget *target)
{
    const BotTransport *transport = target->transport;
    return target->size && !transport->failed && transport->ready() &&
           (!transport->generation || target->generation == transport->generation());
}

/* Called only inside the ESP visitor with a matching diagnostic volume.
 * Do not change the live guest disk or replay an uncertain write. */
bool bare_usb_log_sector(uint32_t lba, const uint8_t *input)
{
    const BotTarget *t = esp_usb_target;
    if (!t || !input || t->block_bytes != 512 || t->transport == disk.transport ||
        t->ufi || t->cbi || lba >= t->size/512 || !target_ready(t))
        return false;
    const uint8_t write[10] = {0x2a, 0, lba>>24, lba>>16, lba>>8, lba, 0, 0, 1, 0};
    const uint8_t sync[10] = {0x35};
    memcpy(write_block, input, 512);
    return bot_transfer(t, write, 10, write_block, 512, false, false) == BOT_SUCCESS &&
           target_ready(t) && bot_transfer(t, sync, 10, NULL, 0, false, false) == BOT_SUCCESS;
}

static BotTarget images;
bool bare_usb_images_start(bool high_mmio)
{
    return select_target(&images, high_mmio, BOT_IMAGES);
}

bool bare_usb_images_ready(void) { return target_ready(&images); }

bool bare_usb_images_read(uint32_t lba, unsigned sectors, uint8_t *dst)
{
    if (!dst || !sectors || !target_ready(&images) ||
        (uint64_t)lba + sectors > images.size / 512)
        return false;
    BotTransport *t = images.transport;
    unsigned batch = (t->buffer_bytes ? t->buffer_bytes() : t->fixed_buffer_bytes) / 512;
    if (!batch)
        return false;
    while (sectors) {
        unsigned n = sectors < batch ? sectors : batch;
        if (!target_ready(&images) || read_blocks(&images, lba, n, dst, false) != BOT_SUCCESS) {
            images.size = 0;
            return false;
        }
        dst += n * 512;
        sectors -= n;
        lba += n;
    }
    return true;
}

static bool read_floppy_image(const BotTarget *drive, uint8_t *image, uint8_t digest[32])
{
    const unsigned sectors = (unsigned)(drive->size / 512);
    const bool mounted = image != NULL;
    static const uint8_t unit_ready[6] = {0};
    UpgradeHash hash;
    if (!target_ready(drive))
        return false;
    upgrade_hash_init(&hash);
    for (unsigned lba = 0; lba < sectors;) {
        const unsigned count = sectors - lba < USB_FLOPPY_BATCH ? sectors - lba : USB_FLOPPY_BATCH;
        uint8_t *data = mounted ? image + lba * 512u : block;
        /* Read the underlying diskette, independent of the guest RAM image.
         * Preserve the mount retry policy, but do not reset and replay a
         * failed read while verifying the original medium after wake. */
        if (read_blocks(drive, lba, count, data, mounted) != BOT_SUCCESS)
            return false;
        upgrade_hash_add(&hash, data, count * 512u);
        lba += count;
    }
    if (!target_ready(drive) || bot_command(drive, unit_ready, sizeof(unit_ready), NULL, 0, false) != BOT_SUCCESS)
        return false;
    upgrade_hash_finish(&hash, digest);
    return true;
}

unsigned bare_usb_floppy_open(bool high_mmio, uint8_t **image)
{
    BotTarget candidate;
    if (!select_target(&candidate, high_mmio, BOT_FLOPPY))
        return 0;
    uint8_t *snapshot = malloc((size_t)candidate.size);
    if (!snapshot)
        return 0;
    if (!read_floppy_image(&candidate, snapshot, floppy_original_digest)) {
        free(snapshot);
        return 0;
    }
    floppy_disk = candidate;
    *image = snapshot;
    bare_serial("Fenix86: USB floppy disc available\n");
    return (unsigned)(floppy_disk.size / 512);
}

void bare_usb_floppy_close(void)
{
    floppy_disk = (BotTarget){0};
}

bool bare_usb_floppy_ready(void)
{
    return target_ready(&floppy_disk);
}

bool bare_usb_optical_ready(void)
{
    return optical_medium_state == OPTICAL_CURRENT && target_ready(&optical_disc);
}

static void optical_hold(OpticalMediumState state)
{
    optical_medium_state = state;
    if (state == OPTICAL_MEDIUM_CHANGED)
        bare_serial("Fenix86: USB optical medium change reported\n");
    else if (state == OPTICAL_MEDIUM_ABSENT)
        bare_serial("Fenix86: USB optical medium not present\n");
    else
        bare_serial("Fenix86: USB optical medium cannot be verified\n");
}

static Result mounted_optical_attempt(const BotTarget *target, const uint8_t *command, unsigned length,
                                      void *data, unsigned bytes, unsigned *verified_bytes)
{
    BotTransport *transport = target->transport;
    if (target->cbi || target->ufi || !target_ready(target))
        return BOT_ERROR;
    const Result result = bot_attempt(target, command, length, data, bytes, true, false, verified_bytes);
    if (result == BOT_ERROR) {
        /* An uncertain BOT phase on a shared device is not safe for either LUN.
         * Do not reset a mounted peer to replay an optical operation. */
        transport->failed = true;
        if (transport == disk.transport) {
            read_page.blocks = 0;
            cache_invalidate();
        }
    }
    return result;
}

static OpticalMediumState optical_sense_state(const uint8_t sense[18], unsigned bytes)
{
    if (bytes < 8)
        return OPTICAL_MEDIUM_UNCERTAIN;
    unsigned key, asc, ascq;
    switch (sense[0] & 0x7f) {
    case 0x70:
    case 0x71:
        if (bytes < 14 || sense[7] < 6)
            return OPTICAL_MEDIUM_UNCERTAIN;
        key = sense[2] & 0xf;
        asc = sense[12];
        ascq = sense[13];
        break;
    case 0x72:
    case 0x73:
        key = sense[1] & 0xf;
        asc = sense[2];
        ascq = sense[3];
        break;
    default:
        return OPTICAL_MEDIUM_UNCERTAIN;
    }
    if (key == 6 && asc == 0x28 && ascq == 0)
        return OPTICAL_MEDIUM_CHANGED;
    /* QEMU reports its empty-tray notification as UNIT ATTENTION 3a/00. */
    if (asc == 0x3a && (key == 2 || (key == 6 && ascq == 0)))
        return OPTICAL_MEDIUM_ABSENT;
    /* A sector error or LUN becoming ready does not prove a new disc. */
    if (key == 3 || (key == 2 && asc == 0x04 && ascq == 1))
        return OPTICAL_CURRENT;
    return OPTICAL_MEDIUM_UNCERTAIN;
}

static bool mounted_optical_command(const BotTarget *target, const uint8_t *command, unsigned length,
                                    void *data, unsigned bytes)
{
    if (optical_medium_state != OPTICAL_CURRENT)
        return false;
    const Result result = mounted_optical_attempt(target, command, length, data, bytes, NULL);
    if (result == BOT_SUCCESS)
        return target_ready(target);
    if (result == BOT_CHECK_CONDITION) {
        uint8_t sense[18];
        unsigned verified = 0;
        const uint8_t request[6] = {0x03, 0, 0, 0, sizeof(sense), 0};
        const Result response = mounted_optical_attempt(target, request, sizeof(request),
                                                        sense, sizeof(sense), &verified);
        const OpticalMediumState state = response == BOT_SUCCESS || response == BOT_SHORT ?
            optical_sense_state(sense, verified) : OPTICAL_MEDIUM_UNCERTAIN;
        if (state != OPTICAL_CURRENT)
            optical_hold(state);
    } else if (result == BOT_ERROR) {
        optical_hold(OPTICAL_MEDIUM_UNCERTAIN);
    }
    return false;
}

static bool mounted_optical_read(const BotTarget *target, uint32_t lba, uint8_t *output)
{
    const uint8_t command[10] = {0x28, 0, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16),
                                 (uint8_t)(lba >> 8), (uint8_t)lba, 0, 0, 1, 0};
    return mounted_optical_command(target, command, sizeof(command), output, USB_OPTICAL_BLOCK_BYTES);
}

/* A cached optical sector is otherwise invisible to the USB host controller.
 * The legacy hub status helpers explicitly sample every owned route segment.
 * Other transports refill this sector through normal I/O on the old mount. */
BareUsbOpticalCache bare_usb_optical_cache_revalidate(void)
{
    if (!bare_usb_optical_ready())
        return BARE_USB_OPTICAL_CACHE_LOST;
    const BotTransport *transport = optical_disc.transport;
    const int ohci = ohci_target(transport);
    const int uhci = uhci_target(transport);
    if (ohci < 0 && uhci < 0)
        return BARE_USB_OPTICAL_CACHE_REFILL;
    if ((ohci >= 0 && !bare_ohci_storage_revalidate((unsigned)ohci)) ||
        (uhci >= 0 && !bare_uhci_storage_revalidate((unsigned)uhci)))
        return BARE_USB_OPTICAL_CACHE_LOST;
    /* Route state cannot detect a tray change on the same USB device. */
    const uint8_t unit_ready[6] = {0};
    if (mounted_optical_command(&optical_disc, unit_ready, sizeof(unit_ready), NULL, 0))
        return BARE_USB_OPTICAL_CACHE_CHECKED;
    return bare_usb_optical_ready() ? BARE_USB_OPTICAL_CACHE_RETRY : BARE_USB_OPTICAL_CACHE_LOST;
}

bool bare_usb_optical_read(uint32_t lba, uint8_t *output)
{
    return output && lba < optical_disc.size / USB_OPTICAL_BLOCK_BYTES && bare_usb_optical_ready() &&
           mounted_optical_read(&optical_disc, lba, output);
}

unsigned bare_usb_storage_block_bytes(void) { return disk.block_bytes; }

bool bare_usb_storage_write(uint32_t lba, const uint8_t *input)
{
    BotTransport *transport = disk.transport;
    const unsigned block_bytes = disk.block_bytes;
    if (!input || disk_media_invalid || !transport || transport->failed || !transport->ready() ||
        (block_bytes != 512 && block_bytes != 4096) || read_page.size <= block_bytes ||
        (uint64_t)lba * 512 >= read_page.size - block_bytes)
        return false;
    const unsigned sectors_per_block = block_bytes / 512;
    const uint32_t index = lba / sectors_per_block;
    const uint64_t data_bytes = read_page.size - block_bytes;
    const uint32_t footer_block = (uint32_t)(data_bytes / block_bytes);
    read_page.blocks = 0;
    cache_invalidate();
    /* A reader can exchange removable media without changing the USB link. */
    if (read_blocks(&disk, footer_block, 1, write_block, false) != BOT_SUCCESS ||
        !bare_storage_persistent_identity(write_block, block_bytes, data_bytes)) {
        disk_media_invalid = true;
        bare_serial("Fenix86: USB persistent media identity unavailable\n");
        return false;
    }
    if (sectors_per_block > 1 && read_blocks(&disk, index, 1, write_block, true) != BOT_SUCCESS)
        return false;
    memcpy(write_block + (lba % sectors_per_block) * 512u, input, 512);
    const uint8_t write[10] = {
        0x2a, 0, (uint8_t)(index >> 24), (uint8_t)(index >> 16), (uint8_t)(index >> 8),
        (uint8_t)index, 0, 0, 1, 0,
    };
    static const uint8_t synchronize[10] = {0x35};
    /* A lost completion never replays a possibly accepted write. */
    return transport->ready() && bot_transfer(&disk, write, sizeof(write), write_block, block_bytes, false, false) == BOT_SUCCESS &&
           transport->ready() && bot_transfer(&disk, synchronize, sizeof(synchronize), NULL, 0, false, false) == BOT_SUCCESS;
}

static bool disk_read_page(int target, uint32_t lba, unsigned sectors, uint8_t *output)
{
    const uint32_t first = lba / (read_page.block_bytes / 512);
    if (first >= read_page.first && first - read_page.first < read_page.blocks) {
        const int uhci = uhci_target(disk.transport);
        if ((target >= 0 && !bare_ohci_storage_revalidate((unsigned)target)) ||
            (uhci >= 0 && !bare_uhci_storage_revalidate((unsigned)uhci)))
            return false;
    }
    return bare_storage_read_page(&read_page, lba, sectors, output);
}

bool bare_usb_storage_read(uint32_t lba, unsigned sectors, uint8_t *output)
{
    BotTransport *transport = disk.transport;
    if (!output || disk_media_invalid || !transport || transport->failed || !transport->ready())
        return false;
    const int target = ohci_target(transport);
    if (target < 0 || disk.block_bytes != 512 || read_ahead_disabled)
        return disk_read_page(target, lba, sectors, output);

    const uint64_t disk_sectors = read_page.size / 512;
    if (!sectors || sectors > BARE_STORAGE_READ_MAX || lba >= disk_sectors ||
        sectors > disk_sectors - lba)
        return false;
    /* Require three adjoining requests before reading ahead. Only backing
     * data enters this buffer, and the media layer handles overlay sectors. */
    if (lba != next_read_lba)
        consecutive_reads = 0;
    else if (consecutive_reads < 2)
        ++consecutive_reads;
    next_read_lba = (uint64_t)lba + sectors;
    /* A hub can still have a change report pending when the guest reads again.
     * Recheck the route before copying cached bytes to the guest. */
    if (cache_contains(lba, sectors)) {
        if (!bare_ohci_storage_revalidate((unsigned)target))
            return false;
        for (unsigned i = 0; i < sectors; ++i)
            memcpy(output + 512 * i, cache_slot(lba + i)->bytes, 512);
        return true;
    }

    unsigned window = read_page.buffer_bytes / 512;
    if (window > disk_sectors - lba)
        window = (unsigned)(disk_sectors - lba);
    /* An 8 KiB (16-sector) OHCI TD costs the exact same OHCI frames as a 1..8 sector read.
     * On any cache miss, round small demand reads up to 16 sectors for free, and expand
     * to the full 32 KiB window once sequential adjacency is observed. */
    const unsigned min_td_sectors = 16;
    unsigned fetch = 0;
    if (consecutive_reads >= 1 && sectors < window)
        fetch = window;
    else if (sectors < min_td_sectors)
        fetch = min_td_sectors < window ? min_td_sectors : window;
    if (fetch > sectors &&
        (lba < read_page.first || lba - read_page.first >= read_page.blocks)) {
        read_page.blocks = 0;
        const Result result = read_blocks(&disk, lba, fetch, read_page.data, false);
        if (result == BOT_SUCCESS) {
            cache_store(lba, fetch, read_page.data);
            read_page.first = lba;
            read_page.blocks = fetch;
            return bare_storage_read_page(&read_page, lba, sectors, output);
        } else {
            /* Revert to demand reads if a speculative request ever fails. */
            read_ahead_disabled = true;
            if (result == BOT_CHECK_CONDITION) {
                uint8_t sense[18];
                const uint8_t request[] = {0x03, 0, 0, 0, sizeof(sense), 0};
                bot_command(&disk, request, sizeof(request), sense, sizeof(sense), true);
            }
        }
    }
    return disk_read_page(target, lba, sectors, output);
}

typedef struct {
    uint8_t descriptor[18], serial[126];
    unsigned length;
    uint32_t route;
} UsbS3Identity;

typedef bool (*UsbS3ReadIdentity)(unsigned, uint8_t *, uint8_t *, unsigned *, uint32_t *);

typedef struct {
    BareUsbBulkResult (*bulk[3])(bool, void *, unsigned, unsigned *);
    UsbS3ReadIdentity identity;
} UsbS3Transport;

static const UsbS3Transport s3_transports[] = {
    {{xhci_bulk_0, xhci_bulk_1, xhci_bulk_2}, bare_s3_xhci_identity},
    {{ehci_bulk_0, ehci_bulk_1, ehci_bulk_2}, bare_s3_ehci_identity},
    {{ohci_bulk_0, ohci_bulk_1, ohci_bulk_2}, bare_s3_ohci_identity},
    {{uhci_bulk_0, uhci_bulk_1, uhci_bulk_2}, bare_s3_uhci_identity},
};

typedef struct {
    UsbS3Identity device;
    const UsbS3Transport *controller;
} UsbS3Binding;

static struct {
    UsbS3Binding binding;
    uint8_t first[4096], last[4096];
    bool prepared, persistent;
} s3_disk;

static struct {
    UsbS3Binding binding;
    uint8_t sectors[4][USB_OPTICAL_BLOCK_BYTES];
    bool mounted, prepared;
} s3_optical;

static struct {
    UsbS3Binding binding;
    bool mounted, prepared;
} s3_floppy;

static bool ehci_suspended, ohci_suspended, uhci_suspended;

static bool s3_read_id(const UsbS3Transport *controller, unsigned index, UsbS3Identity *identity)
{
    return controller->identity(index, identity->descriptor, identity->serial, &identity->length,
                                &identity->route);
}

static bool s3_capture_usb_binding(const BotTransport *transport, UsbS3Binding *binding)
{
    for (unsigned i = 0; i < sizeof(s3_transports) / sizeof(*s3_transports); ++i) {
        const UsbS3Transport *controller = &s3_transports[i];
        for (unsigned index = 0; index < sizeof(controller->bulk) / sizeof(*controller->bulk); ++index) {
            if (transport->bulk == controller->bulk[index] && s3_read_id(controller, index, &binding->device)) {
                binding->controller = controller;
                return true;
            }
        }
    }
    return false;
}

static bool s3_same_device(const UsbS3Identity *a, const UsbS3Identity *b)
{
    return a->route == b->route && a->length == b->length && a->length <= sizeof(a->serial) &&
           !memcmp(a->descriptor, b->descriptor, sizeof(a->descriptor)) &&
           !memcmp(a->serial, b->serial, a->length);
}

/* Slot indices can change when xHCI rebuilds its tables. Keep the saved
 * controller, route and serial authoritative when a different device is absent. */
static bool s3_reopen_usb_target(const UsbS3Binding *binding, const BotTarget *mounted,
                                 BotMedia media, BotTarget *candidate)
{
    const UsbS3Transport *controller = binding->controller;
    for (unsigned index = 0; index < sizeof(controller->bulk) / sizeof(*controller->bulk); ++index) {
        UsbS3Identity current;
        if (!s3_read_id(controller, index, &current) || !s3_same_device(&current, &binding->device))
            continue;
        for (unsigned i = 0; i < sizeof(transports) / sizeof(*transports); ++i) {
            BotTransport *transport = &transports[i];
            if (transport->bulk != controller->bulk[index])
                continue;
            const uint32_t generation = transport->generation();
            if (transport->last_generation != generation) {
                transport->last_generation = generation;
                transport->failed = false;
            }
            const bool ufi = transport->ufi(), cbi = transport->cbi();
            if (transport->failed || ufi != mounted->ufi || cbi != mounted->cbi ||
                mounted->lun > transport->max_lun())
                return false;
            *candidate = (BotTarget){.transport = transport, .lun = mounted->lun, .generation = generation,
                                     .ufi = ufi, .cbi = cbi};
            candidate->size = probe_lun(candidate, media, true);
            return candidate->size == mounted->size && candidate->block_bytes == mounted->block_bytes;
        }
    }
    return false;
}

static bool s3_check_optical_samples(const BotTarget *disc, bool compare)
{
    const uint64_t blocks = disc->size / USB_OPTICAL_BLOCK_BYTES;
    const uint32_t last = (uint32_t)(blocks - 1);
    const uint32_t samples[] = {0, last < 16 ? last : 16, (uint32_t)(blocks / 2), last};
    /* A drive can keep its USB identity when its disc changes. Compare
     * full uncached sectors, including the ISO volume descriptor where present. */
    for (unsigned i = 0; i < sizeof(samples) / sizeof(*samples); ++i) {
        uint8_t *sector = compare ? block : s3_optical.sectors[i];
        if (!mounted_optical_read(disc, samples[i], sector) ||
            (compare && memcmp(sector, s3_optical.sectors[i], USB_OPTICAL_BLOCK_BYTES)))
            return false;
    }
    return true;
}

static void s3_save_optical(void)
{
    s3_optical.mounted = optical_disc.size != 0;
    s3_optical.prepared = bare_usb_optical_ready() && !optical_disc.cbi && !optical_disc.ufi &&
        s3_capture_usb_binding(optical_disc.transport, &s3_optical.binding) &&
        s3_check_optical_samples(&optical_disc, false);
}

static void s3_restore_optical(void)
{
    if (!s3_optical.mounted)
        return;
    BotTarget candidate;
    if (s3_optical.prepared && s3_reopen_usb_target(&s3_optical.binding, &optical_disc, BOT_OPTICAL, &candidate) &&
        s3_check_optical_samples(&candidate, true)) {
        optical_disc = candidate;
        bare_serial("Fenix86: S3 usb optical rebound\n");
    } else {
        /* Fail subsequent reads from the old mount until the user remounts. */
        optical_disc = (BotTarget){0};
        bare_serial("Fenix86: S3 usb optical unavailable\n");
    }
}

static void s3_save_floppy(void)
{
    s3_floppy.mounted = floppy_disk.size != 0;
    s3_floppy.prepared = target_ready(&floppy_disk) &&
        s3_capture_usb_binding(floppy_disk.transport, &s3_floppy.binding);
}

static void s3_restore_floppy(void)
{
    if (!s3_floppy.mounted)
        return;
    BotTarget candidate;
    uint8_t digest[32];
    if (s3_floppy.prepared && s3_reopen_usb_target(&s3_floppy.binding, &floppy_disk, BOT_FLOPPY, &candidate) &&
        read_floppy_image(&candidate, NULL, digest) && !memcmp(digest, floppy_original_digest, sizeof(digest))) {
        floppy_disk = candidate;
        bare_serial("Fenix86: S3 usb floppy rebound\n");
    } else {
        /* Keep the old image inaccessible until an explicit eject and remount. */
        bare_usb_floppy_close();
        bare_serial("Fenix86: S3 usb floppy unavailable\n");
    }
}

static bool s3_save_disk(bool persistent)
{
    s3_disk.prepared = false;
    if (!disk.size)
        return true;
    if (disk_media_invalid || !target_ready(&disk) || disk.cbi || disk.ufi)
        return false;
    if (!s3_capture_usb_binding(disk.transport, &s3_disk.binding))
        return false;
    static const uint8_t synchronize[10] = {0x35};
    const uint32_t last = (uint32_t)(disk.size / disk.block_bytes - 1);
    if ((persistent && bot_transfer(&disk, synchronize, sizeof(synchronize), NULL, 0, false, false) != BOT_SUCCESS) ||
        read_blocks(&disk, 0, 1, s3_disk.first, true) != BOT_SUCCESS ||
        read_blocks(&disk, last, 1, s3_disk.last, true) != BOT_SUCCESS)
        return false;
    if (persistent && !bare_storage_persistent_identity(s3_disk.last, disk.block_bytes,
                                                       disk.size - disk.block_bytes))
        return false;
    s3_disk.persistent = persistent;
    s3_disk.prepared = true;
    return true;
}

bool bare_s3_usb_suspend(bool persistent)
{
    ehci_suspended = false;
    ohci_suspended = false;
    uhci_suspended = false;
    if (!s3_save_disk(persistent))
        return false;
    s3_save_optical();
    s3_save_floppy();
    if (!bare_s3_xhci_suspend())
        return false;
    if (bare_s3_ehci_suspend()) {
        ehci_suspended = true;
        if (bare_s3_ohci_suspend()) {
            ohci_suspended = true;
            if (bare_s3_uhci_suspend()) {
                uhci_suspended = true;
                return true;
            }
        }
    }
    if (!bare_s3_usb_resume())
        bare_halt();
    return false;
}

static bool s3_restore_disk(void)
{
    if (!s3_disk.prepared)
        return true;
    BotTarget candidate;
    if (!s3_reopen_usb_target(&s3_disk.binding, &disk, BOT_DISK, &candidate))
        return false;
    const uint32_t last = (uint32_t)(candidate.size / candidate.block_bytes - 1);
    if (read_blocks(&candidate, 0, 1, write_block, true) != BOT_SUCCESS ||
        memcmp(s3_disk.first, write_block, candidate.block_bytes) ||
        read_blocks(&candidate, last, 1, write_block, true) != BOT_SUCCESS ||
        memcmp(s3_disk.last, write_block, candidate.block_bytes) ||
        (s3_disk.persistent && !bare_storage_persistent_identity(write_block, candidate.block_bytes,
                                                               candidate.size - candidate.block_bytes)))
        return false;

    disk = candidate;
    disk.transport->pin();
    read_page.buffer_bytes = disk.transport->buffer_bytes ? disk.transport->buffer_bytes() :
                                                           disk.transport->fixed_buffer_bytes;
    read_page.blocks = 0;
    cache_invalidate();
    next_read_lba = UINT64_MAX;
    consecutive_reads = 0;
    bare_serial("Fenix86: S3 usb disk rebound\n");
    return true;
}

void bare_s3_usb_abort(void)
{
    bare_s3_xhci_abort();
    if (ehci_suspended)
        bare_s3_ehci_abort();
    if (ohci_suspended)
        bare_s3_ohci_abort();
    if (uhci_suspended)
        bare_s3_uhci_abort();
}

bool bare_s3_usb_resume(void)
{
    if (bare_s3_xhci_resume() &&
        (!ehci_suspended || bare_s3_ehci_resume()) &&
        (!ohci_suspended || bare_s3_ohci_resume()) &&
        (!uhci_suspended || bare_s3_uhci_resume()) && s3_restore_disk()) {
        s3_restore_optical();
        s3_restore_floppy();
        return true;
    }
    disk_media_invalid = true;
    read_page.blocks = 0;
    bare_s3_usb_abort();
    bare_serial("Fenix86: S3 usb resume rejected\n");
    return false;
}
