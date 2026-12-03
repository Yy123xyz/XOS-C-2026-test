#ifndef SYSCALL_USER_H
#define SYSCALL_USER_H

#include "types.h"
#include "fs.h"
#include "syscall_id.h"

int user_sys_yield(void);
void user_sys_shutdown(void) __attribute__((noreturn));
void user_print_char(char c);
void user_printf(char *fmt, ...);
void user_panic(char *s);

/* 基础文件操作的用户态封装 */
int user_sys_open(const char *path, int flags);
int user_sys_openat(int dirfd, const char *path, int flags, int mode);
int user_sys_close(int fd);
int user_sys_read(int fd, void *buf, int count);
int user_sys_write(int fd, const void *buf, int count);
int user_sys_getdents(int fd, void *buf, int count);

/* 内存管理 / 进程管理的用户态封装 */
int user_sys_getpid(void);
int user_sys_getppid(void);
int user_sys_fork(void);
int64 user_sys_brk(void *addr);
int64 user_sys_mmap(void *addr, uint64 length, int prot, int flags,
                    int fd, int64 offset);

/* 进程生命周期 / 信号 */
void user_sys_exit(int status) __attribute__((noreturn));
int user_sys_waitpid(int pid, int *status, int options);
int user_sys_kill(int pid, int sig);
int user_sys_signal(int sig, void (*handler)(int));

#endif /* SYSCALL_USER_H */
