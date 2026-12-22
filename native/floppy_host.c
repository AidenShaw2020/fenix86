/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "floppy_host.h"
#include "boot.h"
#include "upgrade-hash.h"
#include "x86.h"
#include <string.h>

enum {
    DOR = 0x3f2, MSR = 0x3f4, FIFO = 0x3f5, DIR = 0x3f7, CCR = 0x3f7,
    CONTROLLER_ENABLED = 4, MOTOR_A = 0x10, DISK_CHANGED = 0x80,
    READY = 0x80, FROM_CONTROLLER = 0x40, EXECUTION = 0x20,
    SECTOR_BYTES = 512, MAX_TRACK_SECTORS = 36,
    DRIVE_WRITE_PROTECTED = 0x40, SECTOR_NOT_WRITABLE = 0x02,
};

typedef struct {
    uint8_t cylinders, heads, sectors, step;
} Geometry;

static Geometry diskette;
static uint8_t rate;
static unsigned track;
static uint64_t motor_until;
static bool media_lost, write_rearm_required;
static struct {
    uint8_t digest[32];
    bool mounted, prepared;
} s3_fdc;

static void delay_us(unsigned us)
{
    const uint64_t end = bare_time_us() + us;
    while (bare_time_us() < end)
        cpu_pause();
}

static uint8_t await_fifo(uint64_t deadline)
{
    do {
        const uint8_t status = in8(MSR);
        if (status == UINT8_MAX)
            break;
        if (status & READY)
            return status;
        cpu_pause();
    } while (bare_time_us() < deadline);
    return 0;
}

static bool command(const uint8_t *bytes, unsigned size)
{
    const uint64_t deadline = bare_time_us() + 100000;
    for (unsigned i = 0; i < size; ++i) {
        if ((await_fifo(deadline) & (READY | FROM_CONTROLLER | EXECUTION)) != READY)
            return false;
        out8(FIFO, bytes[i]);
    }
    return true;
}

static bool result(uint8_t *bytes, unsigned size, uint64_t deadline)
{
    for (unsigned i = 0; i < size; ++i) {
        if ((await_fifo(deadline) & (READY | FROM_CONTROLLER | EXECUTION)) != (READY | FROM_CONTROLLER))
            return false;
        bytes[i] = in8(FIFO);
    }
    return true;
}

static bool sense(uint8_t *status, uint8_t *cylinder, uint64_t deadline)
{
    const uint8_t request = 0x08;
    return command(&request, 1) && result(status, 1, deadline) &&
           (*status == 0x80 || result(cylinder, 1, deadline));
}

static bool await_seek(unsigned cylinder)
{
    const uint64_t deadline = bare_time_us() + 1000000;
    do {
        uint8_t state, position;
        if (!sense(&state, &position, deadline))
            return false;
        if (state != 0x80 && !(state & 3)) {
            if ((state & 0xf8) != 0x20 || position != cylinder)
                return false;
            track = cylinder;
            return true;
        }
        delay_us(1000);
    } while (bare_time_us() < deadline);
    return false;
}

static bool seek(unsigned cylinder)
{
    if (track == cylinder)
        return true;
    const uint8_t request[] = {0x0f, 0, (uint8_t)cylinder};
    track = UINT32_MAX;
    return command(request, sizeof(request)) && await_seek(cylinder);
}

static void motor_start(void)
{
    if (!motor_until) {
        out8(DOR, CONTROLLER_ENABLED | MOTOR_A);
        delay_us(500000);
    }
    motor_until = bare_time_us() + 2000000;
}

void bare_fdc_poll(void)
{
    if (motor_until && bare_time_us() >= motor_until) {
        out8(DOR, CONTROLLER_ENABLED);
        motor_until = 0;
    }
}

