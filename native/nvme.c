/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "laptop/suspend.h"
#include "storage_pci.h"
#include "settings.h"
#include "x86.h"
#include <string.h>

enum {
    CAP = 0, CC = 0x14, CSTS = 0x1c, AQA = 0x24, ASQ = 0x28, ACQ = 0x30,
    DOORBELL = 0x1000, QUEUE_SIZE = 4,
};

typedef struct { uint32_t word[16]; } Submission;
typedef struct {
    uint32_t result, reserved;
    uint16_t head, queue, command;
    volatile uint16_t status;
} Completion;

_Static_assert(sizeof(Submission) == 64, "NVMe submission entry");
_Static_assert(sizeof(Completion) == 16, "NVMe completion entry");

typedef struct {
    Submission *submit;
    Completion *complete;
    unsigned id, tail, head, phase;
    uint16_t sequence;
} Queue;

typedef struct {
    _Alignas(4096) Submission admin_submit[QUEUE_SIZE], io_submit[QUEUE_SIZE];
    _Alignas(4096) Completion admin_complete[QUEUE_SIZE], io_complete[QUEUE_SIZE];
    _Alignas(4096) uint8_t probe_data[BARE_STORAGE_PAGE_BYTES];
    volatile uint32_t *registers;
    BarePci device;
    unsigned doorbell_stride, timeout_us;
    Queue admin, io;
    bool failed;
} Controller;

typedef struct {
    Controller *controller;
    uint64_t bytes;
    uint32_t id, block_bytes;
} Namespace;

#include "volume.h"
#include "ftp/volumes.h"
static uint32_t local_id;
void bare_nvme_local(uint32_t id) { local_id = id; }

static bool ftp_only;
enum { GUEST_DRIVES = FTP_PORTS };
/* Keep one controller per guest drive or settings disk and a reusable probe.
 * The controller's queues keep their original DMA addresses after selection. */
static Controller controllers[GUEST_DRIVES + 2];
static Controller *active;
static Namespace guest_disks[GUEST_DRIVES], settings_disk;
static unsigned guest_count, settings_count;
static _Alignas(4096) uint8_t read_data[GUEST_DRIVES][BARE_STORAGE_PAGE_BYTES];
static BareStoragePage read_pages[GUEST_DRIVES];
static bool fetch_primary(uint32_t block, unsigned blocks, void *output);
static bool fetch_secondary(uint32_t block, unsigned blocks, void *output);

static bool retained(const Controller *controller)
{
    if (controller == settings_disk.controller)
        return true;
    for (unsigned i = 0; i < guest_count; ++i) {
        if (controller == guest_disks[i].controller)
            return true;
    }
    return false;
}

#define REG(offset) (active->registers[(offset) / 4])

uintptr_t bare_nvme_base(BarePci device, bool high_mmio)
{
    return ((bare_pci_read(device, 8) >> 8) & 255) == 2 ?
           bare_pci_mmio(device, 0x10, BARE_NVME_BYTES, high_mmio) : 0;
}

static bool ready(bool enable)
{
    uint64_t until = bare_time_us() + active->timeout_us;
    do {
        uint32_t status = REG(CSTS);
        if (status & 2)
            return false;
        if ((status & 1) == (unsigned)enable)
            return true;
        cpu_pause();
    } while (bare_time_us() < until);
    return false;
}

static void set_address(uint32_t *value, const void *buffer)
{
    uint64_t location = (uintptr_t)buffer;
    value[0] = (uint32_t)location;
    value[1] = (uint32_t)(location >> 32);
}

static void set_register_address(unsigned offset, const void *buffer)
{
    uint32_t value[2];
    set_address(value, buffer);
    REG(offset) = value[0];
    REG(offset + 4) = value[1];
}

