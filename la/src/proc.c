#include "la.h"
#include "ext4.h"
#include "string.h"

#define MAX_PROCS LA_MAX_PROCS
#define TF_BASE   TRAP_CTX_ADDR   /* 进程 0 的 trapframe；后续每 0x200 一个 */
#define TF_STRIDE 0x200UL

enum { P_FREE, P_READY, P_RUNNING, P_BLOCKED, P_ZOMBIE };

struct proc {
    int pid;
    int state;
    int parent;
    int status;
    uint64 root;
    uint64 wait_uptr;
    int wait_pid;                      /* 正在 wait4 的目标 pid；0=任意 */
    int block_wait;                    /* 1=阻塞在 wait4，别被管道唤醒 */
    int block_sigwait;                 /* 1=阻塞在 rt_sigtimedwait */
    uint32 uid, euid, suid;            /* 凭据：LTP access01 会 setuid(65534) */
    uint32 gid, egid, sgid;
    uint64 sigmask;                    /* rt_sigprocmask 的当前屏蔽字 */
    uint64 pending;                    /* 待投递信号位图（sig-1） */
    uint64 sighand[65];                /* rt_sigaction 的 handler 指针 */
    uint64 sigrest[65];                /* sa_restorer（sigreturn 跳板） */
    uint64 sigflags[65];               /* sa_flags */
    uint64 sigamask[65];               /* sa_mask（暂存） */
    uint64 it_deadline;                /* setitimer(ITIMER_REAL) 到期 tick */
    uint64 it_interval;
    uint64 block_deadline;             /* poll/pselect6 超时（rdtime tick） */
};

static struct proc procs[MAX_PROCS];
static int current;
static int next_pid = 2;

int proc_index(void)
{
    return current;
}

static volatile uint64 *tf_slot(int i)
{
    return (volatile uint64 *)(TF_BASE + (uint64)i * TF_STRIDE);
}

static int pid_index(int pid)
{
    int i;

    for (i = 0; i < MAX_PROCS; i++)
        if (procs[i].state != P_FREE && procs[i].pid == pid)
            return i;
    return -1;
}

void proc_init(uint64 root, uint64 entry)
{
    int i;

    (void)entry;
    for (i = 0; i < MAX_PROCS; i++) {
        procs[i].state = P_FREE;
        procs[i].pid = 0;
    }
    procs[0].pid = 1;
    procs[0].state = P_RUNNING;
    procs[0].parent = 0;
    procs[0].root = root;
    procs[0].wait_pid = 0;
    procs[0].uid = procs[0].euid = procs[0].suid = 0;
    procs[0].gid = procs[0].egid = procs[0].sgid = 0;
    procs[0].sigmask = 0;
    procs[0].pending = 0;
    procs[0].it_deadline = 0;
    procs[0].it_interval = 0;
    current = 0;
    fs_la_init();
    la_pgd_root = root;
    csr_write(CSR_SAVE1, (uint64)tf_slot(0));
}

static void switch_to(int i)
{
    current = i;
    procs[i].state = P_RUNNING;
    la_pgd_root = procs[i].root;
    csr_write(CSR_PGDL, procs[i].root);
    csr_write(CSR_PGDH, 0);
    csr_write(CSR_SAVE1, (uint64)tf_slot(i));
    __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory");
    la_tlb_prefill_kernel();
}

void proc_block_current(void)
{
    procs[current].state = P_BLOCKED;
    procs[current].wait_uptr = 0;
    procs[current].wait_pid = 0;
    procs[current].block_wait = 0;
    procs[current].block_sigwait = 0;
}

void proc_block_current_sigwait(void)
{
    procs[current].state = P_BLOCKED;
    procs[current].wait_uptr = 0;
    procs[current].wait_pid = 0;
    procs[current].block_wait = 0;
    procs[current].block_sigwait = 1;
}

void proc_wake_blocked(void)
{
    int i;

    for (i = 0; i < MAX_PROCS; i++)
        if (procs[i].state == P_BLOCKED && !procs[i].block_wait)
            procs[i].state = P_READY;
}

/*
 * 从 start 的下一个槽开始环形找 READY 进程。之前每次从 0 号槽开始
 * 线性扫，低槽位的 READY 进程（比如 iozone 的第一个子进程）会一直
 * 压住后面的兄弟进程，表现为 -t 2/-t 4 只有一个子进程真正在跑、
 * 父进程永远等不到全部子进程 READY。
 */
static int next_ready(int start)
{
    int n;

    for (n = 1; n <= MAX_PROCS; n++) {
        int i = (start + n) % MAX_PROCS;

        if (procs[i].state == P_READY)
            return i;
    }
    return -1;
}

/*
 * 定时器中断里的时间片轮转。只有存在其它 READY 进程时才抢占，
 * 避免空闲时来回切换。被抢占进程的 trapframe 仍是中断入口保存的
 * 用户态现场，trap.S 返回时会从 CSR_SAVE1 选中的 tf 恢复。
 */
void proc_tick(void)
{
    int t;

    if (procs[current].state != P_RUNNING)
        return;
    t = next_ready(current);
    if (t >= 0) {
        procs[current].state = P_READY;
        switch_to(t);
    }
}

/*
 * 可重启 syscall 的让出：当前进程保持 READY，调用者不前进 ERA。
 * 恢复后 CPU 会重新执行同一条 ecall。
 */
