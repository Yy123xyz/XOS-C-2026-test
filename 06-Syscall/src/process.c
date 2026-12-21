#include "defs.h"
#include "trap.h"
#include "riscv.h"
#include "pmm.h"
#include "process.h"
#include "vm.h"
#include "mm.h"
#include <string.h>
#include <stdint.h>

#ifndef SCHED_DEBUG
#define SCHED_DEBUG 0   /* 置 1 可打印每次进程切换，调试时间片用 */
#endif

pcb_t process_table[MAX_PROCESSES];
int next_pid = 1;
int current_pid = -1;
pcb_t *current_process=NULL;

int yield_sign=0;

extern void procrets();
extern struct trapframe *procsaves(void);
static void procret(void) {
    procrets(current_process->trapframe);
}

pcb_t * curr_proc(){
    return current_process;
}

static void free_proc(pcb_t *p);

/*
 * 从进程表里找一个空槽位（0 号槽位固定给 idle）。
 * 线程（共享页表）退出后不会被 wait，直接回收其槽位供后续线程复用。
 */
static pcb_t *alloc_pcb(void)
{
    for (int i = 1; i < MAX_PROCESSES; i++) {
        if (process_table[i].state == PROC_FREE)
            return &process_table[i];
    }
    /*
     * 槽位用完时回收：线程僵尸没人 wait；被收养到 idle（pid 0）的
     * 僵尸也没有人会 wait，同样可以直接回收。
     */
    for (int i = 1; i < MAX_PROCESSES; i++) {
        if (process_table[i].state == PROC_ZOMBIE &&
            (process_table[i].vm_root_shared ||
             process_table[i].parent_pid == 0)) {
            free_proc(&process_table[i]);
            return &process_table[i];
        }
    }
    return NULL;
}

pcb_t *find_proc_by_pid(int pid)
{
    for (int i = 0; i < MAX_PROCESSES; i++) {
        if (process_table[i].state != PROC_FREE &&
            process_table[i].pid == pid)
            return &process_table[i];
    }
    return NULL;
}

/* 还有别的 pcb（线程/僵尸进程）引用同一张页表时不能销毁 */
static int vm_root_used_by_others(pcb_t *self, uint64 *root)
{
    for (int i = 1; i < MAX_PROCESSES; i++) {
        pcb_t *q = &process_table[i];

        if (q == self || q->state == PROC_FREE)
            continue;
        if (q->vm_root && q->vm_root == root)
            return 1;
    }
    return 0;
}

/* 回收槽位：僵尸进程被父进程 reap 后调用 */
static void free_proc(pcb_t *p)
{
    if (p->stack_addr != 0 && p->stack_size != 0)
        pm_free_pages(p->stack_addr, (int)(p->stack_size / PAGE_SIZE));

    /*
     * 回收本进程的用户页和页表；还有线程共享同一张页表时，
     * 由最后一个退出的线程负责销毁（否则 pthread 测试会踩空页表）。
     */
    if (p->vm_root && !vm_root_used_by_others(p, p->vm_root))
        vm_destroy_root(p->vm_root);
    p->vm_root = NULL;
    p->vm_root_shared = 0;

    p->trapframe = NULL;
    p->stack_addr = 0;
    p->stack_size = 0;
    p->state = PROC_FREE;
    p->pid = -1;
    p->parent_pid = -1;
    p->exit_status = 0;
    p->exit_signal = 0;
    p->killed = 0;
    p->pending_signal = 0;
    p->interrupted = 0;
    p->has_sigframe = 0;
    p->vfork_wait = 0;
    memset(p->sig_handlers, 0, sizeof(p->sig_handlers));
    memset(p->sig_flags, 0, sizeof(p->sig_flags));
    memset(p->sig_restorer, 0, sizeof(p->sig_restorer));
    p->sig_blocked = 0;
    p->rlimit_nofile = FS_MAX_FDS;
    p->in_syscall = 0;
    p->sig_uc = 0;
    p->sig_mc_pc = 0;
    p->brk_base = 0;
    p->brk_cur = 0;
    p->brk_limit = 0;
    p->brk_mapped = 0;
    p->mmap_top = 0;
    memset(p->mmap_bits, 0, sizeof(p->mmap_bits));
    memset(p->mmap_prot, 0, sizeof(p->mmap_prot));
    p->cwd_node = 0;
    p->ext4_cwd[0] = 0;
    fs_fd_table_release(p);
}

/*
 * wait 状态里的信号编码：带 core dump 的信号要置 0x80
 * （LTP abort01 等用 WCOREDUMP 判定）。
 */
static int signal_wait_status(int sig)
{
    int s = sig & 0x7f;

    switch (s) {
    case 3:   /* SIGQUIT */
    case 4:   /* SIGILL  */
    case 5:   /* SIGTRAP */
    case 6:   /* SIGABRT */
    case 7:   /* SIGBUS  */
    case 8:   /* SIGFPE  */
    case 11:  /* SIGSEGV */
    case 24:  /* SIGXCPU */
    case 25:  /* SIGXFSZ */
    case 31:  /* SIGSYS  */
        return s | 0x80;
    default:
        return s;
    }
}

/*
 * 把进程变成僵尸：
 *   - 保留 PCB 和退出状态，等父进程 wait4 回收；
 *   - 活着的子进程交给 idle 收养，已经是僵尸的直接回收；
 *   - 如果父进程正阻塞在 wait4，唤醒它。
 */
