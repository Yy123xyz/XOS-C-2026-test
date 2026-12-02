#ifndef SYSCALL_ID_H
#define SYSCALL_ID_H

/* 本章自己约定的两个系统调用 */
#define SYSCALL_PutChar     1
#define SYSCALL_sched_yield 124

/* 基础 I/O 系统调用，编号与 RISC-V Linux 保持一致 */
#define SYSCALL_openat      56
#define SYSCALL_open        56   /* 等价于 openat，方便旧代码继续使用 */
#define SYSCALL_close       57
#define SYSCALL_getdents64  61
#define SYSCALL_read        63
#define SYSCALL_write       64

/* 进程类系统调用 */
#define SYSCALL_getpid      172
#define SYSCALL_brk         214
#define SYSCALL_fork        220   /* 与 Linux 的 clone 同号，本内核按 fork 语义处理 */
#define SYSCALL_clone       220
#define SYSCALL_mmap        222

#endif /* SYSCALL_ID_H */
