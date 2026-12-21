#ifndef LA_H
#define LA_H

typedef unsigned long long uint64;
typedef unsigned int uint32;
typedef unsigned char uint8;
typedef unsigned short uint16;
typedef unsigned long uintptr;
typedef long long int64;
typedef int int32;

/* LoongArch virt 机器的 NS16550 串口 */
#define UART_BASE 0x1fe001e0UL

/* CSR 编号 */
#define CSR_CRMD      0x0
#define CSR_PRMD      0x1
#define CSR_EUEN      0x2
#define CSR_ECFG      0x4
#define CSR_ESTAT     0x5
#define CSR_ERA       0x6
#define CSR_BADV      0x7
#define CSR_EENTRY    0xc
#define CSR_SAVE0     0x30
#define CSR_SAVE1     0x31
#define CSR_SAVE2     0x32
#define CSR_SAVE3     0x33
#define CSR_PGDL      0x19
#define CSR_PGDH      0x1a
#define CSR_PGD       0x1b
#define CSR_ASID      0x18
#define CSR_TLBRENTRY 0x88
#define CSR_TLBRBADV  0x89
#define CSR_TLBRERA   0x8a
#define CSR_TLBRELO0  0x8c
#define CSR_TLBRELO1  0x8d
#define CSR_TLBREHI   0x8e
#define CSR_TLBRPRMD  0x8f
#define CSR_TCFG      0x41
#define CSR_TICLR     0x44

/* CRMD/PRMD 位：PLV=0-1, IE=2, DA=3, PG=4 */
#define CRMD_IE     (1UL << 2)
#define PRMD_PG     (1UL << 4)
#define PRMD_PLV3   3UL

/* ECFG：定时器中断使能位 = IRQ_TIMER = 11 */
#define ECFG_TIMER  (1UL << 11)

/* 定时器：QEMU virt 恒定 100MHz（10ns/tick） */
#define TIMER_HZ    100000000UL
#define TCFG_EN        1UL
#define TCFG_PERIODIC  2UL

/* LA64 PTE / TLB entry 位（与 QEMU TLBENTRY 一致） */
#define PTE_V      (1UL << 0)
#define PTE_D      (1UL << 1)
#define PTE_PLV(s) (((uint64)(s) & 3) << 2)
#define PTE_MAT    (1UL << 4)          /* 1 = coherent cached */
#define PTE_NX     (1UL << 62)
/* 软件 COW 标记：QEMU/硬件只检查 V/D/PLV/MAT/NX，bit9 在 4K PTE 中
 * 落在 PPN 字段（bit12 起）之外，不会被 TLB 解释。 */
#define PTE_COW    (1UL << 9)
#define PTE_PA_MASK 0x0000fffffffff000ULL

#define PAGE_SIZE  4096UL

/*
 * 固定物理地址布局（内核 ELF 在 0x200000，PMM 从 0x800000 开始）：
 * 老版 LoongArch 工具链在自定义链接脚本下对全局符号的 GOT/PCREL
 * 重定位计算有 bug（取到的地址会偏），所以和汇编共享的数据结构
 * 一律用固定地址，不经过符号解析。
 *
 * 0x600000-0x640000 放运行时固定区：
 *   trapframe 数组 128 槽（0x600000-0x610000，每槽 0x200 字节）
 *   TLB refill 上下文 0x610000
 *   页表根指针 0x611000
 *   trap 栈 0x61a000 向下、refill 栈 0x620000 向下、boot 栈 0x640000 向下
 * lat_ctx -s 96 需要 96+ 进程槽（与 RV MAX_PROCESSES=128 对齐）。
 */
#define TRAP_CTX_ADDR      0x600000UL
#define REFILL_CTX_ADDR    0x610000UL
#define PGD_ROOT_ADDR      0x611000UL
#define TRAP_STACK_TOP     0x61a000UL
#define REFILL_STACK_TOP   0x620000UL
#define BOOT_STACK_TOP     0x640000UL
#define USERBIN_ADDR       0x680000UL
#define USERBIN_MAX        0x10000UL
#define USER_STACK_TOP     0x30000000UL
#define LA_SIGTRAMP_ADDR   0x30000000UL   /* 内核 sigreturn 跳板页 */

/* trapframe 槽位（trap.S 布局）*/
#define TF_A0      4
#define TF_A1      5
#define TF_A2      6
#define TF_A3      7
#define TF_A4      8
#define TF_A5      9
#define TF_A7      11
#define TF_SP      3
#define TF_ERA     32
#define TF_PRMD    33
#define TF_ESTAT   34
#define TF_BADV    35
#define TF_BYTES   288

/* fs_la.c */
#define LA_MAX_PROCS 128
/* basic 的 dup2 用例固定用 fd 100；lmbench lat_ctx -s 96 的父进程
 * 需要 > 192 个管道 fd，所以至少 256。 */
