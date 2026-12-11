/* init：exec busybox 跑一条命令，用来验证 argv/envp 与 busybox 启动 */
static inline long sc(long n, long a, long b, long c, long d)
{
    register long a0 __asm__("a0") = a;
    register long a1 __asm__("a1") = b;
    register long a2 __asm__("a2") = c;
    register long a3 __asm__("a3") = d;
    register long a7 __asm__("a7") = n;

    __asm__ volatile("syscall 0"
                     : "+r"(a0)
                     : "r"(a1), "r"(a2), "r"(a3), "r"(a7)
                     : "memory");
    return a0;
}

void _start(void)
{
    static char *argv[] = { "/bin/busybox", "sh", "-c",
    "echo hi | cat; echo file > /tmp/x; cat /tmp/x; mkdir /d; cd /d; pwd", 0 };
    static char *envp[] = { "PATH=/bin", 0 };
    char msg[] = "init: exec busybox failed\n";

    sc(221, (long)"/bin/busybox", (long)argv, (long)envp, 0);
    sc(64, 1, (long)msg, sizeof(msg) - 1, 0);
    sc(93, 1, 0, 0, 0);
    for (;;)
        ;
}
