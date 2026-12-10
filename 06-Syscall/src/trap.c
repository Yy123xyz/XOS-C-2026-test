#include "defs.h"
#include "trap.h"
#include "process.h"
#include "syscall.h"
#include "mm.h"
/*
 * 时间片长度。QEMU virt 的 time 频率是 10MHz，
 * 1,000,000 ticks ≈ 100ms。
 */
#define TIMER_INTERVAL 1000000ULL

extern void trap_vector();
void kernel_trap_init()
{
    w_stvec((uint64)trap_vector);

    /* S-mode 需要读写 U=1 的用户页 / 任务栈 */
    w_sstatus(r_sstatus() | SSTATUS_SUM);

    /* 使能 S-mode 定时器中断（是否真正交付取决于固件的 mideleg） */
    w_sie(r_sie() | SIE_STIE);

    /*
     * 关键：不要在 S-mode 打开 sstatus.SIE。
     * 当前 trapframe 保存逻辑假设 sscratch 始终指向 trapframe，
     * 若在 S-mode 被定时器打断，会把内核寄存器写进用户 trapframe。
     * 用户态的中断在 sret 时通过 trapframe->status 的 SPIE 位打开。
     */
    intr_off();
}
void init_interrupt() {
    kernel_trap_init();
    /* 先装一次定时器；S-mode 关中断期间只会 pending，进入 U-mode 后触发 */
    sbi_set_timer(r_time() + TIMER_INTERVAL);
}

void print_trapframe(struct trapframe *tf) {
    printf("trapframe at %p\n", tf);
    print_regs(&tf->gpr);
    printf("  status   0x%08x\n", tf->status);
    printf("  epc      0x%08x\n", tf->epc);
    printf("  staval   0x%08x\n", tf->stval);
    printf("  cause    0x%08x\n", tf->cause);
}

void print_csr(struct trapframe *tf) {
    printf("  status   0x%x\n", tf->status);
    printf("  epc      0x%x\n", tf->epc);
    printf("  staval   0x%x\n", tf->stval);
    printf("  cause    0x%x\n", tf->cause);
}
void print_regs(struct pushregs *gpr) {
    printf("  zero     0x%x\n", gpr->zero);
    printf("  ra       0x%x\n", gpr->ra);
    printf("  sp       0x%x\n", gpr->sp);
    printf("  gp       0x%x\n", gpr->gp);
    printf("  tp       0x%x\n", gpr->tp);
    printf("  t0       0x%x\n", gpr->t0);
    printf("  t1       0x%x\n", gpr->t1);
    printf("  t2       0x%x\n", gpr->t2);
    printf("  s0       0x%x\n", gpr->s0);
    printf("  s1       0x%x\n", gpr->s1);
    printf("  a0       0x%x\n", gpr->a0);
    printf("  a1       0x%x\n", gpr->a1);
    printf("  a2       0x%x\n", gpr->a2);
    printf("  a3       0x%x\n", gpr->a3);
    printf("  a4       0x%x\n", gpr->a4);
    printf("  a5       0x%x\n", gpr->a5);
    printf("  a6       0x%x\n", gpr->a6);
    printf("  a7       0x%x\n", gpr->a7);
    printf("  s2       0x%x\n", gpr->s2);
    printf("  s3       0x%x\n", gpr->s3);
    printf("  s4       0x%x\n", gpr->s4);
    printf("  s5       0x%x\n", gpr->s5);
    printf("  s6       0x%x\n", gpr->s6);
    printf("  s7       0x%x\n", gpr->s7);
    printf("  s8       0x%x\n", gpr->s8);
    printf("  s9       0x%x\n", gpr->s9);
    printf("  s10      0x%x\n", gpr->s10);
    printf("  s11      0x%x\n", gpr->s11);
    printf("  t3       0x%x\n", gpr->t3);
    printf("  t4       0x%x\n", gpr->t4);
    printf("  t5       0x%x\n", gpr->t5);
    printf("  t6       0x%x\n", gpr->t6);
}