void proc_yield_ready(void)
{
    procs[current].state = P_READY;
    proc_schedule();
}

static void kill_descendants(int pid);

/*
 * 测试用例被跑完后，把 runner（pid 1）之外的所有残留进程清掉并
 * 归还地址空间；否则用例留下的孤儿/daemon 会永久占着 PCB 槽和
 * 用户页，LTP 跑到后段就会 OOM。
 */
int proc_sweep_orphans(void)
{
    int count = 0;

    for (int guard = 0; guard < MAX_PROCS * 2; guard++) {
        int found = -1;

        for (int i = 1; i < MAX_PROCS; i++) {
            if (i == current || procs[i].state == P_FREE ||
                procs[i].pid <= 1)
                continue;
            found = i;
            break;
        }
        if (found < 0)
            break;
        {
            int pid = procs[found].pid;

            kill_descendants(pid);
            if (procs[found].state != P_FREE) {
                fs_la_kill_proc(found);
                if (procs[found].root) {
                    uint64 r = procs[found].root;

                    procs[found].root = 0;
                    la_free_user_root(r, found);
                }
                procs[found].state = P_FREE;
                procs[found].pid = 0;
                procs[found].parent = 0;
                procs[found].pending = 0;
            }
        }
        count++;
    }
    return count;
}

int proc_has_zombie_child(void)
{
    int i;

    for (i = 0; i < MAX_PROCS; i++)
        if (procs[i].state == P_ZOMBIE &&
            procs[i].parent == procs[current].pid)
            return 1;
    return 0;
}

/*
 * kill(2)：实现 SIGKILL。libc-test 的 runtest 在 5s 超时后用它
 * 终止卡死的子测试；此前 kill 恒返回 0，子进程继续占着 CPU，
 * 整个 libctest 组就永远停在第一个卡死的用例。
 */
static void kill_descendants(int pid)
{
    int k;

    for (k = 0; k < MAX_PROCS; k++) {
        if (procs[k].state != P_FREE && procs[k].parent == pid) {
            int cpid = procs[k].pid;

            kill_descendants(cpid);
            fs_la_kill_proc(k);
            if (procs[k].root) {
                uint64 r = procs[k].root;

                procs[k].root = 0;
                la_free_user_root(r, k);
            }
            procs[k].state = P_FREE;
            procs[k].pid = 0;
        }
    }
}

volatile uint64 *proc_cur_tf(void)
{
    return tf_slot(current);
}

int proc_sig_fatal(int sig)
{
    switch (sig) {
    case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 8:
    case 9: case 10: case 11: case 12: case 13: case 14: case 15:
    case 24: case 25: case 26: case 27: case 29: case 30: case 31:
        return 1;
    default:
        return 0;
    }
}

int proc_kill(volatile uint64 *tf, int pid, int sig)
{
    int i, pp, core;

    if (pid <= 0)
        return 0;
    i = -1;
    for (int k = 0; k < MAX_PROCS; k++)
        if (procs[k].state != P_FREE && procs[k].pid == pid)
            i = k;
    if (i < 0)
        return -3;                     /* ESRCH */
    if (sig <= 0 || sig >= 65)
        return sig == 0 ? 0 : -22;

    /* 目标装了 handler：排队，返回用户态时投递（SIGKILL 除外） */
    if (sig != 9 && procs[i].sighand[sig] > 1) {
        procs[i].pending |= 1UL << (sig - 1);
        if (procs[i].state == P_BLOCKED) {
            if (procs[i].block_wait) {
                /* SA_RESTART：Linux 会重启 wait4，保持阻塞只排队 */
                if (procs[i].sigflags[sig] & 0x10000000UL)
                    return 0;
                {
                    volatile uint64 *ptf = tf_slot(i);

                    ptf[TF_A0] = (uint64)-4;   /* wait4 返回 EINTR */
                    procs[i].wait_uptr = 0;
                    procs[i].wait_pid = 0;
                    procs[i].block_wait = 0;
                }
            }
            procs[i].state = P_READY;
        }
        return 0;
    }
    if (!proc_sig_fatal(sig))
        return 0;                      /* 默认忽略（SIGCHLD/SIGURG/...） */
    if (i == current) {
        proc_self_signal(tf, sig);    /* 不返回 */
        return 0;
    }

    /* 子进程可能又 fork 了：整棵子树一起收掉，避免孤儿卡死后续用例 */
    kill_descendants(procs[i].pid);
    fs_la_kill_proc(i);
    if (procs[i].root) {
        uint64 r = procs[i].root;

        procs[i].root = 0;
        la_free_user_root(r, i);
    }
    procs[i].state = P_ZOMBIE;
    core = (sig == 4 || sig == 6 || sig == 7 || sig == 8 || sig == 11);
    procs[i].status = (sig & 0x7f) | (core ? 0x80 : 0);

    pp = pid_index(procs[i].parent);
    if (pp >= 0 && procs[pp].state == P_BLOCKED &&
        (procs[pp].wait_pid == 0 || procs[pp].wait_pid == procs[i].pid)) {
        if (procs[pp].block_sigwait) {
            /* sigtimedwait：保留僵尸给 SIGCHLD 判定，只唤醒父进程重试 */
            procs[pp].block_sigwait = 0;
            procs[pp].state = P_READY;
        } else if (procs[pp].block_wait) {
            volatile uint64 *ptf = tf_slot(pp);

            ptf[TF_A0] = (uint64)procs[i].pid;
            if (procs[pp].wait_uptr) {
                uint64 save_root = la_pgd_root;

                la_pgd_root = procs[pp].root;
                la_put_user(procs[pp].wait_uptr,
                            (uint64)procs[i].status, 4);
                la_pgd_root = save_root;
            }
            procs[pp].wait_uptr = 0;
            procs[pp].wait_pid = 0;
            procs[pp].block_wait = 0;
            procs[pp].state = P_READY;
            procs[i].state = P_FREE;
        }
    }
    return 0;
}

