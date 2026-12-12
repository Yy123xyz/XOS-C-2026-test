/*
 * LA 上的最小测试驱动：不依赖 busybox，直接按官方 run-all.sh 的
 * 顺序 fork/exec 每个 basic 测例。官方 basic 测试是 freestanding
 * 静态 ELF（VA 0/0x1000），只需要 clone/execve/wait4/chdir/write。
 *
 * 输出格式与官方脚本保持一致：
 *   #### OS COMP TEST GROUP START basic-glibc ####
 *   Testing brk :
 *   ...
 */
typedef unsigned long u64;

static inline long sc5(long n, long a, long b, long c, long d)
{
    register long a0 __asm__("a0") = a;
    register long a1 __asm__("a1") = b;
    register long a2 __asm__("a2") = c;
    register long a3 __asm__("a3") = d;
    register long a7 __asm__("a7") = n;

    __asm__ volatile("syscall 0"
                     : "+r"(a0) : "r"(a1), "r"(a2), "r"(a3), "r"(a7)
                     : "memory");
    return a0;
}

static long sys_write(int fd, const void *buf, u64 len)
{
    return sc5(64, fd, (long)buf, (long)len, 0);
}

static long sys_chdir(const char *p)
{
    return sc5(49, (long)p, 0, 0, 0);
}

static long sys_clone(void)
{
    return sc5(220, 17 /* SIGCHLD */, 0, 0, 0);
}

static long sys_execve(const char *p, char **argv, char **envp)
{
    return sc5(221, (long)p, (long)argv, (long)envp, 0);
}

static long sys_wait4(long pid, int *status)
{
    return sc5(260, pid, (long)status, 0, 0);
}

static long sys_faccessat(const char *p)
{
    return sc5(48, -100, (long)p, 0, 0);
}

/*
 * 内核看门狗：seconds 秒后强制 poweroff。第二个参数 0=本组预算，
 * 1=整轮兜底预算。LA 没有信号，卡死的测例只能靠内核定时器收尸。
 */
static long sys_watchdog(long seconds, long global)
{
    return sc5(1023, seconds, global, 0, 0);
}

static void sys_exit(int code)
{
    sc5(93, code, 0, 0, 0);
    for (;;)
        ;
}

