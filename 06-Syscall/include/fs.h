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
#define O_ACCMODE   0x003
#define O_CREATE    0x040
#define O_EXCL      0x080
#define O_TRUNC     0x200
#define O_APPEND    0x400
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

/* 打开文件描述符：普通文件节点或管道的一端 */
#define FD_KIND_NODE   0
#define FD_KIND_PIPE_R 1
#define FD_KIND_PIPE_W 2

typedef struct {
    int used;
    int node;
    int offset;
    int flags;
    int kind;
    int pipe;
} fs_fd;

/* 和 Linux getdents64 一致的目录项布局 */
struct linux_dirent64 {
    uint64 d_ino;
    int64  d_off;
    uint16 d_reclen;
    uint8  d_type;
    char   d_name[];
};

/* 额外的 errno */
#define EPERM   1
#define ERANGE  34
#define ENOTTY  25
#define EAGAIN  11
#define ECHILD_ 10
#define ENAMETOOLONG 36
#define EPIPE   32
#define ENOEXEC 8
#define ENOSYS  38

/* lseek whence */
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

/* unlinkat flags */
#define AT_REMOVEDIR 0x200

/* riscv64 / asm-generic 的 struct stat 布局（libc 直接用这个 ABI） */
struct kstat {
    uint64 st_dev;
    uint64 st_ino;
    uint32 st_mode;
    uint32 st_nlink;
    uint32 st_uid;
    uint32 st_gid;
    uint64 st_rdev;
    uint64 __pad1;
    int64  st_size;
    int32  st_blksize;
    int32  __pad2;
    int64  st_blocks;
    int64  st_atime;
    uint64 st_atime_nsec;
    int64  st_mtime;
    uint64 st_mtime_nsec;
    int64  st_ctime;
    uint64 st_ctime_nsec;
    uint32 __unused4;
    uint32 __unused5;
};

/* 初始化文件系统（建立根目录和几个初始文件） */
void fs_init(void);

/* 系统调用实现，供 syscall.c 调用 */
int fs_openat(int dirfd, const char *path, int flags, int mode);
int fs_close(int fd);
int fs_read(int fd, void *buf, int count);
int fs_write(int fd, const void *buf, int count);
int fs_getdents64(int fd, void *buf, int count);

int fs_chdir(const char *path);
int fs_getcwd(char *buf, int size);
int fs_mkdirat(int dirfd, const char *path, int mode);
int fs_unlinkat(int dirfd, const char *path, int flags);
int fs_lseek(int fd, int64 offset, int whence);
int fs_dup(int fd);
int fs_dup3(int oldfd, int newfd, int flags);
int fs_fstat(int fd, struct kstat *st);
int fs_pipe2(int *fds, int flags);

/* 进程生命周期钩子：fork 时复制 fd 表，退出时关闭本进程所有 fd */
struct pcb_s;
void fs_copy_fds(struct pcb_s *dst, struct pcb_s *src);
void fs_close_all(struct pcb_s *p);

#endif /* FS_H */
