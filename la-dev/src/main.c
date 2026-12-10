#include "la.h"

static void uart_init(void)
{
    volatile unsigned char *u = (volatile unsigned char *)UART_BASE;

    u[1] = 0x00;   /* IER: 轮询，不开中断 */
    u[3] = 0x03;   /* LCR: 8n1 */
    u[2] = 0x07;   /* FCR: 清 FIFO */
}

void la_main(void)
{
    uart_init();
    uart_puts("\n[XOS-C] LoongArch bring-up OK\n");
    uart_puts("[XOS-C] UART 0x1fe001e0 alive, entering idle loop\n");

    for (;;)
        ;
}
