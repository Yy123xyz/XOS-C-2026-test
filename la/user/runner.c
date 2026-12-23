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

static long sys_wait4(long pid, int *status, int flags)
{
    return sc5(260, pid, (long)status, flags, 0);
}

static long sys_faccessat(const char *p)
{
    return sc5(48, -100, (long)p, 0, 0);
}

static long sys_openat(int dirfd, const char *p, int flags, int mode)
{
    return sc5(56, dirfd, (long)p, flags, mode);
}

static long sys_close(int fd)
{
    return sc5(57, fd, 0, 0, 0);
}

static long sys_getdents64(int fd, void *buf, long len)
{
    return sc5(61, fd, (long)buf, len, 0);
}

static long sys_lseek(int fd, long off, int whence)
{
    return sc5(62, fd, off, whence, 0);
}

static long sys_kill(long pid, long sig)
{
    return sc5(129, pid, sig, 0, 0);
}

static long sys_sigtimedwait(unsigned long *set, void *info, long *ts)
{
    return sc5(137, (long)set, (long)info, (long)ts, 8);
}

static long sys_gettimeofday(long *tv)
{
    return sc5(169, (long)tv, 0, 0, 0);
}

/*
 * 内核看门狗：seconds 秒后强制 poweroff。第二个参数 0=本组预算，
 * 1=整轮兜底预算。LA 没有信号，卡死的测例只能靠内核定时器收尸。
 */
static long sys_watchdog(long seconds, long global)
{
    return sc5(1023, seconds, global, 0, 0);
}

/* libctest 组期间放大 runtest.exe 的 5s 单测超时（icount 虚拟时间） */
static long sys_timeout_scale(long scale)
{
    return sc5(1025, scale, 0, 0, 0);
}

static int wait_bounded(int pid, int *st, long sec);

/* 内核侧清理：杀光 runner 之外的残留进程并回收测试留下的 memfs 文件 */
static long sys_sweep(void)
{
    return sc5(1024, 0, 0, 0, 0);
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

    /* 不用内核虚拟时间看门狗：icount 下 rdtime 与墙钟不等价，且每组
     * 由 runner 自己的 wait_bounded 超时 kill 子进程后继续。 */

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
            wait_bounded(pid, &st, 15);
        }
    }

    puts("#### OS COMP TEST GROUP END basic");
    puts(suffix);
    puts(" ####\n");
    sys_sweep();
}

static const char *lua_tests[] = {
    "date.lua", "file_io.lua", "max_min.lua", "random.lua", "remove.lua",
    "round_num.lua", "sin30.lua", "sort.lua", "strings.lua",
};

static void run_lua(const char *root, const char *suffix)
{
    int i, pid;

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
            wait_bounded(pid, &st, 15);
        puts("testcase lua ");
        puts(lua_tests[i]);
        puts(((st >> 8) == 0) ? " success\n" : " fail\n");
    }

    puts("#### OS COMP TEST GROUP END lua");
    puts(suffix);
    puts(" ####\n");
    sys_sweep();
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
    /*
     * getdents64 修好后 du/find 会真正遍历完整 LTP 目录树，原先 300s
     * 看门狗会在 busybox-musl 的 find 处把整机 poweroff；现在只由
     * runner 的 wait_bounded 超时杀子进程并继续下一组。
     */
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
        wait_bounded(pid, &st, 360);
    sys_sweep();
}

static long now_sec(void);

/*
 * 跑官方镜像里的整组脚本（libctest/libcbench/lmbench/iozone/
 * cyclictest）。脚本自己打印 GROUP START/END 和 testcase 行。
 * 脚本不存在（本地小镜像）就直接跳过。
 */