static bool reset(void)
{
    if (in8(MSR) == UINT8_MAX)
        return false;
    out8(DOR, MOTOR_A);
    delay_us(50);
    out8(DOR, CONTROLLER_ENABLED | MOTOR_A);
    delay_us(500000);
    motor_until = bare_time_us() + 2000000;
    const uint64_t deadline = bare_time_us() + 100000;
    for (unsigned drive = 0; drive < 4; ++drive) {
        uint8_t state, position;
        if (!sense(&state, &position, deadline))
            return false;
        if (state == 0x80)
            break;
    }
    static const uint8_t specify[] = {0x03, 0xcf, 0x03};
    static const uint8_t recalibrate[] = {0x07, 0};
    track = UINT32_MAX;
    return command(specify, sizeof(specify)) && command(recalibrate, sizeof(recalibrate)) &&
           await_seek(0) && seek(1) && seek(0);
}

static BareFdcWrite transfer_track(unsigned cylinder, unsigned step, unsigned head, unsigned first,
                                  unsigned sectors, uint8_t *output, const uint8_t *input)
{
    if (!seek(cylinder * step) || (input && !bare_fdc_ready()))
        return BARE_FDC_WRITE_ERROR;
    const uint8_t request[] = {input ? 0x45 : 0x46, (uint8_t)(head << 2), (uint8_t)cylinder, (uint8_t)head,
                               (uint8_t)first, 2, (uint8_t)(first + sectors - 1), 0x1b, 0xff};
    if (!command(request, sizeof(request)))
        return BARE_FDC_WRITE_ERROR;
    const uint64_t deadline = bare_time_us() + 1200000;
    const uint8_t expected = READY | EXECUTION | (input ? 0 : FROM_CONTROLLER);
    unsigned copied = 0;
    const unsigned size = sectors * SECTOR_BYTES;
    while (copied < size) {
        const uint8_t phase = await_fifo(deadline) & (READY | FROM_CONTROLLER | EXECUTION);
        if (phase != expected)
            break;
        if (input)
            out8(FIFO, input[copied]);
        else
            output[copied] = in8(FIFO);
        ++copied;
    }
    uint8_t status[7];
    if (!result(status, sizeof(status), deadline))
        return BARE_FDC_WRITE_ERROR;
    if (input && (status[1] & SECTOR_NOT_WRITABLE))
        return BARE_FDC_WRITE_PROTECTED;
    /* In non-DMA mode an exact transfer at EOT may report end of cylinder. */
    const unsigned termination = status[0] & 0xc0;
    if (copied != size || status[2] ||
        !((!status[1] && !termination) || (status[1] == 0x80 && termination == 0x40)))
        return BARE_FDC_WRITE_ERROR;
    return BARE_FDC_WRITE_OK;
}

static bool read_track(unsigned cylinder, unsigned step, unsigned head, unsigned first,
                       unsigned sectors, uint8_t *data)
{
    return transfer_track(cylinder, step, head, first, sectors, data, NULL) == BARE_FDC_WRITE_OK;
}

static unsigned little_word(const uint8_t *data)
{
    return data[0] | (unsigned)data[1] << 8;
}

static Geometry identify(const uint8_t *boot)
{
    const unsigned total = little_word(boot + 19);
    const unsigned sectors = little_word(boot + 24);
    const unsigned heads = little_word(boot + 26);
    if (little_word(boot + 11) != SECTOR_BYTES || !total || !sectors || sectors > 36 ||
        !heads || heads > 2 || total % (sectors * heads))
        return (Geometry){0};
    const unsigned cylinders = total / (sectors * heads);
    const bool standard = (cylinders == 40 && (sectors == 8 || sectors == 9)) ||
                          (cylinders == 80 && heads == 2 &&
                           (sectors == 8 || sectors == 9 || sectors == 15 ||
                            (sectors >= 18 && sectors <= 30) || sectors == 36)) ||
                          (cylinders == 82 && heads == 2 && sectors == 21);
    return standard ? (Geometry){cylinders, heads, sectors, 1} : (Geometry){0};
}

