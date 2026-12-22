/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "acpi_platform.h"
#include "acpi_ec.h"
#include "x86.h"
#include <uacpi/acpi.h>
#include <uacpi/namespace.h>
#include <uacpi/opregion.h>
#include <uacpi/resources.h>
#include <uacpi/tables.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

typedef struct {
    uint32_t address[2];
    unsigned count;
} EcRegisterPair;

typedef struct {
    EcRegisterPair ports, mmio;
    bool has_resources;
} EcRegisters;

typedef struct {
    uacpi_namespace_node *node;
    uint32_t uid;
    uint32_t data, control;
    bool use_fallback, memory, shared;
} EcBootResources;

typedef struct {
    uint32_t data, control;
    bool data_reserved, control_reserved;
} EcMemoryClaim;

typedef struct {
    const BareBoot *boot;
    EcBootResources ecdt;
} EcDiscovery;

enum { MAX_EC = 4 };
static BareAcpiEc controllers[MAX_EC];
static bool shared_controller[MAX_EC];
static unsigned controller_count;
static uacpi_namespace_node *ec_nodes[MAX_EC];
static uint32_t ec_event[MAX_EC];

static uacpi_iteration_decision read_register_resource(void *user, uacpi_resource *resource)
{
    EcRegisters *registers = user;
    uint32_t address, length;
    bool memory = false;
    if (resource->type != UACPI_RESOURCE_TYPE_END_TAG)
        registers->has_resources = true;
    switch (resource->type) {
    case UACPI_RESOURCE_TYPE_IO:
        address = resource->io.minimum;
        length = resource->io.length;
        if (address != resource->io.maximum)
            length = 0;
        break;
    case UACPI_RESOURCE_TYPE_FIXED_IO:
        address = resource->fixed_io.address;
        length = resource->fixed_io.length;
        break;
    case UACPI_RESOURCE_TYPE_MEMORY32:
        memory = true;
        address = resource->memory32.minimum;
        length = resource->memory32.write_status && address == resource->memory32.maximum
                 ? resource->memory32.length : 0;
        break;
    case UACPI_RESOURCE_TYPE_FIXED_MEMORY32:
        memory = true;
        address = resource->fixed_memory32.address;
        length = resource->fixed_memory32.write_status ? resource->fixed_memory32.length : 0;
        break;
    default:
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    EcRegisterPair *pair = memory ? &registers->mmio : &registers->ports;
    if (length != 1 || !address || pair->count >= 2) {
        pair->count = 3;
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    pair->address[pair->count++] = address;
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static uint8_t ec_port_read(void *context, uintptr_t address)
{
    (void)context;
    return in8((uint16_t)address);
}

static void ec_port_write(void *context, uintptr_t address, uint8_t value)
{
    (void)context;
    out8((uint16_t)address, value);
}

static uint8_t ec_memory_read(void *context, uintptr_t address)
{
    (void)context;
    return *(volatile uint8_t *)address;
}

static void ec_memory_write(void *context, uintptr_t address, uint8_t value)
{
    (void)context;
    *(volatile uint8_t *)address = value;
}

static uint64_t ec_time_us(void *context)
{
    (void)context;
    return bare_time_us();
}

static uacpi_status ec_region(uacpi_region_op op, uacpi_handle data)
{
    if (op == UACPI_REGION_OP_ATTACH) {
        uacpi_region_attach_data *attach = data;
        const uacpi_generic_region_info region = attach->generic_info;
        return region.base < 256 && region.length <= 256 - region.base
                   ? UACPI_STATUS_OK : UACPI_STATUS_INVALID_ARGUMENT;
    }
    if (op == UACPI_REGION_OP_DETACH)
        return UACPI_STATUS_OK;
    if (op != UACPI_REGION_OP_READ && op != UACPI_REGION_OP_WRITE)
        return UACPI_STATUS_INVALID_ARGUMENT;

    uacpi_region_rw_data *access = data;
    if (access->byte_width != 1 || access->offset > UINT8_MAX)
        return UACPI_STATUS_INVALID_ARGUMENT;
    BareAcpiEc *ec = access->handler_context;
    const bool shared = shared_controller[ec - controllers];
    if (shared) {
        const uacpi_status status = bare_laptop_acpi_lock_ec();
        if (status != UACPI_STATUS_OK)
            return status;
    }

    bool ok;
    if (op == UACPI_REGION_OP_WRITE) {
        ok = bare_ec_write(ec, access->offset, access->value);
    } else {
        uint8_t value;
        ok = bare_ec_read(ec, access->offset, &value);
        if (ok)
            access->value = value;
    }
    if (shared)
        bare_laptop_acpi_unlock_ec();
    return ok ? UACPI_STATUS_OK : UACPI_STATUS_HARDWARE_TIMEOUT;
}

static bool span_contains(BareSpan span, uint64_t address)
{
    return address >= span.base && address - span.base < span.size;
}

static bool memory_register_available(const BareBoot *boot, uint32_t address, bool *described)
{
    /* Both native x64 handoffs already map this PCI/MMIO aperture uncached.
     * The IA-32 handoff uses the platform's physical memory attributes. */
    if (address < UINT32_C(0xc0000000))
        return false;
    const BareSpan occupied[] = {
        boot->image, boot->memory, boot->framebuffer.span, boot->ap_pages, boot->wake_page,
        boot->rom, boot->video_rom, boot->disk,
    };
    for (unsigned i = 0; i < sizeof(occupied) / sizeof(*occupied); ++i)
        if (span_contains(occupied[i], address))
            return false;
    for (unsigned i = 0; i < BARE_DISK_OVERLAY_SPANS; ++i)
        if (span_contains(boot->disk_overlay[i], address))
            return false;
    for (unsigned i = 0; i < boot->range_count; ++i) {
        const BareRange *range = &boot->ranges[i];
        if (!span_contains(range->span, address))
            continue;
        if (range->kind == BARE_MMIO)
            *described = true;
        else if (range->kind != BARE_RESERVED)
            return false;
    }
    return true;
}

static uacpi_iteration_decision read_motherboard_claim(void *user, uacpi_resource *resource)
{
    EcMemoryClaim *claim = user;
    BareSpan span;
    switch (resource->type) {
    case UACPI_RESOURCE_TYPE_FIXED_MEMORY32:
        span = (BareSpan){resource->fixed_memory32.address, resource->fixed_memory32.length};
        break;
    case UACPI_RESOURCE_TYPE_MEMORY32:
        if (resource->memory32.minimum != resource->memory32.maximum)
            return UACPI_ITERATION_DECISION_CONTINUE;
        span = (BareSpan){resource->memory32.minimum, resource->memory32.length};
        break;
    default:
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    claim->data_reserved |= span_contains(span, claim->data);
    claim->control_reserved |= span_contains(span, claim->control);
    return claim->data_reserved && claim->control_reserved
           ? UACPI_ITERATION_DECISION_BREAK : UACPI_ITERATION_DECISION_CONTINUE;
}

static uacpi_iteration_decision motherboard_memory(void *user, uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)depth;
    EcMemoryClaim *claim = user;
    EcMemoryClaim candidate = *claim;
    if (uacpi_for_each_device_resource(node, "_CRS", read_motherboard_claim, &candidate) == UACPI_STATUS_OK)
        *claim = candidate;
    return claim->data_reserved && claim->control_reserved
           ? UACPI_ITERATION_DECISION_BREAK : UACPI_ITERATION_DECISION_CONTINUE;
}

static bool ec_memory_reserved(const BareBoot *boot, uint32_t data, uint32_t control)
{
    EcMemoryClaim claim = {.data = data, .control = control};
    if (!memory_register_available(boot, data, &claim.data_reserved) ||
        !memory_register_available(boot, control, &claim.control_reserved))
        return false;
    if (!claim.data_reserved || !claim.control_reserved)
        uacpi_find_devices("PNP0C02", motherboard_memory, &claim);
    return claim.data_reserved && claim.control_reserved;
}

static bool register_endpoints(const BareBoot *boot, uacpi_namespace_node *node,
                               uint32_t data, uint32_t control, bool memory, bool shared)
{
    if (memory && !ec_memory_reserved(boot, data, control))
        return false;
    uint8_t (*read)(void *, uintptr_t) = memory ? ec_memory_read : ec_port_read;
    for (unsigned i = 0; i < controller_count; ++i) {
        const BareAcpiEc *old = &controllers[i];
        if (old->read == read && (data == old->data || data == old->status_command ||
                                 control == old->data || control == old->status_command))
            return false;
    }

    BareAcpiEc *ec = &controllers[controller_count];
    shared_controller[controller_count] = shared;
    *ec = (BareAcpiEc){.read = read, .write = memory ? ec_memory_write : ec_port_write,
                      .time_us = ec_time_us,
                      .data = data, .status_command = control};
    if (uacpi_install_address_space_handler(node, UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER,
                                             ec_region, ec) != UACPI_STATUS_OK)
        return false;
    ec_nodes[controller_count] = node;
    ++controller_count;
    return true;
}

static bool ecdt_byte_endpoint(struct acpi_gas gas, uint32_t *address)
{
    if (gas.address_space_id != UACPI_ADDRESS_SPACE_SYSTEM_IO &&
        gas.address_space_id != UACPI_ADDRESS_SPACE_SYSTEM_MEMORY)
        return false;
    const uint64_t limit = gas.address_space_id == UACPI_ADDRESS_SPACE_SYSTEM_IO ? UINT16_MAX : UINT32_MAX;
    if (gas.register_bit_width != 8 || gas.register_bit_offset != 0 || gas.access_size > ACPI_ACCESS_BYTE ||
        !gas.address || gas.address > limit)
        return false;
    *address = (uint32_t)gas.address;
    return true;
}

static bool ecdt_node_path(const char *path, uint32_t length)
{
    if (length < 3 || path[0] != '\\')
        return false;
    for (uint32_t i = 1; i < length; ++i) {
        const char byte = path[i];
        if (!byte)
            return i > 1;
        if (byte != '_' && byte != '.' && !(byte >= 'A' && byte <= 'Z') &&
            !(byte >= '0' && byte <= '9'))
            return false;
    }
    return false;
}

static EcBootResources read_ecdt(void)
{
    EcBootResources result = {0};
    uacpi_table table;
    if (uacpi_table_find_by_signature(ACPI_ECDT_SIGNATURE, &table) != UACPI_STATUS_OK)
        return result;

    const struct acpi_ecdt *ecdt = table.ptr;
    if (ecdt->hdr.revision == 1 && ecdt->hdr.length > sizeof(*ecdt) &&
        ecdt->ec_data.address_space_id == ecdt->ec_control.address_space_id &&
        ecdt_byte_endpoint(ecdt->ec_data, &result.data) &&
        ecdt_byte_endpoint(ecdt->ec_control, &result.control) &&
        result.data != result.control &&
        ecdt_node_path(ecdt->ec_id, ecdt->hdr.length - sizeof(*ecdt)) &&
        uacpi_namespace_node_find(uacpi_namespace_root(), ecdt->ec_id, &result.node) == UACPI_STATUS_OK) {
        result.uid = ecdt->uid;
        result.memory = ecdt->ec_data.address_space_id == UACPI_ADDRESS_SPACE_SYSTEM_MEMORY;
    } else {
        result.node = NULL;
    }

    uacpi_table_unref(&table);
    return result;
}

static uacpi_iteration_decision register_controller(void *user, uacpi_namespace_node *node, uacpi_u32 depth)
{
    EcDiscovery *discovery = user;
    EcBootResources *boot = &discovery->ecdt;
    (void)depth;
    if (controller_count == MAX_EC)
        return UACPI_ITERATION_DECISION_BREAK;
    uacpi_u64 lock_required = 0;
    const uacpi_status lock_status = uacpi_eval_integer(node, "_GLK", NULL, &lock_required);
    if (lock_status != UACPI_STATUS_NOT_FOUND && lock_status != UACPI_STATUS_OK)
        return UACPI_ITERATION_DECISION_CONTINUE;
    const bool shared = lock_status == UACPI_STATUS_OK && lock_required == 1;
    if (lock_required > 1 || (shared && !bare_laptop_acpi_has_global_lock()))
        return UACPI_ITERATION_DECISION_CONTINUE;

    EcRegisters registers = {0};
    const uacpi_status status = uacpi_for_each_device_resource(node, "_CRS", read_register_resource, &registers);
    const bool memory = !registers.ports.count;
    const EcRegisterPair *pair = memory ? &registers.mmio : &registers.ports;
    if (status == UACPI_STATUS_OK && pair->count == 2 && pair->address[0] != pair->address[1]) {
        if (register_endpoints(discovery->boot, node, pair->address[0], pair->address[1], memory, shared) && memory)
            bare_serial("Fenix86: host EC using CRS MMIO\n");
    } else if (node == boot->node && (status == UACPI_STATUS_NOT_FOUND ||
                                      (status == UACPI_STATUS_OK && !registers.has_resources))) {
        uacpi_u64 uid;
        const uacpi_status uid_status = uacpi_eval_integer(node, "_UID", NULL, &uid);
        boot->shared = shared;
        boot->use_fallback = (uid_status == UACPI_STATUS_OK && uid == boot->uid) ||
                             (uid_status == UACPI_STATUS_NOT_FOUND && !boot->uid);
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

unsigned bare_laptop_acpi_register_ec(const BareBoot *boot)
{
    EcDiscovery discovery = {.boot = boot, .ecdt = read_ecdt()};
    uacpi_find_devices("PNP0C09", register_controller, &discovery);
    /* Let all complete namespace resource declarations claim their endpoints first. */
    const EcBootResources *ecdt = &discovery.ecdt;
    if (ecdt->use_fallback && controller_count < MAX_EC &&
        register_endpoints(boot, ecdt->node, ecdt->data, ecdt->control, ecdt->memory, ecdt->shared))
        bare_serial(ecdt->memory ? "Fenix86: host EC using ECDT MMIO\n" : "Fenix86: host EC using ECDT I/O\n");
    return controller_count;
}

/* GPE numbers are firmware data, not a chipset default. The fixed GPE0
 * path handles only single integer _GPE objects with an unambiguous owner. */
void bare_laptop_ec_events(uint8_t *mask, unsigned width)
{
    uint8_t duplicates[ACPI_GPE_BYTES] = {0};
    for (unsigned i = 0; i < width; ++i)
        mask[i] = 0;
    for (unsigned i = 0; i < controller_count; ++i) {
        uacpi_u64 gpe;
        ec_event[i] = UINT32_MAX;
        if (uacpi_eval_integer(ec_nodes[i], "_GPE", NULL, &gpe) != UACPI_STATUS_OK || gpe >= width * 8)
            continue;
        ec_event[i] = (uint32_t)gpe;
        unsigned index = gpe / 8;
        uint8_t bit = 1u << (gpe % 8);
        duplicates[index] |= mask[index] & bit;
        mask[index] |= bit;
    }
    for (unsigned i = 0; i < width; ++i)
        mask[i] &= ~duplicates[i];
}

bool bare_laptop_ec_dispatch(unsigned gpe)
{
    for (unsigned i = 0; i < controller_count; ++i) {
        if (ec_event[i] != gpe)
            continue;
        for (unsigned n = 0; n < 16; ++n) {
            uint8_t code;
            if (shared_controller[i] && bare_laptop_acpi_lock_ec() != UACPI_STATUS_OK)
                return false;
            bool ok = bare_ec_query(&controllers[i], &code);
            if (shared_controller[i])
                bare_laptop_acpi_unlock_ec();
            if (!ok || !code)
                return ok;
            extern unsigned bare_last_query;
            bare_last_query = code;
            /* A query method may itself access the EC. Drop the lock first. */
            static const char hex[] = "0123456789ABCDEF";
            char method[] = {'_', 'Q', hex[code >> 4], hex[code & 15], 0};
            uacpi_status status = uacpi_eval(ec_nodes[i], method, NULL, NULL);
            if (status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND)
                return false;
        }
        break;
    }
    return false;
}