static bool execute(Queue *queue, Submission command)
{
    uint16_t id = ++queue->sequence;
    command.word[0] |= (uint32_t)id << 16;
    queue->submit[queue->tail] = command;
    queue->tail = (queue->tail + 1) % QUEUE_SIZE;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG(DOORBELL + (queue->id * 2) * active->doorbell_stride) = queue->tail;

    uint64_t until = bare_time_us() + active->timeout_us;
    Completion *completion = &queue->complete[queue->head];
    do {
        uint16_t status = completion->status;
        if ((status & 1) == queue->phase) {
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            bool matches = completion->command == id && completion->queue == queue->id;
            queue->head = (queue->head + 1) % QUEUE_SIZE;
            if (!queue->head)
                queue->phase ^= 1;
            REG(DOORBELL + (queue->id * 2 + 1) * active->doorbell_stride) = queue->head;
            active->failed = !matches;
            return matches && !(status & 0xffe);
        }
        if (REG(CSTS) & 2)
            break;
        cpu_pause();
    } while (bare_time_us() < until);
    active->failed = true;
    return false;
}

static bool admin_command(unsigned opcode, unsigned nsid, void *buffer, uint32_t cdw10, uint32_t cdw11)
{
    Submission command = {.word = {[0] = opcode, [1] = nsid, [10] = cdw10, [11] = cdw11}};
    set_address(&command.word[6], buffer);
    return execute(&active->admin, command);
}

static bool namespace_io(uint8_t opcode, uint32_t nsid, uint32_t block,
                         unsigned blocks, uint32_t control, void *buffer)
{
    if (active->failed)
        return false;
    Submission command = {.word = {[0] = opcode, [1] = nsid, [10] = block,
                                   [12] = control | (blocks - 1)}};
    set_address(&command.word[6], buffer);
    return execute(&active->io, command);
}

static Namespace identify_namespace(uint32_t nsid)
{
    if (!admin_command(6, nsid, active->probe_data, 0, 0))
        return (Namespace){0};

    uint64_t blocks;
    memcpy(&blocks, active->probe_data, sizeof(blocks));
    unsigned format = (active->probe_data[26] & 15) | ((active->probe_data[26] & 0x60) >> 1);
    unsigned lba_format = 128 + format * 4;
    unsigned shift = active->probe_data[lba_format + 2];
    if (format > active->probe_data[25] || active->probe_data[lba_format] || active->probe_data[lba_format + 1] ||
        (shift != 9 && shift != 12) || !blocks || blocks > (BARE_GUEST_DISK_MAX >> shift))
        return (Namespace){0};
    return (Namespace){.controller = active, .bytes = blocks << shift,
                       .id = nsid, .block_bytes = 1u << shift};
}

static bool initialize(void)
{
    uint32_t cap = REG(CAP), cap_hi = REG(CAP + 4);
    unsigned stride = cap_hi & 15;
    if ((cap & 0xffff) + 1 < QUEUE_SIZE || !(cap_hi & (1u << 5)) ||
        ((cap_hi >> 16) & 15) != 0 || stride > 8)
        return false;
    active->doorbell_stride = 4u << stride;
    active->timeout_us = (((cap >> 24) & 255) + 1) * 500000;
    if (active->timeout_us > 5000000)
        active->timeout_us = 5000000;
    REG(CC) = 0;
    if (!ready(false))
        return false;

    memset(active->admin_complete, 0, sizeof(active->admin_complete));
    memset(active->io_complete, 0, sizeof(active->io_complete));
    active->admin = (Queue){.submit = active->admin_submit, .complete = active->admin_complete, .phase = 1};
    active->io = (Queue){.submit = active->io_submit, .complete = active->io_complete, .id = 1, .phase = 1};
    REG(AQA) = (QUEUE_SIZE - 1) << 16 | (QUEUE_SIZE - 1);
    set_register_address(ASQ, active->admin_submit);
    set_register_address(ACQ, active->admin_complete);
    REG(CC) = (4u << 20) | (6u << 16) | 1;
    if (!ready(true))
        return false;

    uint32_t queue = (QUEUE_SIZE - 1) << 16 | 1;
    return admin_command(5, 0, active->io_complete, queue, 1) &&
           admin_command(1, 0, active->io_submit, queue, (1u << 16) | 1);
}