unsigned bare_fdc_open(void)
{
    diskette = (Geometry){0};
    media_lost = false;
    if (!reset())
        return 0;
    const uint8_t rates[] = {0, 2, 1, 3};
    uint8_t boot[SECTOR_BYTES], probe[SECTOR_BYTES];
    for (unsigned i = 0; i < sizeof(rates); ++i) {
        out8(CCR, rates[i]);
        if (!read_track(0, 1, 0, 1, 1, boot))
            continue;
        Geometry geometry = identify(boot);
        if (!geometry.cylinders && read_track(0, 1, 0, 2, 1, probe)) {
            /* DOS 1.x diskettes may carry their geometry only in FAT byte zero. */
            switch (probe[0]) {
            case 0xfe: geometry = (Geometry){40, 1, 8, 1}; break;
            case 0xfc: geometry = (Geometry){40, 1, 9, 1}; break;
            case 0xff: geometry = (Geometry){40, 2, 8, 1}; break;
            case 0xfd: geometry = (Geometry){40, 2, 9, 1}; break;
            }
        }
        if (!geometry.cylinders)
            continue;
        const unsigned last = geometry.cylinders - 1;
        if (!read_track(last, 1, geometry.heads - 1, geometry.sectors, 1, probe)) {
            if (geometry.cylinders != 40 || !read_track(last, 2, geometry.heads - 1, geometry.sectors, 1, probe))
                continue;
            geometry.step = 2;
        }
        diskette = geometry;
        write_rearm_required = false;
        rate = rates[i];
        motor_until = bare_time_us() + 2000000;
        return geometry.cylinders * geometry.heads * geometry.sectors;
    }
    out8(DOR, CONTROLLER_ENABLED);
    motor_until = 0;
    return 0;
}

bool bare_fdc_ready(void)
{
    if (!diskette.sectors || media_lost)
        return false;
    if (in8(DIR) & DISK_CHANGED)
        media_lost = true;
    return !media_lost;
}

bool bare_fdc_read(unsigned lba, unsigned count, uint8_t *output)
{
    if (!bare_fdc_ready())
        return false;
    const unsigned total = diskette.cylinders * diskette.heads * diskette.sectors;
    if (lba >= total || count > total - lba)
        return false;
    motor_start();
    out8(CCR, rate);
    while (count) {
        const unsigned track_index = lba / diskette.sectors;
        const unsigned offset = lba % diskette.sectors;
        const unsigned left = diskette.sectors - offset;
        const unsigned chunk = count < left ? count : left;
        if (!bare_fdc_ready() ||
            !read_track(track_index / diskette.heads, diskette.step, track_index % diskette.heads,
                        offset + 1, chunk, output) || !bare_fdc_ready()) {
            media_lost = true;
            return false;
        }
        lba += chunk;
        count -= chunk;
        output += chunk * SECTOR_BYTES;
    }
    motor_until = bare_time_us() + 2000000;
    return true;
}

BareFdcWrite bare_fdc_write(unsigned lba, const uint8_t input[SECTOR_BYTES])
{
    if (!bare_fdc_ready() || lba >= (unsigned)diskette.cylinders * diskette.heads * diskette.sectors)
        return BARE_FDC_WRITE_ERROR;
    if (write_rearm_required)
        return BARE_FDC_WRITE_PROTECTED;
    motor_start();
    out8(CCR, rate);
    if (!bare_fdc_ready())
        return BARE_FDC_WRITE_ERROR;

    const unsigned track_index = lba / diskette.sectors;
    const unsigned head = track_index % diskette.heads;
    const uint8_t request[] = {0x04, (uint8_t)(head << 2)};
    uint8_t status;
    if (!command(request, sizeof(request)) || !result(&status, 1, bare_time_us() + 100000)) {
        media_lost = true;
        return BARE_FDC_WRITE_ERROR;
    }
    if (status & DRIVE_WRITE_PROTECTED)
        return BARE_FDC_WRITE_PROTECTED;

    const BareFdcWrite written = transfer_track(track_index / diskette.heads, diskette.step, head,
                                                lba % diskette.sectors + 1, 1, NULL, input);
    if (written == BARE_FDC_WRITE_PROTECTED && bare_fdc_ready())
        return written;
    uint8_t verify[SECTOR_BYTES];
    if (written != BARE_FDC_WRITE_OK || !bare_fdc_read(lba, 1, verify) ||
        memcmp(input, verify, sizeof(verify))) {
        media_lost = true;
        return BARE_FDC_WRITE_ERROR;
    }
    return BARE_FDC_WRITE_OK;
}