// 中断处理程序
void handle_interrupt() {
    struct trapframe *tf=curr_proc()->trapframe;

    uint64 cause_code=tf->cause& SCAUSE_MASK_ECODE;
    switch (cause_code) {
        case SupervisorTimer:
            /*
             * POSIX 定时器可能要求比 100ms 调度 tick 更早的唤醒
             * （cyclictest 用 1ms 周期）；先处理到期定时器，再按
             * “下一个 tick / 下一个定时器” 中较早者重装。
             */
            posix_timer_expire();
            itimer_expire();
            sbi_set_timer(itimer_next_deadline(
                posix_timer_next_deadline(r_time() + TIMER_INTERVAL)));
            yield();
            break;
        case UserSoft:  // 软件中断
			printf("UserSoft interrupt!");
            break;
        default:
			printf("Unknown interrupt! Code = %d\n", cause_code);
            break;
    }
}

// 异常处理程序
void handle_exception() {
    struct trapframe *tf=curr_proc()->trapframe;
    uint64 cause_code=tf->cause& SCAUSE_MASK_ECODE;

    switch (cause_code)
    {
        case UserEnvCall:
        case SupervisorEnvCall:
        case Breakpoint:
            /*
             * U-mode 测试 ELF 用 ecall；
             * 内核 S-mode 任务用 4 字节 ebreak，避免被 OpenSBI 截获。
             */
            tf->epc=tf->epc+4;
            syscall();
            break;
        default: {
            int from_user = (tf->status & SSTATUS_SPP) == 0;
            int sig = SIGSEGV;

            if (cause_code == IllegalInstruction)
                sig = SIGILL;
            else if (cause_code == LoadMisaligned ||
                     cause_code == StoreMisaligned)
                sig = SIGBUS;

            /*
             * 用户态按需分页：MAP_STACK 的 pthread 栈保留区间里
             * 还没有 PTE 的页，在这里分配零页并重试。
             * 不能对 S-mode 走这条路：trapentry 的 sscratch/trapframe
             * 设计不支持内核态嵌套缺页。内核要写用户缓冲区的地方
             * 统一先用 mm_touch_user() 预映射。
             */
            if (from_user && current_process && current_process->pid != 0 &&
                (cause_code == LoadPageFault ||
                 cause_code == StorePageFault ||
                 cause_code == InstructionPageFault) &&
                mm_page_fault(tf->stval,
                              cause_code == StorePageFault,
                              cause_code == InstructionPageFault) == 0)
                break;

            /*
             * 用户态同步异常（缺页、非法指令、非对齐）如果有信号
             * handler，Linux 语义是投递信号并重试故障指令，而不是
             * 直接杀进程。lmbench 的 lat_sig prot 就是靠反复触发
             * store page fault 来测保护异常开销；这里必须保留 epc。
             *
             * 如果已经在 handler 里又故障（has_sigframe），说明
             * handler 本身坏了，按原逻辑杀掉，避免死循环。
             */
            if (from_user && current_process && current_process->pid != 0 &&
                current_process->sig_handlers[sig] > SIG_IGN &&
                !current_process->has_sigframe &&
                !(current_process->sig_blocked & (1ULL << (sig - 1)))) {
                current_process->pending_signal = sig;
                current_process->interrupted = 1;
                deliver_signal(current_process);
                break;
            }

            printf("Exception: cause=%d pid=%d epc=%p ra=%p stval=%p%s\n",
                   cause_code, current_pid, tf->epc, tf->gpr.ra, tf->stval,
                   from_user ? " (user)" : " (kernel)");

            /*
             * 以前统一 epc += 4 会让进程在故障地址上无限“跳过”，
             * 最终把内核拖死。用户态异常按信号终止线程组；
             * 内核态异常多半是 exec 失败后继续使用已销毁的地址空间，
             * 同样杀掉当前进程，避免整机卡在异常循环里。
             */
            if (current_process && current_process->pid != 0)
                exit_by_signal(sig);
            tf->epc=tf->epc+4;
            break;
        }
    }
    // panic("Exception occurred!");
}

// 中断和异常处理的入口
static inline void trap_handler() {
    pcb_t *currproc=curr_proc();
    struct trapframe *tf=currproc->trapframe;
    if (tf->cause & SCAUSE_MASK_INTERRUPT) {
        handle_interrupt(tf);
    } else {
        handle_exception(tf);
    }
    // printf("Trap handler done! current process id:%d\n",currproc->pid);

}

struct trapframe * trap() { 
    trap_handler(); 
    return curr_proc()->trapframe;
    }





