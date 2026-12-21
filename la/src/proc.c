#include "la.h"
#include "ext4.h"
#include "string.h"

#define MAX_PROCS LA_MAX_PROCS
#define TF_BASE   TRAP_CTX_ADDR   /* 进程 0 的 trapframe；后续每 0x200 一个 */
#define TF_STRIDE 0x200UL

enum { P_FREE, P_READY, P_RUNNING, P_BLOCKED, P_ZOMBIE };

#define LA_MAX_PTIMERS 8
struct la_ptimer {
    int used;
    int active;
    int signo;
    int target_pid;
    uint64 interval;
    uint64 expire;
    uint32 overrun;
};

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
    int pend_si_pid[65];               /* 该信号 siginfo.si_pid */
    int pend_si_code[65];              /* 该信号 siginfo.si_code */
    uint64 pend_si_value[65];          /* 该信号 siginfo.si_value */
    uint64 sighand[65];                /* rt_sigaction 的 handler 指针 */
    uint64 sigrest[65];                /* sa_restorer（sigreturn 跳板） */
    uint64 sigflags[65];               /* sa_flags */
    uint64 sigamask[65];               /* sa_mask（暂存） */
    uint64 it_deadline;                /* setitimer(ITIMER_REAL) 到期 tick */
    uint64 it_interval;
    uint64 block_deadline;             /* poll/pselect6 超时（rdtime tick） */

    /* ---- 线程 / futex / TLS ---- */
    int tgid;                          /* 线程组号（leader pid；getpid 返回它） */
    int leader_idx;                    /* 共享 fs/vm/timer 状态的槽位（leader） */
    uint64 clear_tid;                  /* set_tid_address / CLONE_CHILD_CLEARTID */
    int futex_state;                   /* 0=未等待 1=阻塞中 2=已有返回值 */
    long futex_ret;                    /* futex_state=2 时的返回值 */
    uint64 futex_va;                   /* futex 用户虚址（key 按当前 PTE 动态算） */
    uint64 futex_deadline;             /* 绝对超时（rdtime tick），0=无限 */
    uint32 futex_bitset;
    uint64 robust_head;
    uint64 robust_len;
    int group_released;                /* leader 的 root/fd 已经回收过 */
    int vfork_waiter;                  /* CLONE_VFORK：等待子 exec/exit 的父槽位 */
    struct la_ptimer ptim[LA_MAX_PTIMERS];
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

static uint64 proc_rdtime(void);
static void terminate_group(int li, int raw);
static void free_thread_slot(int i);
static void vfork_wake(int idx)
{
    int w;

    if (idx < 0 || idx >= MAX_PROCS)
        return;
    w = procs[idx].vfork_waiter;
    procs[idx].vfork_waiter = -1;
    if (w >= 0 && w < MAX_PROCS && procs[w].state == P_BLOCKED) {
        procs[w].state = P_READY;
        procs[w].block_wait = 0;
        procs[w].block_sigwait = 0;
    }
}

static void release_group_resources(int li);
static void reparent_children_of_group(int tgid);
static void notify_parent_group_exit(int li);
static void group_exit_raw(volatile uint64 *tf, int raw);
static void vfork_wake(int idx);

int proc_owner_index(void)
{
    int li = procs[current].leader_idx;

    if (li < 0 || li >= MAX_PROCS)
        return current;
    return li;
}

static int leader_of_tgid(int tgid)
{
    for (int i = 0; i < MAX_PROCS; i++)
        if (procs[i].state != P_FREE && procs[i].pid == tgid &&
            procs[i].tgid == tgid)
            return i;
    return -1;
}

/* 线程组是否还有活跃线程（leader 变僵尸但其它线程还活着也算活着） */
static int group_has_live_threads(int tgid)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        if (procs[i].state == P_FREE || procs[i].tgid != tgid)
            continue;
        if (procs[i].state != P_ZOMBIE)
            return 1;
    }
    return 0;
}

static int root_used_by_others(int self, uint64 root)
{
    if (!root)
        return 0;
    for (int i = 0; i < MAX_PROCS; i++) {
        if (i == self || procs[i].state == P_FREE)
            continue;
        if (procs[i].root == root)
            return 1;
    }
    return 0;
}

/*
 * futex key 按等待者/唤醒者各自当前页表翻译后的物理字地址计算。
 * 之前缓存进入等待时的物理地址，若该页是 fork 后的 COW 页，用户
 * 写触发复制换页后 PTE 指向新页，等待者记录的旧 PA 就再也匹配
 * 不上唤醒；改成每次动态翻译即可同时兼容 COW 和 MAP_SHARED。
 */
static uint64 futex_key_of(int idx, uint64 va)
{
    uint64 pte;

    if (idx < 0 || idx >= MAX_PROCS)
        return 0;
    pte = la_pte_lookup(procs[idx].root, va & ~3ULL);
    if (!(pte & PTE_V))
        return 0;
    return ((pte & PTE_PA_MASK) | (va & (PAGE_SIZE - 1))) & ~3ULL;
}

static int futex_wake_key(uint64 key, int n, uint32 bits)
{
    int woke = 0;

    if (n <= 0 || !key)
        return 0;
    for (int i = 0; i < MAX_PROCS && woke < n; i++) {
        if (procs[i].state != P_BLOCKED || procs[i].futex_state != 1)
            continue;
        if (futex_key_of(i, procs[i].futex_va) != key)
            continue;
        if (!(procs[i].futex_bitset & bits))
            continue;
        procs[i].futex_state = 2;
        procs[i].futex_ret = 0;
        procs[i].futex_deadline = 0;
        procs[i].block_deadline = 0;
        procs[i].state = P_READY;
        woke++;
    }
    return woke;
}

