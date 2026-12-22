/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "transport.h"
#include "volumes.h"
#include "extras_disk.h"

#include "nt/ops.h"
#include "../ata.h"
#include "../volume.h"

/* This is a separate boot mode. No guest or USB browser runs concurrently.
 * Drive 1 maps one bounded partition at a time for the single FTP client. */
typedef struct {
    BareAta ata;
    bool (*pci)(unsigned, uint32_t, uint8_t *, bool);
    unsigned slot, bytes;
    uint64_t size;
} Device;
typedef struct {
    Device *dev;
    uint32_t start, sectors;
    unsigned bytes;
    char name[24];
    bool system, ntfs;
} Share;
static Device devices[FTP_PORTS*3];
static Share shares[FTP_PORTS*3*5], *current;
static unsigned count, disks;
static bool esp_write;
static FATFS fs;

static bool access_sector(Device *dev, uint32_t at, uint8_t *sector, bool write)
{
    if ((uint64_t)at * 512 >= dev->size) return false;
    if (dev->pci) return dev->pci(dev->slot, at, sector, write);
    return write ? bare_ata_write(&dev->ata, at, sector) : bare_ata_read(&dev->ata, at, sector);
}

void bare_ftp_access(bool write) { esp_write = write; }
unsigned bare_ftp_sector_size(unsigned drive)
{
    return drive == 1 && current ? current->bytes : 0;
}
bool bare_ftp_writable(unsigned drive)
{
    return bare_ftp_sector_size(drive) && (!current->system || esp_write);
}
bool bare_ftp_io(unsigned drive, uint32_t lba, unsigned n, uint8_t *data, bool write)
{
    if (!bare_ftp_sector_size(drive) || (write && !bare_ftp_writable(drive))) return false;
    Share *s = current;
    if (!n || lba >= s->sectors || n > s->sectors - lba) return false;
    unsigned factor = s->bytes / 512;
    for (unsigned i = 0; i < n*factor; ++i)
        if (!access_sector(s->dev, s->start + lba*factor + i, data + i*512, write)) return false;
    return true;
}

static void unmount(void)
{
    if (bare_nt_mounted()) bare_nt_close_volume();
    else if (current) f_mount(NULL, "1:", 0);
    current = NULL;
}

static bool mount_share(Share *s, bool write)
{
    if (s == current && (!write || !s->ntfs || bare_nt_writable())) return true;
    unmount();
    current = s;
    if (s->ntfs) {
        if (bare_nt_open_volume(s->sectors, write)) return !write || bare_nt_writable();
        current = NULL;
        return false;
    }
    if (f_mount(&fs, "1:", 1) == FR_OK && fs.volbase == 0) return true;
    unmount();
    return false;
}

static bool add_share(Device *dev, unsigned partition, uint32_t start, uint32_t sectors)
{
    if (!sectors || count >= sizeof(shares)/sizeof(*shares)) return false;
    Share *s = &shares[count];
    uint8_t boot[512];
    if (!access_sector(dev, start, boot, false)) return false;
    bool ntfs = partition && !memcmp(boot+3, "NTFS    ", 8);
    *s = (Share){dev, start, sectors, partition ? 512 : dev->bytes, "", !partition, ntfs};
    if (!mount_share(s, false)) return false;
    if (partition) snprintf(s->name, sizeof(s->name), "Guest%u", partition);
    else strcpy(s->name, "Fenix86");
    if (disks > 1) snprintf(s->name+strlen(s->name), 12, "-Disk%u", disks);
    ++count;
    unmount();
    return true;
}

static void discover(Device *dev)
{
    uint8_t m[512];
    Volume v;
    unsigned bytes = dev->bytes;
    if (!dev->size || (bytes != 512 && bytes != 4096) ||
        !access_sector(dev, 0, m, false) ||
        !volume_layout(m, bytes, (dev->size >> (bytes == 512 ? 9 : 12)) - 1,
                       volume_word(m+440), &v)) return;
    unsigned factor = bytes/512;
    uint32_t header = v.start * factor, esp = volume_word(m+454);
    if (!access_sector(dev, header, m, false) || memcmp(m, &v, sizeof(v))) return;
    ++disks;
    add_share(dev, 0, esp*factor, v.start-esp);
    uint32_t start = header + 2048, sectors = v.count * factor - 2048;
    if (!access_sector(dev, start, m, false) || m[510] != 85 || m[511] != 170) return;
    if ((m[0] == 0xeb || m[0] == 0xe9) && m[11] == 0 && m[12] == 2 && m[13] &&
        (m[16] || !memcmp(m+3, "NTFS    ", 8)) &&
        add_share(dev, 1, start, sectors)) return;
    for (unsigned i = 0; i < 4; ++i) {
        const uint8_t *p = m + 446 + i * 16;
        uint32_t at = volume_word(p+8), n = volume_word(p+12);
        if (!at || at >= sectors || !n || n > sectors-at) continue;
        if (p[4] != 1 && p[4] != 4 && p[4] != 6 && p[4] != 7 && p[4] != 11 && p[4] != 12 && p[4] != 14) continue;
        bool overlap = false;
        for (unsigned d = 0; d < count; ++d)
            if (shares[d].dev == dev && !shares[d].system &&
                start+at < shares[d].start + shares[d].sectors && shares[d].start < start+at+n)
                overlap = true;
        if (!overlap) add_share(dev, i+1, start+at, n);
    }
}

