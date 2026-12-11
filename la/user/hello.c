/* 最小用户态程序：不链接 libc，直接用 syscall 指令 */
static inline long sys3(long n, long a, long b, long c)
{
    register long a0 __asm__("a0") = a;
    register long a1 __asm__("a1") = b;
    register long a2 __asm__("a2") = c;
    register long a7 __asm__("a7") = n;

    __asm__ volatile("syscall 0"
                     : "+r"(a0) : "r"(a1), "r"(a2), "r"(a7) : "memory");
    return a0;
}

void _start(void)
{
    const char msg[] = "hello from LA user mode\n";

    sys3(64, 1, (long)msg, sizeof(msg) - 1);   /* write */
    sys3(93, 0, 0, 0);                         /* exit */
    for (;;)
        ;
}
