#ifndef PROCESS_H
#define PROCESS_H

#include "trap.h"
#include "fs.h"
// 定义每个进程的状态
typedef enum {
    PROC_FREE,      /* 空槽位，可分配给新进程 */
    PROC_READY,
    PROC_RUNNING,
    PROC_BLOCKED,
    PROC_ZOMBIE,    /* 已退出，等待父进程 wait4 回收 */
    PROC_EXITED     /* 保留：历史代码里的“已退出” */
} proc_state_t;

/* 信号与 wait 相关的最小常量（数值与 Linux 对齐） */
#define SIG_DFL     0
#define SIG_IGN     1
#define SIGILL      4
#define SIGBUS      7
#define SIGKILL     9
#define SIGUSR1     10
#define SIGSEGV     11
#define SIGALRM     14
#define SIGTERM     15
#define SIGCHLD     17

#define WNOHANG     1
#define ECHILD      10
#define ESRCH       3
#define EINTR       4


// 上下文结构体
struct context {
    uint64 ra;
    uint64 sp;

    // callee-saved
    uint64 s0;
    uint64 s1;
    uint64 s2;
    uint64 s3;
    uint64 s4;
    uint64 s5;
    uint64 s6;
    uint64 s7;
    uint64 s8;
    uint64 s9;
    uint64 s10;
    uint64 s11;
};


/* POSIX 定时器：cyclictest 每个工作线程建一个，4 个槽位足够 */
#define MAX_POSIX_TIMERS 4

struct posix_timer {
    int used;          /* timer_create 分配过（timer_settime 可反复 arm） */
    int active;        /* 已 arm、等待到期 */
    int signo;         /* 到期投递的信号（cyclictest 用 SIGALRM） */
    int target_pid;    /* SIGEV_THREAD_ID 指定的线程；0 表示创建者 */
    unsigned int overrun;
    uint64 interval;   /* 周期（ticks）；0 表示 one-shot */
    uint64 expire;     /* 绝对到期时间（ticks） */
};

// 进程控制块 (PCB)
typedef struct pcb_s {
    struct trapframe *trapframe; // 指向中断帧的指针
    struct context context;      // 保存的上下文
    proc_state_t state;          // 进程状态
    int pid;                     // 进程ID
    int parent_pid;              // 父进程 ID（内核进程为 0）
    int exit_status;             // 退出状态，wait4 返回给父进程
    int exit_signal;             // 被信号杀死时的信号编号
    int killed;                  // 已被 kill，下一次调度时转为僵尸
    int pending_signal;          // 待投递的信号
    int interrupted;             // 阻塞中的系统调用被信号打断
    int has_sigframe;            // saved_tf 是否有效
    int vfork_wait;              // CLONE_VFORK：父进程在 clone 里等子进程 exec/exit
    struct trapframe saved_tf;   // 进入处理函数前的用户现场
    /* 每个信号独立的处理函数（0=默认，1=忽略）；下标就是信号号 */
    uint64 sig_handlers[65];
    uint32 sig_flags[65];        /* rt_sigaction 的 sa_flags（SA_SIGINFO 等） */
    uint64 sig_restorer[65];     /* sa_restorer；为空用内核提供的用户态 trampoline */
    uint64 sig_blocked;          /* rt_sigprocmask 的屏蔽字（64 个信号位） */
    uint64 rlimit_nofile;        /* RLIMIT_NOFILE；默认 FS_MAX_FDS */
    int in_syscall;              /* 当前是否在系统调用里（信号帧 PC 用） */
    uint64 sig_uc;               /* SA_SIGINFO：用户栈上的 ucontext 地址 */
    uint64 sig_mc_pc;            /* 构造信号帧时写入的 MC_PC */
    uint64 stack_addr;           // 栈地址
    uint64 stack_size;           // 栈大小

    /* 本进程独立的 Sv39 页表根；内核任务为 NULL，使用 boot 页表 */
    uint64 *vm_root;
    int vm_root_shared;          /* clone(CLONE_VM) 线程：与父进程共享页表 */
    uint64 clear_child_tid;      /* CLONE_CHILD_CLEARTID：退出时清零并唤醒 join */

    /* brk 堆的状态（由 mm_brk 惰性初始化） */
    uint64 brk_base;
    uint64 brk_cur;
    uint64 brk_limit;
    uint64 brk_mapped;           /* 已经建好页映射的堆尾（VA） */

    /* 匿名 mmap 的 bump 指针（VA，保留兼容） */
    uint64 mmap_top;
    /* mmap VA 位图：64MB 槽位 / 4KB = 16384 位，munmap 后复用 */
    uint64 mmap_bits[256];
    /* MAP_SHARED 位图：fork 时这些页共享物理页而不是复制 */
    uint64 mmap_shared[256];
    /* 每个 mmap 页的 prot（低 3 位），用于按需分页时建 PTE */
    uint8 mmap_prot[16384];

    /*
     * 本进程的打开文件表：fork 时复制，CLONE_FILES 线程共享
     * （共享时多个 pcb 指向同一张表，由 fs.c 的引用计数回收）。
     */
    fs_fd *fd_table;

    /*
     * 每进程的当前目录（POSIX：chdir 只影响调用者）。
     * cwd_node 指向内存 FS 节点；进入 EXT4 目录后 ext4_cwd 生效。
     */
    int cwd_node;
    char ext4_cwd[FS_PATH_MAX];

    /* 本进程（线程）创建的 POSIX 定时器 */
    struct posix_timer timers[MAX_POSIX_TIMERS];

    /*
     * ITIMER_REAL（alarm()/setitimer）：绝对到期 ticks，0 表示未 arm。
     * alarm() 的返回值是“上一个 alarm 剩余秒数”，必须真的记住剩余
     * 时间，LTP 的 alarm01..07 全靠这个语义。
     */
    uint64 itimer_expire;
    uint64 itimer_interval;

    /*
     * 凭据模型（LTP access/setuid/chmod 系列需要）。
     * 单用户内核默认全是 0（root），setuid()/setresuid() 只改本进程；
     * fork 继承、exec 保留。fsuid/fsgid 是内核内部的文件访问身份。
     */
    uint32 uid, euid, suid;
    uint32 gid, egid, sgid;
    uint32 fsuid, fsgid;
    uint32 groups[32];           /* 附加组（setgroups） */
    int    ngroups;
    uint16 umask;                /* 文件创建掩码，默认 022 */

    /* POSIX capabilities（LTP capget/capset 系列） */
    uint64 cap_eff, cap_perm, cap_inh, cap_bound;

    /* 进程创建时的 ticks；runner 的 LTP 卡死看门狗用它判断年龄 */
    uint64 start_ticks;
} pcb_t;