static void run_group_script(const char *root, const char *name, long budget_sec)
{
    int pid, st = 0;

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
        /* 官方脚本里有些命令直接写 `busybox`（lmbench 的 mkdir/touch/cp），
         * 必须把测试根放进 PATH，否则 ash 在 /bin 下找不到 busybox。
         * ENOUGH=10000 让 lmbench 跳过 TCG 下每次长达数秒的自动校准
         * （与 RV 08-Syscall 内核注入的环境一致）。 */
        static char pathenv[200];
        char *envs[4];

        app(pathenv, "PATH=");
        app(pathenv + slen(pathenv), root);
        app(pathenv + slen(pathenv), ":/bin:/sbin:/usr/bin:/usr/sbin");
        envs[0] = pathenv;
        envs[1] = (char *)"ENOUGH=10000";
        envs[2] = (char *)"HOME=/";
        envs[3] = 0;
        app(path, root);
        app(path + slen(path), "/busybox");
        app(argv0, "busybox");
        argv[0] = argv0;
        argv[1] = (char *)"sh";
        argv[2] = (char *)name;
        argv[3] = 0;
        sys_execve(path, argv, envs);
        sys_exit(127);
    }
    if (pid > 0) {
        /*
         * 组内超时后 kill 掉整棵子进程树并继续下一组，而不是靠内核
         * 看门狗 poweroff。官方镜像里 iozone/lmbench 任一条卡死时，
         * 这样至少还能拿到后面另一变体/其它组的分。
         */
        unsigned long set = 1UL << 16;   /* SIGCHLD */
        long start = now_sec();

        for (;;) {
            long ts[2];

            if (sys_wait4(pid, &st, 1) == pid)   /* WNOHANG */
                break;
            if (now_sec() - start >= budget_sec) {
                sys_kill(pid, 9);
                sys_wait4(pid, &st, 0);
                break;
            }
            ts[0] = 1;
            ts[1] = 0;
            sys_sigtimedwait(&set, 0, ts);
        }
        while (sys_wait4(-1, &st, 1) > 0)
            ;
        sys_sweep();
    }

    puts("[grp] leave ");
    puts(root);
    puts("/");
    puts(name);
    puts("\n");
}

/*
 * LTP 组：官方 ltp_testcode.sh 是 `for f in ltp/testcases/bin/*; do $f; done`，
 * 但 LA 没有信号投递，LTP 用例自带的 alarm 超时不会触发，任何一个
 * 卡死的用例都会吃掉整组时间。这里在 runner 里自己遍历目录，每个
 * 用例用 sigtimedwait(SIGCHLD, 20s) 限时，超时就 kill 掉再继续。
 */