static int slen(const char *s)
{
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static void puts(const char *s)
{
    sys_write(1, s, (u64)slen(s));
}

static void put_uint(unsigned long v)
{
    char b[24];
    int n = 0;

    if (v == 0) {
        sys_write(1, "0", 1);
        return;
    }
    while (v && n < 23) {
        b[n++] = '0' + (v % 10);
        v /= 10;
    }
    while (n > 0) {
        n--;
        sys_write(1, &b[n], 1);
    }
}

static char *app(char *d, const char *s)
{
    while (*s)
        *d++ = *s++;
    *d = 0;
    return d;
}

static const char *tests[] = {
    "brk", "chdir", "clone", "close", "dup2", "dup", "execve", "exit",
    "fork", "fstat", "getcwd", "getdents", "getpid", "getppid",
    "gettimeofday", "mkdir_", "mmap", "mount", "munmap", "openat",
    "open", "pipe", "read", "sleep", "times", "umount", "uname",
    "unlink", "wait", "waitpid", "write", "yield",
};

static char path[160];
static char dir[80];
static char argv0[160];
static char *argv[4];
static char *envp[2] = { "PATH=/bin", 0 };

static void run_variant(const char *root, const char *suffix)
{
    int i, pid;

    sys_watchdog(300, 0);              /* basic 一组 5 分钟上限 */

    /* 目录不存在就跳过这个变体 */
    app(dir, root);
    app(dir + slen(dir), "/basic");
    if (sys_chdir(dir) < 0) {
        puts("LA SKIP basic");
        puts(suffix);
        puts(": no ");
        puts(dir);
        puts("\n");
        return;
    }

    puts("#### OS COMP TEST GROUP START basic");
    puts(suffix);
    puts(" ####\n");

    for (i = 0; i < (int)(sizeof(tests) / sizeof(tests[0])); i++) {
        app(path, root);
        app(path + slen(path), "/basic/");
        app(path + slen(path), tests[i]);

        puts("Testing ");
        puts(tests[i]);
        puts(" :\n");

        pid = (int)sys_clone();
        if (pid == 0) {
            long er;

            app(argv0, path);
            argv[0] = argv0;
            argv[1] = 0;
            er = sys_execve(path, argv, envp);
            puts("runner: exec failed: ");
            puts(path);
            puts(" err=");
            put_uint((unsigned long)(-er));
            puts("\n");
            sys_exit(127);
        }
        if (pid > 0) {
            int st = 0;
            sys_wait4(pid, &st);
        }
    }

    puts("#### OS COMP TEST GROUP END basic");
    puts(suffix);
    puts(" ####\n");
}

static const char *lua_tests[] = {
    "date.lua", "file_io.lua", "max_min.lua", "random.lua", "remove.lua",
    "round_num.lua", "sin30.lua", "sort.lua", "strings.lua",
};

static void run_lua(const char *root, const char *suffix)
{
    int i, pid;

    sys_watchdog(180, 0);
    if (sys_chdir(root) < 0) {
        puts("LA SKIP lua");
        puts(suffix);
        puts(": no root\n");
        return;
    }

    puts("#### OS COMP TEST GROUP START lua");
    puts(suffix);
    puts(" ####\n");

    for (i = 0; i < (int)(sizeof(lua_tests) / sizeof(lua_tests[0])); i++) {
        int st = 0;

        pid = (int)sys_clone();
        if (pid == 0) {
            long er;

            app(path, root);
            app(path + slen(path), "/lua");
            app(argv0, "lua");
            argv[0] = argv0;
            argv[1] = (char *)lua_tests[i];
            argv[2] = 0;
            er = sys_execve(path, argv, envp);
            puts("runner: lua exec failed: ");
            puts(path);
            puts(" err=");
            put_uint((unsigned long)(-er));
            puts("\n");
            sys_exit(127);
        }
        if (pid > 0)
            sys_wait4(pid, &st);
        puts("testcase lua ");
        puts(lua_tests[i]);
        puts(((st >> 8) == 0) ? " success\n" : " fail\n");
    }

    puts("#### OS COMP TEST GROUP END lua");
    puts(suffix);
    puts(" ####\n");
}

/*
 * busybox 组：直接跑官方脚本，让镜像里的 busybox 自己输出
 * START/END 和 testcase 行。目前本地 8.3 工具链的静态 glibc
 * busybox 在 TLS 初始化处崩溃（组标记都不会打印）；评测机的
 * gcc-13 构建版本若正常，这一组就能直接得分。
 */
static void run_busybox(const char *root, const char *suffix)
{
    int pid, st = 0;

    (void)suffix;
    sys_watchdog(300, 0);
    if (sys_chdir(root) < 0)
        return;

    pid = (int)sys_clone();
    if (pid == 0) {
        app(path, root);
        app(path + slen(path), "/busybox");
        app(argv0, "busybox");
        argv[0] = argv0;
        argv[1] = (char *)"sh";
        argv[2] = (char *)"busybox_testcode.sh";
        argv[3] = 0;
        sys_execve(path, argv, envp);
        puts("runner: busybox exec failed: ");
        puts(path);
        puts("\n");
        sys_exit(127);
    }
    if (pid > 0)
        sys_wait4(pid, &st);
}

/*
 * 跑官方镜像里的整组脚本（libctest/libcbench/lmbench/iozone/
 * cyclictest）。脚本自己打印 GROUP START/END 和 testcase 行。
 * 脚本不存在（本地小镜像）就直接跳过。
 */
static void run_group_script(const char *root, const char *name, long budget_sec)
{
    int pid, st = 0;

    sys_watchdog(budget_sec, 0);
    if (sys_chdir(root) < 0)
        return;
    if (sys_faccessat(name) < 0)
        return;

    /* 组前后各留一行：runner 中途挂掉时能看出走到哪一组 */
    puts("[grp] enter ");
    puts(root);
    puts("/");
    puts(name);
    puts("\n");

    pid = (int)sys_clone();
    if (pid == 0) {
        app(path, root);
        app(path + slen(path), "/busybox");
        app(argv0, "busybox");
        argv[0] = argv0;
        argv[1] = (char *)"sh";
        argv[2] = (char *)name;
        argv[3] = 0;
        sys_execve(path, argv, envp);
        sys_exit(127);
    }
    if (pid > 0)
        sys_wait4(pid, &st);

    puts("[grp] leave ");
    puts(root);
    puts("/");
    puts(name);
    puts("\n");
}

void _start(void)
{
    /*
     * 先给整轮一个兜底上限：即使某一组连看门狗都没来得及重置，
     * 也不会把评测机的 LA 轮拖到超时（超时会把整轮判 0）。
     */
    puts("LA RUNNER START\n");
    sys_watchdog(2700, 1);

    /* 与官方 run-all.sh 一致：每组先 glibc 再 musl，保证一组出问题
     * 时另一列的基础组已经拿到分。 */
    run_variant("/glibc", "-glibc");
    run_variant("/musl", "-musl");
    run_lua("/glibc", "-glibc");
    run_lua("/musl", "-musl");
    run_busybox("/glibc", "-glibc");
    run_busybox("/musl", "-musl");

    /*
     * 重负载组按“分值/稳定性”排序：libctest-musl 是 LA 最大的一块
     * （213 分），iozone 次之（67 分），libcbench 最后。
     * 上一轮 LA 在 libcbench-musl 里触发了内核异常后关机，后面的组
     * 全部没跑到；因此把 libcbench 放到最后，即使它把内核弄挂，
     * libctest/iozone 的输出也已经落盘。
     */
    run_group_script("/musl", "libctest_testcode.sh", 900);
    run_group_script("/glibc", "iozone_testcode.sh", 600);
    run_group_script("/musl", "iozone_testcode.sh", 600);
    run_group_script("/glibc", "libcbench_testcode.sh", 300);
    run_group_script("/musl", "libcbench_testcode.sh", 300);

    /*
     * lmbench / cyclictest 暂时不跑：
     *  - lmbench 的 benchmp 靠 setitimer+SIGALRM 停止子进程，LA 既没有
     *    信号投递也没有 setitimer，会永久等待（上一轮就卡在这里）；
     *  - cyclictest 依赖 pthread(CLONE_VM)，LA 的 clone 还不支持线程。
     * 等这两块内核设施补齐再打开，避免再拖死整轮。
     */
#if 0
    run_group_script("/glibc", "lmbench_testcode.sh", 600);
    run_group_script("/musl", "lmbench_testcode.sh", 600);
    run_group_script("/glibc", "cyclictest_testcode.sh", 300);
    run_group_script("/musl", "cyclictest_testcode.sh", 300);
#endif

    puts("LA RUNNER DONE\n");
    sys_exit(0);
}