void zombie_process(pcb_t *p, int status)
{
    pcb_t *parent;

    if (p->state == PROC_ZOMBIE || p->state == PROC_FREE)
        return;

    p->exit_status = status;
    p->state = PROC_ZOMBIE;
    p->pending_signal = 0;
    p->interrupted = 0;
    p->has_sigframe = 0;
    posix_timer_clear(p);   /* 线程退出后定时器不能再打到一个被复用的 PCB */
    p->itimer_expire = 0;
    p->itimer_interval = 0;
    fs_fd_table_release(p);   /* 退出时关闭本进程的 fd（Linux 语义） */

    /*
     * 僵尸进程永远不再回到用户态：立即归还它的用户页和页表。
     * 以前要等父进程 wait 或 PCB 槽位耗尽才回收，LTP 跑几百个
     * 用例后（大量 daemon/fork 孤儿没人 wait）页池就被僵尸占满，
     * 后续 fork 全部 "vm copy failed"，整个 ltp 组提前结束。
     * MAP_SHARED 页有引用计数，这里只减引用、不会踩到父进程的页。
     */
    if (p->vm_root && !vm_root_used_by_others(p, p->vm_root)) {
        uint64 *root = p->vm_root;

        p->vm_root = NULL;
        if (p == current_process)
            vm_switch_to_boot();   /* 不能一边用 satp 一边释放根页表 */
        vm_destroy_root(root);
    }

    for (int i = 1; i < MAX_PROCESSES; i++) {
        pcb_t *q = &process_table[i];
        if (q == p || q->state == PROC_FREE || q->parent_pid != p->pid)
            continue;
        if (q->state == PROC_ZOMBIE)
            free_proc(q);
        else
            q->parent_pid = 0;
    }

    parent = find_proc_by_pid(p->parent_pid);
    if (parent) {
        if (parent->state == PROC_BLOCKED)
            parent->state = PROC_READY;
    }
}

extern void sigreturn_trampoline(void);

/*
 * 极简信号投递：
 *   - 保存完整用户现场到 pcb->saved_tf；
 *   - PC 指到处理函数，ra 指到 sigreturn trampoline；
 *   - 处理函数 return 后执行 ecall(rt_sigreturn)，由内核恢复现场。
 *
 * 不能只改 ra=epc：ecall 所在的 C 函数依赖原本的 ra 返回，
 * 覆盖 ra 会让它 ret 到自己。
 */
#define SA_SIGINFO 0x4
/*
 * RISC-V 上 siginfo_t 128 字节，ucontext_t 约 950 字节，
 * 信号帧留 2KB（ucontext 从 frame+128 开始）。
 */
#define USER_SIGFRAME_SIZE 2048
/* ucontext_t 内部偏移（musl riscv64 实测，见 qemu-riscv64 打印）：
 * uc_sigmask @40，uc_mcontext @176（有 8 字节对齐填充），
 * mcontext.__gregs[0] 就是 MC_PC。 */
#define UC_OFF          128
#define UC_SIGMASK_OFF  40
#define UC_MCONTEXT_OFF 176
#define UC_MC_PC_OFF    (UC_MCONTEXT_OFF + 0)

/*
 * 在用户栈上构造 siginfo_t。SA_SIGINFO 的处理函数（musl 的
 * pthread_cancel 就是）会读 si_signo/si_code/si_pid，缺了会踩空。
 * asm-generic 布局：signo/errno/code 各 4 字节，si_pid/si_uid 在偏移 16/20。
 */
static void build_user_siginfo(uint64 addr, int sig, int code, int pid)
{
    volatile uint64 *q = (volatile uint64 *)addr;

    for (int i = 0; i < 16; i++)   /* 128 字节清零 */
        q[i] = 0;

    ((volatile int *)addr)[0] = sig;
    ((volatile int *)addr)[1] = 0;
    ((volatile int *)addr)[2] = code;
    ((volatile int *)addr)[4] = pid;   /* si_pid */
    ((volatile int *)addr)[5] = 0;     /* si_uid */
}

void deliver_signal(pcb_t *p)
{
    int sig;
    uint32 flags;

    if (!p || !p->trapframe || p->pending_signal == 0)
        return;

    sig = p->pending_signal;
    if (sig <= 0 || sig > 64) {
        p->pending_signal = 0;
        return;
    }

    /*
     * 屏蔽中的信号保持 pending（POSIX 语义）：
     * sigwait / sigtimedwait 需要看到它，而默认动作不能在这里清掉。
     * 这个检查必须在 SIG_DFL/SIG_IGN 之前。
     */
    if (p->sig_blocked & (1ULL << (sig - 1)))
        return;

    if (p->sig_handlers[sig] <= SIG_IGN) {
        p->pending_signal = 0;
        return;
    }

    /*
     * 信号处理函数还在执行时不要再嵌套投递（musl 的 handler
     * 用 tkill 重发 SIGCANCEL，sa_mask 里屏蔽了自己）。保持
     * pending，等 rt_sigreturn 恢复现场后再投递。
     */
    if (p->has_sigframe)
        return;

    flags = p->sig_flags[sig];

    p->saved_tf = *p->trapframe;
    p->has_sigframe = 1;

    if (flags & SA_SIGINFO) {
        /*
         * 标准三段式参数 (sig, siginfo*, ucontext*)：在调用者栈顶
         * 下方留 2KB，放 siginfo + ucontext。
         *
         * musl 的 pthread_cancel handler 会读/改 ucontext 里的
         * MC_PC：如果 PC 落在 __syscall_cp_asm 的
         * [__cp_begin, __cp_end) 内，它会改成 __cp_cancel，
         * rt_sigreturn 后再执行取消清理。所以这里必须写入真实的
         * 用户 PC；处于系统调用中时，真实 PC 是 ecall 本身
         * （trapframe 里存的是 ecall+4）。
         */
        uint64 frame = (p->trapframe->gpr.sp - USER_SIGFRAME_SIZE) & ~15ULL;
        uint64 uc = frame + UC_OFF;
        uint64 pc = p->trapframe->epc;

        /* pthread 栈是惰性的：先把信号帧要写的两页补好 */
        mm_touch_user(frame, USER_SIGFRAME_SIZE, 1);

        for (int i = 0; i < USER_SIGFRAME_SIZE / 8; i++)
            ((volatile uint64 *)frame)[i] = 0;
        build_user_siginfo(frame, sig, -6 /* SI_TKILL */, p->pid);

        if (p->in_syscall && pc >= 4)
            pc -= 4;

        *(volatile uint64 *)(uintptr)(uc + UC_SIGMASK_OFF) = p->sig_blocked;
        *(volatile uint64 *)(uintptr)(uc + UC_MC_PC_OFF) = pc;
        p->sig_uc = uc;
        p->sig_mc_pc = pc;

        p->trapframe->gpr.a0 = (uint64)sig;
        p->trapframe->gpr.a1 = frame;
        p->trapframe->gpr.a2 = uc;
        p->trapframe->gpr.sp = frame;
    } else {
        p->trapframe->gpr.a0 = (uint64)sig;
    }

    p->trapframe->epc = p->sig_handlers[sig];
    /*
     * Linux/RISC-V 靠 sa_restorer（或 VDSO 里的 __restore_rt）让
     * handler return 后执行 rt_sigreturn。musl 在 riscv64 上不填
     * restorer，所以内核必须提供一段“用户可执行”的 trampoline；
     * 之前指向内核符号，handler 一 return 就在 U-mode 取指失败。
     */
    p->trapframe->gpr.ra = p->sig_restorer[sig] ?
                           p->sig_restorer[sig] :
                           vm_sigreturn_trampoline();
    p->pending_signal = 0;
    p->interrupted = 0;
}

