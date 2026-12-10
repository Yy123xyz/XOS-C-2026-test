#include "la.h"

/* 32 个 GPR（r0..r31）+ ERA/PRMD/ESTAT/BADV，trap.S 的布局 */
unsigned long long trap_ctx[36];

static unsigned long long ticks;

void la_trap_c(void)
{
    unsigned long long estat = trap_ctx[34];
    unsigned int ecode = (unsigned int)((estat >> 16) & 0x3f);

    if (ecode == 0) {
        /* 中断：定时器是 IS[11] */
        if (estat & (1ULL << 11)) {
            volatile unsigned long long one = 1;

            /* 写 TICLR bit0 清定时器中断 */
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

    /* Ecode 0xb = SYSCALL：先打印并跳过指令，验证异常路径 */
    if (ecode == 0xb) {
        uart_puts("[syscall] a7=");
        uart_puthex(trap_ctx[11]);      /* a7 = r11 */
        uart_puts("\n");
        trap_ctx[32] += 4;              /* ERA += 4 */
        return;
    }

    uart_puts("[exception] ecode=");
    uart_puthex(ecode);
    uart_puts(" era=");
    uart_puthex(trap_ctx[32]);
    uart_puts(" badv=");
    uart_puthex(trap_ctx[35]);
    uart_puts("\n");
    for (;;)
        ;
}