static uint64 proc_rdtime(void)
{
    uint64 v;

    __asm__ volatile("rdtime.d %0, $zero" : "=r"(v));
    return v;
}

/* poll/ppoll/pselect6 的超时：返回 0 表示不设超时（永久阻塞）。
 * 重启同一条被信号/调度打断的 syscall 时沿用原 deadline，避免每次
 * 重试都重新计时永远不超时。 */
void proc_clear_block_deadline(void)
{
    procs[current].block_deadline = 0;
}

uint64 proc_block_deadline(void)
{
    return procs[current].block_deadline;
}

void proc_set_block_deadline_ms(long ms)
{
    if (ms <= 0) {
        procs[current].block_deadline = 0;
        return;
    }
    procs[current].block_deadline = proc_rdtime() + (uint64)ms * 100000UL;
}

/* sigtimedwait 用：deadline 已经是绝对 rdtime tick */
void proc_set_block_deadline_abs(uint64 dl)
{
    procs[current].block_deadline = dl;
}

/* 空闲/看门狗路径调用：唤醒超时的阻塞进程，以及有待处理信号的
 * 阻塞进程。返回被唤醒的个数。 */
int proc_wake_expired(uint64 now)
{
    int woke = 0;

    for (int i = 0; i < MAX_PROCS; i++) {
        uint64 p;
        int wake = 0;

        if (procs[i].state != P_BLOCKED)
            continue;
        if (procs[i].block_deadline && now >= procs[i].block_deadline) {
            /* 不清 deadline：poll/pselect6 重入时靠它判断“已经超时，
             * 应返回 0”。清掉会让 syscall 重新 arm 一个完整超时，
             * 永远醒不来（iozone -t 4 的子进程 select 睡眠卡死）。 */
            procs[i].state = P_READY;
            woke++;
            continue;
        }
        p = procs[i].pending & ~procs[i].sigmask;
        for (int sig = 1; sig <= 64 && p; sig++, p >>= 1) {
            if ((p & 1) &&
                (procs[i].sighand[sig] > 1 || proc_sig_fatal(sig))) {
                wake = 1;              /* 让进程重跑 syscall，入口投递 */
                break;
            }
        }
        if (wake) {
            procs[i].state = P_READY;
            woke++;
        }
    }
    return woke;
}

void proc_schedule(void)
{
    int t = next_ready(current);

    if (t >= 0) {
        switch_to(t);
        return;
    }
    if (procs[current].state == P_RUNNING)
        return;
    for (;;) {
        t = next_ready(current);
        if (t >= 0) {
            switch_to(t);
            return;
        }
        /*
         * 不能直接 idle：trap 入口会把 CRMD.IE 清掉，内核里没有其它
         * 代码再打开它，一旦所有进程都阻塞（lmbench 的 select 超时、
         * 父子管道同步），时钟中断永远不会到来，idle 就永久卡死。
         * 这里用 rdtime 轮询：检查 select 超时、ITIMER、全局看门狗。
         */
        proc_timer_tick(proc_rdtime());
        proc_wake_expired(proc_rdtime());
        la_watchdog_poll(proc_rdtime());
    }
}

int proc_fork(volatile uint64 *tf, uint64 stack)
{
    int i, pid;

    for (i = 1; i < MAX_PROCS; i++)
        if (procs[i].state == P_FREE)
            break;
    if (i == MAX_PROCS)
        return -1;

    pid = next_pid++;
    procs[i].pid = pid;
    procs[i].state = P_READY;
    procs[i].parent = procs[current].pid;
    procs[i].status = 0;
    procs[i].root = la_vm_copy_root(procs[current].root);
    procs[i].uid = procs[current].uid;
    procs[i].euid = procs[current].euid;
    procs[i].suid = procs[current].suid;
    procs[i].gid = procs[current].gid;
    procs[i].egid = procs[current].egid;
    procs[i].sgid = procs[current].sgid;
    procs[i].sigmask = procs[current].sigmask;
    procs[i].pending = 0;
    procs[i].it_deadline = 0;
    procs[i].it_interval = 0;
    procs[i].block_deadline = 0;
    procs[i].wait_uptr = 0;
    procs[i].wait_pid = 0;
    procs[i].block_wait = 0;
    procs[i].block_sigwait = 0;
    for (int h = 0; h < 65; h++) {
        procs[i].sighand[h] = procs[current].sighand[h];
        procs[i].sigrest[h] = procs[current].sigrest[h];
        procs[i].sigflags[h] = procs[current].sigflags[h];
        procs[i].sigamask[h] = procs[current].sigamask[h];
    }
    fs_la_after_fork(current, i);
    la_vm_inherit_shared(current, i);
    {
        volatile uint64 *ctf = tf_slot(i);
        int k;

        for (k = 0; k < TF_BYTES / 8; k++)
            ctf[k] = tf[k];
        ctf[TF_A0] = 0;
        /*
         * basic 的 clone(fn, arg, stack, size, SIGCHLD) 走
         * __clone 汇编：子进程返回后从 $sp 取 fn/arg 调用。
         * 内核必须把子进程的 sp 换到调用者给的新栈，否则父子
         * 共用同一个栈，子进程取到垃圾 fn 直接异常。
         */
        if (stack)
            ctf[TF_SP] = stack;
        /* 子进程从 clone 返回，也要跳过 ecall */
        ctf[TF_ERA] += 4;
    }
    tf[TF_A0] = (uint64)pid;
    return 0;
}