#define LA_MAX_FDS   256
int proc_index(void);
void fs_la_init(void);
void fs_la_gc(void);
int proc_sweep_orphans(void);
/* 当前测例变体根（"glibc"/"musl"）：动态链接器打开 /lib/... 时映射到 <root>/lib/... */
void fs_la_set_root(const char *path);
/* 返回当前变体根（"" 表示未设置）；exec 无 shebang 脚本时用它找 <root>/busybox */
const char *fs_la_root(void);
/* applet 路径（/bin/xxx 等）识别与 busybox 定位 */
int fs_la_is_applet(const char *path);
int fs_la_busybox_for(const char *path, char *out, int max);
void fs_la_set_brk(uint64 v);
void fs_la_after_fork(int parent, int child);
void fs_la_on_exec(void);
void fs_la_on_exit(void);
void fs_la_close_owner(int idx);
/* SIGKILL 掉别的进程时清掉它的 fd 表（管道引用计数） */
void fs_la_kill_proc(int idx);
uint64 fs_la_brk(uint64 addr);
long fs_la_munmap(uint64 addr, uint64 len);
uint64 fs_la_mmap(uint64 addr, uint64 len, uint64 prot, uint64 flags,
                  int fd, uint64 off);
long fs_la_openat(int dirfd, uint64 path_uva, int flags, int mode);
long fs_la_close(int fd);
long fs_la_read(int fd, uint64 buf_uva, uint64 len);
long fs_la_write(int fd, uint64 buf_uva, uint64 len);
long fs_la_lseek(int fd, int64 off, int whence);
long fs_la_fstat(int fd, uint64 st_uva);
long fs_la_statx(int dirfd, uint64 path_uva, int flags, uint32 mask,
                 uint64 stx_uva);
long fs_la_statat(int dirfd, uint64 path_uva, uint64 st_uva, int flags);
long fs_la_getdents64(int fd, uint64 buf_uva, uint64 len);
long fs_la_access(uint64 path_uva, int mode);
long fs_la_pipe2(uint64 fds_uva, int flags);
long fs_la_dup(int fd);
long fs_la_dup2(int oldfd, int newfd);
long fs_la_fcntl(int fd, int cmd, int arg);
long fs_la_fadvise(int fd, int advice);
/* 最小 socket 层（LTP accept/bind/getsockname 错误路径） */
long fs_la_socket(int domain, int type, int proto);
long fs_la_socket_bind(int fd, uint64 addr, int len);
long fs_la_socket_listen(int fd, int backlog);
long fs_la_socket_accept(int fd, uint64 addr, uint64 alen, int flags);
long fs_la_socket_connect(int fd, uint64 addr, int len);
long fs_la_socket_getname(int fd, uint64 addr, uint64 alen, int peer);
long fs_la_socket_opt(int fd, int level, int optname, uint64 val, uint64 len,
                      int get);
long fs_la_socket_io(int fd, uint64 buf, uint64 len, int flags, int is_send,
                     uint64 addr, uint64 addrlen);
long fs_la_chdir(uint64 path_uva);
long fs_la_getcwd(uint64 buf_uva, uint64 len);
long fs_la_mkdirat(int dirfd, uint64 path_uva, int mode);
long fs_la_mknodat(int dirfd, uint64 path_uva, int mode, int dev);
/* 符号链接：symlink01-03/readlink/access02 等依赖 */
long fs_la_symlinkat(uint64 target_uva, int dirfd, uint64 path_uva);
long fs_la_linkat(int olddirfd, uint64 old_uva, int newdirfd, uint64 new_uva,
                  int flags);
long fs_la_readlinkat(int dirfd, uint64 path_uva, uint64 buf_uva, uint64 len);
long fs_la_unlinkat(uint64 path_uva, int flags);
long fs_la_rename(uint64 old_uva, uint64 new_uva);
/* truncate/ftruncate：LTP tst_test 初始化文件时会 ftruncate(fd, 4096) */
long fs_la_truncate(uint64 path_uva, int64 len);
long fs_la_ftruncate(int fd, int64 len);
/* chmod/chown/umask：LTP 的 tmpdir 夹具和 access 组依赖真实权限位 */
long fs_la_fchmod(int fd, int mode);
long fs_la_fchmodat(int dirfd, uint64 path_uva, int mode);
long fs_la_fchown(int fd, int uid, int gid);
long fs_la_fchownat(int dirfd, uint64 path_uva, int uid, int gid, int flags);
int fs_la_umask(int mask);
/* utimensat(dirfd, path, times, flags)；path_uva==0 表示 futimens(fd) */
long fs_la_utimensat(int dirfd, uint64 path_uva, uint64 times_uva, int flags);
/* RLIMIT_NOFILE（rlimit-open-files 用例） */
void fs_la_set_nofile(int lim);
int fs_la_get_nofile(void);
/* rdtime 秒（utimensat 的 UTIME_NOW） */
uint64 la_now_sec(void);
#define LA_BLOCK 0x5a5a
#define PMM_START_ADDR     0x400000UL
#define TRAP_ENTRY_ADDR    0x201000UL
#define TLBR_ENTRY_ADDR    0x202000UL

