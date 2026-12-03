#include "syscall_user.h"
#include "types.h"
#include <stdarg.h>

#define MAX_ARGS 6

/*
 * 用户态发起系统调用。
 * a7 放调用号，a0~a5 放参数，返回值从 a0 取回。
 */
static inline int64 syscall_user_new(int num, ...)
{
    va_list ap;
    uint64 a[MAX_ARGS];
    uint64 ret;

    va_start(ap, num);
    for (int i = 0; i < MAX_ARGS; i++)
        a[i] = va_arg(ap, uint64);
    va_end(ap);

    register uint64 a0 asm("a0") = a[0];
    register uint64 a1 asm("a1") = a[1];
    register uint64 a2 asm("a2") = a[2];
    register uint64 a3 asm("a3") = a[3];
    register uint64 a4 asm("a4") = a[4];
    register uint64 a5 asm("a5") = a[5];
    register uint64 a7 asm("a7") = (uint64)num;

    /*
     * 内核任务跑 S-mode，ecall 会被 OpenSBI 当作 SBI 调用。
     * 用 4 字节 ebreak（0x00100073）陷入 S-mode 自己的 trap handler。
     * 真正的 U-mode 测试 ELF 仍使用 ecall（cause=8）。
     */
    asm volatile(".word 0x00100073"
                 : "+r"(a0)
                 : "r"(a1), "r"(a2), "r"(a3), "r"(a4), "r"(a5), "r"(a7)
                 : "memory");

    ret = a0;
    return (int64)ret;
}

int user_sys_yield(void)
{
    return (int)syscall_user_new(SYSCALL_sched_yield,
                                 (uint64)0, (uint64)0, (uint64)0,
                                 (uint64)0, (uint64)0, (uint64)0);
}

int user_sys_putchar(int c)
{
    return (int)syscall_user_new(SYSCALL_PutChar,
                                 (uint64)c, (uint64)0, (uint64)0,
                                 (uint64)0, (uint64)0, (uint64)0);
}

void user_sys_shutdown(void)
{
    syscall_user_new(SYSCALL_Shutdown,
                     (uint64)0, (uint64)0, (uint64)0,
                     (uint64)0, (uint64)0, (uint64)0);
    while (1)
        ;
}

int user_sys_openat(int dirfd, const char *path, int flags, int mode)
{
    return (int)syscall_user_new(SYSCALL_openat,
                                 (uint64)(int64)dirfd, (uint64)path,
                                 (uint64)flags, (uint64)mode,
                                 (uint64)0, (uint64)0);
}

int user_sys_open(const char *path, int flags)
{
    return user_sys_openat(AT_FDCWD, path, flags, 0);
}

int user_sys_close(int fd)
{
    return (int)syscall_user_new(SYSCALL_close,
                                 (uint64)(int64)fd, (uint64)0, (uint64)0,
                                 (uint64)0, (uint64)0, (uint64)0);
}

int user_sys_read(int fd, void *buf, int count)
{
    return (int)syscall_user_new(SYSCALL_read,
                                 (uint64)(int64)fd, (uint64)buf,
                                 (uint64)count, (uint64)0,
                                 (uint64)0, (uint64)0);
}

int user_sys_write(int fd, const void *buf, int count)
{
    return (int)syscall_user_new(SYSCALL_write,
                                 (uint64)(int64)fd, (uint64)buf,
                                 (uint64)count, (uint64)0,
                                 (uint64)0, (uint64)0);
}

int user_sys_getdents(int fd, void *buf, int count)
{
    return (int)syscall_user_new(SYSCALL_getdents64,
                                 (uint64)(int64)fd, (uint64)buf,
                                 (uint64)count, (uint64)0,
                                 (uint64)0, (uint64)0);
}

int user_sys_getpid(void)
{
    return (int)syscall_user_new(SYSCALL_getpid,
                                 (uint64)0, (uint64)0, (uint64)0,
                                 (uint64)0, (uint64)0, (uint64)0);
}

int user_sys_fork(void)
{
    return (int)syscall_user_new(SYSCALL_fork,
                                 (uint64)0, (uint64)0, (uint64)0,
                                 (uint64)0, (uint64)0, (uint64)0);
}