/*
 * robust mutex：线程退出时遍历 set_robust_list 注册的链表，把仍由
 * 本线程持有的锁字改成 FUTEX_OWNER_DIED 并唤醒等待者。链表/锁都在
 * 用户内存里，按该线程的根页表访问（失败时直接跳过）。
 */
static void robust_release_one(int idx, uint64 node, int64 futex_off)
{
    uint64 uaddr;
    uint64 uval;

    if (!node)
        return;
    uaddr = (uint64)((int64)node + futex_off);
    if (!la_user_ok(uaddr))
        return;
    uval = la_get_user(uaddr, 4);
    if ((uint32)(uval & 0x3fffffffU) != (uint32)procs[idx].pid)
        return;
    {
        uint32 nval = (uint32)(uval & 0x80000000U) | 0x40000000U;
        uint64 key;

        la_put_user(uaddr, nval, 4);
        key = futex_key_of(idx, uaddr);
        if (key)
            futex_wake_key(key, 1, 0xffffffffU);
    }
}

static void robust_cleanup_thread(int idx)
{
    struct proc *p;
    uint64 save, head, entry, pend;
    int64 futex_off;
    int limit = 0;

    if (idx < 0 || idx >= MAX_PROCS)
        return;
    p = &procs[idx];
    if (!p->robust_head || !p->root)
        return;
    save = la_pgd_root;
    la_pgd_root = p->root;
    head = p->robust_head;
    if (!la_user_ok(head) || !la_user_ok(head + 8)) {
        la_pgd_root = save;
        return;
    }
    futex_off = (int64)la_get_user(head + 8, 8);
    entry = la_get_user(head, 8);
    pend = la_user_ok(head + 16) ? la_get_user(head + 16, 8) : 0;
    while (entry && entry != head && limit++ < 1024) {
        uint64 next = la_get_user(entry, 8);

        robust_release_one(idx, entry, futex_off);
        if (entry == pend)
            pend = 0;
        if (!next || next == entry)
            break;
        entry = next;
    }
    if (pend)
        robust_release_one(idx, pend, futex_off);
    la_pgd_root = save;
}

/* 线程退出清 clear_child_tid 并 futex 唤醒等待它的 pthread_join */
static void clear_tid_for(int idx)
{
    struct proc *p = &procs[idx];
    uint64 va;
    uint64 save;
    uint64 pa;

    if (idx < 0 || idx >= MAX_PROCS || !p->clear_tid)
        return;
    va = p->clear_tid;
    p->clear_tid = 0;
    save = la_pgd_root;
    if (p->root)
        la_pgd_root = p->root;
    la_put_user(va, 0, 4);
    pa = la_va_to_pa(va) & ~3ULL;
    la_pgd_root = save;
    if (pa)
        futex_wake_key(pa, 1, 0xffffffffU);
}

