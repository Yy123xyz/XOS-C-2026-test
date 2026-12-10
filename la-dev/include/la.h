#ifndef LA_H
#define LA_H

#include <stdint.h>

/* LoongArch virt 机器的 NS16550 串口 */
#define UART_BASE 0x1fe001e0UL

static inline void uart_putc(char c)
{
    volatile unsigned char *u = (volatile unsigned char *)UART_BASE;

    while ((u[5] & 0x20) == 0)   /* LSR.THRE */
        ;
    u[0] = (unsigned char)c;
}

static inline void uart_puts(const char *s)
{
    while (*s)
        uart_putc(*s++);
}

#endif