int64 user_sys_brk(void *addr)
{
    return syscall_user_new(SYSCALL_brk,
                            (uint64)addr, (uint64)0, (uint64)0,
                            (uint64)0, (uint64)0, (uint64)0);
}

int64 user_sys_mmap(void *addr, uint64 length, int prot, int flags,
                    int fd, int64 offset)
{
    return syscall_user_new(SYSCALL_mmap,
                            (uint64)addr, length, (uint64)(int64)prot,
                            (uint64)(int64)flags, (uint64)(int64)fd,
                            (uint64)offset);
}

int user_sys_getppid(void)
{
    return (int)syscall_user_new(SYSCALL_getppid,
                                 (uint64)0, (uint64)0, (uint64)0,
                                 (uint64)0, (uint64)0, (uint64)0);
}

void user_sys_exit(int status)
{
    syscall_user_new(SYSCALL_exit,
                     (uint64)(int64)status, (uint64)0, (uint64)0,
                     (uint64)0, (uint64)0, (uint64)0);
    while (1)
        ;
}

int user_sys_waitpid(int pid, int *status, int options)
{
    return (int)syscall_user_new(SYSCALL_wait4,
                                 (uint64)(int64)pid, (uint64)status,
                                 (uint64)(int64)options, (uint64)0,
                                 (uint64)0, (uint64)0);
}

int user_sys_kill(int pid, int sig)
{
    return (int)syscall_user_new(SYSCALL_kill,
                                 (uint64)(int64)pid, (uint64)(int64)sig,
                                 (uint64)0, (uint64)0,
                                 (uint64)0, (uint64)0);
}

struct user_sigaction {
    void (*handler)(int);
    uint64 flags;
    void (*restorer)(void);
    uint64 mask;
};

int user_sys_signal(int sig, void (*handler)(int))
{
    struct user_sigaction sa;

    sa.handler = handler;
    sa.flags = 0;
    sa.restorer = 0;
    sa.mask = 0;

    return (int)syscall_user_new(SYSCALL_rt_sigaction,
                                 (uint64)(int64)sig, (uint64)&sa,
                                 (uint64)0, (uint64)sizeof(sa.mask),
                                 (uint64)0, (uint64)0);
}

void user_print_char(char c)
{
    user_sys_putchar(c);
}

static char digits[] = "0123456789abcdef";

static void user_printint(int xx, int base, int sign)
{
    char buf[16];
    int i;
    uint x;

    if (sign && (sign = xx < 0))
        x = -xx;
    else
        x = xx;

    i = 0;
    do {
        buf[i++] = digits[x % base];
    } while ((x /= base) != 0);

    if (sign)
        buf[i++] = '-';

    while (--i >= 0)
        user_print_char(buf[i]);
}

static void user_printptr(uint64 x)
{
    int i;
    user_print_char('0');
    user_print_char('x');
    for (i = 0; i < (sizeof(uint64) * 2); i++, x <<= 4)
        user_print_char(digits[x >> (sizeof(uint64) * 8 - 4)]);
}

/* Print to the console. only understands %d, %x, %p, %s. */
void user_printf(char *fmt, ...)
{
    va_list ap;
    int i, c;
    char *s;

    if (fmt == 0)
        user_panic("null fmt");

    va_start(ap, fmt);
    for (i = 0; (c = fmt[i] & 0xff) != 0; i++) {
        if (c != '%') {
            user_print_char(c);
            continue;
        }
        c = fmt[++i] & 0xff;
        if (c == 0)
            break;
        switch (c) {
        case 'd':
            user_printint(va_arg(ap, int), 10, 1);
            break;
        case 'x':
            user_printint(va_arg(ap, int), 16, 1);
            break;
        case 'p':
            user_printptr(va_arg(ap, uint64));
            break;
        case 'c':
            user_print_char((char)va_arg(ap, int));
            break;
        case 's':
            if ((s = va_arg(ap, char *)) == 0)
                s = "(null)";
            for (; *s; s++)
                user_print_char(*s);
            break;
        case '%':
            user_print_char('%');
            break;
        default:
            user_print_char('%');
            user_print_char(c);
            break;
        }
    }
    va_end(ap);
}

void user_panic(char *s)
{
    user_printf("panic: ");
    user_printf(s);
    user_printf("\n");
    while (1) {
    }
}