#define trap_ctx   ((volatile unsigned long long *)TRAP_CTX_ADDR)
#define la_pgd_root (*(volatile unsigned long long *)PGD_ROOT_ADDR)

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

/* pmm.c */
uint64 pmm_alloc_page(void);
void pmm_free_page(uint64 p);
void pmm_ref_inc(uint64 p);
uint64 pmm_ref_count(uint64 p);
void pmm_print_stats(void);
void la_free_user_root(uint64 root, int owner);

/* vm.c */
void la_copy_user(void *dst, uint64 uva, uint64 len);
uint64 la_map_page(uint64 root, uint64 va, uint64 pa, uint64 plv, int exec);
uint64 la_unmap_page(uint64 root, uint64 va);
void la_vm_unmap_range(uint64 va, uint64 len);
uint64 la_pte_lookup(uint64 root, uint64 va);
void la_set_pte(uint64 root, uint64 va, uint64 pte);
uint64 la_va_to_pa(uint64 va);
void la_run_user(const void *img, uint64 size);
void la_poweroff(void);
/* 按当前 cwd 解析 execve 路径（busybox 的 ./busybox、./lua 等相对路径） */
void fs_la_resolve(const char *in, char *out, int max);
/* poll(2)：返回 revents（0=未就绪）；busybox ash 的 read 内建依赖它 */
int fs_la_poll(int fd, int events);
int la_exec_ext4(const char *path);
int la_load_elf_ext4(const char *path, uint64 *out_root, uint64 *out_entry,
                     uint64 *out_phdr, int *out_phnum, int *out_phent,
                     uint64 *out_brk, uint64 *out_at_base,
                     uint64 *out_at_entry);
int la_load_elf_image(const void *img, uint64 size, uint64 *out_root,
                      uint64 *out_entry, uint64 *out_brk);
uint64 la_vm_copy_root(uint64 src_root);
/* SysV 共享内存：fork 时该 VA 区间要共享物理页（iozone -t 4 需要） */
void la_vm_mark_shared(uint64 va, uint64 len);
void la_vm_clear_shared(void);
void la_vm_inherit_shared(int parent, int child);
/* MAP_STACK 匿名区域按需分页：不预分配 8MB 线程栈 */
int la_vm_mark_lazy(uint64 va, uint64 len);
int la_vm_is_lazy(uint64 va);
void la_vm_unmark_lazy(uint64 va, uint64 len);
void la_vm_clear_lazy_owner(int owner);
void la_vm_inherit_lazy(int parent, int child);
/* PROT_NONE 映射区间：syscall 参数校验时按 EFAULT 处理 */
void la_vm_mark_prot_none(uint64 va, uint64 len);
void la_vm_unmark_prot_none(uint64 va, uint64 len);
void la_vm_protect(uint64 va, uint64 len, int prot);
void la_vm_clear_prot_none(void);
/* SysV shm 最小实现（shmget/shmat/shmctl/shmdt） */
long fs_la_shmget(int key, uint64 size, int flags);
uint64 fs_la_shmat(int shmid, uint64 addr, int flags);
long fs_la_shmctl(int shmid, int cmd, uint64 buf);
void la_put_user(uint64 uva, uint64 val, int len);
uint64 la_get_user(uint64 uva, int len);
int la_user_ok(uint64 uva);
/* 批量内核 -> 用户拷贝（按页翻译，避免逐字节查页表） */
void la_put_user_buf(uint64 uva, const void *src, uint64 len);

/* proc.c */
void proc_init(uint64 root, uint64 entry);
/* stack 非 0 时子进程从该栈开始（basic 的 clone 用例传新栈） */
int proc_fork(volatile uint64 *tf, uint64 stack);
/* 完整 clone(flags, stack, ptid, ctid, tls)，支持 CLONE_VM/THREAD/FILES/SIGHAND/TLS */
int proc_clone(volatile uint64 *tf, uint64 flags, uint64 stack,
               uint64 ptid, uint64 ctid, uint64 tls);
/* 当前进程所属线程组的 leader 槽位（fs/vm 共享状态按它索引） */
int proc_owner_index(void);
int proc_exec(volatile uint64 *tf, uint64 path_uva, uint64 argv_uva,
              uint64 envp_uva);
