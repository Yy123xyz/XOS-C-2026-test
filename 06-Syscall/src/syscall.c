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

/*
 * Linux riscv64 的 kernel sigaction 布局：
 *   handler, flags, restorer, mask（各 8 字节）。
 * 这里只关心 handler，其余字段原样忽略。
 */
struct kernel_sigaction {
    uint64 handler;
    uint64 flags;
    uint64 restorer;
    uint64 mask;
};

static int64 syscall_sigaction(int sig, struct kernel_sigaction *act,
                               struct kernel_sigaction *old)
{
    if (!current_process)
        return -EINVAL;
    if (sig <= 0 || sig > 64)
        return -EINVAL;

    if (old)
        old->handler = current_process->sig_handler;
    if (act)
        current_process->sig_handler = act->handler;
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

    /*
     * rt_sigreturn 要整块恢复现场，不能在末尾再写 a0 / 投递信号。
     */
    if (id == SYSCALL_rt_sigreturn) {
        restore_signal_frame(current_process);
        return;
    }

    switch (id) {
    case SYSCALL_exit:
    case SYSCALL_exit_group:
        exit_process((int)a0);
        ret = 0;   /* 不会到达 */
        break;

    case SYSCALL_kill:
        ret = (int64)send_signal((int)a0, (int)a1);
        break;

    case SYSCALL_rt_sigaction:
        ret = syscall_sigaction((int)a0, (struct kernel_sigaction *)a1,
                                (struct kernel_sigaction *)a2);
        break;

    case SYSCALL_sched_yield:
        ret = syscall_sched_yield();
        break;

    case SYSCALL_PutChar:
        ret = syscall_putchar((int)a0);
        break;

    /* 自定义：测试跑完后主动关机，避免评测机等待超时 */
    case SYSCALL_Shutdown:
        shutdown();
        ret = 0;   /* 不会到达 */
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

    /* 173：getppid() */
    case SYSCALL_getppid:
        ret = (int64)process_getppid();
        break;

    /* 260：wait4(pid, status, options, rusage) */
    case SYSCALL_wait4:
        ret = (int64)wait_process((int)a0, (int *)a1, (int)a2);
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

    /*
     * 当前进程自己收到信号时，在 syscall 返回前把 PC 改到处理函数。
     * 其他进程的待投递信号由调度器在切换到它之前处理。
     */
    if (current_process && current_process->pending_signal)
        deliver_signal(current_process);
}
