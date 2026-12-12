#include "la.h"
#include "ext4.h"
#include "string.h"

#define MAX_PROCS 8
#define TF_BASE   0x218000UL      /* 进程 0 的 trapframe；后续每 0x200 一个 */
#define TF_STRIDE 0x200UL

enum { P_FREE, P_READY, P_RUNNING, P_BLOCKED, P_ZOMBIE };

struct proc {
    int pid;
    int state;
    int parent;
    int status;
    uint64 root;
    uint64 wait_uptr;
    int block_wait;                    /* 1=阻塞在 wait4，别被管道唤醒 */
};

static struct proc procs[MAX_PROCS];
static int current;
static int next_pid = 2;

int proc_index(void)
{
    return current;
}

static volatile uint64 *tf_slot(int i)
{
    return (volatile uint64 *)(TF_BASE + (uint64)i * TF_STRIDE);
}

static int pid_index(int pid)
{
    int i;

    for (i = 0; i < MAX_PROCS; i++)
        if (procs[i].state != P_FREE && procs[i].pid == pid)
            return i;
    return -1;
}

void proc_init(uint64 root, uint64 entry)
{
    int i;

    (void)entry;
    for (i = 0; i < MAX_PROCS; i++) {
        procs[i].state = P_FREE;
        procs[i].pid = 0;
    }
    procs[0].pid = 1;
    procs[0].state = P_RUNNING;
    procs[0].parent = 0;
    procs[0].root = root;
    current = 0;
    fs_la_init();
    la_pgd_root = root;
    csr_write(CSR_SAVE1, (uint64)tf_slot(0));
}

static void switch_to(int i)
{
    current = i;
    procs[i].state = P_RUNNING;
    la_pgd_root = procs[i].root;
    csr_write(CSR_PGDL, procs[i].root);
    csr_write(CSR_PGDH, 0);
    csr_write(CSR_SAVE1, (uint64)tf_slot(i));
    __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory");
    la_tlb_prefill_kernel();
}

void proc_block_current(void)
{
    procs[current].state = P_BLOCKED;
    procs[current].block_wait = 0;
}

void proc_wake_blocked(void)
{
    int i;

    for (i = 0; i < MAX_PROCS; i++)
        if (procs[i].state == P_BLOCKED && !procs[i].block_wait)
            procs[i].state = P_READY;
}

void proc_schedule(void)
{
    int i;

    for (i = 0; i < MAX_PROCS; i++) {
        if (i != current && procs[i].state == P_READY) {
            switch_to(i);
            return;
        }
    }
    if (procs[current].state == P_RUNNING)
        return;
    for (;;) {
        for (i = 0; i < MAX_PROCS; i++)
            if (procs[i].state == P_READY) {
                switch_to(i);
                return;
            }
        __asm__ volatile("idle 0");
    }
}

int proc_fork(volatile uint64 *tf)
{
    int i, pid;

    for (i = 1; i < MAX_PROCS; i++)
        if (procs[i].state == P_FREE)
            break;
    if (i == MAX_PROCS)
        return -1;

    pid = next_pid++;
    procs[i].pid = pid;
    procs[i].state = P_READY;
    procs[i].parent = procs[current].pid;
    procs[i].status = 0;
    procs[i].root = la_vm_copy_root(procs[current].root);
    fs_la_after_fork(current, i);
    {
        volatile uint64 *ctf = tf_slot(i);
        int k;

        for (k = 0; k < TF_BYTES / 8; k++)
            ctf[k] = tf[k];
        ctf[TF_A0] = 0;
        /* 子进程从 clone 返回，也要跳过 ecall */
        ctf[TF_ERA] += 4;
    }
    tf[TF_A0] = (uint64)pid;
    return 0;
}

static int strchr2(const char *p)
{
    while (*p) {
        if (*p == '/')
            return 1;
        p++;
    }
    return 0;
}

