#ifndef SYSCALL_ID_H
#define SYSCALL_ID_H

/* 本章自己约定的系统调用 */
#define SYSCALL_PutChar     1
#define SYSCALL_Shutdown    2
#define SYSCALL_sched_yield 124

/* 基础 I/O / 文件系统系统调用，编号与 RISC-V Linux 保持一致 */
#define SYSCALL_getcwd      17
#define SYSCALL_dup         23
#define SYSCALL_dup3        24
#define SYSCALL_fcntl       25
#define SYSCALL_ioctl       29
#define SYSCALL_mkdirat     34
#define SYSCALL_unlinkat    35
#define SYSCALL_symlinkat   36
#define SYSCALL_linkat      37
#define SYSCALL_renameat    38
#define SYSCALL_umount2     39
#define SYSCALL_mount       40
#define SYSCALL_statfs      43
#define SYSCALL_fstatfs     44
#define SYSCALL_truncate    45
#define SYSCALL_ftruncate   46
#define SYSCALL_fallocate   47
#define SYSCALL_faccessat   48
#define SYSCALL_chdir       49
#define SYSCALL_fchdir      50
#define SYSCALL_chroot      51
#define SYSCALL_fchmod      52
#define SYSCALL_fchmodat    53
#define SYSCALL_fchownat    54
#define SYSCALL_fchown      55
#define SYSCALL_openat      56
#define SYSCALL_open        56   /* 等价于 openat，方便旧代码继续使用 */
#define SYSCALL_close       57
#define SYSCALL_pipe2       59
#define SYSCALL_getdents64  61
#define SYSCALL_lseek       62
#define SYSCALL_read        63
#define SYSCALL_write       64
#define SYSCALL_readv       65
#define SYSCALL_writev      66
#define SYSCALL_pread64     67
#define SYSCALL_pwrite64    68
#define SYSCALL_sendfile    71
#define SYSCALL_ppoll       73
#define SYSCALL_readlinkat  78
#define SYSCALL_newfstatat  79
#define SYSCALL_fstat       80

/* busybox / libc 运行时常见调用 */
#define SYSCALL_sync        81
#define SYSCALL_fsync       82
#define SYSCALL_fdatasync   83
#define SYSCALL_utimensat   88
#define SYSCALL_personality 92
#define SYSCALL_getitimer   102
#define SYSCALL_setitimer   103
#define SYSCALL_clock_getres 114
#define SYSCALL_syslog      116
#define SYSCALL_sched_setaffinity 122
#define SYSCALL_sched_getaffinity 123
#define SYSCALL_sched_get_priority_max 125
#define SYSCALL_sched_get_priority_min 126
#define SYSCALL_setuid      146
#define SYSCALL_setgid      144
#define SYSCALL_setreuid    145
#define SYSCALL_setresuid   147
#define SYSCALL_getresuid   148
#define SYSCALL_setresgid   149
#define SYSCALL_getresgid   150
#define SYSCALL_setfsuid    151
#define SYSCALL_setfsgid    152
#define SYSCALL_setpgid     154
#define SYSCALL_getpgid     155
#define SYSCALL_getsid      156
#define SYSCALL_setsid      157
#define SYSCALL_getgroups   158
#define SYSCALL_setgroups   159
#define SYSCALL_getrlimit   163
#define SYSCALL_setrlimit   164
#define SYSCALL_getrusage   165
#define SYSCALL_umask       166
#define SYSCALL_prctl       167
#define SYSCALL_getcpu      168
#define SYSCALL_sysinfo     179

/* libc 启动/运行时常见调用 */
#define SYSCALL_set_tid_address 96
#define SYSCALL_futex       98
#define SYSCALL_set_robust_list 99
#define SYSCALL_get_robust_list 100
#define SYSCALL_membarrier  283
#define SYSCALL_nanosleep   101
#define SYSCALL_clock_gettime 113
#define SYSCALL_clock_nanosleep 115
#define SYSCALL_rt_sigprocmask 135
#define SYSCALL_rt_sigtimedwait 137
#define SYSCALL_times       153
#define SYSCALL_uname       160
#define SYSCALL_gettimeofday 169
#define SYSCALL_getuid      174
#define SYSCALL_geteuid     175
#define SYSCALL_getgid      176
#define SYSCALL_getegid     177
#define SYSCALL_gettid      178

/* 进程类系统调用 */
#define SYSCALL_exit        93
#define SYSCALL_exit_group  94
#define SYSCALL_kill        129
#define SYSCALL_tkill       130
#define SYSCALL_tgkill      131
#define SYSCALL_rt_sigaction 134
#define SYSCALL_rt_sigreturn 139
#define SYSCALL_getpid      172
#define SYSCALL_getppid     173
#define SYSCALL_brk         214
#define SYSCALL_fork        220   /* 与 Linux 的 clone 同号，本内核按 fork 语义处理 */
#define SYSCALL_clone       220
#define SYSCALL_mmap        222
#define SYSCALL_munmap      215
#define SYSCALL_mremap       216
#define SYSCALL_mprotect    226
#define SYSCALL_mlock       228
#define SYSCALL_munlock     229
#define SYSCALL_mlockall    230
#define SYSCALL_munlockall  231
#define SYSCALL_mincore     232
#define SYSCALL_madvise     233
#define SYSCALL_execve      221
#define SYSCALL_prlimit64   261
#define SYSCALL_renameat2   276
#define SYSCALL_getrandom   278
#define SYSCALL_rseq        293
#define SYSCALL_riscv_hwprobe 258
#define SYSCALL_statx       291
#define SYSCALL_wait4       260
#define SYSCALL_clone3      435
#define SYSCALL_openat2     437
#define SYSCALL_faccessat2  439

#endif /* SYSCALL_ID_H */
