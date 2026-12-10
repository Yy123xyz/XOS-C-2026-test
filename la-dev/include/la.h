#ifndef LA_H
#define LA_H

typedef unsigned long long uint64;

/* LoongArch virt 机器的 NS16550 串口 */
#define UART_BASE 0x1fe001e0UL

/* CSR 编号 */
#define CSR_CRMD    0x0
#define CSR_PRMD    0x1
#define CSR_EUEN    0x2
#define CSR_ECFG    0x4
#define CSR_ESTAT   0x5
#define CSR_ERA     0x6
#define CSR_BADV    0x7
#define CSR_EENTRY  0xc
#define CSR_TCFG    0x41
#define CSR_TVAL    0x42
#define CSR_TICLR   0x44

/* CRMD/PRMD 位 */
#define CRMD_IE     (1UL << 2)
/* ECFG：定时器中断使能位 = IRQ_TIMER = 11 */
#define ECFG_TIMER  (1UL << 11)

/* 定时器：QEMU virt 恒定 100MHz（10ns/tick） */
#define TIMER_HZ    100000000UL
/* TCFG: En=bit0, Periodic=bit1, InitVal=bits2..47 */
#define TCFG_EN        1UL
#define TCFG_PERIODIC  2UL

static inline uint64 csr_read(int csr)
{
    uint64 v;
    __asm__ volatile("csrrd %0, %1" : "=r"(v) : "i"(csr));
    return v;
}

static inline void csr_write(int csr, uint64 v)
{
    __asm__ volatile("csrwr %0, %1" : "+r"(v) : "i"(csr));
}

static inline void csr_xchg(int csr, uint64 mask, uint64 val)
{
    __asm__ volatile("csrxchg %0, %1, %2"
                     : "+r"(val) : "r"(mask), "i"(csr));
}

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

static inline void uart_puthex(uint64 v)
{
    static const char h[] = "0123456789abcdef";
    int i;

    uart_puts("0x");
    for (i = 60; i >= 0; i -= 4)
        uart_putc(h[(v >> i) & 0xf]);
}

#endif