typedef uint64 (*proc_func_t)(void*);

void init_process_management(void);
int create_process(proc_func_t entry, void *arg);
int create_user_process(uint64 entry, uint64 sp, uint64 *root);
int fork_process(struct trapframe *parent_tf);
/* share_vm：CLONE_VM 线程共享页表；share_files：CLONE_FILES 共享 fd 表 */
int fork_process_ex(struct trapframe *parent_tf, int share_vm,
                    int share_files, uint64 child_sp);
void yield(void);
void scheduler(void);
void context_switch_to_idle(void);
void task_delay(volatile int count);

/* 进程生命周期 / 信号的最小实现 */
void exit_process(int status) __attribute__((noreturn));
/* exit_group：终止共享同一地址空间的所有线程后再退出 */
void exit_group_process(int status) __attribute__((noreturn));
/*
 * 用户态异常（缺页、非法指令等）无法继续执行时，按信号终止整个
 * 线程组。不能像以前那样 epc += 4：跳过故障指令只会在同一地址上
 * 反复触发，最终把内核卡死。
 */
void exit_by_signal(int sig) __attribute__((noreturn));
int wait_process(int pid, int *status, int options);
int send_signal(int pid, int sig);
/* 当前进程是否有可投递（未被屏蔽）的信号 */
int signal_pending(void);
/*
 * CLONE_VM 线程共享地址空间，brk/mmap 状态必须共用同一份：
 * 返回线程组里 pid 最小的 pcb（进程 leader）作为 mm 状态所有者。
 */
pcb_t *process_mm_owner(pcb_t *p);
/*
 * 设置信号处理函数。POSIX 里 handler 是进程级的：共享地址空间的
 * 所有线程都要同步（CLONE_SIGHAND），否则 pthread_cancel 的
 * SIGCANCEL 只装在调用者线程上，目标线程看不到。
 */
void process_set_sigaction(int sig, uint64 handler, uint32 flags,
                           uint64 restorer);
int process_getppid(void);
void deliver_signal(pcb_t *p);
void restore_signal_frame(pcb_t *p);
void zombie_process(pcb_t *p, int status);
pcb_t *find_proc_by_pid(int pid);
/* 测试点结束后清理除 keep_pid / 当前进程外的所有进程 */
void process_cleanup_except(int keep_pid);
/* rt_sigtimedwait 用：该进程是否有已退出、待回收的子进程 */
int has_zombie_child(int parent_pid);
/*
 * LTP 看门狗：官方 ltp_testcode.sh 会直接执行 testcases/bin 下的
 * 每个文件，其中有些是永远等待信号的 helper（cgroup_fj_proc 等）。
 * 若某个直接子进程存活超过 max_age_ticks，连同它的后代一起 SIGKILL，
 * 让脚本继续跑下一个用例。返回杀掉的进程数。
 */
int process_kill_stale_children(int parent_pid, uint64 max_age_ticks);

/* POSIX 定时器：到期把信号挂到目标线程，由 sigwait 消费 */
void posix_timer_clear(pcb_t *p);
void posix_timer_expire(void);
/* 返回最早的定时器到期时间；没有定时器时返回 fallback */
uint64 posix_timer_next_deadline(uint64 fallback);

/* ITIMER_REAL：定时器中断里检查到期，SIGALRM 默认动作是终止进程 */
void itimer_expire(void);
uint64 itimer_next_deadline(uint64 fallback);

void context_switch(struct context *, struct context *);

#define MAX_PROCESSES 128   /* lat_ctx -s 96 需要 96+ 进程 */
extern pcb_t *curr_proc();
extern pcb_t *current_process;
extern int current_pid;



extern int yield_sign;

#endif /* PROCESS_H */