pcb_t *process_mm_owner(pcb_t *p)
{
    pcb_t *owner;

    if (!p || !p->vm_root)
        return p;
    owner = p;
    for (int i = 1; i < MAX_PROCESSES; i++) {
        pcb_t *q = &process_table[i];

        if (q->state == PROC_FREE || q->vm_root != p->vm_root)
            continue;
        if (q->pid < owner->pid)
            owner = q;
    }
    return owner;
}

void process_set_sigaction(int sig, uint64 handler, uint32 flags,
                           uint64 restorer)
{
    pcb_t *p = current_process;

    if (!p || sig <= 0 || sig > 64)
        return;

    for (int i = 0; i < MAX_PROCESSES; i++) {
        pcb_t *q = &process_table[i];

        if (q->state == PROC_FREE)
            continue;
        /* 同一线程组（共享页表）的 handler 保持一致 */
        if (q != p && (!p->vm_root || q->vm_root != p->vm_root))
            continue;
        q->sig_handlers[sig] = handler;
        q->sig_flags[sig] = flags;
        q->sig_restorer[sig] = restorer;
    }
}

/* rt_sigreturn：把进入 handler 前的现场整块恢复 */
void restore_signal_frame(pcb_t *p)
{
    uint64 pc = 0;

    if (!p || !p->trapframe || !p->has_sigframe)
        return;

    /*
     * musl 的取消 handler 会修改 uc_mcontext.MC_PC 来重定向到
     * __cp_cancel；用户态改过的 PC 要以 ucontext 为准。
     */
    if (p->sig_uc)
        pc = *(volatile uint64 *)(uintptr)(p->sig_uc + UC_MC_PC_OFF);

    *p->trapframe = p->saved_tf;
    if (p->sig_uc && pc && pc != p->sig_mc_pc)
        p->trapframe->epc = pc;

    p->has_sigframe = 0;
    p->sig_uc = 0;
    p->sig_mc_pc = 0;
}

/*
 * 当前进程是否有未被屏蔽的待投递信号。
 * 阻塞中的系统调用（nanosleep/futex/pipe）用它及时返回 -EINTR，
 * 否则 pthread_cancel 要等到 sleep 自然结束才生效。
 */
int signal_pending(void)
{
    pcb_t *p = current_process;
    int sig;

    if (!p)
        return 0;
    /* 调度器可能已经把信号装进 trapframe（pending 已清零） */
    if (p->has_sigframe)
        return 1;
    if (!(sig = p->pending_signal))
        return 0;
    if (sig > 0 && sig <= 64 &&
        (p->sig_blocked & (1ULL << (sig - 1))))
        return 0;
    return 1;
}

/*
 * exit / exit_group 的公共实现。
 * 自我退出后永远不再返回用户态，直接切回 idle 让调度器继续。
 */
void exit_process(int status)
{
    pcb_t *p = current_process;

    if (!p || p->pid == 0) {
        while (1)
            ;
    }

    /*
     * CLONE_CHILD_CLEARTID：线程退出时把用户态的 tid 清零。
     * pthread_join 在 futex 上轮询这个值，清零后即可返回。
     */
    if (p->clear_child_tid && p->vm_root) {
        mm_touch_user(p->clear_child_tid, 4, 1);
        if (vm_user_page_mapped(p->vm_root, p->clear_child_tid))
            *(volatile int *)(uintptr)p->clear_child_tid = 0;
    }
    p->clear_child_tid = 0;

    /* 与 Linux wait 状态编码保持一致：正常退出码放在高 8 位 */
    zombie_process(p, (status & 0xff) << 8);
    context_switch_to_idle();

    /* 正常不会回到这里 */
    while (1)
        ;
}

/*
 * exit_group：一个线程组整体退出。
 * 共享同一 vm_root 的其它线程必须先变僵尸，否则它们会继续在
 * 即将被回收的地址空间里运行（pthread 测试的典型崩溃点）。
 */
void exit_group_process(int status)
{
    pcb_t *p = current_process;
    uint64 *root = p ? p->vm_root : NULL;

    if (root) {
        for (int i = 1; i < MAX_PROCESSES; i++) {
            pcb_t *q = &process_table[i];

            if (q == p || q->state == PROC_FREE)
                continue;
            if (q->vm_root == root)
                zombie_process(q, SIGKILL);
        }
    }
    exit_process(status);
}

/*
 * 用户态异常终止：结整个线程组，再按信号语义退出当前线程。
 * 由 trap.c 在 U-mode 缺页/非法指令等无法恢复的异常时调用。
 */
void exit_by_signal(int sig)
{
    pcb_t *p = current_process;
    uint64 *root = p ? p->vm_root : NULL;

    if (!p || p->pid == 0) {
        while (1)
            ;
    }

    if (root) {
        for (int i = 1; i < MAX_PROCESSES; i++) {
            pcb_t *q = &process_table[i];

            if (q == p || q->state == PROC_FREE)
                continue;
            if (q->vm_root == root)
                zombie_process(q, SIGKILL);
        }
    }

    /* wait 状态低 7 位记录致命信号 */
    zombie_process(p, signal_wait_status(sig));
    context_switch_to_idle();

    while (1)
        ;
}

/*
 * wait4(pid, status, options) 的最小实现：
 *   pid <= 0 表示回收任意子进程；WNOHANG 时没有僵尸立即返回 0。
 *   没有可回收子进程时父进程进入 BLOCKED，子进程退出时再唤醒。
 */