static bool scan_namespaces(unsigned guest_drives, bool want_settings)
{
    static uint32_t namespace_ids[1024];
    uint32_t last = 0;
    do {
        if (!admin_command(6, last, active->probe_data, 2, 0))
            return false;
        memcpy(namespace_ids, active->probe_data, sizeof(namespace_ids));
        for (unsigned i = 0; i < 1024; ++i) {
            uint32_t nsid = namespace_ids[i];
            if (!nsid)
                return true;
            if (nsid <= last || nsid >= UINT32_MAX - 1)
                return false;
            last = nsid;
            Namespace ns = identify_namespace(nsid);
            if (active->failed)
                return false;
            if (!ns.bytes)
                continue;
            if (want_settings && ns.bytes == BARE_SETTINGS_SECTORS * UINT64_C(512)) {
                if (!namespace_io(2, nsid, 0, 1, 0, active->probe_data)) {
                    settings_count = 2;
                    if (active->failed)
                        return false;
                    continue;
                }
                if (bare_settings_block_identity(active->probe_data, ns.block_bytes)) {
                    if (!settings_count)
                        settings_disk = ns;
                    if (settings_count < 2)
                        ++settings_count;
                    continue;
                }
            }
            if (local_id) {
                bare_disk_progress(BARE_SECTOR, "NVMe", nsid, 0, ns.block_bytes);
                uint64_t last_block = (ns.bytes >> (ns.block_bytes == 512 ? 9 : 12)) - 1;
                if (!namespace_io(2, nsid, 0, 1, 0, active->probe_data) ||
                    !bare_disk_check(active->probe_data, ns.block_bytes, last_block, ftp_only ? volume_word(active->probe_data + 440) : local_id, "NVMe", nsid, 0))
                    continue;
            }
            if (guest_count < guest_drives) {
                guest_disks[guest_count++] = ns;
                if (guest_count == guest_drives && !want_settings)
                    return true;
            }
        }
    } while (last);
    return true;
}

void bare_nvme_scan(bool high_mmio, unsigned guest_drives, bool want_settings)
{
    BarePci device;
    unsigned cursor = 0;
    if (guest_drives > GUEST_DRIVES)
        return;
    while (bare_pci_next(0x0108, &cursor, &device)) {
        uintptr_t base = bare_nvme_base(device, high_mmio);
        if (!base)
            continue;
        unsigned slot = 0;
        while (slot < sizeof(controllers) / sizeof(controllers[0]) && retained(&controllers[slot]))
            ++slot;
        if (slot >= sizeof(controllers) / sizeof(controllers[0]))
            break;

        active = &controllers[slot];
        active->registers = (void *)base;
        active->device = device;
        active->timeout_us = 500000;
        active->failed = false;
        bare_pci_enable_dma(device);
        if (initialize() && !scan_namespaces(guest_drives, want_settings) && want_settings)
            settings_count = 2; /* An incomplete scan cannot establish a unique disk. */
        /* Discovery appends only namespaces belonging to the current controller. */
        while (active->failed && guest_count && guest_disks[guest_count - 1].controller == active)
            guest_disks[--guest_count] = (Namespace){0};
        if (!retained(active)) {
            REG(CC) = 0;
            if (!ready(false))
                break; /* Do not reuse memory still owned by an active controller. */
        }
        if (guest_count == guest_drives && !want_settings)
            break;
    }
    active = NULL;
    for (unsigned i = 0; i < guest_count; ++i) {
        const Namespace *ns = &guest_disks[i];
        read_pages[i] = (BareStoragePage){.size = ns->bytes, .data = read_data[i],
                                         .block_bytes = ns->block_bytes, .buffer_bytes = sizeof(read_data[i]),
                                         .fetch = i == 0 ? fetch_primary : fetch_secondary};
        bare_serial(i == 0 ? "Fenix86: NVMe companion attached\n" :
                             "Fenix86: NVMe games companion attached\n");
    }
}

