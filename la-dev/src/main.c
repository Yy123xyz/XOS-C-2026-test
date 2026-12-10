#include "la.h"

extern char _trap_entry[];
extern unsigned long long trap_ctx[36];

static void uart_init(void)
{
    volatile unsigned char *u = (volatile unsigned char *)UART_BASE;

    u[1] = 0x00;   /* IER: 轮询，不开中断 */
    u[3] = 0x03;   /* LCR: 8n1 */
    u[2] = 0x07;   /* FCR: 清 FIFO */
}

void la_main(void)
{
    unsigned long long cfg;

    uart_init();
    uart_puts("\n[XOS-C] LoongArch bring-up OK\n");
    uart_puts("[XOS-C] enabling timer trap...\n");

    /* $tp 永久指向 trap_ctx；入口汇编依赖这个约定 */
    __asm__ volatile("move $tp, %0" :: "r"(&trap_ctx));

    csr_write(CSR_EENTRY, (unsigned long long)_trap_entry);
    csr_write(CSR_ECFG, ECFG_TIMER);

    /*
     * 100ms 周期。QEMU 的 constant timer 把 TCFG 的 bit[47:2]
     * 直接当成 10ns 计数（CONSTANT_TIMER_TICK_MASK 后乘 10ns），
     * 所以这里写 10,000,000 而不是 <<2。
     */
    cfg = (TIMER_HZ / 10) | TCFG_PERIODIC | TCFG_EN;
    csr_write(CSR_TCFG, cfg);

    /* 打开 CRMD.IE，开始收中断 */
    csr_xchg(CSR_CRMD, CRMD_IE, CRMD_IE);

    uart_puts("[XOS-C] timer armed, idling\n");

    /* 验证异常入口：ecall 应该被 trap 打印并跳过 */
    __asm__ volatile("li.w $a7, 0x1234\n\tsyscall 0");

    for (;;)
        __asm__ volatile("idle 0");
}