int wait_process(int pid, int *status, int options)
{
    for (;;) {
        pcb_t *zombie = NULL;
        int has_child = 0;

        for (int i = 1; i < MAX_PROCESSES; i++) {
            pcb_t *p = &process_table[i];
            /* 线程不是 waitable child：pthread_join 靠 futex 等 tid 清零 */
            if (p->state == PROC_FREE || p->parent_pid != current_pid ||
                p->vm_root_shared)
                continue;
            has_child = 1;
            if (p->state == PROC_ZOMBIE && (pid <= 0 || p->pid == pid)) {
                zombie = p;
                break;
            }
        }

        if (zombie) {
            int child_pid = zombie->pid;
            if (status)
                *status = zombie->exit_status;
            free_proc(zombie);
            return child_pid;
        }

        if (!has_child)
            return -ECHILD;
        if (options & WNOHANG)
            return 0;

        /*
         * wait4 不返回 -EINTR。Linux 只有在被处理函数打断、且没有
         * 可回收子进程时才这样返回；但 LTP 的 tst_test 把 waitpid
         * 的任何 EINTR 直接判成 TBROK——而这个信号恰好总在子进程
         * 退出的同一时刻到达（之前每个 LTP 用例都因此 broken）。
         * 这里直接清掉标志继续等：信号仍留在 pending_signal，
         * syscall 出口会照常投递处理函数。
         */
        current_process->interrupted = 0;

        current_process->state = PROC_BLOCKED;
        yield();
        /* 被唤醒后重新扫描子进程 */
    }
}

int process_getppid(void)
{
    return current_process ? current_process->parent_pid : -1;
}

/*
 * 测试点结束后的兜底清理：测例可能 fork 出没有 wait 的孤儿进程，
 * 它们已经被过继给 idle，但仍会参与调度。下一个测试点会重置整个
 * 用户页池，如果这些进程还活着就会跑在已释放的地址空间上。
 */
int has_zombie_child(int parent_pid)
{
    for (int i = 1; i < MAX_PROCESSES; i++) {
        pcb_t *p = &process_table[i];

        if (p->state == PROC_ZOMBIE && p->parent_pid == parent_pid &&
            !p->vm_root_shared)
            return 1;
    }
    return 0;
}

void process_cleanup_except(int keep_pid)
{
    for (int i = 1; i < MAX_PROCESSES; i++) {
        pcb_t *p = &process_table[i];

        if (p->state == PROC_FREE || p->pid == keep_pid ||
            p->pid == current_pid)
            continue;

        if (p->vm_root && !vm_root_used_by_others(p, p->vm_root))
            vm_destroy_root(p->vm_root);
        p->vm_root = NULL;
        p->vm_root_shared = 0;

        if (p->stack_addr && p->stack_size)
            pm_free_pages(p->stack_addr,
                          (int)(p->stack_size / PAGE_SIZE));

        fs_fd_table_release(p);
        memset(p, 0, sizeof(*p));
        p->state = PROC_FREE;
        p->pid = -1;
        p->parent_pid = -1;
    }
}

/*
 * kill 的最小语义：
 *   - sig == 0 只做存在性检查；
 *   - 注册了处理函数：记录 pending，目标被调度/返回用户态时投递；
 *   - 没注册（或 SIG_DFL）：目标进程变成僵尸。
 */
int send_signal(int pid, int sig)
{
    pcb_t *p = find_proc_by_pid(pid);
    uint64 h;

    if (!p)
        return -ESRCH;
    if (p->state == PROC_ZOMBIE)
        return 0;
    if (sig == 0)
        return 0;

    h = (sig > 0 && sig <= 64) ? p->sig_handlers[sig] : 0;

    /*
     * SIGCHLD 的默认动作是忽略，不是终止。kill(pid, SIGCHLD)
     * 在没装 handler 时不能让目标进程变成僵尸。
     */
    if (sig == SIGCHLD && h <= SIG_IGN)
        return 0;

    /* SIGKILL 不可捕获/忽略；其它信号才走用户 handler 或 SIG_IGN */
    if (sig != SIGKILL && h > SIG_IGN) {
        p->pending_signal = sig;
        if (p->pid != current_pid && p->state == PROC_BLOCKED) {
            /* 让阻塞中的 wait4 返回 -EINTR，回到 syscall 出口再投递 */
            p->interrupted = 1;
            p->state = PROC_READY;
        }
        return 0;
    }
    if (sig != SIGKILL && h == SIG_IGN)
        return 0;

    /*
     * SIGKILL 按进程组语义：共享地址空间的其它线程一起标记。
     * 否则测试超时被 kill 后，pthread 线程会继续运行并占满 PCB。
     */
    if (sig == SIGKILL && p->vm_root) {
        for (int i = 1; i < MAX_PROCESSES; i++) {
            pcb_t *q = &process_table[i];

            if (q == p || q->state == PROC_FREE)
                continue;
            if (q->vm_root != p->vm_root)
                continue;
            q->killed = 1;
            q->exit_signal = signal_wait_status(SIGKILL);
            if (q->state == PROC_BLOCKED)
                q->state = PROC_READY;
        }
    }

    if (p->pid == current_pid) {
        zombie_process(p, sig & 0x7f);
        context_switch_to_idle();
        while (1)
            ;
    }

    p->killed = 1;
    p->exit_signal = signal_wait_status(sig);
    if (p->state == PROC_BLOCKED)
        p->state = PROC_READY;
    return 0;
}

/* q 是否是 pid 的后代（沿 parent_pid 链向上找） */
static int pcb_descends_from(pcb_t *q, int pid)
{
    int guard = 0;

    while (q && q->parent_pid > 0 && guard++ < MAX_PROCESSES) {
        if (q->parent_pid == pid)
            return 1;
        q = find_proc_by_pid(q->parent_pid);
    }
    return 0;
}

/*
 * LTP 看门狗。官方 ltp_testcode.sh 直接逐个执行 testcases/bin 下的
 * 文件，其中混有 helper（cgroup_fj_proc 在 sigsuspend 上永久等待），
 * 没有任何 per-test 超时。一旦某个 helper 卡住，脚本 2400s 都用不
 * 到下一个用例。这里由 runner 周期性调用：某个直接子进程活得太久，
 * 就把它和它的后代一起 SIGKILL，脚本的 "$file" 返回后继续。
 */
