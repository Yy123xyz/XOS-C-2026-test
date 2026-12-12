#ifndef FS_H
#define FS_H

#include "types.h"

/*
 * 极简内存文件系统。
 * 这一章只实现最基本的文件操作：open / read / write / close / getdents。
 * 不涉及磁盘，也不涉及 VFS 层，所有文件都放在内核的静态数组里。
 */

#define FS_MAX_NODES   2048        /* 最多多少个文件/目录（槽位可复用） */
#define FS_NAME_MAX    32          /* 文件名最大长度 */
#define FS_FILE_MAX    (8 * 1024 * 1024)  /* 单文件上限；iozone 要写 4MB */
/*
 * 每个进程最多打开多少个文件（rlimit 可下调）。
 * basic/test_dup2 会 dup2(1, 100)，64 直接 EBADF；Linux 默认 1024，
 * 这里取 256，兼顾 fd 编号空间与每 PCB 的 fd 表内存。
 */
#define FS_MAX_FDS     256
#define FS_PATH_MAX    128

#define FS_DIR  1
#define FS_FILE 2
#define FS_SYMLINK 3

/* open flags，和 Linux 的数值保持一致，方便以后替换成真正的文件系统 */
#define O_RDONLY    0x000
#define O_WRONLY    0x001
#define O_RDWR      0x002
#define O_ACCMODE   0x003
#define O_CREATE    0x040
#define O_EXCL      0x080
#define O_TRUNC     0x200
#define O_APPEND    0x400
#define O_NONBLOCK  0x800
#define O_DIRECTORY 0x10000

/* openat 的特殊 dirfd：表示相对于当前工作目录 */
#define AT_FDCWD    (-100)

/* getdents64 的目录项类型 */
#define DT_UNKNOWN 0
#define DT_DIR     4
#define DT_REG     8
#define DT_LNK     10

/* Linux 风格错误码（返回值为负） */
#define ENOENT  2
#define EIO     5
#define EBADF   9
#define EACCES  13
#define EBUSY   16
#define EEXIST  17
#define EXDEV   18
#define ENOTDIR 20
#define EISDIR  21
#define EINVAL  22
#define EMFILE  24
#define ENOSPC  28
#define EROFS   30

/* 打开文件描述符：内存节点、管道的一端，或 EXT4 磁盘上的只读文件 */
#define FD_KIND_NODE    0
#define FD_KIND_PIPE_R  1
#define FD_KIND_PIPE_W  2
#define FD_KIND_EXT4    3
#define FD_KIND_CONSOLE 4   /* dup(1)/dup(2) 出来的串口 fd */
#define FD_KIND_CLOSED  5   /* 0/1/2 被显式 close 后，允许重新分配 */
#define FD_KIND_SOCKET  6   /* 最小 socket 占位（LTP 的大量用例只检查错误路径） */
#define FD_KIND_ANON    7   /* eventfd/epoll/timerfd/... 匿名 fd */

/* FD_KIND_ANON 的子类型 */
#define ANON_EPOLL      1
#define ANON_EVENTFD    2
#define ANON_SIGNALFD   3
#define ANON_TIMERFD    4
#define ANON_PIDFD      5
#define ANON_INOTIFY    6
#define ANON_FSCTX      7
#define ANON_OPEN_TREE  8   /* open_tree()：没有 struct file，accept() 要返回 EBADF */

