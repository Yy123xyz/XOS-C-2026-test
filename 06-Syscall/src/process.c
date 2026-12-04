#include "defs.h"
#include "trap.h"
#include "pmm.h"
#include "process.h"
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

/* 从进程表里找一个空槽位（0 号槽位固定给 idle） */
static pcb_t *alloc_pcb(void)
{
    for (int i = 1; i < MAX_PROCESSES; i++) {
        if (process_table[i].state == PROC_FREE)
            return &process_table[i];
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

/* 回收槽位：僵尸进程被父进程 reap 后调用 */
static void free_proc(pcb_t *p)
{
    if (p->stack_addr != 0 && p->stack_size != 0)
        pm_free_pages(p->stack_addr, (int)(p->stack_size / PAGE_SIZE));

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
    p->sig_handler = 0;
    p->brk_base = 0;
    p->brk_cur = 0;
    p->brk_limit = 0;
    p->brk_mapped = 0;
    p->mmap_top = 0;
    fs_close_all(p);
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
    fs_close_all(p);   /* 退出时关闭本进程的 fd（Linux 语义） */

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
    if (parent && parent->state == PROC_BLOCKED)
        parent->state = PROC_READY;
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
void deliver_signal(pcb_t *p)
{
    if (!p || !p->trapframe || p->pending_signal == 0)
        return;

    if (p->sig_handler <= SIG_IGN) {
        p->pending_signal = 0;
        return;
    }

    p->saved_tf = *p->trapframe;
    p->has_sigframe = 1;

    p->trapframe->gpr.a0 = (uint64)p->pending_signal;
    p->trapframe->epc = p->sig_handler;
    p->trapframe->gpr.ra = (uint64)sigreturn_trampoline;
    p->pending_signal = 0;
    p->interrupted = 0;
}

/* rt_sigreturn：把进入 handler 前的现场整块恢复 */
void restore_signal_frame(pcb_t *p)
{
    if (!p || !p->trapframe || !p->has_sigframe)
        return;

    *p->trapframe = p->saved_tf;
    p->has_sigframe = 0;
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

    /* 与 Linux wait 状态编码保持一致：正常退出码放在高 8 位 */
    zombie_process(p, (status & 0xff) << 8);
    context_switch_to_idle();

    /* 正常不会回到这里 */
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

        /* 阻塞期间被信号打断，先返回 -EINTR；信号会在 syscall 返回前投递 */
        if (current_process->interrupted) {
            current_process->interrupted = 0;
            return -EINTR;
        }

        for (int i = 1; i < MAX_PROCESSES; i++) {
            pcb_t *p = &process_table[i];
            if (p->state == PROC_FREE || p->parent_pid != current_pid)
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
 * kill 的最小语义：
 *   - sig == 0 只做存在性检查；
 *   - 注册了处理函数：记录 pending，目标被调度/返回用户态时投递；
 *   - 没注册（或 SIG_DFL）：目标进程变成僵尸。
 */
int send_signal(int pid, int sig)
{
    pcb_t *p = find_proc_by_pid(pid);

    if (!p)
        return -ESRCH;
    if (p->state == PROC_ZOMBIE)
        return 0;
    if (sig == 0)
        return 0;

    if (p->sig_handler > SIG_IGN) {
        p->pending_signal = sig;
        if (p->pid != current_pid && p->state == PROC_BLOCKED) {
            /* 让阻塞中的 wait4 返回 -EINTR，回到 syscall 出口再投递 */
            p->interrupted = 1;
            p->state = PROC_READY;
        }
        return 0;
    }

    if (p->sig_handler == SIG_IGN && sig != SIGKILL)
        return 0;

    if (p->pid == current_pid) {
        zombie_process(p, sig & 0x7f);
        context_switch_to_idle();
        while (1)
            ;
    }

    p->killed = 1;
    p->exit_signal = sig & 0x7f;
    if (p->state == PROC_BLOCKED)
        p->state = PROC_READY;
    return 0;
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
    idle_pcb->trapframe->epc= (uint64 )idle_process;
    /*
     * 内核任务现在跑 S-mode（SPP=1）：内核页 U=0，S-mode 才能执行。
     * idle 的 SPIE=0，调度器本身不会被时间片抢占。
     */
    idle_pcb->trapframe->status = SSTATUS_SPP | SSTATUS_SUM;

    idle_pcb->trapframe->gpr.sp= (uintptr)idle_pcb->trapframe;
    idle_pcb->context.ra = (uint64)procret;

    idle_pcb->context.sp = (uintptr)stack_addr;
    idle_pcb->state = PROC_RUNNING;
    idle_pcb->pid = 0;
    idle_pcb->parent_pid = -1;
    idle_pcb->stack_addr = stack_addr;
    idle_pcb->stack_size = stack_size;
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

int create_process(proc_func_t entry, void *arg) {
    uint64 stack_size = 8 * 1024;
    uint64 stack_addr;
    pcb_t *pcb = alloc_pcb();

    (void)arg;

    if (!pcb) return -1;

    stack_addr = pm_alloc_pages(stack_size / PAGE_SIZE);
    if (!stack_addr) return -1;

    memset(pcb, 0, sizeof(*pcb));

    // uint64 *stack = (uint64 *)(stack_addr + stack_size);
    // *(--stack) = (uint64)arg;  // 参数
    // *(--stack) = (uint64)entry; // 函数入口地址

        // 分配 trapframe 内存
    pcb->trapframe = (struct trapframe *)(stack_addr+stack_size-sizeof(struct trapframe));


    pcb->trapframe->epc= (uint64 )entry;

    /*
     * 普通任务第一次 sret 回 U-mode 时打开中断：
     * sret 会令 SIE = SPIE，从而让定时器能抢占用户态。
     */
    pcb->trapframe->status = SSTATUS_SPP | SSTATUS_SPIE | SSTATUS_SUM;

    pcb->trapframe->gpr.sp= (uintptr)pcb->trapframe;

    pcb->context.sp = (uintptr)stack_addr;
    pcb->context.ra = (uint64)procret;

    
    pcb->state = PROC_READY;
    pcb->pid = next_pid++;
    pcb->parent_pid = 0;
    pcb->stack_addr = stack_addr;
    pcb->stack_size = stack_size;
    printf("Process %d created with state PROC_READY\n", pcb->pid);
    return pcb->pid;
}

/*
 * 创建一个真正的 U-mode 用户进程：入口和用户栈都由 ELF loader 提供。
 * 内核 PCB/栈仍然是 S-mode 恒等映射的地址。
 */
int create_user_process(uint64 entry, uint64 sp)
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
    /* SPP=0 -> U-mode；SUM 让 S-mode 的 trap handler 能访问用户栈/缓冲区 */
    p->trapframe->status = SSTATUS_SPIE | SSTATUS_SUM;
    p->parent_pid = current_pid;
    return pid;
}

static int in_stack_range(uint64 addr, uint64 lo, uint64 hi)
{
    return addr >= lo && addr < hi;
}

/*
 * 把复制到子进程栈里的 trapframe / 栈帧链修正到新栈地址。
 *
 * trapframe 里 sp、s0 等寄存器可能指向父进程的用户栈；栈帧之间
 * 保存的 frame pointer（saved s0）也一样。子进程必须在自己的栈上
 * 继续运行，所以凡是落在父栈区间里的值，整体加上 delta。
 */
static void relocate_user_stack(struct trapframe *tf, uint64 old_lo,
                                uint64 old_hi, int64 delta)
{
    uintptr *gpr = (uintptr *)&tf->gpr;
    uint64 fp;

    for (int i = 1; i < 32; i++) {
        if (in_stack_range(gpr[i], old_lo, old_hi))
            gpr[i] = (uintptr)((int64)gpr[i] + delta);
    }

    /*
     * GCC 在 -fno-omit-frame-pointer 下生成的标准 prologue：
     *   addi sp, sp, -N; sd ra, N-8(sp); sd s0, N-16(sp); addi s0, sp, N
     * 因此上一帧的 frame pointer 保存在 [s0-16]。
     */
    fp = tf->gpr.s0;
    for (int guard = 0; guard < 128; guard++) {
        uint64 *saved;
        uint64 prev;

        /* fp 已经是新栈地址，减掉 delta 回到父栈区间再判断 */
        if (!in_stack_range(fp - (uint64)delta, old_lo, old_hi))
            break;

        saved = (uint64 *)(fp - 16);
        prev = *saved;
        if (!in_stack_range(prev, old_lo, old_hi))
            break;

        *saved = prev + (uint64)delta;
        fp = prev + (uint64)delta;
    }
}

/*
 * 极简 fork：
 *   - 分配一块新的用户栈，把父进程整块栈（含 trapframe）复制过去；
 *   - 修正副本里指向父栈的地址；
 *   - 子进程的返回值为 0，父进程拿到子进程 pid。
 *
 * 没有页表，所以 text/data 是天然共享的；这里至少让两个进程
 * 拥有各自的用户栈，避免互相踩栈。
 */
int fork_process(struct trapframe *parent_tf)
{
    uint64 stack_size = 8 * 1024;
    uint64 stack_addr;
    uint64 new_tf_addr;
    int64 delta;
    pcb_t *parent;
    pcb_t *child;

    child = alloc_pcb();
    if (!child)
        return -1;

    stack_addr = pm_alloc_pages(stack_size / PAGE_SIZE);
    if (!stack_addr)
        return -1;

    parent = current_process;
    memset(child, 0, sizeof(*child));

    for (uint64 i = 0; i < stack_size; i++)
        ((char *)stack_addr)[i] = ((char *)parent->stack_addr)[i];

    new_tf_addr = stack_addr + stack_size - sizeof(struct trapframe);
    delta = (int64)new_tf_addr - (int64)(uint64)parent_tf;

    child->trapframe = (struct trapframe *)new_tf_addr;
    relocate_user_stack(child->trapframe, parent->stack_addr,
                        parent->stack_addr + stack_size, delta);

    /* fork 在子进程里返回 0 */
    child->trapframe->gpr.a0 = 0;

    child->context.ra = (uint64)procret;
    child->context.sp = stack_addr;
    child->state = PROC_READY;
    child->pid = next_pid++;
    child->parent_pid = parent->pid;
    child->sig_handler = parent->sig_handler;  /* 信号处理函数按 POSIX 继承 */
    child->stack_addr = stack_addr;
    child->stack_size = stack_size;

    /* 无 MMU，子进程和父进程共享同一块 brk 堆 */
    child->brk_base = parent->brk_base;
    child->brk_cur = parent->brk_cur;
    child->brk_limit = parent->brk_limit;
    child->brk_mapped = parent->brk_mapped;
    child->mmap_top = parent->mmap_top;

    fs_copy_fds(child, parent);

    printf("Process %d forked from %d\n", child->pid, parent->pid);
    return child->pid;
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
        pcb_t *next_pcb = pick_next_ready();
        pcb_t *old_pcb;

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

        context_switch(&old_pcb->context, &next_pcb->context);
    }
}