#define EXEC_MAX_ARGS 8
static char argbuf[EXEC_MAX_ARGS][256];
static char envbuf[EXEC_MAX_ARGS][256];

static int copy_str_u64(char *dst, uint64 uva, int max)
{
    int i;

    for (i = 0; i < max - 1; i++) {
        dst[i] = (char)la_get_user(uva + i, 1);
        if (!dst[i])
            return 0;
    }
    dst[max - 1] = 0;
    return 0;
}

/* 在新地址空间里构造 argc/argv/envp/auxv 初始栈，返回最终 sp */
static uint64 build_user_stack(uint64 root, uint64 entry, uint64 phdr_va,
                               int phnum, int phent, uint64 at_base,
                               uint64 at_entry, char (*args)[256],
                               int argc, char (*envs)[256], int envc)
{
    uint64 top = (USER_STACK_TOP - 16) & ~15ULL;
    uint64 argp[EXEC_MAX_ARGS], envp[EXEC_MAX_ARGS];
    uint64 rnd_va;
    int i;

    la_pgd_root = root;

    /* 16 字节 AT_RANDOM 数据 */
    top -= 16;
    rnd_va = top;
    for (i = 0; i < 16; i++)
        la_put_user(top + i, (uint64)(0x5a + i), 1);

    /* 字符串（从高地址往下放） */
    for (i = envc - 1; i >= 0; i--) {
        int n = (int)strlen(envs[i]) + 1;
        int k;

        top -= (uint64)n;
        for (k = 0; k < n; k++)
            la_put_user(top + k, (uint64)(unsigned char)envs[i][k], 1);
        envp[i] = top;
    }
    for (i = argc - 1; i >= 0; i--) {
        int n = (int)strlen(args[i]) + 1;
        int k;

        top -= (uint64)n;
        for (k = 0; k < n; k++)
            la_put_user(top + k, (uint64)(unsigned char)args[i][k], 1);
        argp[i] = top;
    }

    top &= ~15ULL;

    /* auxv */
    {
        uint64 aux[32];
        int na = 0;

        aux[na++] = 6;  aux[na++] = 4096;          /* AT_PAGESZ */
        aux[na++] = 25; aux[na++] = rnd_va;        /* AT_RANDOM */
        aux[na++] = 11; aux[na++] = 0;             /* AT_UID */
        aux[na++] = 12; aux[na++] = 0;             /* AT_EUID */
        aux[na++] = 13; aux[na++] = 0;             /* AT_GID */
        aux[na++] = 14; aux[na++] = 0;             /* AT_EGID */
        aux[na++] = 17; aux[na++] = 100;           /* AT_CLKTCK */
        aux[na++] = 9;  aux[na++] = at_entry;      /* AT_ENTRY */
        if (at_base) {
            aux[na++] = 7;  aux[na++] = at_base;   /* AT_BASE */
        }
        if (phdr_va) {
            aux[na++] = 3; aux[na++] = phdr_va;    /* AT_PHDR */
            aux[na++] = 4; aux[na++] = (uint64)phent;
            aux[na++] = 5; aux[na++] = (uint64)phnum;
        }
        aux[na++] = 0; aux[na++] = 0;              /* AT_NULL */

        /* 用 auxv 上方的 8 字节 padding 把最终 sp 调成 16 对齐 */
        {
            uint64 total = 8 + (uint64)(argc + 1) * 8 +
                           (uint64)(envc + 1) * 8 + (uint64)na * 8;

            if ((top - total) & 15)
                top -= 8;
        }
        top -= (uint64)na * 8;
        for (i = 0; i < na; i++)
            la_put_user(top + (uint64)i * 8, aux[i], 8);
    }

    /* envp 指针 + NULL */
    top -= (uint64)(envc + 1) * 8;
    for (i = 0; i < envc; i++)
        la_put_user(top + (uint64)i * 8, envp[i], 8);
    la_put_user(top + (uint64)envc * 8, 0, 8);

    /* argv 指针 + NULL */
    top -= (uint64)(argc + 1) * 8;
    for (i = 0; i < argc; i++)
        la_put_user(top + (uint64)i * 8, argp[i], 8);
    la_put_user(top + (uint64)argc * 8, 0, 8);

    /* argc 紧跟在 argv 前面 */
    top -= 8;
    la_put_user(top, (uint64)argc, 8);
    return top;
}