struct la_dirent64 {
    u64 d_ino;
    long d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

static long now_sec(void)
{
    long tv[2];

    tv[0] = 0;
    tv[1] = 0;
    sys_gettimeofday(tv);
    return tv[0];
}

/*
 * 限时等待子进程；超时只杀这个子进程并 sweep 残留孤儿，绝不靠内核
 * 看门狗 poweroff 整机，避免一个测例/一组拖死后面所有组。
 */
static int wait_bounded(int pid, int *st, long sec)
{
    unsigned long set = 1UL << 16;   /* SIGCHLD */
    long start = now_sec();

    for (;;) {
        long ts[2];

        if (sys_wait4(pid, st, 1) == pid)
            return 0;
        if (now_sec() - start >= sec) {
            sys_kill(pid, 9);
            for (;;) {
                if (sys_wait4(pid, st, 1) == pid)
                    break;
                if (now_sec() - start >= sec + 5) {
                    if (st)
                        *st = 9 << 8;
                    break;
                }
                ts[0] = 1;
                ts[1] = 0;
                sys_sigtimedwait(&set, 0, ts);
            }
            sys_sweep();
            if (st && (st[0] & 0x7f) == 0)
                *st = 9 << 8;
            return -1;
        }
        ts[0] = 1;
        ts[1] = 0;
        sys_sigtimedwait(&set, 0, ts);
    }
}

static void ltp_run_one(const char *root, const char *name)
{
    char path2[200], a0[200], proot[80], ppath[240];
    char *argv[2];
    char *envs[4];
    int pid, st = 0, code;
    unsigned long set = 1UL << 16;   /* SIGCHLD = 17 */
    long ts[2];

    app(path2, root);
    app(path2 + slen(path2), "/ltp/testcases/bin/");
    app(path2 + slen(path2), name);

    /* 与官方 ltp_testcode.sh 相同的用例标记，平台按它把 Summary 归属
     * 到具体用例；必须打印在用例输出之前。 */
    puts("RUN LTP CASE ");
    puts(name);
    puts("\n");

    /* LTP 数据文件通过 LTPROOT 定位；LA 没有 chroot，用物理路径 */
    app(proot, "LTPROOT=");
    app(proot + slen(proot), root);
    app(proot + slen(proot), "/ltp");
    /* 官方脚本会把 testcases/bin 放进 PATH，用例间会互相 exec 辅助程序 */
    app(ppath, "PATH=");
    app(ppath + slen(ppath), root);
    app(ppath + slen(ppath), "/ltp/testcases/bin:");
    app(ppath + slen(ppath), root);
    app(ppath + slen(ppath), "/bin:/bin:/sbin:/usr/bin:/usr/sbin:/usr/local/bin");
    envs[0] = ppath;
    envs[1] = proot;
    envs[2] = (char *)"TMPDIR=/tmp";
    envs[3] = 0;

    pid = (int)sys_clone();
    if (pid == 0) {
        app(a0, path2);
        argv[0] = a0;
        argv[1] = 0;
        sys_execve(path2, argv, envs);
        sys_exit(127);
    }
    if (pid <= 0) {
        puts("FAIL LTP CASE ");
        puts(name);
        puts(" : 125\n");
        return;
    }

    /*
     * 5 秒足够正常 LTP 用例（多在 1s 内结束，access01 的 199 条
     * 断言也只要 1-2s）；LA 没有信号，需要 alarm/pause 的用例只能
     * 靠这个超时收掉。超时缩短到 5s 后同样预算能多覆盖 ~50% 用例，
     * 而 LTP 计分是所有用例 passed 断言之和。
     */
    ts[0] = 5;
    ts[1] = 0;
    if (sys_sigtimedwait(&set, 0, ts) != 17)
        sys_kill(pid, 9);
    sys_wait4(pid, &st, 0);

    /* 官方脚本打印 `<test>` 的退出码；被 SIGKILL 超时收掉时为 137。 */
    if ((st & 0x7f) == 0)
        code = (st >> 8) & 0xff;
    else
        code = 128 + (st & 0x7f);
    puts("FAIL LTP CASE ");
    puts(name);
    puts(" : ");
    put_uint((unsigned long)code);
    puts("\n");

    /*
     * LTP 用例可能留下被 reparent 到 runner 的子进程：非阻塞地把
     * 已经退出的收掉，避免 16 个进程槽被僵尸占满。
     */
    while (sys_wait4(-1, &st, 1) > 0)
        ;
    sys_sweep();
}

static int name_cmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static void name_copy(char *dst, const char *src)
{
    int k = 0;

    while (src[k] && k < 127) {
        dst[k] = src[k];
        k++;
    }
    dst[k] = 0;
}

/*
 * ext4 的 getdents 返回哈希序，而官方脚本 `for f in bin/*` 是字典序。
 * 每轮全目录扫描挑出比 last 大的最小名字，保证预算优先花在字典序
 * 靠前的用例上（access/dup/stat 这些断言多的都在前面）。
 */
static int ltp_pick_next(long fd, char *last)
{
    static char dbuf[4096];
    char best[128];
    int found = 0;
    long n;

    sys_lseek(fd, 0, 0);
    for (;;) {
        unsigned int off = 0;

        n = sys_getdents64(fd, dbuf, (long)sizeof(dbuf));
        if (n <= 0)
            break;
        while (off < (unsigned int)n) {
            struct la_dirent64 *d = (struct la_dirent64 *)(dbuf + off);
            char nm[128];

            if (d->d_reclen == 0)
                break;
            if ((d->d_type == 8 || d->d_type == 0) && d->d_name[0]) {
                name_copy(nm, d->d_name);
                if (name_cmp(nm, ".") && name_cmp(nm, "..") &&
                    name_cmp(nm, last) > 0 &&
                    (!found || name_cmp(nm, best) < 0)) {
                    name_copy(best, nm);
                    found = 1;
                }
            }
            off += d->d_reclen;
        }
    }
    if (found)
        name_copy(last, best);
    return found;
}

static void run_ltp_dir(const char *root, long budget_sec)
{
    char dir[160], name[128];
    long fd, start;

    app(dir, root);
    app(dir + slen(dir), "/ltp/testcases/bin");
    if (sys_chdir(root) < 0)
        return;
    fd = sys_openat(-100, dir, 0x10000, 0);   /* O_RDONLY|O_DIRECTORY */
    if (fd < 0)
        return;

    puts("[ltp] enter ");
    puts(root);
    puts("\n");
    puts("#### OS COMP TEST GROUP START ltp-");
    puts(root + (root[0] == '/' ? 1 : 0));
    puts(" ####\n");
    start = now_sec();
    name[0] = 0;

    while (ltp_pick_next(fd, name)) {
        ltp_run_one(root, name);
        if (now_sec() - start > budget_sec) {
            puts("[ltp] budget ");
            puts(root);
            puts("\n");
            break;
        }
    }
    sys_close(fd);
    puts("[ltp] leave ");
    puts(root);
    puts("\n");
    /* 即使预算耗尽也必须输出 END，否则平台会丢弃整组结果。 */
    puts("#### OS COMP TEST GROUP END ltp-");
    puts(root + (root[0] == '/' ? 1 : 0));
    puts(" ####\n");
}

void _start(void)
{
    /*
     * 先给整轮一个兜底上限：即使某一组连看门狗都没来得及重置，
     * 也不会把评测机的 LA 轮拖到超时（超时会把整轮判 0）。
     */
    puts("LA RUNNER START\n");
    /*
     * 平台 QEMU 超时是墙钟 7200s，而 -icount 下 rdtime 是虚拟时间
     * （8ns/指令），两者不再等价；再用 6900s 虚拟时间的全局看门狗
     * 可能在墙钟还有余量时提前 poweroff。runner 正常结束会由
     * proc_exit(pid 1) 关机，异常则交给平台 7200s 墙钟兜底，因此
     * 这里关闭全局虚拟时间看门狗（0=禁用）。
     */
    sys_watchdog(0, 1);

    /* 与官方 run-all.sh 一致：每组先 glibc 再 musl，保证一组出问题
     * 时另一列的基础组已经拿到分。 */
    run_variant("/glibc", "-glibc");
    run_variant("/musl", "-musl");
    run_lua("/glibc", "-glibc");
    run_lua("/musl", "-musl");
    run_busybox("/glibc", "-glibc");
    run_busybox("/musl", "-musl");

    /*
     * 重负载组按“分值/危险度”排序：
     *   1. cyclictest（依赖 pthread + POSIX 定时器，先跑）
     *   2. libctest-musl（215 分）
     *   3. LTP glibc/musl（各 ~340 分，runner 内每个用例 5s 超时）
     *   4. libcbench / iozone
     *   5. lmbench（benchmp 依赖 setitimer+SIGALRM；放在最后，卡死时
     *      只损失本组，前面已经输出的组标记都保留）
     */
    run_group_script("/glibc", "cyclictest_testcode.sh", 120);
    run_group_script("/musl", "cyclictest_testcode.sh", 120);
    sys_timeout_scale(3);
    run_group_script("/musl", "libctest_testcode.sh", 600);
    sys_timeout_scale(1);
    run_group_script("/glibc", "libcbench_testcode.sh", 240);
    run_group_script("/musl", "libcbench_testcode.sh", 240);
    run_group_script("/glibc", "lmbench_testcode.sh", 300);
    run_group_script("/musl", "lmbench_testcode.sh", 300);
    run_group_script("/glibc", "iozone_testcode.sh", 600);
    run_group_script("/musl", "iozone_testcode.sh", 600);

    /*
     * LTP 放最后：它用例多、卡死/内存压力最大，万一出问题也只
     * 牺牲 LTP 后面没跑到的部分，前面的性能组已经拿分。每个用例
     * 5s 超时（约 346 个用例最坏 1730s），预算给 1800s 覆盖整组，
     * 结束后 sys_sweep() 回收孤儿和 memfs 文件。
     */
    run_ltp_dir("/glibc", 1800);
    run_ltp_dir("/musl", 1800);

    puts("LA RUNNER DONE\n");
    sys_exit(0);
}