void proc_init(uint64 root, uint64 entry)
{
    int i;

    (void)entry;
    for (i = 0; i < MAX_PROCS; i++) {
        procs[i].state = P_FREE;
        procs[i].pid = 0;
        procs[i].vfork_waiter = -1;
        for (int k = 0; k < LA_MAX_PTIMERS; k++) {
            procs[i].ptim[k].used = 0;
            procs[i].ptim[k].active = 0;
        }
    }
    procs[0].pid = 1;
    procs[0].state = P_RUNNING;
    procs[0].parent = 0;
    procs[0].root = root;
    procs[0].tgid = 1;
    procs[0].leader_idx = 0;
    procs[0].clear_tid = 0;
    procs[0].futex_state = 0;
    procs[0].futex_ret = 0;
    procs[0].futex_va = 0;
    procs[0].futex_deadline = 0;
    procs[0].futex_bitset = 0;
    procs[0].robust_head = 0;
    procs[0].robust_len = 0;
    procs[0].group_released = 0;
    procs[0].vfork_waiter = -1;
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
        if (procs[i].state == P_BLOCKED && !procs[i].block_wait &&
            procs[i].futex_state != 1)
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

/*
 * 测试用例被跑完后，把 runner（pid 1）之外的所有残留进程清掉并
 * 归还地址空间；否则用例留下的孤儿/daemon 会永久占着 PCB 槽和
 * 用户页，LTP 跑到后段就会 OOM。
 */
int proc_sweep_orphans(void)
{
    int count = 0;
    int my_tgid = procs[current].tgid;

    for (int guard = 0; guard < MAX_PROCS * 2; guard++) {
        int found = -1;

        for (int i = 1; i < MAX_PROCS; i++) {
            if (i == current || procs[i].state == P_FREE ||
                procs[i].pid <= 1 || procs[i].tgid == 1 ||
                procs[i].tgid == my_tgid)
                continue;
            found = i;
            break;
        }
        if (found < 0)
            break;
        {
            int tgid = procs[found].tgid;
            int li = procs[found].leader_idx;

            /* 先把 leader 资源还掉（需要 procs[li].root 还活着），
             * 再释放所有线程槽位；先 free_thread_slot(li) 会把 root
             * 清 0 导致整块地址空间泄漏。 */
            for (int j = 0; j < MAX_PROCS; j++) {
                if (procs[j].state == P_FREE || procs[j].tgid != tgid ||
                    j == current)
                    continue;
                robust_cleanup_thread(j);
                clear_tid_for(j);
            }
            release_group_resources(li);
            for (int j = 0; j < MAX_PROCS; j++) {
                if (procs[j].state == P_FREE || procs[j].tgid != tgid ||
                    j == current)
                    continue;
                free_thread_slot(j);
            }
            if (procs[li].state != P_FREE && li != current)
                free_thread_slot(li);
        }
        count++;
    }
    return count;
}

int proc_has_zombie_child(void)
{
    int my_tgid = procs[current].tgid;

    for (int i = 0; i < MAX_PROCS; i++) {
        if (procs[i].state == P_ZOMBIE &&
            procs[i].pid == procs[i].tgid &&
            procs[i].parent == my_tgid &&
            !group_has_live_threads(procs[i].tgid))
            return 1;
    }
    return 0;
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

/* 终止另一个线程组（不是当前进程组），reparent/通知父进程 */
static void terminate_group(int li, int raw)
{
    int tgid = procs[li].tgid;

    for (int j = 0; j < MAX_PROCS; j++) {
        if (procs[j].state == P_FREE || procs[j].tgid != tgid ||
            j == li)
            continue;
        robust_cleanup_thread(j);
        clear_tid_for(j);
        free_thread_slot(j);
    }
    robust_cleanup_thread(li);
    procs[li].state = P_ZOMBIE;
    procs[li].status = raw;
    reparent_children_of_group(tgid);
    release_group_resources(li);
    notify_parent_group_exit(li);
}

static int proc_kill_slot(volatile uint64 *tf, int i, int sig, int si_code)
{
    int core;

    if (i < 0 || i >= MAX_PROCS || procs[i].state == P_FREE)
        return -3;
    if (sig <= 0 || sig >= 65)
        return sig == 0 ? 0 : -22;

    /* 目标装了 handler：排队，返回用户态时投递（SIGKILL 除外） */
    if (sig != 9 && procs[i].sighand[sig] > 1) {
        uint64 bit = 1ULL << (sig - 1);

        procs[i].pending |= bit;
        procs[i].pend_si_code[sig] = si_code;
        procs[i].pend_si_pid[sig] = procs[current].tgid;
        if (procs[i].state == P_BLOCKED &&
            !(procs[i].sigmask & bit)) {
            if (procs[i].futex_state == 1) {
                procs[i].futex_state = 2;
                procs[i].futex_ret = -4;       /* EINTR */
                procs[i].futex_deadline = 0;
                procs[i].block_deadline = 0;
            }
            procs[i].wait_uptr = 0;
            procs[i].wait_pid = 0;
            procs[i].block_wait = 0;
            procs[i].block_sigwait = 0;
            procs[i].state = P_READY;
        }
        return 0;
    }
    if (!proc_sig_fatal(sig))
        return 0;                      /* 默认忽略（SIGCHLD/SIGURG/...） */

    core = (sig == 4 || sig == 6 || sig == 7 || sig == 8 || sig == 11);
    {
        int raw = (sig & 0x7f) | (core ? 0x80 : 0);

        if (procs[i].tgid == procs[current].tgid) {
            group_exit_raw(tf, raw);   /* 发给自己的线程组：整体退出 */
            return 0;
        }
        terminate_group(procs[i].leader_idx, raw);
        return 0;
    }
}

int proc_kill(volatile uint64 *tf, int pid, int sig)
{
    int i;

    if (pid <= 0)
        return 0;
    i = pid_index(pid);
    if (i < 0)
        return -3;                     /* ESRCH */
    return proc_kill_slot(tf, i, sig, 0);       /* kill(): SI_USER */
}

int proc_kill_tid(volatile uint64 *tf, int tgid, int tid, int sig)
{
    int i;

    if (tid <= 0)
        return -3;
    i = pid_index(tid);
    if (i < 0)
        return -3;
    if (tgid > 0 && procs[i].tgid != tgid)
        return -3;
    return proc_kill_slot(tf, i, sig, -6);      /* tgkill/tkill: SI_TKILL */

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
        /* sigtimedwait 等的是 pending 集合里的信号（通常已屏蔽），
         * 不能按 ~sigmask 过滤，否则定时器/线程信号永远等不到。 */
        if (procs[i].block_sigwait && procs[i].pending) {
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
            if (procs[i].futex_state == 1) {
                procs[i].futex_state = 2;
                procs[i].futex_ret = -4;       /* EINTR */
                procs[i].futex_deadline = 0;
                procs[i].block_deadline = 0;
            }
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
        {
            uint64 now = proc_rdtime();

            proc_posix_timer_expire(now);
            proc_timer_tick(now);
            proc_wake_expired(now);
            la_watchdog_poll(now);
        }
    }
}

#define CL_VM             0x00000100UL
#define CL_FS             0x00000200UL
#define CL_FILES          0x00000400UL
#define CL_SIGHAND        0x00000800UL
#define CL_THREAD         0x00010000UL
#define CL_SETTLS         0x00080000UL
#define CL_PARENT_SETTID  0x00100000UL
#define CL_CHILD_CLEARTID 0x00200000UL
#define CL_CHILD_SETTID   0x01000000UL

int proc_clone(volatile uint64 *tf, uint64 flags, uint64 stack,
               uint64 ptid, uint64 ctid, uint64 tls)
{
    struct proc *parent = &procs[current];
    struct proc *c;
    int i, pid;
    int is_thread = (flags & CL_THREAD) != 0;
    int share_vm = (flags & CL_VM) != 0;
    int parent_owner = parent->leader_idx;
    uint64 root;

    if (is_thread && (!share_vm || !(flags & CL_SIGHAND)))
        return -22;                    /* EINVAL：CLONE_THREAD 需 CLONE_VM|SIGHAND */

    for (i = 1; i < MAX_PROCS; i++)
        if (procs[i].state == P_FREE)
            break;
    if (i == MAX_PROCS)
        return -12;                    /* EAGAIN/ENOMEM */

    pid = next_pid++;
    c = &procs[i];
    c->pid = pid;
    c->state = P_READY;
    c->status = 0;
    c->uid = parent->uid;
    c->euid = parent->euid;
    c->suid = parent->suid;
    c->gid = parent->gid;
    c->egid = parent->egid;
    c->sgid = parent->sgid;
    c->sigmask = parent->sigmask;
    c->pending = 0;
    c->it_deadline = 0;
    c->it_interval = 0;
    c->block_deadline = 0;
    c->wait_uptr = 0;
    c->wait_pid = 0;
    c->block_wait = 0;
    c->block_sigwait = 0;
    c->clear_tid = 0;
    c->futex_state = 0;
    c->futex_ret = 0;
    c->futex_va = 0;
    c->futex_deadline = 0;
    c->futex_bitset = 0;
    c->robust_head = 0;
    c->robust_len = 0;
    c->group_released = 0;
    c->vfork_waiter = -1;
    for (int k = 0; k < LA_MAX_PTIMERS; k++) {
        c->ptim[k].used = 0;
        c->ptim[k].active = 0;
        c->ptim[k].overrun = 0;
    }
    for (int h = 0; h < 65; h++) {
        c->sighand[h] = parent->sighand[h];
        c->sigrest[h] = parent->sigrest[h];
        c->sigflags[h] = parent->sigflags[h];
        c->sigamask[h] = parent->sigamask[h];
    }

    if (is_thread) {
        /*
         * pthread 线程：共享 VM root、fd 表、cwd、brk/mmap 状态，
         * 全部通过 leader_idx 访问；不复制任何页表或 fd。
         */
        c->tgid = parent->tgid;
        c->leader_idx = parent->leader_idx;
        c->parent = procs[parent->leader_idx].parent;
        root = parent->root;
    } else {
        c->tgid = pid;
        c->leader_idx = i;
        c->parent = parent->tgid;
        if (share_vm) {
            root = parent->root;
        } else {
            root = la_vm_copy_root(parent->root);
        }
        fs_la_after_fork(parent_owner, i);
        la_vm_inherit_shared(parent_owner, i);
        la_vm_inherit_lazy(parent_owner, i);
    }
    c->root = root;

    if ((flags & CL_CHILD_CLEARTID) && ctid)
        c->clear_tid = ctid;

    {
        volatile uint64 *ctf = tf_slot(i);
        int k;

        for (k = 0; k < TF_BYTES / 8; k++)
            ctf[k] = tf[k];
        ctf[TF_A0] = 0;
        if (stack)
            ctf[TF_SP] = stack;
        if (flags & CL_SETTLS)
            ctf[2] = tls;              /* 保存的用户 $tp（trap.S offset 16） */
        /* 子进程从 clone 返回，也要跳过 ecall */
        ctf[TF_ERA] += 4;
    }

    /* CLONE_PARENT_SETTID：父进程给的地址写子 tid */
    if ((flags & CL_PARENT_SETTID) && ptid) {
        if (la_user_ok(ptid))
            la_put_user(ptid, (uint64)pid, 4);
    }
    /* CLONE_CHILD_SETTID：子进程地址空间里写自己的 tid */
    if ((flags & CL_CHILD_SETTID) && ctid) {
        uint64 save = la_pgd_root;

        if (c->root)
            la_pgd_root = c->root;
        if (la_user_ok(ctid))
            la_put_user(ctid, (uint64)pid, 4);
        la_pgd_root = save;
    }

    if ((flags & 0x4000UL) && !is_thread) {   /* CLONE_VFORK */
        /*
         * vfork：父进程阻塞到子进程 exec 或 exit。子进程与父共享
         * 同一页表根，父被挂起期间不会并发使用栈；子 exec 时不能
         * 释放这个共享 root（见 proc_exec 的 root_used_by_others）。
         */
        c->vfork_waiter = current;
        parent->state = P_BLOCKED;
    }
    tf[TF_A0] = (uint64)pid;
    return 0;
}

int proc_fork(volatile uint64 *tf, uint64 stack)
{
    return proc_clone(tf, 17, stack, 0, 0, 0);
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
                    int have = 0, k, na = 0;

                    if (fs_la_busybox_for(rpath, bb, (int)sizeof(bb)))
                        have = 1;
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
            /*
             * /bin/<applet>（以及变体根下的 /glibc/bin/cat、/usr/bin/tr）
             * 在只读盘上没有真实文件：回退到 busybox 多调用二进制，
             * argv[0] 保留 applet 名，busybox 会按 basename 分派。
             */
            char bb[160];

            if (fs_la_is_applet(rpath) &&
                fs_la_busybox_for(rpath, bb, (int)sizeof(bb))) {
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

        vfork_wake(current);
        if (old_root && old_root != root &&
            !root_used_by_others(current, old_root))
            la_free_user_root(old_root, proc_owner_index());

        for (i = 0; i < TF_BYTES / 8; i++)
            tf[i] = 0;
        tf[TF_ERA] = entry;
        tf[TF_PRMD] = 0x17;           /* PLV3 | IE | PG */
        tf[TF_SP] = sp;
    }
    fs_la_on_exec();
    proc_clear_handlers();            /* exec 复位自定义 handler，mask 保留 */
    procs[current].clear_tid = 0;
    procs[current].robust_head = 0;
    procs[current].robust_len = 0;
    for (int k = 0; k < LA_MAX_PTIMERS; k++) {
        procs[current].ptim[k].used = 0;
        procs[current].ptim[k].active = 0;
    }
    return 0;
}

/* raw 是 wait4 原始状态字：正常退出 (code<<8)，信号死亡 sig|0x80 */

static void release_group_resources(int li)
{
    uint64 r;

    if (li < 0 || li >= MAX_PROCS || procs[li].group_released)
        return;
    vfork_wake(li);
    procs[li].group_released = 1;
    r = procs[li].root;
    procs[li].root = 0;
    for (int i = 0; i < MAX_PROCS; i++) {
        if (procs[i].state != P_FREE && procs[i].leader_idx == li &&
            procs[i].root == r)
            procs[i].root = 0;
    }
    if (r && !root_used_by_others(li, r))
        la_free_user_root(r, li);
    la_vm_clear_lazy_owner(li);
    fs_la_close_owner(li);
}

static void reparent_children_of_group(int tgid)
{
    for (int k = 1; k < MAX_PROCS; k++) {
        if (procs[k].state != P_FREE && procs[k].parent == tgid &&
            procs[k].tgid != tgid)
            procs[k].parent = 1;
    }
}

/* 进程组最后一个线程退出后唤醒父进程的 wait4 / sigtimedwait */
static void notify_parent_group_exit(int li)
{
    int ppid = procs[li].parent;
    int died_pid = procs[li].pid;

    if (ppid <= 0)
        return;
    for (int i = 0; i < MAX_PROCS; i++) {
        if (procs[i].state == P_FREE || procs[i].tgid != ppid)
            continue;
        if (procs[i].state == P_BLOCKED &&
            (procs[i].wait_pid == 0 || procs[i].wait_pid == died_pid)) {
            if (procs[i].block_sigwait) {
                procs[i].block_sigwait = 0;
                procs[i].state = P_READY;
            } else if (procs[i].block_wait) {
                procs[i].wait_uptr = 0;
                procs[i].wait_pid = 0;
                procs[i].block_wait = 0;
                procs[i].state = P_READY;
            }
        }
    }
    {
        int pl = leader_of_tgid(ppid);

        if (pl >= 0 && procs[pl].sighand[17] > 1) {
            procs[pl].pending |= 1UL << 16;
            procs[pl].pend_si_code[17] = 0;     /* SI_USER */
            procs[pl].pend_si_pid[17] = procs[li].tgid;
            procs[pl].pend_si_value[17] = 0;
        }
    }
}

/* leader 已变僵尸且线程组没有活线程时，回收地址空间/fd 并通知父进程 */
static void finalize_leader_if_done(int li)
{
    int tgid;

    if (li < 0 || li >= MAX_PROCS || procs[li].state != P_ZOMBIE)
        return;
    tgid = procs[li].tgid;
    if (group_has_live_threads(tgid))
        return;
    reparent_children_of_group(tgid);
    release_group_resources(li);
    notify_parent_group_exit(li);
}

static void free_thread_slot(int i)
{
    procs[i].state = P_FREE;
    procs[i].pid = 0;
    procs[i].tgid = 0;
    procs[i].leader_idx = i;
    procs[i].root = 0;
    procs[i].status = 0;
    procs[i].pending = 0;
    procs[i].clear_tid = 0;
    procs[i].futex_state = 0;
    procs[i].futex_ret = 0;
    procs[i].futex_deadline = 0;
    procs[i].block_deadline = 0;
    procs[i].wait_uptr = 0;
    procs[i].wait_pid = 0;
    procs[i].block_wait = 0;
    procs[i].block_sigwait = 0;
    procs[i].it_deadline = 0;
    procs[i].it_interval = 0;
    procs[i].robust_head = 0;
    procs[i].robust_len = 0;
    procs[i].group_released = 0;
    procs[i].vfork_waiter = -1;
    for (int k = 0; k < LA_MAX_PTIMERS; k++) {
        procs[i].ptim[k].used = 0;
        procs[i].ptim[k].active = 0;
        procs[i].ptim[k].overrun = 0;
    }
}

/* SYS_exit：只退出当前线程；线程组最后一个线程退出时才释放进程资源 */
void proc_exit(volatile uint64 *tf, int status)
{
    int ci = current;
    int li = procs[ci].leader_idx;
    int tgid = procs[ci].tgid;
    int raw = (status & 0xff) << 8;

    (void)tf;
    robust_cleanup_thread(ci);
    clear_tid_for(ci);

    /* 1 号进程（init / 内置 runner）退出 = 全部测试跑完，关机 */
    if (procs[li].pid == 1)
        la_poweroff();

    if (ci == li) {
        /* 主线程退出：保留 leader 槽位；其它线程还可能继续跑 */
        procs[ci].state = P_ZOMBIE;
        procs[ci].status = raw;
        finalize_leader_if_done(li);
    } else {
        /* 普通工作线程退出：只释放自己的槽位，不动共享 root/fd */
        free_thread_slot(ci);
        finalize_leader_if_done(li);
    }
    proc_schedule();
}

/* 退出整个线程组（exit_group / 致命信号 / 异常） */
static void group_exit_raw(volatile uint64 *tf, int raw)
{
    int li = procs[current].leader_idx;

    (void)tf;
    if (procs[li].pid == 1)
        la_poweroff();
    terminate_group(li, raw);
    proc_schedule();
}

void proc_exit_group(volatile uint64 *tf, int status)
{
    group_exit_raw(tf, (status & 0xff) << 8);
}

/*
 * 进程被信号杀死（abort() 的 SIGABRT 等）：wait4 的原始状态字是
 * sig | 0x80（WCOREDUMP）。整个线程组一起终止。
 */
void proc_self_signal(volatile uint64 *tf, int sig)
{
    int core = (sig == 4 || sig == 6 || sig == 7 || sig == 8 || sig == 11);

    group_exit_raw(tf, (sig & 0x7f) | (core ? 0x80 : 0));
}

void proc_fault_exit(volatile uint64 *tf, int code)
{
    group_exit_raw(tf, (code & 0xff) << 8);
}

/* 返回 pid、-ECHILD，或 WAIT_BLOCK 表示已标记 BLOCKED、调用者负责调度 */
int proc_wait(volatile uint64 *tf, int pid, uint64 uptr, int options)
{
    int i, has_child = 0;
    int my_tgid = procs[current].tgid;

    (void)tf;
    for (i = 1; i < MAX_PROCS; i++) {
        if (procs[i].state == P_ZOMBIE &&
            procs[i].pid == procs[i].tgid &&
            procs[i].parent == my_tgid &&
            (pid <= 0 || procs[i].pid == pid)) {
            int c;
            int st;

            if (group_has_live_threads(procs[i].tgid))
                continue;              /* leader 已 pthread_exit，还有线程活着 */
            c = procs[i].pid;
            st = procs[i].status;
            free_thread_slot(i);
            if (uptr)
                la_put_user(uptr, (uint64)st, 4);
            return c;
        }
    }
    for (i = 1; i < MAX_PROCS; i++) {
        if (procs[i].state != P_FREE &&
            procs[i].pid == procs[i].tgid &&
            procs[i].parent == my_tgid)
            has_child = 1;
    }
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
    return procs[current].tgid;
}

int proc_gettid(void)
{
    return procs[current].pid;
}

int proc_getppid(void)
{
    return procs[current].parent;
}

int proc_set_tid_address(uint64 addr)
{
    procs[current].clear_tid = addr;
    return procs[current].pid;
}

void proc_set_robust_list(uint64 head, uint64 len)
{
    procs[current].robust_head = head;
    procs[current].robust_len = len;
}

int proc_get_robust_list(int pid, uint64 head_uva, uint64 len_uva)
{
    int i = current;

    if (pid > 0) {
        i = pid_index(pid);
        if (i < 0)
            return -3;                 /* ESRCH */
    }
    if (!head_uva || !len_uva || !la_user_ok(head_uva) ||
        !la_user_ok(len_uva))
        return -14;
    la_put_user(head_uva, procs[i].robust_head, 8);
    la_put_user(len_uva, procs[i].robust_len, 8);
    return 0;
}

#define FUTEX_OP_WAIT         0
#define FUTEX_OP_WAKE         1
#define FUTEX_OP_REQUEUE      3
#define FUTEX_OP_CMP_REQUEUE  4
#define FUTEX_OP_WAIT_BITSET  9
#define FUTEX_OP_WAKE_BITSET  10

long proc_futex(uint64 uaddr, uint64 op_raw, uint32 val, uint64 timeout,
                uint64 uaddr2, uint32 val3)
{
    struct proc *p = &procs[current];
    int op = (int)(op_raw & 0x7f);
    uint64 now = proc_rdtime();

    if (op == FUTEX_OP_WAIT || op == FUTEX_OP_WAIT_BITSET) {
        uint32 bits = 0xffffffffU;
        uint64 deadline = 0;

        /* 重跑被唤醒的 FUTEX_WAIT：先看已有结果 */
        if (p->futex_state == 2) {
            long r = p->futex_ret;

            p->futex_state = 0;
            p->futex_ret = 0;
            p->futex_deadline = 0;
            p->block_deadline = 0;
            return r;
        }
        if (p->futex_state == 1) {
            if (p->futex_deadline && now >= p->futex_deadline) {
                p->futex_state = 0;
                p->futex_deadline = 0;
                p->block_deadline = 0;
                return -110;           /* ETIMEDOUT */
            }
            p->block_deadline = p->futex_deadline;
            return FUTEX_BLOCK;
        }
        if (uaddr & 3)
            return -22;
        if (!la_user_ok(uaddr))
            return -14;
        if ((uint32)la_get_user(uaddr, 4) != val)
            return -11;                /* EAGAIN */
        if (op == FUTEX_OP_WAIT_BITSET) {
            bits = val3;
            if (bits == 0)
                return -22;
        }
        if (timeout) {
            uint64 sec, nsec;

            if (!la_user_ok(timeout))
                return -14;
            sec = la_get_user(timeout, 8);
            nsec = la_get_user(timeout + 8, 8);
            if (nsec >= 1000000000ULL)
                return -22;
            if (op == FUTEX_OP_WAIT)
                deadline = now + sec * 100000000ULL + nsec / 10;
            else
                deadline = sec * 100000000ULL + nsec / 10;
            if (deadline <= now)
                return -110;
        }
        p->futex_state = 1;
        p->futex_ret = 0;
        p->futex_va = uaddr & ~3ULL;
        p->futex_bitset = bits;
        p->futex_deadline = deadline;
        p->block_deadline = deadline;
        return FUTEX_BLOCK;
    }

    if (op == FUTEX_OP_WAKE || op == FUTEX_OP_WAKE_BITSET) {
        uint32 bits = 0xffffffffU;
        uint64 pa;

        if (uaddr & 3)
            return -22;
        if (!la_user_ok(uaddr))
            return -14;
        if (op == FUTEX_OP_WAKE_BITSET) {
            bits = val3;
            if (bits == 0)
                return -22;
        }
        pa = futex_key_of(current, uaddr);
        return futex_wake_key(pa, (int)val, bits);
    }

    if (op == FUTEX_OP_REQUEUE || op == FUTEX_OP_CMP_REQUEUE) {
        int nrwake = (int)val;
        int nrreq = (int)timeout;
        uint64 pa, pa2;
        int woke, requeued = 0;

        if ((uaddr & 3) || (uaddr2 & 3))
            return -22;
        if (!la_user_ok(uaddr) || !la_user_ok(uaddr2))
            return -14;
        if (op == FUTEX_OP_CMP_REQUEUE &&
            (uint32)la_get_user(uaddr, 4) != val3)
            return -11;
        pa = futex_key_of(current, uaddr);
        pa2 = futex_key_of(current, uaddr2);
        woke = futex_wake_key(pa, nrwake, 0xffffffffU);
        for (int i = 0; i < MAX_PROCS && requeued < nrreq; i++) {
            if (procs[i].state == P_BLOCKED &&
                procs[i].futex_state == 1 &&
                futex_key_of(i, procs[i].futex_va) == pa) {
                procs[i].futex_va = uaddr2 & ~3ULL;
                (void)pa2;
                requeued++;
            }
        }
        return woke + requeued;
    }
    return -38;                        /* ENOSYS */
}

/* ---------------- POSIX 定时器（cyclictest） ---------------- */
#define TT_TIMER_ABSTIME 1
#define TT_SIGEV_THREAD_ID 4
#define TT_TICKS_PER_SEC  TIMER_HZ
#define TT_NS_PER_TICK   (1000000000ULL / TIMER_HZ)

static int tt_ts_to_ticks(uint64 uva, uint64 *out)
{
    uint64 sec, nsec;

    if (!uva || !la_user_ok(uva) || !la_user_ok(uva + 8))
        return -14;
    sec = la_get_user(uva, 8);
    nsec = la_get_user(uva + 8, 8);
    if ((int64)sec < 0 || (int64)nsec < 0 || nsec >= 1000000000ULL)
        return -22;
    *out = sec * TT_TICKS_PER_SEC + nsec / TT_NS_PER_TICK;
    return 0;
}

static void tt_ticks_to_ts(uint64 ticks, uint64 uva)
{
    if (!uva)
        return;
    la_put_user(uva, ticks / TT_TICKS_PER_SEC, 8);
    la_put_user(uva + 8, (ticks % TT_TICKS_PER_SEC) * TT_NS_PER_TICK, 8);
}

long proc_timer_create(int clockid, uint64 sev_uva, uint64 tid_uva)
{
    struct proc *p = &procs[current];
    int id, signo, notify, tid = 0;

    (void)clockid;
    if (!sev_uva || !tid_uva || !la_user_ok(sev_uva) ||
        !la_user_ok(tid_uva))
        return -14;
    for (id = 0; id < LA_MAX_PTIMERS; id++)
        if (!p->ptim[id].used)
            break;
    if (id == LA_MAX_PTIMERS)
        return -11;                    /* EAGAIN */
    signo = (int)la_get_user(sev_uva + 8, 4);
    notify = (int)la_get_user(sev_uva + 12, 4);
    if (notify & TT_SIGEV_THREAD_ID)
        tid = (int)la_get_user(sev_uva + 16, 4);
    if (signo <= 0 || signo > 64)
        return -22;
    p->ptim[id].used = 1;
    p->ptim[id].active = 0;
    p->ptim[id].signo = signo;
    p->ptim[id].target_pid = tid ? tid : p->pid;
    p->ptim[id].interval = 0;
    p->ptim[id].expire = 0;
    p->ptim[id].overrun = 0;
    la_put_user(tid_uva, (uint64)id, 4);
    return 0;
}

long proc_timer_settime(int id, int flags, uint64 new_uva, uint64 old_uva)
{
    struct proc *p = &procs[current];
    struct la_ptimer *t;
    uint64 iv = 0, val = 0, now;
    int e;

    if (id < 0 || id >= LA_MAX_PTIMERS || !new_uva)
        return -22;
    t = &p->ptim[id];
    if (!t->used)
        return -22;
    e = tt_ts_to_ticks(new_uva, &iv);       /* it_interval */
    if (e)
        return e;
    e = tt_ts_to_ticks(new_uva + 16, &val); /* it_value */
    if (e)
        return e;
    if (old_uva && la_user_ok(old_uva)) {
        now = proc_rdtime();
        tt_ticks_to_ts(t->interval, old_uva);
        tt_ticks_to_ts(t->active && t->expire > now ?
                       t->expire - now : 0, old_uva + 16);
    }
    t->interval = iv;
    t->overrun = 0;
    now = proc_rdtime();
    if (val == 0) {
        t->active = 0;
        t->expire = 0;
    } else {
        t->expire = (flags & TT_TIMER_ABSTIME) ? val : now + val;
        t->active = 1;
    }
    la_timer_schedule(now);
    return 0;
}

long proc_timer_gettime(int id, uint64 cur_uva)
{
    struct proc *p = &procs[current];
    struct la_ptimer *t;
    uint64 now;

    if (id < 0 || id >= LA_MAX_PTIMERS || !cur_uva)
        return -22;
    t = &p->ptim[id];
    if (!t->used)
        return -22;
    if (!la_user_ok(cur_uva) || !la_user_ok(cur_uva + 16))
        return -14;
    now = proc_rdtime();
    tt_ticks_to_ts(t->interval, cur_uva);
    tt_ticks_to_ts(t->active && t->expire > now ?
                   t->expire - now : 0, cur_uva + 16);
    return 0;
}

long proc_timer_getoverrun(int id)
{
    struct proc *p = &procs[current];

    if (id < 0 || id >= LA_MAX_PTIMERS)
        return -22;
    if (!p->ptim[id].used)
        return -22;
    {
        long ov = (long)p->ptim[id].overrun;

        p->ptim[id].overrun = 0;
        return ov;
    }
}

long proc_timer_delete(int id)
{
    struct proc *p = &procs[current];

    if (id < 0 || id >= LA_MAX_PTIMERS)
        return -22;
    if (!p->ptim[id].used)
        return -22;
    p->ptim[id].used = 0;
    p->ptim[id].active = 0;
    la_timer_schedule(proc_rdtime());
    return 0;
}

void proc_posix_timer_expire(uint64 now)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        if (procs[i].state == P_FREE)
            continue;
        for (int j = 0; j < LA_MAX_PTIMERS; j++) {
            struct la_ptimer *t = &procs[i].ptim[j];

            if (!t->used || !t->active || t->expire > now)
                continue;
            {
                int ti = t->target_pid > 0 ?
                         pid_index(t->target_pid) : i;
                struct proc *tgt = (ti >= 0) ? &procs[ti] : 0;

                if (tgt && tgt->state != P_FREE &&
                    tgt->state != P_ZOMBIE) {
                    uint64 bit = 1UL << (t->signo - 1);

                    if (tgt->pending & bit) {
                        t->overrun++;
                    } else {
                        tgt->pending |= bit;
                        tgt->pend_si_code[t->signo] = -2;  /* SI_TIMER */
                        tgt->pend_si_pid[t->signo] = procs[i].tgid;
                        tgt->pend_si_value[t->signo] = 0;
                    }
                } else {
                    t->overrun++;
                }
            }
            if (t->interval) {
                t->expire += t->interval;
                if (t->expire <= now) {
                    uint64 miss = (now - t->expire) / t->interval + 1;

                    t->overrun += (uint32)miss;
                    t->expire += miss * t->interval;
                }
            } else {
                t->active = 0;
                t->expire = 0;
            }
        }
    }
}