int process_kill_stale_children(int parent_pid, uint64 max_age_ticks)
{
    uint64 now = r_time();

    for (int i = 1; i < MAX_PROCESSES; i++) {
        pcb_t *p = &process_table[i];
        int child_pid;

        if (p->state == PROC_FREE || p->state == PROC_ZOMBIE)
            continue;
        if (p->pid == current_pid || p->parent_pid != parent_pid)
            continue;
        if (now < p->start_ticks + max_age_ticks)
            continue;

        child_pid = p->pid;
        for (int j = 1; j < MAX_PROCESSES; j++) {
            pcb_t *q = &process_table[j];

            if (q->state == PROC_FREE || q->state == PROC_ZOMBIE)
                continue;
            if (q->pid == current_pid)
                continue;
            if (q == p || pcb_descends_from(q, child_pid))
                send_signal(q->pid, SIGKILL);
        }
        printf("runner: ltp test pid %d stuck, killed\n", child_pid);
        return 1;
    }
    return 0;
}

/*
 * POSIX 定时器（cyclictest 用）。
 *
 * cyclictest 的 MODE_CYCLIC 对每个工作线程 timer_create() 一个
 * SIGEV_THREAD_ID 定时器，然后 sigwait() 等信号。信号是阻塞的、
 * 通常没有用户 handler，所以到期时不能走 send_signal()（那会按
 * 默认动作杀进程），只需要把信号挂到目标线程的 pending_signal，
 * 由 rt_sigtimedwait 轮询消费。
 */
void posix_timer_clear(pcb_t *p)
{
    if (!p)
        return;
    memset(p->timers, 0, sizeof(p->timers));
}

void posix_timer_expire(void)
{
    uint64 now = r_time();

    for (int i = 1; i < MAX_PROCESSES; i++) {
        pcb_t *p = &process_table[i];

        if (p->state == PROC_FREE)
            continue;

        for (int j = 0; j < MAX_POSIX_TIMERS; j++) {
            struct posix_timer *t = &p->timers[j];

            if (!t->used || !t->active || t->expire > now)
                continue;

            pcb_t *target = find_proc_by_pid(t->target_pid);

            if (target && target->state != PROC_FREE &&
                target->state != PROC_ZOMBIE) {
                if (target->pending_signal == 0)
                    target->pending_signal = t->signo;
                else
                    t->overrun++;
            }

            if (t->interval) {
                t->expire += t->interval;
                /*
                 * 落后多个周期时不要补发一串中断（会形成中断风暴），
                 * 直接跳到下一个未来周期，把跳过的次数记为 overrun。
                 */
                if (t->expire <= now) {
                    uint64 miss = (now - t->expire) / t->interval + 1;

                    t->overrun += (unsigned int)miss;
                    t->expire += miss * t->interval;
                }
            } else {
                t->active = 0;
                t->expire = 0;
            }
        }
    }
}

uint64 posix_timer_next_deadline(uint64 fallback)
{
    uint64 best = fallback;

    for (int i = 1; i < MAX_PROCESSES; i++) {
        pcb_t *p = &process_table[i];

        if (p->state == PROC_FREE)
            continue;
        for (int j = 0; j < MAX_POSIX_TIMERS; j++) {
            struct posix_timer *t = &p->timers[j];

            if (t->used && t->active && t->expire < best)
                best = t->expire;
        }
    }
    return best;
}

/*
 * ITIMER_REAL：与 POSIX 定时器不同，到期信号按普通信号语义走
 * （有 handler 就投递，SIG_IGN 丢弃，SIG_DFL 终止进程）。
 * glibc/musl 的 alarm() 都建立在 setitimer(ITIMER_REAL) 上。
 */
void itimer_expire(void)
{
    uint64 now = r_time();

    for (int i = 1; i < MAX_PROCESSES; i++) {
        pcb_t *p = &process_table[i];

        if (p->state == PROC_FREE || p->state == PROC_ZOMBIE)
            continue;
        if (!p->itimer_expire || p->itimer_expire > now)
            continue;

        if (p->itimer_interval) {
            p->itimer_expire += p->itimer_interval;
            if (p->itimer_expire <= now)
                p->itimer_expire = now + p->itimer_interval;
        } else {
            p->itimer_expire = 0;
        }

        if (p->sig_handlers[SIGALRM] > SIG_IGN) {
            if (p->pending_signal == 0)
                p->pending_signal = SIGALRM;
            if (p->state == PROC_BLOCKED) {
                p->interrupted = 1;
                p->state = PROC_READY;
            }
        } else if (p->sig_handlers[SIGALRM] == SIG_IGN) {
            /* 忽略：什么也不做 */
        } else {
            /* 默认动作：终止。当前进程交给调度器的 killed 收尸路径，
             * 避免在中断上下文里直接切走。 */
            p->killed = 1;
            p->exit_signal = SIGALRM & 0x7f;
            if (p->state == PROC_BLOCKED)
                p->state = PROC_READY;
        }
    }
}

uint64 itimer_next_deadline(uint64 fallback)
{
    uint64 best = fallback;

    for (int i = 1; i < MAX_PROCESSES; i++) {
        pcb_t *p = &process_table[i];

        if (p->state == PROC_FREE || p->state == PROC_ZOMBIE)
            continue;
        if (p->itimer_expire && p->itimer_expire < best)
            best = p->itimer_expire;
    }
    return best;
}

void idle_process(void) {
    scheduler();
}



