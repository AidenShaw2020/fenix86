/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BARE_FTP_NT_OPS_H
#define BARE_FTP_NT_OPS_H
#include "../../../efi/fatfs/rename.h"
#include "../../../efi/fatfs/ff.h"
#include <stdbool.h>
bool bare_nt_open_volume(uint32_t sectors, bool allow_write);
bool bare_nt_mounted(void);
bool bare_nt_writable(void);
void bare_nt_close_volume(void);
FRESULT bare_nt_open(FIL *f, const char *path, BYTE mode);
FRESULT bare_nt_close(FIL *f);
FRESULT bare_nt_read(FIL *f, void *b, UINT n, UINT *done);
FRESULT bare_nt_write(FIL *f, const void *b, UINT n, UINT *done);
FRESULT bare_nt_sync(FIL *f);
FRESULT bare_nt_stat(const char *path, FILINFO *info);
FRESULT bare_nt_opendir(DIR *d, const char *path);
FRESULT bare_nt_readdir(DIR *d, FILINFO *info);
FRESULT bare_nt_closedir(DIR *d);
FRESULT bare_nt_unlink(const char *path);
FRESULT bare_nt_rename(const char *path, const char *to);
FRESULT bare_nt_mkdir(const char *path);
#ifdef BARE_FTP_DISPATCH
#undef f_open
#define f_open(f, path, mode) (bare_nt_mounted() ? bare_nt_open(f, path, mode) : fat_open(f, path, mode))
#undef f_close
#define f_close(f) (bare_nt_mounted() ? bare_nt_close(f) : fat_close(f))
#undef f_read
#define f_read(f, b, n, done) (bare_nt_mounted() ? bare_nt_read(f, b, n, done) : fat_read(f, b, n, done))
#undef f_write
#define f_write(f, b, n, done) (bare_nt_mounted() ? bare_nt_write(f, b, n, done) : fat_write(f, b, n, done))
#undef f_sync
#define f_sync(f) (bare_nt_mounted() ? bare_nt_sync(f) : fat_sync(f))
#undef f_stat
#define f_stat(path, info) (bare_nt_mounted() ? bare_nt_stat(path, info) : fat_stat(path, info))
#undef f_opendir
#define f_opendir(d, path) (bare_nt_mounted() ? bare_nt_opendir(d, path) : fat_opendir(d, path))
#undef f_readdir
#define f_readdir(d, info) (bare_nt_mounted() ? bare_nt_readdir(d, info) : fat_readdir(d, info))
#undef f_closedir
#define f_closedir(d) (bare_nt_mounted() ? bare_nt_closedir(d) : fat_closedir(d))
#undef f_unlink
#define f_unlink(path) (bare_nt_mounted() ? bare_nt_unlink(path) : fat_unlink(path))
#undef f_rename
#define f_rename(path, to) (bare_nt_mounted() ? bare_nt_rename(path, to) : fat_rename(path, to))
#undef f_mkdir
#define f_mkdir(path) (bare_nt_mounted() ? bare_nt_mkdir(path) : fat_mkdir(path))
#endif
#endif