uint64 proc_boot_stack(uint64 root, uint64 entry, uint64 phdr_va,
                       int phnum, int phent, uint64 at_base,
                       uint64 at_entry, const char *path)
{
    static char a[1][256];
    int i;

    for (i = 0; i < 255 && path[i]; i++)
        a[0][i] = path[i];
    a[0][i] = 0;
    return build_user_stack(root, entry, phdr_va, phnum, phent, at_base,
                            at_entry, a, 1, 0, 0);
}

int proc_exec(volatile uint64 *tf, uint64 path_uva, uint64 argv_uva,
              uint64 envp_uva)
{
    char path[128];
    char rpath[160];
    uint64 root, entry, phdr_va = 0, brk_end = 0, at_base = 0, at_entry = 0;
    uint64 old_root;
    int phnum = 0, phent = 0;
    int argc = 0, envc = 0, i;

    for (i = 0; i < 127; i++) {
        path[i] = (char)la_get_user(path_uva + i, 1);
        if (!path[i])
            break;
    }
    path[127] = 0;

    /* execve 的路径可能是相对的（busybox 脚本里的 ./busybox、./lua），
     * EXT4 加载器只认磁盘绝对路径，先按进程 cwd 解析。 */
    fs_la_resolve(path, rpath, sizeof(rpath));

    /* argv/envp 必须在切换地址空间之前从旧空间拷出来 */
    if (argv_uva) {
        for (i = 0; i < EXEC_MAX_ARGS; i++) {
            uint64 p = la_get_user(argv_uva + (uint64)i * 8, 8);

            if (!p)
                break;
            copy_str_u64(argbuf[i], p, 256);
            argc++;
        }
    }
    if (envp_uva) {
        for (i = 0; i < EXEC_MAX_ARGS; i++) {
            uint64 p = la_get_user(envp_uva + (uint64)i * 8, 8);

            if (!p)
                break;
            copy_str_u64(envbuf[i], p, 256);
            envc++;
        }
    }
    if (argc == 0) {
        copy_str_u64(argbuf[0], path_uva, 256);
        argc = 1;
    }

    {
        int err = la_load_elf_ext4(rpath, &root, &entry, &phdr_va, &phnum,
                                   &phent, &brk_end, &at_base, &at_entry);

        if (err != 0) {
            /* /bin/<applet> 不存在时回退到 busybox（argv[0] 仍是 applet 名） */
            const char *p = path + 1;

            while (*p && *p != '/')
                p++;
            if (path[0] == '/' && *p == '/' && p[1] &&
                strchr2(p + 1) == 0) {
                const char *bb = "/bin/busybox";
                int bi;

                for (bi = 0; bi < 127 && bb[bi]; bi++)
                    path[bi] = bb[bi];
                path[bi] = 0;
                err = la_load_elf_ext4(path, &root, &entry, &phdr_va,
                                       &phnum, &phent, &brk_end, &at_base,
                                       &at_entry);
            }
            if (err != 0) {
                /* 串口直接留一行，runner 的 stdout 丢了也能定位 */
                uart_puts("[exec] fail ");
                uart_puts(rpath);
                uart_puts(" err=");
                uart_puthex((uint64)(-err));
                uart_puts("\n");
                return err;
            }
        }
    }

    /* /glibc/xxx 或 /musl/xxx：动态链接器之后打开的 /lib/... 需要映射 */
    fs_la_set_root(rpath);

    old_root = procs[current].root;
    procs[current].root = root;
    fs_la_set_brk(brk_end);
    {
        uint64 sp = build_user_stack(root, entry, phdr_va, phnum, phent,
                                     at_base, at_entry, argbuf, argc,
                                     envbuf, envc);

        csr_write(CSR_PGDL, root);
        csr_write(CSR_PGDH, 0);
        __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory");
        la_tlb_prefill_kernel();

        if (old_root && old_root != root)
            la_free_user_root(old_root);

        for (i = 0; i < TF_BYTES / 8; i++)
            tf[i] = 0;
        tf[TF_ERA] = entry;
        tf[TF_PRMD] = 0x17;           /* PLV3 | IE | PG */
        tf[TF_SP] = sp;
    }
    fs_la_on_exec();
    return 0;
}