uint64_t bare_nvme_size(void) { return guest_disks[0].bytes; }
uint64_t bare_nvme_games_size(void) { return guest_disks[1].bytes; }
unsigned bare_nvme_settings_count(void) { return settings_count; }

static bool fetch_blocks(uint32_t nsid, uint32_t block, unsigned blocks, void *output)
{
    static bool reported_batch;
    if (!namespace_io(2, nsid, block, blocks, 0, output))
        return false;
    if (blocks > 1 && !reported_batch) {
        reported_batch = true;
        bare_serial("Fenix86: NVMe multi-block read completed\n");
    }
    return true;
}

static uint32_t esp_nvme_nsid;
static bool nvme_esp_fetch(uint32_t block, unsigned blocks, void *output)
{
    return namespace_io(2, esp_nvme_nsid, block, blocks, 0, output);
}

static bool nvme_esp_read(void *ctx, uint32_t lba, unsigned sectors, uint8_t *buf)
{
    return bare_storage_read_page((BareStoragePage *)ctx, lba, sectors, buf);
}

static bool probe_devices(bool high_mmio, BareEspDiskVisitor visitor, void *user_ctx, BareDiskTest report)
{
    if (!visitor && !report)
        return false;
    BarePci device;
    unsigned cursor = 0;
    Controller *probe_ctrl = &controllers[GUEST_DRIVES + 1];
    while (bare_pci_next(0x0108, &cursor, &device)) {
        uintptr_t base = bare_nvme_base(device, high_mmio);
        if (!base) {
            if (report) report("NVMe", 0, 0, 0, NULL, NULL, "controller unavailable", NULL);
            continue;
        }
        active = probe_ctrl;
        active->registers = (void *)base;
        active->device = device;
        active->timeout_us = 500000;
        active->failed = false;
        bare_pci_enable_dma(device);
        bool done = false;
        if (initialize()) {
            char model[41] = {0};
            if (report && admin_command(6, 0, active->probe_data, 1, 0))
                bare_disk_model(model, active->probe_data + 24, false);
            uint32_t namespace_ids[1024];
            if (!active->failed && admin_command(6, 0, active->probe_data, 2, 0)) {
                memcpy(namespace_ids, active->probe_data, sizeof(namespace_ids));
                for (unsigned i = 0; i < 1024 && !done; ++i) {
                    const uint32_t nsid = namespace_ids[i];
                    if (!nsid || nsid >= UINT32_MAX - 1)
                        break;
                    Namespace ns = identify_namespace(nsid);
                    if (active->failed || !ns.bytes || !ns.block_bytes) {
                        if (report) report("NVMe", nsid, 0, 0, NULL, NULL, "identify failed", NULL);
                        if (active->failed) break;
                        continue;
                    }
                    esp_nvme_nsid = nsid;
                    BareStoragePage page = {
                        .size = ns.bytes, .data = active->probe_data,
                        .block_bytes = ns.block_bytes, .buffer_bytes = sizeof(active->probe_data),
                        .fetch = nvme_esp_fetch,
                    };
                    if (report)
                        report("NVMe", nsid, ns.bytes, ns.block_bytes, nvme_esp_read, &page, NULL, model);
                    else
                        done = visitor(nvme_esp_read, &page, user_ctx);
                    if (active->failed) break;
                }
            } else if (report) report("NVMe", 0, 0, 0, NULL, NULL, "namespace scan failed", NULL);
        } else if (report) report("NVMe", 0, 0, 0, NULL, NULL, "initialization failed", NULL);
        REG(CC) = 0;
        const bool stopped = ready(false);
        active = NULL;
        if (done || !stopped)
            return done;
    }
    return false;
}

bool bare_nvme_probe_esp(bool high_mmio, BareEspDiskVisitor visitor, void *user_ctx)
{
    return probe_devices(high_mmio, visitor, user_ctx, NULL);
}

void bare_nvme_test(bool high_mmio, BareDiskTest report)
{
    probe_devices(high_mmio, NULL, NULL, report);
}

