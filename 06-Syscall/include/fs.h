#ifndef FS_H
#define FS_H

#include "types.h"

/*
 * 极简内存文件系统。
 * 这一章只实现最基本的文件操作：open / read / write / close / getdents。
 * 不涉及磁盘，也不涉及 VFS 层，所有文件都放在内核的静态数组里。
 */

#define FS_MAX_NODES   16          /* 最多多少个文件/目录 */
#define FS_NAME_MAX    32          /* 文件名最大长度 */
#define FS_FILE_MAX    4096        /* 单个文件最大字节数 */
#define FS_MAX_FDS     16          /* 每个进程最多打开多少个文件 */
#define FS_PATH_MAX    128

#define FS_DIR  1
#define FS_FILE 2

/* open flags，和 Linux 的数值保持一致，方便以后替换成真正的文件系统 */
#define O_RDONLY    0x000
#define O_WRONLY    0x001
#define O_RDWR      0x002
#define O_CREATE    0x040
#define O_DIRECTORY 0x10000

/* openat 的特殊 dirfd：表示相对于当前工作目录 */
#define AT_FDCWD    (-100)

/* getdents64 的目录项类型 */
#define DT_UNKNOWN 0
#define DT_DIR     4
#define DT_REG     8

/* Linux 风格错误码（返回值为负） */
#define ENOENT  2
#define EBADF   9
#define EACCES  13
#define EEXIST  17
#define ENOTDIR 20
#define EISDIR  21
#define EINVAL  22
#define ENOSPC  28
#define EMFILE  24

/* 和 Linux getdents64 一致的目录项布局 */
struct linux_dirent64 {
    uint64 d_ino;
    int64  d_off;
    uint16 d_reclen;
    uint8  d_type;
    char   d_name[];
};

/* 初始化文件系统（建立根目录和几个初始文件） */
void fs_init(void);

/* 系统调用实现，供 syscall.c 调用 */
int fs_openat(int dirfd, const char *path, int flags, int mode);
int fs_close(int fd);
int fs_read(int fd, void *buf, int count);
int fs_write(int fd, const void *buf, int count);
int fs_getdents64(int fd, void *buf, int count);

#endif /* FS_H */
