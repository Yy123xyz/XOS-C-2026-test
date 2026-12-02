#include "defs.h"
#include "trap.h"
#include "process.h"
#include "syscall.h"
#include "fs.h"
#include "mm.h"

/*
 * 系统调用实现。
 *
 * 寄存器约定沿用 RISC-V / Linux 的标准做法：
 *   a7 = 系统调用号
 *   a0 ~ a5 = 参数
 *   a0 = 返回值
 */

static int64 syscall_sched_yield(void)
{
    yield();
    return 0;
}

static int64 syscall_putchar(int c)
{
    console_putchar(c);
    return 0;
}

void syscall(void)
{
    struct trapframe *trapframe = curr_proc()->trapframe;
    int64 id = (int64)trapframe->gpr.a7;
    int64 a0 = (int64)trapframe->gpr.a0;
    int64 a1 = (int64)trapframe->gpr.a1;
    int64 a2 = (int64)trapframe->gpr.a2;
    int64 a3 = (int64)trapframe->gpr.a3;
    int64 a4 = (int64)trapframe->gpr.a4;
    int64 a5 = (int64)trapframe->gpr.a5;
    int64 ret;

    switch (id) {
    case SYSCALL_sched_yield:
        ret = syscall_sched_yield();
        break;

    case SYSCALL_PutChar:
        ret = syscall_putchar((int)a0);
        break;

    /* 56：openat(dirfd, path, flags, mode) */
    case SYSCALL_open:
        ret = fs_openat((int)a0, (const char *)a1, (int)a2, (int)a3);
        break;

    /* 57：close(fd) */
    case SYSCALL_close:
        ret = fs_close((int)a0);
        break;

    /* 61：getdents64(fd, buf, count) */
    case SYSCALL_getdents64:
        ret = fs_getdents64((int)a0, (void *)a1, (int)a2);
        break;

    /* 63：read(fd, buf, count) */
    case SYSCALL_read:
        ret = fs_read((int)a0, (void *)a1, (int)a2);
        break;

    /* 64：write(fd, buf, count) */
    case SYSCALL_write:
        ret = fs_write((int)a0, (const void *)a1, (int)a2);
        break;

    /* 172：getpid() */
    case SYSCALL_getpid:
        ret = (int64)current_pid;
        break;

    /* 214：brk(addr)，返回新的 program break */
    case SYSCALL_brk:
        ret = mm_brk((uint64)a0);
        break;

    /* 220：fork()，复制当前进程的 trapframe 和用户栈 */
    case SYSCALL_fork:
        ret = (int64)fork_process(trapframe);
        break;

    /* 222：mmap(addr, length, prot, flags, fd, offset) */
    case SYSCALL_mmap:
        ret = (int64)mm_mmap((uint64)a0, (uint64)a1, (int)a2, (int)a3,
                             (int)a4, (int64)a5);
        break;

    default:
        printf("unknown syscall %d\n", (int)id);
        ret = -1;
        break;
    }

    trapframe->gpr.a0 = (uint64)ret;
}
