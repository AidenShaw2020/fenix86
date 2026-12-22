/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NTFS-3G device operations for the currently selected guest partition.
 * No POSIX file descriptors and no access outside the sliced volume. */
#include "config.h"
#include "device.h"
#include "volume.h"
#include "dir.h"
#include "attrib.h"
#include "inode.h"
#include "unistr.h"
#include "logging.h"
#include "ops.h"
#include "../volumes.h"

_Static_assert(sizeof(MFT_RECORD) == 48 && offsetof(MFT_RECORD, bytes_allocated) == 28,
               "Incorrect NTFS file record layout");
_Static_assert(sizeof(ATTR_RECORD) == 72 && sizeof(MFT_RECORD_FLAGS) == 2,
               "NTFS-3G requires packed enum support");

static ntfs_volume *vol;
static s64 length, cursor;
static bool writable;

int ntfs_log_redirect(const char *fn, const char *src, int line, u32 level, void *data, const char *fmt, ...)
{
    if (level & (NTFS_LOG_LEVEL_ERROR | NTFS_LOG_LEVEL_PERROR)) {
        extern void bare_serial(const char *);
        char where[128];
        snprintf(where, sizeof(where), "Fenix86: NTFS %s line %d errno %d\n", fn, line, errno);
        bare_serial(where);
    }
    return 0;
}

static int dev_open(struct ntfs_device *d, int flags)
{
    if (flags != O_RDONLY && !writable) { errno = EROFS; return -1; }
    if (flags == O_RDONLY) NDevSetReadOnly(d);
    NDevSetOpen(d);
    cursor = 0;
    return 0;
}
static int dev_close(struct ntfs_device *d) { NDevClearOpen(d); return 0; }
static int dev_sync(struct ntfs_device *d) { NDevClearDirty(d); return 0; }
static int dev_stat(struct ntfs_device *d, struct stat *st) { errno = ENOSYS; return -1; }
static int dev_ctl(struct ntfs_device *d, unsigned long op, void *data) { errno = ENOSYS; return -1; }
static s64 dev_seek(struct ntfs_device *d, s64 off, int whence)
{
    s64 base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? cursor : whence == SEEK_END ? length : -1;
    if (base < 0 || off < -base || off > length-base) { errno = EINVAL; return -1; }
    cursor = base + off;
    return cursor;
}
static s64 transfer(struct ntfs_device *d, void *buf, s64 n, s64 off, bool write)
{
    if (write && (!writable || NDevReadOnly(d))) { errno = EROFS; return -1; }
    if (n < 0 || off < 0 || off > length || (write && n > length-off)) { errno = EIO; return -1; }
    if (n > length-off) n = length-off;
    uint8_t sector[512];
    for (s64 done = 0; done < n;) {
        unsigned skip = (off+done) & 511;
        unsigned take = n-done < 512-skip ? (unsigned)(n-done) : 512-skip;
        uint32_t lba = (off+done) >> 9;
        if ((!write || take != 512) && !bare_ftp_io(1, lba, 1, sector, false)) goto error;
        if (write) {
            memcpy(sector+skip, (uint8_t *)buf+done, take);
            if (!bare_ftp_io(1, lba, 1, sector, true)) goto error;
        } else memcpy((uint8_t *)buf+done, sector+skip, take);
        done += take;
    }
    return n;
error:
    errno = EIO;
    return -1;
}
static s64 dev_pread(struct ntfs_device *d, void *buf, s64 n, s64 off)
{ return transfer(d, buf, n, off, false); }
static s64 dev_pwrite(struct ntfs_device *d, const void *buf, s64 n, s64 off)
{ return transfer(d, (void *)buf, n, off, true); }
static s64 dev_read(struct ntfs_device *d, void *buf, s64 n)
{
    s64 got = dev_pread(d, buf, n, cursor);
    if (got > 0) cursor += got;
    return got;
}
static s64 dev_write(struct ntfs_device *d, const void *buf, s64 n)
{
    s64 put = dev_pwrite(d, buf, n, cursor);
    if (put > 0) cursor += put;
    return put;
}

static ntfs_volume *mount_nt(bool write)
{
    static struct ntfs_device_operations ops = {dev_open, dev_close, dev_seek, dev_read, dev_write,
                                                dev_pread, dev_pwrite, dev_sync, dev_stat, dev_ctl};
    struct ntfs_device *d = ntfs_device_alloc("Guest", 0, &ops, NULL);
    if (!d) return NULL;
    writable = write;
    ntfs_volume *v = ntfs_device_mount(d, write ? NTFS_MNT_NONE : NTFS_MNT_RDONLY);
    if (!v) ntfs_device_free(d);
    return v;
}

