#include "la.h"

static unsigned long long ticks;

#define SYS_write            64
#define SYS_exit             93
#define SYS_exit_group       94
#define SYS_set_tid_address  96
#define SYS_set_robust_list  99
#define SYS_getpid           172
#define SYS_getppid          173
#define SYS_brk              214
#define SYS_clone            220
#define SYS_execve           221
#define SYS_wait4            260
#define CLONE_VM             0x100
#define WAIT_BLOCK           0x7fff

void la_tlb_refill_c(void)
{
    unsigned long long badv = csr_read(CSR_TLBRBADV);
    /* TLB 一项覆盖 8KB 奇偶页对：LO0=偶页(bit12=0)，LO1=奇页 */
    unsigned long long pair = badv & ~0x1fffULL;
    unsigned long long pe, po;

    if (badv < 0x0f000000UL ||
        (badv >= 0x18000000UL && badv < 0x19000000UL) ||
        (badv >= 0x20000000UL && badv < 0x28000000UL) ||
        (badv >= 0x40000000UL && badv < 0x80000000UL)) {
        /*
         * 内核物理/PCI 地址恒等映射成 PLV0。用户地址都 >= 0x120000000
         * （栈在 0x30000000），不会落进这些范围。
         */
        unsigned long long flags = PTE_V | PTE_D | PTE_MAT;

        pe = pair | flags;
        po = (pair + PAGE_SIZE) | flags;
    } else {
        pe = la_pte_lookup(la_pgd_root, pair);
        po = la_pte_lookup(la_pgd_root, pair + PAGE_SIZE);
    }

    csr_write(CSR_TLBREHI, pair | 12);
    csr_write(CSR_TLBRELO0, pe);
    csr_write(CSR_TLBRELO1, po);
    __asm__ volatile("tlbfill");
}

static void do_syscall(volatile uint64 *tf)
{
    unsigned long long nr = tf[TF_A7];
    unsigned long long a0 = tf[TF_A0];
    unsigned long long a1 = tf[TF_A1];
    unsigned long long a2 = tf[TF_A2];
    long ret;

    switch (nr) {
    case SYS_write: {
        unsigned long long i;
        char ch;

        if (a0 != 1 && a0 != 2) {
            ret = -9;
            break;
        }
        for (i = 0; i < a2; i++) {
            la_copy_user(&ch, a1 + i, 1);
            uart_putc(ch);
        }
        ret = (long)a2;
        break;
    }
    case SYS_exit:
    case SYS_exit_group:
        proc_exit(tf, (int)a0);
        return;
    case SYS_getpid:
        ret = proc_getpid();
        break;
    case SYS_getppid:
        ret = proc_getppid();
        break;
    case SYS_set_tid_address:
        ret = proc_getpid();
        break;
    case SYS_set_robust_list:
        ret = 0;
        break;
    case SYS_brk:
        ret = 0;
        break;
    case SYS_clone:
        /* 线程（CLONE_VM）暂不支持；其余按 fork 处理 */
        if (a0 & CLONE_VM) {
            ret = -38;
            break;
        }
        if (proc_fork(tf) == 0)
            ret = (long)tf[TF_A0];
        else
            ret = -12;                 /* ENOMEM */
        break;
    case SYS_execve:
        if (proc_exec(tf, a0) == 0)
            return;                    /* tf 已整体重写，不再动 */
        ret = -2;
        break;
    case SYS_wait4: {
        int r = proc_wait(tf, (int)a0, a1);

        if (r == WAIT_BLOCK) {
            tf[TF_A0] = 0;
            tf[TF_ERA] += 4;
            proc_schedule();
            return;
        }
        ret = r;
        break;
    }
    default:
        ret = -38;                     /* ENOSYS */
        break;
    }

    tf[TF_A0] = (unsigned long long)ret;
    tf[TF_ERA] += 4;
}

void la_trap_c(void)
{
    volatile uint64 *tf = (volatile uint64 *)csr_read(CSR_SAVE1);
    unsigned long long estat = tf[TF_ESTAT];
    unsigned int ecode = (unsigned int)((estat >> 16) & 0x3f);

    if (ecode == 0) {
        if (estat & (1ULL << 11)) {
            volatile unsigned long long one = 1;

            __asm__ volatile("csrwr %0, 0x44" : "+r"(one));
            ticks++;
        }
        return;
    }

    if (ecode == 0xb) {
        do_syscall(tf);
        return;
    }

    uart_puts("[exception] estat=");
    uart_puthex(estat);
    uart_puts(" era=");
    uart_puthex(tf[TF_ERA]);
    uart_puts(" badv=");
    uart_puthex(tf[TF_BADV]);
    uart_puts("\n");
    proc_exit(tf, 139);
}
