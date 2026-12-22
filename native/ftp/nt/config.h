/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_TIME_H 1
#define HAVE_ERRNO_H 1
#define HAVE_FCNTL_H 1
#define HAVE_VSNPRINTF 1
#define HAVE_SNPRINTF 1
#define HAVE_STRDUP 1
#define HAVE_STRUCT_TIMESPEC 1
#define NO_NTFS_DEVICE_DEFAULT_IO_OPS 1
#define HAVE_LITTLE_ENDIAN 1
#define NTFS_LITTLE_ENDIAN 1
#define PATH_MAX 4096
#define NAME_MAX 255
#define CHAR_BIT 8
#define INT_MAX 2147483647
#define LONG_MAX INT_MAX
#define LLONG_MAX 9223372036854775807LL
#define EACCES 13
#define EPERM 1
#define ENOSPC 28
#define ENOTSUP 95
#define EOPNOTSUPP 95
#define ENOTDIR 20
#define EISDIR 21
#define EEXIST 17
#define ERANGE 34
#define EROFS 30
#define ENAMETOOLONG 36
#define EBUSY 16
#define ENOSYS 38
#define ENOTEMPTY 39
#define EILSEQ 84
#define ENODEV 19
#define EOVERFLOW 75
#define ENODATA 61
#define EFAULT 14
#define EFBIG 27
#define ESPIPE 29
#define EINVAL 22
#define ENXIO 6
#define EMLINK 31
#define EINTR 4
#define EIO 5
#define S_IFMT 0170000
#define S_IFREG 0100000
#define S_IFDIR 0040000
#define S_IFLNK 0120000
#define S_IFBLK 0060000
#define S_IFCHR 0020000
#define S_IFSOCK 0140000
#define S_IFIFO 0010000
typedef unsigned int mode_t, uid_t, gid_t;
typedef long long off_t;
typedef intptr_t ssize_t;
#define __timespec_defined 1
#define S_ISDIR(m) (((m)&S_IFMT)==S_IFDIR)
#define S_ISLNK(m) (((m)&S_IFMT)==S_IFLNK)
#define S_ISREG(m) (((m)&S_IFMT)==S_IFREG)
#define major(d) ((d)>>8)
#define minor(d) ((d)&255)
#define ffs __builtin_ffs
#define O_RDONLY 0
#define O_RDWR 2
#define LC_ALL 0
#define setlocale(c,s) "C"
typedef uint32_t dev_t;
typedef int pid_t;
#define S_IREAD 0400
#define S_IWRITE 0200
#define S_IEXEC 0100
#define S_IRUSR 0400
#define S_IWUSR 0200
#define S_IXUSR 0100
#define S_IRGRP 0040
#define S_IWGRP 0020
#define S_IXGRP 0010
#define S_IROTH 0004
#define S_IWOTH 0002
#define S_IXOTH 0001
#define S_ISUID 04000
#define S_ISGID 02000
#define S_ISVTX 01000
#define EMSGSIZE 90
#define srandom srand
#define random rand
struct stat { uid_t st_uid; gid_t st_gid; mode_t st_mode; };
int open(const char *p, int flags, ...);
int close(int fd);
ssize_t read(int fd, void *b, size_t n);
uid_t getuid(void);
gid_t getgid(void);
pid_t getpid(void);
#define S_ISBLK(m) (((m)&S_IFMT)==S_IFBLK)
#define S_ISCHR(m) (((m)&S_IFMT)==S_IFCHR)
#define makedev(a,b) (((a)<<8)|(b))