static bool fetch_primary(uint32_t block, unsigned blocks, void *output)
{
    return fetch_blocks(guest_disks[0].id, block, blocks, output);
}

static bool fetch_secondary(uint32_t block, unsigned blocks, void *output)
{
    return fetch_blocks(guest_disks[1].id, block, blocks, output);
}

static bool read_disk(unsigned index, uint32_t lba, unsigned sectors, uint8_t *output)
{
    active = guest_disks[index].controller;
    return active && !active->failed && bare_storage_read_page(&read_pages[index], lba, sectors, output);
}

bool bare_nvme_read(uint32_t lba, unsigned sectors, uint8_t *output)
{
    return read_disk(0, lba, sectors, output);
}

bool bare_nvme_games_read(uint32_t lba, unsigned sectors, uint8_t *output)
{
    return read_disk(1, lba, sectors, output);
}

unsigned bare_nvme_block_bytes(void) { return guest_disks[0].block_bytes; }

static bool write_disk(unsigned i, uint32_t lba, const uint8_t *input)
{
    const Namespace *disk = &guest_disks[i];
    active = disk->controller;
    if (!input || !active || active->failed || disk->bytes <= disk->block_bytes ||
        (uint64_t)lba * 512 >= disk->bytes - disk->block_bytes)
        return false;
    const unsigned sectors_per_block = disk->block_bytes / 512;
    const uint32_t block = lba / sectors_per_block;
    uint8_t *data = active->probe_data;
    if (sectors_per_block > 1 && !namespace_io(2, disk->id, block, 1, 0, data))
        return false;
    memcpy(data + (lba % sectors_per_block) * 512u, input, 512);
    /* Invalidate the read page even if the outcome of the write is uncertain. */
    read_pages[i].blocks = 0;
    return namespace_io(1, disk->id, block, 1, 1u << 30, data); /* FUA */
}

bool bare_nvme_write(uint32_t lba, const uint8_t *input)
{
    return write_disk(0, lba, input);
}

void bare_nvme_ftp_scan(bool high)
{
    ftp_only = true;
    local_id = 1;
    bare_nvme_scan(high, FTP_PORTS, false);
}
uint64_t bare_nvme_ftp_size(unsigned i, unsigned *bytes)
{
    if (!ftp_only || i >= guest_count) return 0;
    *bytes = guest_disks[i].block_bytes;
    return guest_disks[i].bytes;
}
bool bare_nvme_ftp_io(unsigned i, uint32_t lba, uint8_t *sector, bool write)
{
    if (!ftp_only || i >= guest_count) return false;
    if (write) return write_disk(i, lba, sector);
    const Namespace *ns = &guest_disks[i];
    active = ns->controller;
    unsigned factor = ns->block_bytes / 512;
    if (!active || active->failed || (uint64_t)lba * 512 >= ns->bytes ||
        !namespace_io(2, ns->id, lba / factor, 1, 0, active->probe_data)) return false;
    memcpy(sector, active->probe_data + (lba % factor)*512, 512);
    return true;
}

bool bare_nvme_settings_read(uint32_t lba, uint8_t *output)
{
    if (!output || settings_count != 1 || lba > 2)
        return false;
    active = settings_disk.controller;
    if (!active || active->failed)
        return false;
    if (!namespace_io(2, settings_disk.id, lba, 1, 0, active->probe_data))
        return false;
    memcpy(output, active->probe_data, 512);
    return true;
}

bool bare_nvme_settings_write(uint32_t lba, const uint8_t *input)
{
    if (!input || settings_count != 1 || lba < 1 || lba > 2)
        return false;
    active = settings_disk.controller;
    if (!active || active->failed)
        return false;
    if (!namespace_io(2, settings_disk.id, 0, 1, 0, active->probe_data) ||
        !bare_settings_block_identity(active->probe_data, settings_disk.block_bytes))
        return false;
    /* Each journal entry gets its own native block. Keep the bytes outside
     * the shared 512-byte record when updating a 4 KiB block. */
    if (settings_disk.block_bytes == 4096 &&
        !namespace_io(2, settings_disk.id, lba, 1, 0, active->probe_data))
        return false;
    memcpy(active->probe_data, input, 512);
    return namespace_io(1, settings_disk.id, lba, 1, 1u << 30, active->probe_data); /* FUA */
}

