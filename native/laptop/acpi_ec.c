/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "acpi_ec.h"

enum {
    EC_OUTPUT_FULL = 1u,
    EC_INPUT_FULL = 2u,
    EC_READ = 0x80,
    EC_WRITE = 0x81,
    EC_WAIT_US = 50000,
};

static bool wait_status(BareAcpiEc *ec, unsigned mask, unsigned expected)
{
    const uint64_t start = ec->time_us(ec->context);
    do {
        const uint8_t status = ec->read(ec->context, ec->status_command);
        if (status == UINT8_MAX)
            return false;
        if ((status & mask) == expected)
            return true;
    } while (ec->time_us(ec->context) - start < EC_WAIT_US);
    return false;
}

static bool transfer(BareAcpiEc *ec, uint8_t address, uint8_t *value, bool write)
{
    if (ec->interrupted || !wait_status(ec, EC_INPUT_FULL | EC_OUTPUT_FULL, 0))
        return false;
    ec->write(ec->context, ec->status_command, write ? EC_WRITE : EC_READ);
    if (!wait_status(ec, EC_INPUT_FULL, 0))
        goto failed;
    ec->write(ec->context, ec->data, address);
    if (write) {
        if (!wait_status(ec, EC_INPUT_FULL, 0))
            goto failed;
        ec->write(ec->context, ec->data, *value);
        if (!wait_status(ec, EC_INPUT_FULL, 0))
            goto failed;
    } else {
        if (!wait_status(ec, EC_INPUT_FULL | EC_OUTPUT_FULL, EC_OUTPUT_FULL))
            goto failed;
        *value = ec->read(ec->context, ec->data);
    }
    return true;

failed:
    /* No further request may consume a late result as if it were its own. */
    ec->interrupted = true;
    return false;
}

bool bare_ec_read(BareAcpiEc *ec, uint8_t address, uint8_t *value)
{
    return transfer(ec, address, value, false);
}

bool bare_ec_write(BareAcpiEc *ec, uint8_t address, uint8_t value)
{
    return transfer(ec, address, &value, true);
}

/* Called only for an asserted EC GPE, serialized with region accesses. */
bool bare_ec_query(BareAcpiEc *ec, uint8_t *code)
{
    enum { EC_SCI = 0x20, EC_QUERY = 0x84 };
    *code = 0;
    if (ec->interrupted || !wait_status(ec, EC_INPUT_FULL | EC_OUTPUT_FULL, 0))
        return false;
    uint8_t status = ec->read(ec->context, ec->status_command);
    if (status == UINT8_MAX)
        return false;
    if (!(status & EC_SCI))
        return true;
    ec->write(ec->context, ec->status_command, EC_QUERY);
    if (!wait_status(ec, EC_INPUT_FULL | EC_OUTPUT_FULL, EC_OUTPUT_FULL)) {
        ec->interrupted = true;
        return false;
    }
    *code = ec->read(ec->context, ec->data);
    return true;
}