// 创建空闲进程（0号进程）
void create_idle_process(void) {
    uint64 stack_size = 8 * 1024;
    uint64 stack_addr = pm_alloc_pages(stack_size / PAGE_SIZE);
    if (!stack_addr) return;
    pcb_t *idle_pcb = &process_table[0];

    // 分配 trapframe 内存
    idle_pcb->trapframe = (struct trapframe *)(stack_addr+stack_size-sizeof(struct trapframe));
    /*
     * 内核栈来自物理页池，未必是零页；trapframe 里的 fpr/fcsr
     * 等字段如果不初始化，第一次 sret 会把垃圾 fcsr 恢复给
     * 用户态（frm 非法时任何 rm=DYN 的浮点指令都会 SIGILL）。
     */
    memset(idle_pcb->trapframe, 0, sizeof(*idle_pcb->trapframe));
    idle_pcb->trapframe->epc= (uint64 )idle_process;
    /*
     * 内核任务现在跑 S-mode（SPP=1）：内核页 U=0，S-mode 才能执行。
     * idle 的 SPIE=0，调度器本身不会被时间片抢占。
     */
    idle_pcb->trapframe->status = SSTATUS_SPP | SSTATUS_SUM;

    idle_pcb->trapframe->gpr.sp= (uintptr)idle_pcb->trapframe;
    idle_pcb->context.ra = (uint64)procret;

    /*
     * 第一次进入 procret 时的内核栈顶必须落在 trapframe 之下，
     * 不能用 stack_addr（栈底）：procret 的 16 字节栈帧会写到
     * 栈外，踩坏相邻物理页（可能是另一个进程栈顶的 trapframe）。
     */
    idle_pcb->context.sp = (uintptr)idle_pcb->trapframe;
    idle_pcb->state = PROC_RUNNING;
    idle_pcb->pid = 0;
    idle_pcb->parent_pid = -1;
    idle_pcb->stack_addr = stack_addr;
    idle_pcb->stack_size = stack_size;
    idle_pcb->vm_root = 0;   /* idle 使用 boot 页表 */
    idle_pcb->umask = 022;
    /* root 初始 capability 全满；后续 create_process 从这里继承 */
    idle_pcb->cap_eff = idle_pcb->cap_perm = idle_pcb->cap_inh =
        idle_pcb->cap_bound = ~0ULL;
    current_process = idle_pcb;
    current_pid = 0;
}

void init_process_management(void) {
    for (int i = 0; i < MAX_PROCESSES; ++i) {
        process_table[i].state = PROC_FREE;
        process_table[i].trapframe = NULL;
        process_table[i].pid = -1;
        process_table[i].parent_pid = -1;
    }
    create_idle_process();
}

/*
 * 新进程的凭据/umask 初始化：有父进程就继承（fork/clone），
 * 否则是 root + 默认 umask 022。start_ticks 供 LTP 看门狗使用。
 */
static void cred_init(pcb_t *p, pcb_t *parent)
{
    if (parent) {
        p->uid = parent->uid;
        p->euid = parent->euid;
        p->suid = parent->suid;
        p->gid = parent->gid;
        p->egid = parent->egid;
        p->sgid = parent->sgid;
        p->fsuid = parent->fsuid;
        p->fsgid = parent->fsgid;
        p->ngroups = parent->ngroups;
        memcpy(p->groups, parent->groups, sizeof(p->groups));
        p->umask = parent->umask;
        p->cap_eff = parent->cap_eff;
        p->cap_perm = parent->cap_perm;
        p->cap_inh = parent->cap_inh;
        p->cap_bound = parent->cap_bound;
    } else {
        p->uid = p->euid = p->suid = 0;
        p->gid = p->egid = p->sgid = 0;
        p->fsuid = p->fsgid = 0;
        p->ngroups = 0;
        p->umask = 022;
        /* root 初始拥有全部 capability（bounding 也一样） */
        p->cap_eff = p->cap_perm = p->cap_inh = p->cap_bound = ~0ULL;
    }
    p->start_ticks = r_time();
}

int create_process(proc_func_t entry, void *arg) {
    /* 内核栈：trap handler 现在运行在这里，需要容纳 fs/ext4/elf 调用链 */
    uint64 stack_size = 16 * 1024;
    uint64 stack_addr;
    pcb_t *pcb = alloc_pcb();

    (void)arg;

    if (!pcb) return -1;

    stack_addr = pm_alloc_pages(stack_size / PAGE_SIZE);
    if (!stack_addr) return -1;

    memset(pcb, 0, sizeof(*pcb));
    cred_init(pcb, current_process);
    if (fs_fd_table_init(pcb) != 0) {
        pm_free_pages(stack_addr, (int)(stack_size / PAGE_SIZE));
        return -1;
    }

    // uint64 *stack = (uint64 *)(stack_addr + stack_size);
    // *(--stack) = (uint64)arg;  // 参数
    // *(--stack) = (uint64)entry; // 函数入口地址

        // 分配 trapframe 内存
    pcb->trapframe = (struct trapframe *)(stack_addr+stack_size-sizeof(struct trapframe));

    /*
     * 第一次 sret 前必须初始化整个 trapframe：物理页池不保证零页，
     * 未初始化的 fcsr 可能带非法 frm（5-7），用户态第一条
     * rm=DYN 的浮点指令就会 SIGILL（cyclictest 的 print_stat 即此）。
     */
    memset(pcb->trapframe, 0, sizeof(*pcb->trapframe));

    pcb->trapframe->epc= (uint64 )entry;

    /*
     * 普通任务第一次 sret 回 U-mode 时打开中断：
     * sret 会令 SIE = SPIE，从而让定时器能抢占用户态。
     */
    pcb->trapframe->status = SSTATUS_SPP | SSTATUS_SPIE | SSTATUS_SUM |
                             SSTATUS_FS_INITIAL;

    pcb->trapframe->gpr.sp= (uintptr)pcb->trapframe;

    /*
     * 见 create_idle_process：第一次 procret 的栈帧必须留在
     * 本进程栈内（trapframe 之下），否则会写到 stack_addr 之外。
     */
    pcb->context.sp = (uintptr)pcb->trapframe;
    pcb->context.ra = (uint64)procret;

    
    pcb->state = PROC_READY;
    pcb->pid = next_pid++;
    pcb->parent_pid = 0;
    pcb->stack_addr = stack_addr;
    pcb->stack_size = stack_size;
    pcb->rlimit_nofile = FS_MAX_FDS;
    printf("Process %d created with state PROC_READY\n", pcb->pid);
    return pcb->pid;
}

/*
 * 创建一个真正的 U-mode 用户进程：入口和用户栈都由 ELF loader 提供。
 * 内核 PCB/栈仍然是 S-mode 恒等映射的地址。
 */