uint64 proc_posix_next_deadline(uint64 fallback)
{
    uint64 best = fallback;

    for (int i = 0; i < MAX_PROCS; i++) {
        if (procs[i].state == P_FREE)
            continue;
        for (int j = 0; j < LA_MAX_PTIMERS; j++) {
            struct la_ptimer *t = &procs[i].ptim[j];

            if (t->used && t->active && t->expire &&
                (best == 0 || t->expire < best))
                best = t->expire;
        }
    }
    return best;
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
    int tgid = procs[current].tgid;

    if (sig < 0 || sig >= 65)
        return;
    for (int i = 0; i < MAX_PROCS; i++)
        if (procs[i].state != P_FREE && procs[i].tgid == tgid)
            procs[i].sighand[sig] = h;
}

/* ---------------- 信号 pending / 定时器状态 ---------------- */

void proc_signal_self(int sig)
{
    if (sig > 0 && sig < 65) {
        procs[current].pending |= 1UL << (sig - 1);
        procs[current].pend_si_code[sig] = 0;
        procs[current].pend_si_pid[sig] = procs[current].tgid;
        procs[current].pend_si_value[sig] = 0;
    }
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

int proc_pending_pid(int sig)
{
    if (sig <= 0 || sig >= 65)
        return 0;
    return procs[current].pend_si_pid[sig];
}

int proc_pending_code(int sig)
{
    if (sig <= 0 || sig >= 65)
        return 0;
    return procs[current].pend_si_code[sig];
}

uint64 proc_pending_value(int sig)
{
    if (sig <= 0 || sig >= 65)
        return 0;
    return procs[current].pend_si_value[sig];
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
    int tgid = procs[current].tgid;

    if (sig > 0 && sig < 65)
        for (int i = 0; i < MAX_PROCS; i++)
            if (procs[i].state != P_FREE && procs[i].tgid == tgid)
                procs[i].sigrest[sig] = v;
}

void proc_set_sigflags(int sig, uint64 v)
{
    int tgid = procs[current].tgid;

    if (sig > 0 && sig < 65)
        for (int i = 0; i < MAX_PROCS; i++)
            if (procs[i].state != P_FREE && procs[i].tgid == tgid)
                procs[i].sigflags[sig] = v;
}

void proc_set_sigamask(int sig, uint64 v)
{
    int tgid = procs[current].tgid;

    if (sig > 0 && sig < 65)
        for (int i = 0; i < MAX_PROCS; i++)
            if (procs[i].state != P_FREE && procs[i].tgid == tgid)
                procs[i].sigamask[sig] = v;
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
            procs[i].pend_si_code[14] = -2;    /* SI_TIMER */
            procs[i].pend_si_pid[14] = procs[i].tgid;
            procs[i].pend_si_value[14] = 0;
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
    int tgid = procs[current].tgid;

    for (int i = 0; i < MAX_PROCS; i++) {
        if (procs[i].state == P_FREE || procs[i].tgid != tgid)
            continue;
        for (int h = 1; h < 65; h++) {
            procs[i].sighand[h] = 0;
            procs[i].sigrest[h] = 0;
            procs[i].sigflags[h] = 0;
            procs[i].sigamask[h] = 0;
        }
    }
}
