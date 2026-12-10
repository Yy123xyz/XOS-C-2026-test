/* fork + exec + wait 的最小测试（纯 syscall，不链接 libc） */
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
    long pid = sc(220, 17, 0, 0, 0);       /* clone(SIGCHLD) */

    if (pid == 0) {
        char cmsg[] = "child: exec\n";

        sc(64, 1, (long)cmsg, sizeof(cmsg) - 1, 0);
        sc(221, (long)"/bin/hello", 0, 0, 0);
        sc(93, 1, 0, 0, 0);                /* exec 失败则 exit(1) */
    }

    {
        int st = -1;
        long r = sc(260, -1, (long)&st, 0, 0);
        char msg[] = "parent: wait returned\n";

        (void)r;
        (void)st;
        sc(64, 1, (long)msg, sizeof(msg) - 1, 0);
    }

    /* 测 openat/read：读磁盘上的 /hello.txt */
    {
        char buf[64];
        long fd = sc(56, -100, (long)"/hello.txt", 0, 0);
        char pre[] = "file: ";

        if (fd >= 0) {
            long n = sc(63, fd, (long)buf, sizeof(buf) - 1, 0);

            sc(64, 1, (long)pre, sizeof(pre) - 1, 0);
            if (n > 0)
                sc(64, 1, (long)buf, n, 0);
            sc(57, fd, 0, 0, 0);
        }
    }
    sc(93, 0, 0, 0, 0);
    for (;;)
        ;
}