int create_user_process(uint64 entry, uint64 sp, uint64 *root)
{
    int pid = create_process((proc_func_t)(uintptr)entry, 0);
    pcb_t *p;

    if (pid < 0)
        return -1;

    p = find_proc_by_pid(pid);
    if (!p)
        return -1;

    p->trapframe->epc = entry;
    p->trapframe->gpr.sp = sp;
    /* Linux/RISC-V 进程入口约定 a0 = 0（rtld_fini） */
    p->trapframe->gpr.a0 = 0;
    /*
     * SPP=0 -> U-mode；SUM 让 S-mode 的 trap handler 能访问用户栈/缓冲区；
     * FS=Initial 打开浮点单元（FS=Off 时 U 态第一条 FP 指令就会 SIGILL）。
     */
    p->trapframe->status = SSTATUS_SPIE | SSTATUS_SUM | SSTATUS_FS_INITIAL;
    p->parent_pid = current_pid;
    p->vm_root = root;
    /* 继承 runner 设置好的脚本工作目录 */
    if (current_process) {
        p->cwd_node = current_process->cwd_node;
        memcpy(p->ext4_cwd, current_process->ext4_cwd, FS_PATH_MAX);
    }
    return pid;
}

static int in_kstack(uint64 a, uint64 lo, uint64 hi)
{
    return a >= lo && a < hi;
}

/*
 * S-mode 内核任务（内置自测）的“用户栈”就是内核栈本身。
 * fork 复制内核栈后，trapframe 里的 sp / s0 / 帧指针链仍指向父栈，
 * 必须整体加上 delta 换到子进程的新栈；否则子进程会继续踩父进程栈。
 *
 * U-mode 进程不做这一步：它们的寄存器都是用户 VA，用户地址空间
 * 已经是复制出来的独立副本。
 */
static void relocate_kernel_stack(struct trapframe *tf, uint64 lo,
                                  uint64 hi, int64 delta)
{
    uintptr *gpr = (uintptr *)&tf->gpr;
    uint64 fp;

    for (int i = 1; i < 32; i++) {
        if (in_kstack(gpr[i], lo, hi))
            gpr[i] = (uintptr)((int64)gpr[i] + delta);
    }

    fp = tf->gpr.s0;
    for (int guard = 0; guard < 256; guard++) {
        uint64 *saved;
        uint64 prev;

        if (!in_kstack(fp - (uint64)delta, lo, hi))
            break;
        saved = (uint64 *)(uintptr)(fp - 16);
        prev = *saved;
        if (!in_kstack(prev, lo, hi))
            break;
        *saved = prev + (uint64)delta;
        fp = prev + (uint64)delta;
    }
}

/*
 * fork：
 *   - 子进程拿到独立的页表根，用户地址空间整体复制一份
 *     （fork 语义需要父子写时隔离；这里用 eager copy 换实现简单）；
 *   - 内核栈（含 trapframe）复制到新的内核栈；
 *   - 子进程 a0 = 0，父进程拿到子进程 pid。
 */
int fork_process_ex(struct trapframe *parent_tf, int share_vm, int share_files,
                    uint64 child_sp)
{
    uint64 stack_size = 16 * 1024;
    uint64 stack_addr;
    uint64 new_tf_addr;
    pcb_t *parent;
    pcb_t *child;
    uint64 *child_root = NULL;
    int shared = 0;

    child = alloc_pcb();
    if (!child) {
        return -1;
    }

    stack_addr = pm_alloc_pages(stack_size / PAGE_SIZE);
    if (!stack_addr) {
        return -1;
    }

    parent = current_process;

    if (share_vm && parent->vm_root) {
        /* 线程：共享父进程页表，不复制用户内存 */
        child_root = parent->vm_root;
        shared = 1;
    } else if (parent->vm_root) {
        /* 进程：先复制用户地址空间，失败时回滚 */
        child_root = vm_new_root();
        if (!child_root) {
            pm_free_pages(stack_addr, (int)(stack_size / PAGE_SIZE));
            return -1;
        }
        if (vm_copy_user(child_root, parent->vm_root,
                         parent->mmap_shared) != 0) {
            vm_destroy_root(child_root);
            pm_free_pages(stack_addr, (int)(stack_size / PAGE_SIZE));
            return -1;
        }
    }

    memset(child, 0, sizeof(*child));
    cred_init(child, parent);

    memcpy((void *)(uintptr)stack_addr,
           (void *)(uintptr)parent->stack_addr, stack_size);

    new_tf_addr = stack_addr + stack_size - sizeof(struct trapframe);

    child->trapframe = (struct trapframe *)new_tf_addr;
    /* fork：用户内存是父进程的副本，VA 不变，只需改返回值 */
    child->trapframe->gpr.a0 = 0;
    /*
     * clone 的第二个参数是子进程/线程栈：
     *   - 普通 clone(fn, stack, ...)（不带 CLONE_VM）也必须换栈，
     *     用户态 __clone 把 fn/arg 存在新栈上，靠子进程 sp 取回；
     *   - fork() 走 a1=0，保持父进程栈副本。
     */
    if (child_sp)
        child->trapframe->gpr.sp = child_sp;

    /* S-mode 内核任务：把 trapframe 里的栈指针/帧链换到子进程内核栈 */
    if (child->trapframe->status & SSTATUS_SPP) {
        int64 delta = (int64)new_tf_addr - (int64)(uintptr)parent_tf;

        relocate_kernel_stack(child->trapframe, parent->stack_addr,
                              parent->stack_addr + stack_size, delta);
    }
    (void)parent_tf;

    child->context.ra = (uint64)procret;
    /* 同 create_process：首次 procret 的栈帧要落在本进程栈内 */
    child->context.sp = (uintptr)new_tf_addr;
    child->state = PROC_READY;
    child->pid = next_pid++;
    child->parent_pid = parent->pid;
    /* 信号处理函数按 POSIX 继承（每个信号各自独立） */
    memcpy(child->sig_handlers, parent->sig_handlers,
           sizeof(child->sig_handlers));
    memcpy(child->sig_flags, parent->sig_flags, sizeof(child->sig_flags));
    memcpy(child->sig_restorer, parent->sig_restorer,
           sizeof(child->sig_restorer));
    child->sig_blocked = parent->sig_blocked;
    child->rlimit_nofile = parent->rlimit_nofile;
    child->stack_addr = stack_addr;
    child->stack_size = stack_size;
    child->vm_root = child_root;
    child->vm_root_shared = shared;

    /* 堆和 mmap 状态也复制 */
    child->brk_base = parent->brk_base;
    child->brk_cur = parent->brk_cur;
    child->brk_limit = parent->brk_limit;
    child->brk_mapped = parent->brk_mapped;
    child->mmap_top = parent->mmap_top;
    memcpy(child->mmap_bits, parent->mmap_bits, sizeof(child->mmap_bits));
    memcpy(child->mmap_shared, parent->mmap_shared,
           sizeof(child->mmap_shared));
    memcpy(child->mmap_prot, parent->mmap_prot, sizeof(child->mmap_prot));
    /* POSIX：fork 继承父进程的当前目录（之后各自独立） */
    child->cwd_node = parent->cwd_node;
    memcpy(child->ext4_cwd, parent->ext4_cwd, FS_PATH_MAX);

    /* CLONE_FILES 线程共享 fd 表；普通 fork 复制一份 */
    if (share_files && parent->fd_table) {
        fs_fd_table_share(child, parent);
    } else if (fs_copy_fds(child, parent) != 0) {
        if (child_root && !shared)
            vm_destroy_root(child_root);
        pm_free_pages(stack_addr, (int)(stack_size / PAGE_SIZE));
        child->state = PROC_FREE;
        child->pid = -1;
        return -1;
    }

    /*
     * 不要每个 fork/线程都打印：libc-bench 的 2500 线程测试会刷爆
     * 串口并拖慢评测。只在需要调试调度时打开。
     */
#if 0
    printf("Process %d forked from %d\n", child->pid, parent->pid);
#endif
    return child->pid;
}