static int strchr2(const char *p)
{
    while (*p) {
        if (*p == '/')
            return 1;
        p++;
    }
    return 0;
}

/*
 * 官方 iozone 脚本的一条命令有 10 个参数
 * （./iozone -t 4 -i 0 -i 1 -r 1k -s 1m），之前只有 8 个槽，
 * 参数被截断成 "-r" 后面没有值，iozone 报 option requires an
 * argument，整组拿不到分。
 */
#define EXEC_MAX_ARGS 32
static char argbuf[EXEC_MAX_ARGS][256];
static char envbuf[EXEC_MAX_ARGS][256];

static void kstr_copy(char *dst, const char *src, int max)
{
    int i;

    for (i = 0; i < max - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = 0;
}

static int copy_str_u64(char *dst, uint64 uva, int max)
{
    int i;

    for (i = 0; i < max - 1; i++) {
        dst[i] = (char)la_get_user(uva + i, 1);
        if (!dst[i])
            return 0;
    }
    dst[max - 1] = 0;
    return 0;
}

/* 在新地址空间里构造 argc/argv/envp/auxv 初始栈，返回最终 sp */
static uint64 build_user_stack(uint64 root, uint64 entry, uint64 phdr_va,
                               int phnum, int phent, uint64 at_base,
                               uint64 at_entry, char (*args)[256],
                               int argc, char (*envs)[256], int envc)
{
    uint64 top = (USER_STACK_TOP - 16) & ~15ULL;
    uint64 argp[EXEC_MAX_ARGS], envp[EXEC_MAX_ARGS];
    uint64 rnd_va;
    int i;

    la_pgd_root = root;

    /* 16 字节 AT_RANDOM 数据 */
    top -= 16;
    rnd_va = top;
    for (i = 0; i < 16; i++)
        la_put_user(top + i, (uint64)(0x5a + i), 1);

    /* 字符串（从高地址往下放） */
    for (i = envc - 1; i >= 0; i--) {
        int n = (int)strlen(envs[i]) + 1;
        int k;

        top -= (uint64)n;
        for (k = 0; k < n; k++)
            la_put_user(top + k, (uint64)(unsigned char)envs[i][k], 1);
        envp[i] = top;
    }
    for (i = argc - 1; i >= 0; i--) {
        int n = (int)strlen(args[i]) + 1;
        int k;

        top -= (uint64)n;
        for (k = 0; k < n; k++)
            la_put_user(top + k, (uint64)(unsigned char)args[i][k], 1);
        argp[i] = top;
    }

    top &= ~15ULL;

    /* auxv */
    {
        uint64 aux[32];
        int na = 0;

        aux[na++] = 6;  aux[na++] = 4096;          /* AT_PAGESZ */
        aux[na++] = 25; aux[na++] = rnd_va;        /* AT_RANDOM */
        aux[na++] = 11; aux[na++] = 0;             /* AT_UID */
        aux[na++] = 12; aux[na++] = 0;             /* AT_EUID */
        aux[na++] = 13; aux[na++] = 0;             /* AT_GID */
        aux[na++] = 14; aux[na++] = 0;             /* AT_EGID */
        aux[na++] = 17; aux[na++] = 100;           /* AT_CLKTCK */
        aux[na++] = 9;  aux[na++] = at_entry;      /* AT_ENTRY */
        if (at_base) {
            aux[na++] = 7;  aux[na++] = at_base;   /* AT_BASE */
        }
        if (phdr_va) {
            aux[na++] = 3; aux[na++] = phdr_va;    /* AT_PHDR */
            aux[na++] = 4; aux[na++] = (uint64)phent;
            aux[na++] = 5; aux[na++] = (uint64)phnum;
        }
        aux[na++] = 0; aux[na++] = 0;              /* AT_NULL */

        /* 用 auxv 上方的 8 字节 padding 把最终 sp 调成 16 对齐 */
        {
            uint64 total = 8 + (uint64)(argc + 1) * 8 +
                           (uint64)(envc + 1) * 8 + (uint64)na * 8;

            if ((top - total) & 15)
                top -= 8;
        }
        top -= (uint64)na * 8;
        for (i = 0; i < na; i++)
            la_put_user(top + (uint64)i * 8, aux[i], 8);
    }

    /* envp 指针 + NULL */
    top -= (uint64)(envc + 1) * 8;
    for (i = 0; i < envc; i++)
        la_put_user(top + (uint64)i * 8, envp[i], 8);
    la_put_user(top + (uint64)envc * 8, 0, 8);

    /* argv 指针 + NULL */
    top -= (uint64)(argc + 1) * 8;
    for (i = 0; i < argc; i++)
        la_put_user(top + (uint64)i * 8, argp[i], 8);
    la_put_user(top + (uint64)argc * 8, 0, 8);

    /* argc 紧跟在 argv 前面 */
    top -= 8;
    la_put_user(top, (uint64)argc, 8);
    return top;
}

uint64 proc_boot_stack(uint64 root, uint64 entry, uint64 phdr_va,
                       int phnum, int phent, uint64 at_base,
                       uint64 at_entry, const char *path)
{
    static char a[1][256];
    int i;

    for (i = 0; i < 255 && path[i]; i++)
        a[0][i] = path[i];
    a[0][i] = 0;
    return build_user_stack(root, entry, phdr_va, phnum, phent, at_base,
                            at_entry, a, 1, 0, 0);
}

int proc_exec(volatile uint64 *tf, uint64 path_uva, uint64 argv_uva,
              uint64 envp_uva)
{
    char path[128];
    char rpath[160];
    uint64 root, entry, phdr_va = 0, brk_end = 0, at_base = 0, at_entry = 0;
    uint64 old_root;
    int phnum = 0, phent = 0;
    int argc = 0, envc = 0, i;

    for (i = 0; i < 127; i++) {
        path[i] = (char)la_get_user(path_uva + i, 1);
        if (!path[i])
            break;
    }
    path[127] = 0;

    /* execve 的路径可能是相对的（busybox 脚本里的 ./busybox、./lua），
     * EXT4 加载器只认磁盘绝对路径，先按进程 cwd 解析。 */
    fs_la_resolve(path, rpath, sizeof(rpath));

    /* argv/envp 必须在切换地址空间之前从旧空间拷出来 */
    if (argv_uva) {
        for (i = 0; i < EXEC_MAX_ARGS; i++) {
            uint64 p = la_get_user(argv_uva + (uint64)i * 8, 8);

            if (!p)
                break;
            copy_str_u64(argbuf[i], p, 256);
            argc++;
        }
    }
    if (envp_uva) {
        for (i = 0; i < EXEC_MAX_ARGS; i++) {
            uint64 p = la_get_user(envp_uva + (uint64)i * 8, 8);

            if (!p)
                break;
            copy_str_u64(envbuf[i], p, 256);
            envc++;
        }
    }
    if (argc == 0) {
        copy_str_u64(argbuf[0], path_uva, 256);
        argc = 1;
    }

    /* 正常情况下直接用调用者的 argv；脚本回退会换成 ["sh", 脚本, ...] */
    char (*xargs)[256] = argbuf;
    int xargc = argc;

    {
        int err = la_load_elf_ext4(rpath, &root, &entry, &phdr_va, &phnum,
                                   &phent, &brk_end, &at_base, &at_entry);

        /*
         * 文本脚本（官方 libctest 的 run-static.sh 等）：
         *  - 没有 shebang；或
         *  - shebang 是 sh/ash/bash/dash；或
         *  - shebang 是 "#!/./busybox sh"（v0.2 镜像里的写法）。
         * busybox ash 收到 ENOEXEC 后会去 exec /bin/sh，而测试根下
         * 没有 /bin。内核直接改跑 <variant>/busybox，参数为
         * ["sh", 脚本, 原参数...]，等价于 `busybox sh 脚本`。
         */
        if (err == -8) {
            uint32 sino;
            uint8 stype;
            uint64 ssize;

            if (ext4_lookup(rpath, &sino, &stype, &ssize) == 0 &&
                stype == EXT4_FT_REG_FILE && ssize > 0) {
                char hdr[128];
                int hn = ext4_read(sino, 0, hdr, sizeof(hdr) - 1);
                int run_sh = 0;

                if (hn > 0) {
                    hdr[hn] = 0;
                    if (hn >= 4 && hdr[0] == 0x7f && hdr[1] == 'E' &&
                        hdr[2] == 'L' && hdr[3] == 'F') {
                        run_sh = 0;          /* 合法 ELF 的其它加载错误 */
                    } else if (hdr[0] == '#' && hdr[1] == '!') {
                        char *q = hdr + 2, *b;

                        while (*q == ' ' || *q == '\t')
                            q++;
                        b = q;
                        while (*q && *q != ' ' && *q != '\t' &&
                               *q != '\n')
                            q++;
                        for (char *t = b; t < q; t++)
                            if (*t == '/')
                                b = t + 1;
                        if ((q - b == 2 && b[0] == 's' && b[1] == 'h') ||
                            (q - b == 3 && b[0] == 'a' && b[1] == 's' &&
                             b[2] == 'h') ||
                            (q - b == 4 && b[0] == 'b' && b[1] == 'a' &&
                             b[2] == 's' && b[3] == 'h') ||
                            (q - b == 4 && b[0] == 'd' && b[1] == 'a' &&
                             b[2] == 's' && b[3] == 'h') ||
                            /* 官方 libctest 脚本用 "#!/./busybox sh" */
                            (q - b == 7 && b[0] == 'b' && b[1] == 'u' &&
                             b[2] == 's' && b[3] == 'y' && b[4] == 'b' &&
                             b[5] == 'o' && b[6] == 'x'))
                            run_sh = 1;
                    } else {
                        run_sh = 1;          /* 无 shebang 的文本脚本 */
                    }
                }

                if (run_sh) {
                    static char sargs[EXEC_MAX_ARGS][256];
                    char bb[160];
                    const char *rt = fs_la_root();
                    uint32 bi;
                    uint8 bt;
                    uint64 bs;
                    int have = 0, k, na = 0;

                    if (rt[0]) {
                        int n = 0;

                        while (rt[n] && n < 140) {
                            bb[n] = rt[n];
                            n++;
                        }
                        kstr_copy(bb + n, "/busybox",
                                  (int)sizeof(bb) - n);
                        if (ext4_lookup(bb, &bi, &bt, &bs) == 0)
                            have = 1;
                    }
                    if (!have) {
                        kstr_copy(bb, "/bin/busybox", (int)sizeof(bb));
                        if (ext4_lookup(bb, &bi, &bt, &bs) == 0)
                            have = 1;
                    }
                    if (have) {
                        kstr_copy(sargs[0], "sh", 256);
                        kstr_copy(sargs[1], rpath, 256);
                        na = 2;
                        for (k = 1; k < argc && na < EXEC_MAX_ARGS; k++)
                            kstr_copy(sargs[na++], argbuf[k], 256);
                        err = la_load_elf_ext4(bb, &root, &entry, &phdr_va,
                                               &phnum, &phent, &brk_end,
                                               &at_base, &at_entry);
                        if (err == 0) {
                            xargs = sargs;
                            xargc = na;
                        }
                    }
                }
            }
        }

        if (err != 0) {
            /* /bin/<applet> 不存在时回退到 busybox（argv[0] 仍是 applet 名） */
            const char *p = path + 1;

            while (*p && *p != '/')
                p++;
            if (path[0] == '/' && *p == '/' && p[1] &&
                strchr2(p + 1) == 0) {
                char bb[160];
                const char *rt = fs_la_root();
                uint32 bi;
                uint8 bt;
                uint64 bs;
                int have = 0;

                if (rt[0]) {
                    int n = 0;

                    while (rt[n] && n < 140) {
                        bb[n] = rt[n];
                        n++;
                    }
                    kstr_copy(bb + n, "/busybox", (int)sizeof(bb) - n);
                    if (ext4_lookup(bb, &bi, &bt, &bs) == 0)
                        have = 1;
                }
                if (!have) {
                    kstr_copy(bb, "/bin/busybox", (int)sizeof(bb));
                    if (ext4_lookup(bb, &bi, &bt, &bs) == 0)
                        have = 1;
                }
                if (have)
                    err = la_load_elf_ext4(bb, &root, &entry, &phdr_va,
                                           &phnum, &phent, &brk_end,
                                           &at_base, &at_entry);
            }
            if (err != 0) {
                /* 串口直接留一行，runner 的 stdout 丢了也能定位 */
                uart_puts("[exec] fail ");
                uart_puts(rpath);
                uart_puts(" err=");
                uart_puthex((uint64)(-err));
                uart_puts("\n");
                return err;
            }
        }
    }

    /* /glibc/xxx 或 /musl/xxx：动态链接器之后打开的 /lib/... 需要映射 */
    fs_la_set_root(rpath);

    old_root = procs[current].root;
    procs[current].root = root;
    fs_la_set_brk(brk_end);
    {
        uint64 sp = build_user_stack(root, entry, phdr_va, phnum, phent,
                                     at_base, at_entry, xargs, xargc,
                                     envbuf, envc);

        csr_write(CSR_PGDL, root);
        csr_write(CSR_PGDH, 0);
        __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory");
        la_tlb_prefill_kernel();

        if (old_root && old_root != root)
            la_free_user_root(old_root, current);

        for (i = 0; i < TF_BYTES / 8; i++)
            tf[i] = 0;
        tf[TF_ERA] = entry;
        tf[TF_PRMD] = 0x17;           /* PLV3 | IE | PG */
        tf[TF_SP] = sp;
    }
    fs_la_on_exec();
    proc_clear_handlers();            /* exec 复位自定义 handler，mask 保留 */
    return 0;
}

/* raw 是 wait4 原始状态字：正常退出 (code<<8)，信号死亡 sig|0x80 */
static void proc_do_exit(volatile uint64 *tf, int raw)
{
    int pp;

    (void)tf;
    fs_la_on_exit();

    /* 1 号进程（init / 内置 runner）退出 = 全部测试跑完，关机 */
    if (procs[current].pid == 1)
        la_poweroff();

    procs[current].state = P_ZOMBIE;
    procs[current].status = raw;

    pp = pid_index(procs[current].parent);
    if (pp >= 0 && procs[pp].state == P_BLOCKED &&
        (procs[pp].wait_pid == 0 ||
         procs[pp].wait_pid == procs[current].pid)) {
        if (procs[pp].block_sigwait) {
            /*
             * 父进程阻塞在 rt_sigtimedwait：不能动 trapframe 的 A0
             * （重跑 ecall 还需要原 set 指针），也不能把子进程直接
             * 收掉（后面的 wait4 需要读退出状态）。保留 P_ZOMBIE，
             * 唤醒父进程重试 sigtimedwait 看到僵尸返回 SIGCHLD。
             */
            procs[pp].block_sigwait = 0;
            procs[pp].state = P_READY;
        } else if (procs[pp].block_wait) {
            volatile uint64 *ptf = tf_slot(pp);

            ptf[TF_A0] = (uint64)procs[current].pid;
            if (procs[pp].wait_uptr) {
                /*
                 * 此时 la_pgd_root 还是退出子进程的地址空间。wait4 的
                 * status 必须写进父进程的栈，否则只有子进程那份 fork
                 * 拷贝被改到，父进程读到的仍是栈上的旧值，waitpid 判定
                 * 失败。临时切到父进程的页表根再写。
                 */
                uint64 save_root = la_pgd_root;

                la_pgd_root = procs[pp].root;
                la_put_user(procs[pp].wait_uptr,
                            (uint64)procs[current].status, 4);
                la_pgd_root = save_root;
            }
            procs[pp].wait_uptr = 0;
            procs[pp].wait_pid = 0;
            procs[pp].block_wait = 0;
            procs[pp].state = P_READY;
            procs[current].state = P_FREE;
        }
    }
    /* SIGCHLD 只在父进程装了 handler 时才排队：常驻 SIGCHLD pending
     * 会打乱 busybox ash 的作业控制/等待逻辑（本地 busybox 组卡死）。 */
    if (pp >= 0 && procs[pp].sighand[17] > 1)
        procs[pp].pending |= 1UL << 16;

    /*
     * 子进程 reparent 到 1 号进程（Linux 语义）：LTP 用例经常
     * fork 后自己先退出，如果子进程一直挂着“已死父进程”的 pid，
     * 退出后没人 wait 会永久占一个进程槽。
     */
    for (int k = 1; k < MAX_PROCS; k++)
        if (procs[k].state != P_FREE &&
            procs[k].parent == procs[current].pid)
            procs[k].parent = 1;

    /* 归还退出进程的用户页和页表，否则每次 exec/fork 都会永久
     * 泄漏一份地址空间，跑满测试组之前就把 1GB PMM 耗尽。 */
    {
        uint64 r = procs[current].root;

        procs[current].root = 0;
        if (r)
            la_free_user_root(r, current);
    }

    /* 切换后必须返回，让 trap.S 用新的 tf ertn；
     * 不能在这里 idle，否则 CPU 会停住而不是进入下一个进程。 */
    proc_schedule();
}

void proc_exit(volatile uint64 *tf, int status)
{
    proc_do_exit(tf, (status & 0xff) << 8);
}

/*
 * 进程被信号杀死（abort() 的 SIGABRT 等）：wait4 的原始状态字是
 * sig | 0x80（WCOREDUMP）。abort01 要 WIFSIGNALED + WTERMSIG==SIGIOT
 * + core，普通 exit(139) 过不了。
 */
void proc_self_signal(volatile uint64 *tf, int sig)
{
    int core = (sig == 4 || sig == 6 || sig == 7 || sig == 8 || sig == 11);

    proc_do_exit(tf, (sig & 0x7f) | (core ? 0x80 : 0));
}

/* 返回 pid、-ECHILD，或 WAIT_BLOCK 表示已标记 BLOCKED、调用者负责调度 */
int proc_wait(volatile uint64 *tf, int pid, uint64 uptr, int options)
{
    int i, has_child = 0;

    (void)tf;
    for (i = 1; i < MAX_PROCS; i++) {
        if (procs[i].state == P_ZOMBIE &&
            procs[i].parent == procs[current].pid &&
            (pid <= 0 || procs[i].pid == pid)) {
            int c = procs[i].pid;
            int st = procs[i].status;

            procs[i].state = P_FREE;
            if (uptr)
                la_put_user(uptr, (uint64)st, 4);
            return c;
        }
    }
    for (i = 1; i < MAX_PROCS; i++)
        if (procs[i].state != P_FREE && procs[i].parent == procs[current].pid)
            has_child = 1;
    if (!has_child)
        return -10;                    /* ECHILD */
    if (options & 1)                    /* WNOHANG：没有可回收的子进程 */
        return 0;
    procs[current].state = P_BLOCKED;
    procs[current].wait_uptr = uptr;
    procs[current].wait_pid = pid > 0 ? pid : 0;
    procs[current].block_wait = 1;
    return 0x7fff;                     /* WAIT_BLOCK */
}

int proc_getpid(void)
{
    return procs[current].pid;
}

int proc_getppid(void)
{
    return procs[current].parent;
}

/* ---------------- 进程凭据（setuid/setgid 家族） ---------------- */
#define CRED_NONE 0xffffffffU

uint32 proc_uid(void)  { return procs[current].uid; }
uint32 proc_euid(void) { return procs[current].euid; }
uint32 proc_suid(void) { return procs[current].suid; }
uint32 proc_gid(void)  { return procs[current].gid; }
uint32 proc_egid(void) { return procs[current].egid; }
uint32 proc_sgid(void) { return procs[current].sgid; }

static int uid_allowed(uint32 u)
{
    return u == procs[current].uid || u == procs[current].euid ||
           u == procs[current].suid;
}

static int gid_allowed(uint32 g)
{
    return g == procs[current].gid || g == procs[current].egid ||
           g == procs[current].sgid;
}

int proc_setuid(uint32 u)
{
    if (procs[current].euid != 0 && u != CRED_NONE &&
        !uid_allowed(u))
        return -1;
    procs[current].uid = procs[current].euid = procs[current].suid = u;
    return 0;
}

int proc_setgid(uint32 g)
{
    if (procs[current].euid != 0 && g != CRED_NONE &&
        !gid_allowed(g))
        return -1;
    procs[current].gid = procs[current].egid = procs[current].sgid = g;
    return 0;
}

int proc_setresuid(uint32 r, uint32 e, uint32 s)
{
    if (procs[current].euid != 0) {
        if (r != CRED_NONE && !uid_allowed(r))
            return -1;
        if (e != CRED_NONE && !uid_allowed(e))
            return -1;
        if (s != CRED_NONE && !uid_allowed(s))
            return -1;
    }
    if (r != CRED_NONE) procs[current].uid = r;
    if (e != CRED_NONE) procs[current].euid = e;
    if (s != CRED_NONE) procs[current].suid = s;
    return 0;
}

int proc_setresgid(uint32 r, uint32 e, uint32 s)
{
    if (procs[current].euid != 0) {
        if (r != CRED_NONE && !gid_allowed(r))
            return -1;
        if (e != CRED_NONE && !gid_allowed(e))
            return -1;
        if (s != CRED_NONE && !gid_allowed(s))
            return -1;
    }
    if (r != CRED_NONE) procs[current].gid = r;
    if (e != CRED_NONE) procs[current].egid = e;
    if (s != CRED_NONE) procs[current].sgid = s;
    return 0;
}

int proc_setreuid(uint32 r, uint32 e)
{
    int rv;
    uint32 old_e = procs[current].euid;

    if (procs[current].euid != 0) {
        if (r != CRED_NONE && r != procs[current].uid && r != old_e)
            return -1;
        if (e != CRED_NONE && !uid_allowed(e))
            return -1;
    }
    if (r != CRED_NONE) procs[current].uid = r;
    if (e != CRED_NONE) {
        procs[current].euid = e;
        procs[current].suid = e;
    }
    rv = 0;
    return rv;
}

int proc_setregid(uint32 r, uint32 e)
{
    uint32 old_e = procs[current].egid;

    if (procs[current].euid != 0) {
        if (r != CRED_NONE && r != procs[current].gid && r != old_e)
            return -1;
        if (e != CRED_NONE && !gid_allowed(e))
            return -1;
    }
    if (r != CRED_NONE) procs[current].gid = r;
    if (e != CRED_NONE) {
        procs[current].egid = e;
        procs[current].sgid = e;
    }
    return 0;
}

/* rt_sigprocmask / rt_sigaction 的每进程状态（内核不投递信号，但
 * glibc 的 sigsetjmp 正确性依赖屏蔽字的读写） */
uint64 proc_sigmask(void)
{
    return procs[current].sigmask;
}

void proc_set_sigmask(uint64 m)
{
    procs[current].sigmask = m;
}

uint64 proc_sighand(int sig)
{
    if (sig < 0 || sig >= 65)
        return 0;
    return procs[current].sighand[sig];
}

void proc_set_sighand(int sig, uint64 h)
{
    if (sig < 0 || sig >= 65)
        return;
    procs[current].sighand[sig] = h;
}

/* ---------------- 信号 pending / 定时器状态 ---------------- */

void proc_signal_self(int sig)
{
    if (sig > 0 && sig < 65)
        procs[current].pending |= 1UL << (sig - 1);
}

uint64 proc_pending(void)
{
    return procs[current].pending;
}

void proc_clear_pending(int sig)
{
    if (sig > 0 && sig < 65)
        procs[current].pending &= ~(1UL << (sig - 1));
}

uint64 proc_sigrest(int sig)
{
    return (sig > 0 && sig < 65) ? procs[current].sigrest[sig] : 0;
}

uint64 proc_sigflags(int sig)
{
    return (sig > 0 && sig < 65) ? procs[current].sigflags[sig] : 0;
}

uint64 proc_sigamask(int sig)
{
    return (sig > 0 && sig < 65) ? procs[current].sigamask[sig] : 0;
}

void proc_set_sigrest(int sig, uint64 v)
{
    if (sig > 0 && sig < 65)
        procs[current].sigrest[sig] = v;
}

void proc_set_sigflags(int sig, uint64 v)
{
    if (sig > 0 && sig < 65)
        procs[current].sigflags[sig] = v;
}

void proc_set_sigamask(int sig, uint64 v)
{
    if (sig > 0 && sig < 65)
        procs[current].sigamask[sig] = v;
}

void proc_itimer_get(uint64 *dl, uint64 *iv)
{
    *dl = procs[current].it_deadline;
    *iv = procs[current].it_interval;
}

void proc_itimer_set(uint64 dl, uint64 iv)
{
    procs[current].it_deadline = dl;
    procs[current].it_interval = iv;
}

/* 定时器中断里对所有进程检查 ITIMER_REAL，到期投递 SIGALRM（14） */
void proc_timer_tick(uint64 now)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        if (procs[i].state == P_FREE || !procs[i].it_deadline)
            continue;
        if (now >= procs[i].it_deadline) {
            procs[i].pending |= 1UL << 13;
            if (procs[i].it_interval)
                procs[i].it_deadline += procs[i].it_interval;
            else
                procs[i].it_deadline = 0;
        }
    }
}

/* exec 后自定义 handler 复位（mask 保留），Linux 语义 */
void proc_clear_handlers(void)
{
    for (int h = 1; h < 65; h++) {
        procs[current].sighand[h] = 0;
        procs[current].sigrest[h] = 0;
        procs[current].sigflags[h] = 0;
        procs[current].sigamask[h] = 0;
    }
}