void proc_exit(volatile uint64 *tf, int status);
void proc_exit_group(volatile uint64 *tf, int status);
int proc_wait(volatile uint64 *tf, int pid, uint64 status_uptr, int options);
void proc_schedule(void);
void proc_block_current(void);
void proc_block_current_sigwait(void);
void proc_wake_blocked(void);
/* 时间片轮转：定时器中断里调用，有其它 READY 进程时抢占当前进程 */
void proc_tick(void);
/* 让出 CPU 但保持 READY（可重启的 syscall 用），恢复后重新执行 ecall */
void proc_yield_ready(void);
/* 是否有僵尸子进程（rt_sigtimedwait 的 SIGCHLD 语义） */
int proc_has_zombie_child(void);
/* kill/tkill/tgkill：默认动作为终止的信号会杀死目标进程（abort 的 SIGABRT） */
int proc_kill(volatile uint64 *tf, int pid, int sig);
int proc_kill_tid(volatile uint64 *tf, int tgid, int tid, int sig);
/* 当前进程被信号杀死（wait4 报 WIFSIGNALED），不返回 */
void proc_self_signal(volatile uint64 *tf, int sig);
void la_enter_user(uint64 root, uint64 entry, uint64 sp);
/* invltlb 之后重新填内核恒等映射的 TLB 项，避免 TLBR 入口嵌套缺页 */
void la_tlb_prefill_kernel(void);
uint64 proc_boot_stack(uint64 root, uint64 entry, uint64 phdr_va,
                       int phnum, int phent, uint64 at_base,
                       uint64 at_entry, const char *path);
int proc_getpid(void);
int proc_gettid(void);
int proc_set_tid_address(uint64 addr);
void proc_set_robust_list(uint64 head, uint64 len);
int proc_get_robust_list(int pid, uint64 head_uva, uint64 len_uva);
/* futex：返回 FUTEX_BLOCK 表示已设置阻塞状态，调用者负责阻塞/调度 */
#define FUTEX_BLOCK 0x7ffcL
long proc_futex(uint64 uaddr, uint64 op, uint32 val, uint64 timeout,
                uint64 uaddr2, uint32 val3);
/* 异常终止整个线程组（raw 为 wait4 状态字） */
void proc_fault_exit(volatile uint64 *tf, int code);
/* POSIX 定时器（cyclictest：timer_create/timer_settime/sigwait） */
long proc_timer_create(int clockid, uint64 sev_uva, uint64 tid_uva);
long proc_timer_settime(int id, int flags, uint64 new_uva, uint64 old_uva);
long proc_timer_gettime(int id, uint64 cur_uva);
long proc_timer_getoverrun(int id);
long proc_timer_delete(int id);
void proc_posix_timer_expire(uint64 now);
uint64 proc_posix_next_deadline(uint64 fallback);
/* 让硬件定时器在下一个 10ms 系统 tick 或最近的 POSIX 定时器到期 */
void la_timer_schedule(uint64 now);
void proc_clear_block_deadline(void);
uint64 proc_block_deadline(void);
void proc_set_block_deadline_ms(long ms);
void proc_set_block_deadline_abs(uint64 dl);
int proc_wake_expired(uint64 now);
void la_watchdog_poll(uint64 now);
int proc_getppid(void);
uint32 proc_uid(void);
uint32 proc_euid(void);
uint32 proc_suid(void);
uint32 proc_gid(void);
uint32 proc_egid(void);
uint32 proc_sgid(void);
int proc_setuid(uint32 u);
int proc_setgid(uint32 g);
int proc_setresuid(uint32 r, uint32 e, uint32 s);
int proc_setresgid(uint32 r, uint32 e, uint32 s);
int proc_setreuid(uint32 r, uint32 e);
int proc_setregid(uint32 r, uint32 e);
/* rt_sigprocmask / rt_sigaction 的每进程状态 */
uint64 proc_sigmask(void);
void proc_set_sigmask(uint64 m);
uint64 proc_sighand(int sig);
void proc_set_sighand(int sig, uint64 h);
/* 信号 pending / action 细节 / ITIMER_REAL */
void proc_signal_self(int sig);
uint64 proc_pending(void);
void proc_clear_pending(int sig);
int proc_pending_pid(int sig);
int proc_pending_code(int sig);
uint64 proc_pending_value(int sig);
uint64 proc_sigrest(int sig);
uint64 proc_sigflags(int sig);
uint64 proc_sigamask(int sig);
void proc_set_sigrest(int sig, uint64 v);
void proc_set_sigflags(int sig, uint64 v);
void proc_set_sigamask(int sig, uint64 v);
void proc_itimer_get(uint64 *dl, uint64 *iv);
void proc_itimer_set(uint64 dl, uint64 iv);
void proc_timer_tick(uint64 now);
void proc_clear_handlers(void);
int proc_sig_fatal(int sig);
volatile uint64 *proc_cur_tf(void);
void la_tlb_refill_c(void);

#endif
