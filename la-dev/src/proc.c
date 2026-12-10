#include "la.h"
#include "ext4.h"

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
};

static struct proc procs[MAX_PROCS];
static int current;
static int next_pid = 2;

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

int proc_exec(volatile uint64 *tf, uint64 path_uva)
{
    char path[128];
    uint64 root, entry;
    int i;

    for (i = 0; i < 127; i++) {
        path[i] = (char)la_get_user(path_uva + i, 1);
        if (!path[i])
            break;
    }
    path[127] = 0;

    if (la_load_elf_ext4(path, &root, &entry) != 0)
        return -1;

    procs[current].root = root;
    la_pgd_root = root;
    csr_write(CSR_PGDL, root);
    csr_write(CSR_PGDH, 0);
    __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory");

    for (i = 0; i < TF_BYTES / 8; i++)
        tf[i] = 0;
    tf[TF_ERA] = entry;
    tf[TF_PRMD] = 0x17;               /* PLV3 | IE | PG */
    tf[TF_SP] = USER_STACK_TOP - 16;
    return 0;
}

void proc_exit(volatile uint64 *tf, int status)
{
    int pp;

    (void)tf;
    procs[current].state = P_ZOMBIE;
    procs[current].status = status & 0xff;

    pp = pid_index(procs[current].parent);
    if (pp >= 0 && procs[pp].state == P_BLOCKED) {
        volatile uint64 *ptf = tf_slot(pp);

        ptf[TF_A0] = (uint64)procs[current].pid;
        if (procs[pp].wait_uptr)
            la_put_user(procs[pp].wait_uptr,
                        (uint64)(procs[current].status << 8), 4);
        procs[pp].wait_uptr = 0;
        procs[pp].state = P_READY;
        procs[current].state = P_FREE;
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