bool bare_nt_open_volume(uint32_t sectors, bool allow_write)
{
    length = (s64)sectors * 512;
    vol = mount_nt(false);
    if (!vol) return false;
    /* Never request recovery, clear a dirty flag or discard a hibernation file.
     * The writable mount also checks the transaction log and hibernation. */
    if (allow_write && !(vol->flags & VOLUME_IS_DIRTY)) {
        bare_nt_close_volume();
        vol = mount_nt(true);
        if (!vol) vol = mount_nt(false);
    }
    return vol != NULL;
}
bool bare_nt_mounted(void) { return vol != NULL; }
bool bare_nt_writable(void) { return vol && writable && !NVolReadOnly(vol); }
void bare_nt_close_volume(void)
{
    if (vol) ntfs_umount(vol, FALSE);
    vol = NULL;
    writable = false;
}

/* Only one FTP transfer can be active. Directory and file state cannot
 * outlive the selected volume. A rename is link + unlink within one folder. */
static ntfs_inode *file_node, *directory;
static ntfs_attr *stream;
static s64 offset;
static bool writing;
static bool isdir(ntfs_inode *n) { return n->mrec->flags & MFT_RECORD_IS_DIRECTORY; }
static ntfs_inode *lookup(const char *path)
{
    ntfs_inode *n = ntfs_pathname_to_inode(vol, NULL, path+2);
    if (!n) return NULL;
    if ((n->mft_no < FILE_first_user && n->mft_no != FILE_root) ||
        (n->flags & (FILE_ATTR_ENCRYPTED | FILE_ATTR_REPARSE_POINT))) {
        ntfs_inode_close(n);
        errno = EACCES;
        return NULL;
    }
    return n;
}
static ntfs_inode *parent(const char *path, ntfschar **name, int *len)
{
    char folder[300];
    const char *tail = strrchr(path, '/');
    if (!bare_nt_writable() || !tail || !tail[1] || tail-path >= (ptrdiff_t)sizeof(folder) ||
        tail[1] == '$' || !strcasecmp(tail+1, "hiberfil.sys")) return NULL;
    memcpy(folder, path, tail-path);
    folder[tail-path] = 0;
    *len = ntfs_mbstoucs(tail+1, name);
    if (*len < 1 || *len > 255) return NULL;
    return lookup(folder);
}
static ntfs_inode *create(const char *path, mode_t type)
{
    ntfschar *name = NULL;
    int len;
    ntfs_inode *p = parent(path, &name, &len), *n = NULL;
    if (p) {
        n = ntfs_create(p, p->security_id, name, len, type);
        ntfs_inode_close(p);
    }
    free(name);
    return n;
}
FRESULT bare_nt_mkdir(const char *path)
{
    ntfs_inode *n = create(path, S_IFDIR);
    if (!n) return FR_DENIED;
    return ntfs_inode_close(n) ? FR_DISK_ERR : FR_OK;
}
FRESULT bare_nt_stat(const char *path, FILINFO *info)
{
    ntfs_inode *n = lookup(path);
    if (!n) return errno == ENOENT ? FR_NO_FILE : FR_DENIED;
    if (info) {
        memset(info, 0, sizeof(*info));
        if (isdir(n)) info->fattrib = AM_DIR;
        else info->fsize = n->data_size;
    }
    return ntfs_inode_close(n) ? FR_DISK_ERR : FR_OK;
}
FRESULT bare_nt_open(FIL *f, const char *path, BYTE mode)
{
    if (file_node) return FR_DENIED;
    writing = mode & FA_WRITE;
    if (writing && (!(mode & FA_CREATE_NEW) || !bare_nt_writable())) return FR_DENIED;
    file_node = writing ? create(path, S_IFREG) : lookup(path);
    if (!file_node) return errno == EEXIST ? FR_EXIST : FR_NO_FILE;
    if (!isdir(file_node)) stream = ntfs_attr_open(file_node, AT_DATA, AT_UNNAMED, 0);
    if (!stream) { ntfs_inode_close(file_node); file_node = NULL; return FR_DENIED; }
    offset = 0;
    return FR_OK;
}
FRESULT bare_nt_read(FIL *f, void *b, UINT n, UINT *done)
{
    if (!stream || writing) return FR_DENIED;
    s64 got = ntfs_attr_pread(stream, offset, n, b);
    if (got < 0 || got > n) return FR_DISK_ERR;
    offset += got;
    *done = (UINT)got;
    return FR_OK;
}
FRESULT bare_nt_write(FIL *f, const void *b, UINT n, UINT *done)
{
    if (!stream || !writing || !bare_nt_writable()) return FR_DENIED;
    s64 put = ntfs_attr_pwrite(stream, offset, n, b);
    if (put != n) return FR_DISK_ERR;
    offset += put;
    *done = n;
    return FR_OK;
}
FRESULT bare_nt_sync(FIL *f)
{
    return !file_node || ntfs_inode_sync(file_node) ? FR_DISK_ERR : FR_OK;
}
FRESULT bare_nt_close(FIL *f)
{
    if (!file_node) return FR_INVALID_OBJECT;
    int err = writing ? ntfs_attr_pclose(stream) : 0;
    ntfs_attr_close(stream);
    int rc = ntfs_inode_close(file_node);
    stream = NULL;
    file_node = NULL;
    return rc || err ? FR_DISK_ERR : FR_OK;
}
FRESULT bare_nt_unlink(const char *path)
{
    ntfschar *name = NULL;
    int len;
    ntfs_inode *p = parent(path, &name, &len), *n = p ? lookup(path) : NULL;
    FRESULT result = FR_DENIED;
    if (n) {
        if (!ntfs_delete(vol, path+2, n, p, name, len)) result = FR_OK;
    } else if (p) ntfs_inode_close(p);
    free(name);
    return result;
}
FRESULT bare_nt_rename(const char *path, const char *to)
{
    if (!bare_nt_writable()) return FR_DENIED;
    FRESULT exists = bare_nt_stat(to, NULL);
    if (exists != FR_NO_FILE) return exists == FR_OK ? FR_EXIST : FR_DENIED;
    ntfschar *name = NULL;
    int len;
    ntfs_inode *p = parent(to, &name, &len), *n = p ? lookup(path) : NULL;
    int rc = n && !isdir(n) ? ntfs_link(n, p, name, len) : -1;
    if (n && ntfs_inode_close(n)) rc = -1;
    if (p && ntfs_inode_close(p)) rc = -1;
    free(name);
    if (rc) return FR_DISK_ERR;
    return bare_nt_unlink(path);
}