void bare_fdc_close(void)
{
    if (motor_until)
        out8(DOR, CONTROLLER_ENABLED);
    motor_until = 0;
    diskette = (Geometry){0};
}

static bool fdc_media_digest(uint8_t digest[32])
{
    static uint8_t contents[MAX_TRACK_SECTORS * SECTOR_BYTES];
    if (!bare_fdc_ready() || diskette.sectors > MAX_TRACK_SECTORS)
        return false;
    const unsigned sectors = diskette.sectors;
    const unsigned total = diskette.cylinders * diskette.heads * sectors;
    UpgradeHash hash;
    upgrade_hash_init(&hash);
    for (unsigned lba = 0; lba < total; lba += sectors) {
        if (!bare_fdc_read(lba, sectors, contents))
            return false;
        upgrade_hash_add(&hash, contents, sectors * SECTOR_BYTES);
    }
    if (!bare_fdc_ready())
        return false;
    upgrade_hash_finish(&hash, digest);
    return true;
}

void bare_fdc_s3_suspend(void)
{
    s3_fdc.mounted = diskette.sectors != 0 && !media_lost;
    s3_fdc.prepared = s3_fdc.mounted && fdc_media_digest(s3_fdc.digest);
    if (!s3_fdc.mounted && !motor_until)
        return;
    /* A completed digest leaves the PIO controller idle. Reset a failed or
     * partially completed command, but stop the motor without stepping when
     * the mounted diskette has been verified. */
    out8(DOR, s3_fdc.prepared ? CONTROLLER_ENABLED : 0);
    motor_until = 0;
    track = UINT32_MAX;
    if (s3_fdc.mounted && !s3_fdc.prepared)
        media_lost = true;
}

void bare_fdc_s3_cancel(void)
{
    /* No platform reset occurred. The controller is still idle and PIO
     * configured, and the next request can restart the stopped motor. */
    if (s3_fdc.mounted && s3_fdc.prepared)
        bare_fdc_ready();
    s3_fdc.mounted = false;
}

void bare_fdc_s3_resume(void)
{
    if (!s3_fdc.mounted)
        return;
    s3_fdc.mounted = false;
    /* Platform resume may erase the change latch while recalibrating. The
     * digest can restore reads, but only a new mount may arm physical writes. */
    write_rearm_required = true;
    if (s3_fdc.prepared) {
        /* Drive A is selected with the motor off. A seek or recalibration
         * can clear DIR, so observe it before resetting the controller. */
        out8(DOR, CONTROLLER_ENABLED);
        if (bare_fdc_ready()) {
            uint8_t digest[32];
            if (reset() && fdc_media_digest(digest) && !memcmp(digest, s3_fdc.digest, sizeof(digest))) {
                bare_serial("Fenix86: S3 host FDC diskette restored\n");
                return;
            }
        } else {
            bare_serial("Fenix86: S3 host FDC change latch set\n");
        }
    }
    media_lost = true;
    out8(DOR, 0);
    motor_until = 0;
    track = UINT32_MAX;
    bare_serial("Fenix86: S3 host FDC diskette unavailable\n");
}