void bare_ftp_scan(bool high)
{
    bare_ahci_ftp_scan();
    bare_nvme_ftp_scan(high);
    unsigned cursor = 0;
    for (unsigned i = 0; i < FTP_PORTS; ++i) {
        Device *a = &devices[i], *n = a+FTP_PORTS, *p = n+FTP_PORTS;
        a->pci = bare_ahci_ftp_io;
        n->pci = bare_nvme_ftp_io;
        a->slot = n->slot = i;
        a->size = bare_ahci_ftp_size(i, &a->bytes);
        n->size = bare_nvme_ftp_size(i, &n->bytes);
        if (i == 0 ? bare_ata_open_primary_master(&p->ata) :
            i < 4 ? bare_ata_open(&p->ata, i-1) : bare_ata_next_native(&p->ata, &cursor)) {
            p->size = p->ata.sectors * 512;
            p->bytes = 512;
        }
    }
}

void extras_disk_open(void)
{
    count = disks = 0;
    for (unsigned i = 0; i < sizeof(devices)/sizeof(*devices); ++i) discover(&devices[i]);
}
void extras_disk_close(void)
{
    unmount();
    count = 0;
    esp_write = false;
}
bool bare_ftp_system(void)
{
    for (unsigned i = 0; i < count; ++i) if (shares[i].system) return true;
    return false;
}
bool bare_ftp_guest(void)
{
    for (unsigned i = 0; i < count; ++i) if (!shares[i].system) return true;
    return false;
}
const char *extras_disk_name(unsigned index) { return index < count ? shares[index].name : NULL; }

bool extras_disk_resolve(const char *cwd, const char *arg, char *out) {
    if (strlen(arg) + (*arg == '/' ? 0 : strlen(cwd) + 1) >= FTP_PATH) return false;
    char joined[FTP_PATH];
    if (*arg == '/') strcpy(joined, arg);
    else snprintf(joined, sizeof(joined), "%s/%s", cwd, arg);
    size_t n = 0;
    const char *s = joined;
    while (*s) {
        while (*s == '/') s++;
        const char *start = s;
        while (*s && *s != '/') {
            unsigned char c = *s++;
            if (c < 32 || c == 127 || strchr("\\:*?\"<>|", c)) return false;
        }
        size_t length = s - start;
        if (!length || (length == 1 && *start == '.')) continue;
        if (length == 2 && start[0] == '.' && start[1] == '.') {
            while (n && out[n - 1] != '/') n--;
            if (n) n--;
            continue;
        }
        if (start[length - 1] == ' ' || start[length - 1] == '.' || *start == ' ') return false;
        out[n++] = '/';
        memcpy(out + n, start, length);
        n += length;
    }
    if (!n) out[n++] = '/';
    out[n] = 0;
    return true;
}


bool extras_disk_path(const char *path, bool write, bool permission, char *out)
{
    if (path[0] != '/' || !path[1]) return false;
    const char *tail = strchr(path+1, '/');
    if (!tail) tail = path + strlen(path);
    unsigned n = (unsigned)(tail-path-1);
    for (unsigned i = 0; i < count; ++i) {
        Share *s = &shares[i];
        if (n != strlen(s->name) || strncasecmp(path+1, s->name, n)) continue;
        if (write && (!*tail || (s->system && (!esp_write || !permission)))) return false;
        if (s->ntfs && write && (tail[1] == '$' || !strcasecmp(tail+1, "hiberfil.sys"))) return false;
        if (!mount_share(s, write)) return false;
        return snprintf(out, FTP_PATH, "1:%s", *tail ? tail : "/") < FTP_PATH;
    }
    return false;
}