static FILINFO batch[32];
static unsigned used, next_item, seen;
static bool more;
static int collect(void *ctx, const ntfschar *name, int chars, int type,
                   s64 pos, MFT_REF mref, unsigned kind)
{
    unsigned *skip = ctx;
    if (type == FILE_NAME_DOS || MREF(mref) < FILE_first_user ||
        (chars && name[0] == '.' && (chars == 1 || (chars == 2 && name[1] == '.')))) return 0;
    if (*skip) { --*skip; return 0; }
    if (used == 32) { more = true; return 1; }
    ++seen;
    FILINFO *info = &batch[used];
    memset(info, 0, sizeof(*info));
    char *dst = info->fname;
    if (ntfs_ucstombs(name, chars, &dst, sizeof(info->fname)) <= 0 ||
        strchr(dst, '\n') || strchr(dst, '\r')) return 0;
    if (kind == NTFS_DT_DIR) info->fattrib = AM_DIR;
    else {
        ntfs_inode *n = ntfs_inode_open(vol, mref);
        if (!n) return 0;
        info->fsize = n->data_size;
        ntfs_inode_close(n);
    }
    ++used;
    return 0;
}
FRESULT bare_nt_opendir(DIR *d, const char *path)
{
    if (directory) return FR_DENIED;
    directory = lookup(path);
    if (!directory) return FR_NO_PATH;
    if (!isdir(directory)) { bare_nt_closedir(d); return FR_NO_PATH; }
    next_item = used = seen = 0;
    more = true;
    return FR_OK;
}
FRESULT bare_nt_readdir(DIR *d, FILINFO *info)
{
    if (!directory) return FR_INVALID_OBJECT;
    if (next_item == used && more) {
        next_item = used = 0;
        unsigned skip = seen;
        s64 pos = 0;
        more = false;
        if (ntfs_readdir(directory, &pos, &skip, collect) && !more) return FR_DISK_ERR;
    }
    if (next_item < used) *info = batch[next_item++];
    else info->fname[0] = 0;
    return FR_OK;
}
FRESULT bare_nt_closedir(DIR *d)
{
    int rc = directory ? ntfs_inode_close(directory) : -1;
    directory = NULL;
    return rc ? FR_DISK_ERR : FR_OK;
}

/* NTFS-3G's optional Unix user mappings are unavailable on this host. */
void ntfs_log_early_error(const char *fmt, ...) {}
int open(const char *p, int flags, ...) { errno = ENOSYS; return -1; }
ssize_t read(int fd, void *b, size_t n) { errno = ENOSYS; return -1; }
int close(int fd) { errno = ENOSYS; return -1; }
uid_t getuid(void) { return 65534; }
gid_t getgid(void) { return 65534; }
pid_t getpid(void) { return 1; }