/* Host S3. The caller has stopped guest I/O and parked helpers. */
enum { NVME_S3_LIMIT = GUEST_DRIVES + 1 };

typedef struct {
    Controller *driver;
    uint32_t pci_id, bar_low, bar_high;
    uint16_t command;
    uint8_t serial[20];
    bool touched;
} NvmeS3Controller;

typedef struct {
    Namespace *disk;
    uint8_t identity[40]; /* NGUID, EUI64 and optional 16-byte UUID */
} NvmeS3Namespace;

static NvmeS3Controller s3_controllers[NVME_S3_LIMIT];
static NvmeS3Namespace s3_namespaces[NVME_S3_LIMIT];
static unsigned s3_controllers_count, s3_namespace_count;

static bool nonzero(const uint8_t *bytes, unsigned count)
{
    while (count--) {
        if (*bytes++)
            return true;
    }
    return false;
}

static bool s3_namespace_identity(const Namespace *disk, uint8_t identity[40])
{
    const Namespace detected = identify_namespace(disk->id);
    if (detected.bytes != disk->bytes || detected.block_bytes != disk->block_bytes)
        return false;
    memset(identity, 0, 40);
    memcpy(identity, active->probe_data + 104, 24);

    if (admin_command(6, disk->id, active->probe_data, 3, 0)) {
        const uint8_t *list = active->probe_data;
        for (unsigned offset = 0; offset + 4 <= sizeof(active->probe_data);) {
            const unsigned type = list[offset], length = list[offset + 1];
            if (!type && !length)
                break;
            if (!length || length > sizeof(active->probe_data) - offset - 4)
                return false;
            if (type == 3 && length == 16)
                memcpy(identity + 24, list + offset + 4, 16);
            offset += 4 + length;
        }
    }
    return !active->failed && nonzero(identity, 40);
}

static bool s3_controller_identity(uint8_t serial[20])
{
    if (!admin_command(6, 0, active->probe_data, 1, 0))
        return false;
    memcpy(serial, active->probe_data + 4, 20);
    for (unsigned i = 0; i < 20; ++i) {
        if (serial[i] && serial[i] != ' ')
            return true;
    }
    return false;
}

static bool s3_record_namespace(Namespace *disk)
{
    if (!disk->controller)
        return true;
    if (s3_namespace_count == NVME_S3_LIMIT)
        return false;
    active = disk->controller;
    if (active->failed)
        return false;
    unsigned index;
    for (index = 0; index < s3_controllers_count; ++index) {
        if (s3_controllers[index].driver == active)
            break;
    }
    if (index == s3_controllers_count) {
        if (index == NVME_S3_LIMIT)
            return false;
        const BarePci device = active->device;
        NvmeS3Controller *saved = &s3_controllers[index];
        *saved = (NvmeS3Controller){
            .driver = active, .pci_id = bare_pci_read(device, 0),
            .bar_low = bare_pci_read(device, 0x10), .bar_high = bare_pci_read(device, 0x14),
            .command = (uint16_t)bare_pci_read(device, 4)
        };
        if (!s3_controller_identity(saved->serial))
            return false;
        ++s3_controllers_count;
    }
    NvmeS3Namespace *saved = &s3_namespaces[s3_namespace_count];
    if (!s3_namespace_identity(disk, saved->identity) ||
        !execute(&active->io, (Submission){.word = {[1] = disk->id}})) /* Flush */
        return false;
    saved->disk = disk;
    ++s3_namespace_count;
    return true;
}

static bool s3_bus_off(const NvmeS3Controller *saved)
{
    const BarePci device = saved->driver->device;
    if (bare_pci_read(device, 0) != saved->pci_id)
        return false;
    bare_pci_set_command(device, (uint16_t)bare_pci_read(device, 4) & ~4u);
    return !(bare_pci_read(device, 4) & 4);
}