int fork_process(struct trapframe *parent_tf)
{
    return fork_process_ex(parent_tf, 0, 0, 0);
}

void yield(void) {
    context_switch_to_idle();
}

void context_switch_to_idle(void) {
    pcb_t *old_pcb = current_process;

    if (old_pcb == 0)
        return;

    /*
     * 只有真正在运行的进程才重新入队。
     * BLOCKED / ZOMBIE 不能被这里“复活”，否则 wait4 永远等不到
     * 僵尸、exit 出去的进程还会被再次调度。
     */
    if (old_pcb->pid != 0 && old_pcb->state == PROC_RUNNING)
        old_pcb->state = PROC_READY;

    current_process = &process_table[0];
    current_pid = 0;

#if SCHED_DEBUG
    printf("scheduler: process %d -> idle\n", old_pcb->pid);
#endif

    /* idle 使用 boot 页表；内核栈在恒等映射区间，切换 satp 安全 */
    vm_switch(&process_table[0]);
    context_switch(&old_pcb->context, &process_table[0].context);
}

void task_delay(volatile int count)
{
	count *= 50000;
	while (count--);
}

/*
 * 时间片轮转游标：每次从上次选中进程的下一个 pid 开始扫描。
 * 扫描一整圈（MAX_PROCESSES-1 个用户槽位）都没有别的 READY 时，
 * 游标自然绕回自己，因此单进程也能继续被选中，不会空转死锁。
 * pid 0 是 idle，不参与轮转。
 */
static int sched_scan_pid = 1;

static pcb_t *pick_next_ready(void)
{
    for (int n = 0; n < MAX_PROCESSES - 1; n++) {
        int idx = sched_scan_pid;
        pcb_t *p;

        sched_scan_pid++;
        if (sched_scan_pid >= MAX_PROCESSES)
            sched_scan_pid = 1;

        p = &process_table[idx];
        if (p->state == PROC_READY)
            return p;
    }
    return NULL;
}

void scheduler(void) {
    while (1) {
        pcb_t *next_pcb;
        pcb_t *old_pcb;

        /*
         * 先批量收掉所有被 SIGKILL 且处于 READY 的进程，再选下一个。
         * cgroup_regression_fork_processes 被看门狗杀掉时会有上百个
         * 子进程同时带 killed 标记；若先调度父 shell，它会立刻 fork
         * 下一条命令，而 PCB 槽位还全被这些 killed-ready 占着，fork
         * 返回 -1（EPERM），整段 LTP 脚本从这里起就再也不能 fork，
         * RUN LTP CASE 停在 116。批量 zombie_process 后，被杀子进程
         * 的槽位要么被父进程释放、要么变成 parent_pid=0 的僵尸可复用。
         */
        for (int i = 1; i < MAX_PROCESSES; i++) {
            pcb_t *q = &process_table[i];

            if (q->state == PROC_READY && q->killed)
                zombie_process(q, q->exit_signal);
        }

        next_pcb = pick_next_ready();

        if (next_pcb == NULL) {
            /*
             * 所有用户进程都在阻塞/退出。正常情况下子进程 READY 会
             * 立刻被选中；只有父子都阻塞时才会短暂走到这里。
             */
            task_delay(1000);
            continue;
        }

        /* 被 kill 且没有处理函数的进程：在这里收尸，唤醒父进程 */
        if (next_pcb->killed) {
            zombie_process(next_pcb, next_pcb->exit_signal);
            continue;
        }

        /*
         * 先切到目标地址空间再投递信号：deliver_signal 要往用户栈
         * 写 siginfo/ucontext。之前先写后切 satp，从 idle 的 boot
         * 页表写别的进程的用户栈会触发 S-mode store page fault。
         */
        vm_switch(next_pcb);

        /*
         * 普通 READY 进程的信号在这里投递；
         * blocked 中被唤醒的进程交给 syscall 出口处理（-EINTR 路径）。
         */
        if (next_pcb->pending_signal && !next_pcb->interrupted)
            deliver_signal(next_pcb);

        old_pcb = current_process;
        if (old_pcb && old_pcb->pid != 0 && old_pcb->state == PROC_RUNNING)
            old_pcb->state = PROC_READY;

        current_pid = next_pcb->pid;
        current_process = next_pcb;
        next_pcb->state = PROC_RUNNING;

#if SCHED_DEBUG
        printf("scheduler: process %d -> process %d\n",
               old_pcb ? old_pcb->pid : -1, current_pid);
#endif

        /* 地址空间已切好，恢复目标进程的内核上下文 */
        context_switch(&old_pcb->context, &next_pcb->context);
    }
}