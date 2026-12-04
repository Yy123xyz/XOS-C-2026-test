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
#define SYSCALL_umount2     39
#define SYSCALL_mount       40
#define SYSCALL_chdir       49
#define SYSCALL_openat      56
#define SYSCALL_open        56   /* 等价于 openat，方便旧代码继续使用 */
#define SYSCALL_close       57
#define SYSCALL_pipe2       59
#define SYSCALL_getdents64  61
#define SYSCALL_lseek       62
#define SYSCALL_read        63
#define SYSCALL_write       64
#define SYSCALL_readlinkat  78
#define SYSCALL_newfstatat  79
#define SYSCALL_fstat       80

/* libc 启动/运行时常见调用 */
#define SYSCALL_set_tid_address 96
#define SYSCALL_futex       98
#define SYSCALL_set_robust_list 99
#define SYSCALL_nanosleep   101
#define SYSCALL_clock_gettime 113
#define SYSCALL_clock_nanosleep 115
#define SYSCALL_rt_sigprocmask 135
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
#define SYSCALL_rt_sigaction 134
#define SYSCALL_rt_sigreturn 139
#define SYSCALL_getpid      172
#define SYSCALL_getppid     173
#define SYSCALL_brk         214
#define SYSCALL_fork        220   /* 与 Linux 的 clone 同号，本内核按 fork 语义处理 */
#define SYSCALL_clone       220
#define SYSCALL_mmap        222
#define SYSCALL_munmap      215
#define SYSCALL_mprotect    226
#define SYSCALL_madvise     233
#define SYSCALL_execve      221
#define SYSCALL_prlimit64   261
#define SYSCALL_getrandom   278
#define SYSCALL_rseq        293
#define SYSCALL_wait4       260

#endif /* SYSCALL_ID_H */