static bool s3_disable_controller(const NvmeS3Controller *saved)
{
    active = saved->driver;
    const BarePci device = active->device;
    if (bare_pci_read(device, 0) != saved->pci_id ||
        bare_nvme_base(device, true) != (uintptr_t)active->registers)
        return false;
    REG(CC) = 0;
    return ready(false);
}

static bool s3_suspend_controller(NvmeS3Controller *saved)
{
    saved->touched = true;
    const bool disabled = s3_disable_controller(saved);
    const bool isolated = s3_bus_off(saved);
    return disabled && isolated;
}

void bare_s3_nvme_abort(void)
{
    bool cleared = true;
    for (unsigned i = 0; i < s3_controllers_count; ++i) {
        NvmeS3Controller *saved = &s3_controllers[i];
        if (!saved->touched)
            continue;
        cleared &= s3_bus_off(saved);
        cleared &= s3_disable_controller(saved);
        saved->driver->failed = true;
    }
    active = NULL;
    bare_serial(cleared ? "Fenix86: S3 nvme dma cleaned\n" : "Fenix86: S3 nvme dma cleanup unconfirmed\n");
}

static bool s3_restore_controller(const NvmeS3Controller *saved)
{
    active = saved->driver;
    const BarePci device = active->device;
    if (bare_pci_read(device, 0) != saved->pci_id)
        return false;
    bare_pci_set_command(device, 0);
    bare_pci_write(device, 0x10, saved->bar_low);
    if ((saved->bar_low & 7) == 4)
        bare_pci_write(device, 0x14, saved->bar_high);
    bare_pci_set_command(device, saved->command & ~4u);
    if ((bare_pci_read(device, 4) & 4) || !s3_disable_controller(saved))
        return false;

    /* Assign new admin/I/O queue state only after the old controller stopped. */
    active->failed = false;
    bare_pci_enable_dma(device);
    if (!initialize())
        return false;
    uint8_t serial[20];
    return s3_controller_identity(serial) && !memcmp(serial, saved->serial, sizeof(serial));
}

bool bare_s3_nvme_resume(void)
{
    for (unsigned i = 0; i < s3_controllers_count; ++i) {
        const NvmeS3Controller *saved = &s3_controllers[i];
        if (saved->touched && !s3_restore_controller(saved)) {
            bare_s3_nvme_abort();
            return false;
        }
    }
    for (unsigned i = 0; i < s3_namespace_count; ++i) {
        const NvmeS3Namespace *saved = &s3_namespaces[i];
        active = saved->disk->controller;
        uint8_t identity[40];
        if (!s3_namespace_identity(saved->disk, identity) || memcmp(identity, saved->identity, sizeof(identity))) {
            bare_serial("Fenix86: S3 nvme identity rejected\n");
            bare_s3_nvme_abort();
            return false;
        }
        bare_serial("Fenix86: S3 nvme namespace restored\n");
    }
    for (unsigned i = 0; i < guest_count; ++i)
        read_pages[i].blocks = 0;
    active = NULL;
    bare_serial("Fenix86: S3 nvme dma restored\n");
    return true;
}

bool bare_s3_nvme_suspend(void)
{
    s3_controllers_count = s3_namespace_count = 0;
    bool valid = true;
    for (unsigned i = 0; i < guest_count && valid; ++i)
        valid = s3_record_namespace(&guest_disks[i]);
    if (valid)
        valid = s3_record_namespace(&settings_disk);
    if (!valid) {
        active = NULL;
        return false;
    }
    for (unsigned i = 0; i < s3_controllers_count; ++i) {
        if (!s3_suspend_controller(&s3_controllers[i])) {
            if (!bare_s3_nvme_resume())
                bare_halt();
            return false;
        }
    }
    active = NULL;
    bare_serial("Fenix86: S3 nvme dma stopped\n");
    return true;
}
