#include "la.h"

static unsigned long long ticks;

#define SYS_write       64
#define SYS_exit        93
#define SYS_exit_group  94

void la_tlb_refill_c(void)
{
    unsigned long long badv = csr_read(CSR_TLBRBADV);
    /* TLB 一项覆盖 8KB 的奇偶页对：LO0=偶页(bit12=0)，LO1=奇页 */
    unsigned long long pair = badv & ~0x1fffULL;
    unsigned long long pe, po;

    if (badv < 0x0f000000UL ||
        (badv >= 0x18000000UL && badv < 0x19000000UL) ||
        (badv >= 0x20000000UL && badv < 0x28000000UL) ||
        (badv >= 0x40000000UL && badv < 0x80000000UL)) {
        /*
         * 低 240MB 是内核的物理内存区（内核镜像、页表、用户页）：
         * 内核 trap 在 PG 模式下访问物理地址时，直接恒等映射成 PLV0。
         * 用户地址都 >= 0x120000000，不会落进这个范围。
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

static void do_syscall(void)
{
    unsigned long long nr = trap_ctx[11];
    unsigned long long a0 = trap_ctx[4];
    unsigned long long a1 = trap_ctx[5];
    unsigned long long a2 = trap_ctx[6];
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
        uart_puts("[user exited, halt]\n");
        for (;;)
            __asm__ volatile("idle 0");
    default:
        ret = -38;
        break;
    }
    trap_ctx[4] = (unsigned long long)ret;
    trap_ctx[32] += 4;
}

void la_trap_c(void)
{
    unsigned long long estat = trap_ctx[34];
    unsigned int ecode = (unsigned int)((estat >> 16) & 0x3f);

    if (ecode == 0) {
        if (estat & (1ULL << 11)) {
            volatile unsigned long long one = 1;

            __asm__ volatile("csrwr %0, 0x44" : "+r"(one));
            ticks++;
            if ((ticks % 10) == 0) {
                uart_puts("[tick] ");
                uart_puthex(ticks / 10);
                uart_puts("s\n");
            }
        }
        return;
    }

    if (ecode == 0xb) {
        do_syscall();
        return;
    }

    uart_puts("[exception] estat=");
    uart_puthex(estat);
    uart_puts(" era=");
    uart_puthex(trap_ctx[32]);
    uart_puts(" badv=");
    uart_puthex(trap_ctx[35]);
    uart_puts(" prmd=");
    uart_puthex(trap_ctx[33]);
    uart_puts(" sp=");
    uart_puthex(trap_ctx[3]);
    uart_puts(" ra=");
    uart_puthex(trap_ctx[1]);
    uart_puts("\n");
    for (;;)
        ;
}