typedef struct {
    int used;
    int node;
    int64 offset;          /* 文件偏移；lseek_large 需要 64 位 */
    int flags;
    int kind;
    int pipe;
    uint32 ext4_ino;       /* FD_KIND_EXT4：inode 号 */
    uint32 ext4_is_dir;    /* FD_KIND_EXT4：是否是目录 */
    uint64 ext4_size;      /* FD_KIND_EXT4：文件大小 */
    char ext4_path[FS_PATH_MAX];  /* FD_KIND_EXT4：相对磁盘根的路径 */
    /* FD_KIND_SOCKET：最小 socket 状态（没有真正的网络栈） */
    int sock_family;
    int sock_type;
    int sock_listening;
    int sock_bound;
    int anon_type;          /* FD_KIND_ANON：子类型 */
    uint64 anon_counter;    /* eventfd 计数器 */
    int ro;                 /* 打开时所在文件系统是只读挂载（fchmod/fchown/utimens） */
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
#define ELOOP   40
#define EPIPE   32
#define ESPIPE  29
#define ENODEV  19
#define ENOEXEC 8
#define ENOSYS  38
/* socket 相关 errno */
#define ENOTSOCK        88
#define EDESTADDRREQ    89
#define EMSGSIZE        90
#define EPROTOTYPE      91
#define ENOPROTOOPT     92
#define EPROTONOSUPPORT 93
#define ESOCKTNOSUPPORT 94
#define EOPNOTSUPP      95
#define EAFNOSUPPORT    97
#define EADDRINUSE      98
#define EADDRNOTAVAIL   99
#define ENETDOWN        100
#define ENETUNREACH     101
#define ENOBUFS         105
#define EISCONN         106
#define ENOTCONN        107
#define ETIMEDOUT       110
#define ECONNREFUSED    111
#define EALREADY        114
#define EINPROGRESS     115
#define EFAULT          14
#define ESRCH           3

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
/* 匿名 fd：eventfd/epoll/timerfd/signalfd/inotify/pidfd/fsctx */
int fs_anon_create(int type);
/* memfd_create：一个不挂在目录里的内存文件节点 */
int fs_memfd_create(void);
/* 符号链接：target 是内核串；readlinkat 不跟随最后一个链接 */
int fs_symlinkat(int dirfd, const char *target, const char *linkpath);
int fs_readlinkat(int dirfd, const char *path, char *buf, int bufsiz);
/* execve：内存 FS 覆盖层里的普通文件大小（非标准 bin 目录） */
int fs_mem_script_size(const char *path, int *size);
/* fcntl(F_GETFL/F_SETFL)：只暴露 access mode + append/nonblock */
int fs_getfl(int fd);
int fs_setfl(int fd, int flags);
int fs_read(int fd, void *buf, int count);
int fs_write(int fd, const void *buf, int count);
int fs_getdents64(int fd, void *buf, int count);

/*
 * 文件-backed mmap 的支撑接口：
 *   - fs_fd_ext4_info：查询 fd 对应的 EXT4 inode/大小（非 EXT4 fd 返回 -1）
 *   - fs_read_at：按绝对偏移读取，不改变 fd 的读写位置
 */
int fs_fd_ext4_info(int fd, uint32 *ino, uint64 *size);
int fs_fd_file_size(int fd, uint64 *size);   /* 任意普通文件（内存/EXT4） */
int fs_mem_exists(const char *path);         /* 内存 FS 中是否存在（exec 的 applet 回退） */
int fs_fd_readable(int fd);                  /* ppoll/read 用：是否可读 */
int fs_read_at(int fd, uint64 off, void *buf, uint32 len);
/* 按绝对偏移写入，不改变 fd 的读写位置（pwrite64；iozone 需要） */
int fs_write_at(int fd, uint64 off, const void *buf, uint32 len);

/* faccessat：按 mode 和进程凭据检查权限；成功 0，失败负 errno */
int fs_faccessat(int dirfd, const char *path, int mode, int flags);
/* chmod/chown（内存 FS；EXT4 只读盘忽略成功，方便 LTP 清理路径） */
int fs_fchmod(int fd, int mode);
int fs_fchmodat(int dirfd, const char *path, int mode);
int fs_fchown(int fd, int uid, int gid);
int fs_fchownat(int dirfd, const char *path, int uid, int gid, int flags);

int fs_chdir(const char *path);
int fs_getcwd(char *buf, int size);
/* runner 同步脚本 cd：把 EXT4 逻辑 cwd 设为 rel（相对磁盘根） */
void fs_set_ext4_cwd(const char *rel);
/*
 * 测试变体根目录（"" 表示磁盘根，"glibc"/"musl" 表示官方盘里的子目录）。
 * 设了之后，EXT4 命名空间中的绝对路径 /lib/... 会映射到 <root>/lib/...，
 * 官方镜像的 PT_INTERP=/lib/ld-linux... 才能找到。
 */
void fs_set_test_root(const char *rel);
/* 把 path 解析成 EXT4 根下的路径（考虑 ext4_cwd），结果写入 out */
void fs_resolve_ext4_path(const char *path, char *out, int max);
/*
 * 按用户可见路径查找 EXT4 文件；测试根下找不到时回退到另一个
 * 变体根（glibc/ 与 musl/）和磁盘根。成功返回 0，命中的磁盘路径
 * 写入 out。
 */
int fs_ext4_lookup_variant(const char *path, char *out, int max,
                           uint32 *ino, uint8 *type, uint64 *size);
int fs_mkdirat(int dirfd, const char *path, int mode);
int fs_unlinkat(int dirfd, const char *path, int flags);
int fs_renameat(int olddirfd, const char *oldpath, int newdirfd,
                const char *newpath);
/* linkat：错误语义（EPERM/EXDEV/EROFS/ELOOP），暂无硬链接存储 */
int fs_linkat(int olddirfd, const char *oldpath, int newdirfd,
              const char *newpath, int flags);
/*
 * 挂载表：我们不做真正的文件系统切换，只记录挂载点路径和只读标志。
 * LTP 的 needs_rofs 场景（mkfs 后 mount + remount,ro）据此返回 EROFS/EBUSY。
 */
void fs_mount_change(const char *dir, int flags);
void fs_umount(const char *dir);
int fs_fchdir(int fd);
int fs_ftruncate(int fd, int64 length);
/* 返回值必须是 int64：lseek_large 会 seek 到 >2G */
int64 fs_lseek(int fd, int64 offset, int whence);
/*
 * 设置时间戳。set_a/set_m 为 0 表示不变（UTIME_OMIT 由调用者处理）。
 * 返回 0 或负 errno。
 */
int fs_utimens(int fd, int64 asec, int64 ansec,
               int64 msec, int64 mnsec, int set_a, int set_m);
/* 路径不存在时区分 ENOENT / ENOTDIR（utimensat 测例要求） */
int fs_path_error(int dirfd, const char *path);
int fs_dup(int fd);
int fs_dup3(int oldfd, int newfd, int flags);
int fs_fstat(int fd, struct kstat *st);
int fs_pipe2(int *fds, int flags);

/*
 * 最小 socket 层：没有网络栈，只提供真实的 fd 和错误路径语义。
 * LTP 的 accept01/02/03、bind、getsockname 等用例的大部分断言
 * 检查的是“错误的参数/非 socket fd 返回什么错误”，这些能直接过。
 */
int fs_socket(int domain, int type, int proto);
int fs_socket_bind(int fd, const void *addr, int len);
int fs_socket_listen(int fd, int backlog);
int fs_socket_accept(int fd, void *addr, int *addrlen);
int fs_socket_connect(int fd, const void *addr, int len);
int fs_socket_getsockname(int fd, void *addr, int *addrlen);
int fs_socket_getpeername(int fd, void *addr, int *addrlen);
int fs_socket_setsockopt(int fd, int level, int opt,
                         const void *val, int len);
int fs_socket_getsockopt(int fd, int level, int opt, void *val, int *len);
int fs_socket_shutdown(int fd, int how);
int fs_socket_sendto(int fd);
int fs_socket_recvfrom(int fd);

/* LTP 的 tst_kconfig：/boot/config-<uname -r> 存在才继续跑 */
int fs_acct(const char *path);

/* 进程生命周期钩子：fork 时复制 fd 表，退出时关闭本进程所有 fd */
struct pcb_s;
int fs_copy_fds(struct pcb_s *dst, struct pcb_s *src);
void fs_close_all(struct pcb_s *p);
/* 线程（CLONE_FILES）共享同一份 fd 表，引用计数管理 */
int fs_fd_table_init(struct pcb_s *p);
void fs_fd_table_share(struct pcb_s *dst, struct pcb_s *src);
void fs_fd_table_release(struct pcb_s *p);

#endif /* FS_H */