void proc_exit(volatile uint64 *tf, int status)
{
    int pp;

    (void)tf;
    fs_la_on_exit();

    /* 1 号进程（init / 内置 runner）退出 = 全部测试跑完，关机 */
    if (procs[current].pid == 1)
        la_poweroff();

    procs[current].state = P_ZOMBIE;
    procs[current].status = status & 0xff;

    pp = pid_index(procs[current].parent);
    if (pp >= 0 && procs[pp].state == P_BLOCKED) {
        volatile uint64 *ptf = tf_slot(pp);

        ptf[TF_A0] = (uint64)procs[current].pid;
        if (procs[pp].wait_uptr) {
            /*
             * 此时 la_pgd_root 还是退出子进程的地址空间。wait4 的
             * status 必须写进父进程的栈，否则只有子进程那份 fork
             * 拷贝被改到，父进程读到的仍是栈上的旧值，waitpid 判定
             * 失败。临时切到父进程的页表根再写。
             */
            uint64 save_root = la_pgd_root;

            la_pgd_root = procs[pp].root;
            la_put_user(procs[pp].wait_uptr,
                        (uint64)(procs[current].status << 8), 4);
            la_pgd_root = save_root;
        }
        procs[pp].wait_uptr = 0;
        procs[pp].block_wait = 0;
        procs[pp].state = P_READY;
        procs[current].state = P_FREE;
    }

    /* 归还退出进程的用户页和页表，否则每次 exec/fork 都会永久
     * 泄漏一份地址空间，跑满测试组之前就把 1GB PMM 耗尽。 */
    {
        uint64 r = procs[current].root;

        procs[current].root = 0;
        if (r)
            la_free_user_root(r);
    }

    /* 切换后必须返回，让 trap.S 用新的 tf ertn；
     * 不能在这里 idle，否则 CPU 会停住而不是进入下一个进程。 */
    proc_schedule();
}

/* 返回 pid、-ECHILD，或 WAIT_BLOCK 表示已标记 BLOCKED、调用者负责调度 */
int proc_wait(volatile uint64 *tf, int pid, uint64 uptr)
{
    int i, has_child = 0;

    (void)tf;
    for (i = 1; i < MAX_PROCS; i++) {
        if (procs[i].state == P_ZOMBIE &&
            procs[i].parent == procs[current].pid &&
            (pid <= 0 || procs[i].pid == pid)) {
            int c = procs[i].pid;
            int st = procs[i].status;

            procs[i].state = P_FREE;
            if (uptr)
                la_put_user(uptr, (uint64)(st << 8), 4);
            return c;
        }
    }
    for (i = 1; i < MAX_PROCS; i++)
        if (procs[i].state != P_FREE && procs[i].parent == procs[current].pid)
            has_child = 1;
    if (!has_child)
        return -10;                    /* ECHILD */
    procs[current].state = P_BLOCKED;
    procs[current].wait_uptr = uptr;
    procs[current].block_wait = 1;
    return 0x7fff;                     /* WAIT_BLOCK */
}

int proc_getpid(void)
{
    return procs[current].pid;
}

int proc_getppid(void)
{
    return procs[current].parent;
}
