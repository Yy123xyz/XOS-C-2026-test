#include "la.h"
#include "ext4.h"
#include "string.h"

enum { LA_FD_FREE, LA_FD_CONSOLE, LA_FD_EXT4, LA_FD_PIPE_R, LA_FD_PIPE_W,
       LA_FD_MEM, LA_FD_NULL, LA_FD_ZERO, LA_FD_SOCK };

#define LA_MAX_PIPES 128
#define PIPE_SIZE    4096
#define MEM_MAX      512
/*
 * iozone 自动模式要写 4MB 文件；数据页按需分配，页索引按 4 张 4KB
 * 页（每张 512 项）组织，支持 8MB 文件。unlink/rename/truncate 会
 * 归还数据页和索引页，避免 LTP 几百个用例把 1GB PMM 吃光。
 */
#define MEM_FILE_CAP (8 * 1024 * 1024)
#define MEM_INDEX_MAX (MEM_FILE_CAP / PAGE_SIZE)
#define MEM_IDX_PAGES ((MEM_INDEX_MAX + 511) / 512)

struct la_fd {
    int used;
    int kind;
    uint32 ino;        /* EXT4 inode 或 MEM 下标 */
    uint64 off;
    uint64 size;
    int isdir;
    int flags;
    /* 最小 socket 层（LTP accept/bind/getsockname 错误路径） */
    int sock_family;
    int sock_type;
    int sock_listening;
    int sock_bound;
    int sock_port;                     /* AF_INET bind 分配的端口（主机序） */
    int cloexec;                       /* fcntl(F_SETFD) 的 FD_CLOEXEC */
};

struct pipe_s {
    int used;
    int readers, writers;
    int rpos, wpos, count;
    unsigned char buf[PIPE_SIZE];
};

struct mem_node {
    int used;
    int isdir;
    char path[128];
    uint64 idx[MEM_IDX_PAGES]; /* 页索引表页的物理地址（每项指向 4KB 数据页） */
    int permanent;     /* bootstrap 节点，fs_la_gc() 不回收 */
    uint32 size;
    uint64 atime_sec, atime_nsec;
    uint64 mtime_sec, mtime_nsec;
    uint16 mode;       /* 权限位；LTP access/chmod 依赖 */
    uint16 ftype;      /* 0120000=symlink、0010000=FIFO 等；0 表示普通文件/目录 */
    uint16 nlink;      /* 硬链接数（link02 检查 st_nlink） */
    uint32 uid, gid;
    char target[128];  /* symlink 目标 */
};

static struct la_fd fdtab[LA_MAX_PROCS][LA_MAX_FDS];
static struct pipe_s pipes[LA_MAX_PIPES];
static struct mem_node mems[MEM_MAX];
static int mem_bootstrapping;
/* RLIMIT_NOFILE：0 表示用 fd 表上限（rlimit-open-files 用例） */
static int fd_limit[LA_MAX_PROCS];
/* 每进程 umask，默认 022（fs_la_init 初始化，fork 继承） */
static int la_umask_tab[LA_MAX_PROCS];

static int la_umask_cur(void)
{
    return la_umask_tab[proc_owner_index()] & 0777;
}
static char cwd[LA_MAX_PROCS][128];
static uint64 brk_cur[LA_MAX_PROCS];
static uint64 brk_base_tab[LA_MAX_PROCS];
static uint64 mmap_top[LA_MAX_PROCS];

/*
 * 当前测例的变体根（glibc / musl）。官方盘把两套运行库放在
 * <variant>/lib 下，而动态链接器打开的是 /lib/libc.so.6、
 * /etc/ld.so.cache 这类绝对路径，所以 ext4 查找失败时再按变体
 * 根映射一次（等价于 RV 侧 fs_test_root 的 chroot 语义）。
 */
static char la_test_root[16];

/*
 * 官方 basic/brk 测例用 32 位整数打印并回传 program break（RV 侧
 * 基准值 0x20000000），所以初始 break 必须落在 4GB 以下。LA 的 PIE
 * 主程序加载在 0x120000000，ELF 末尾的 brk_end 截断后会让测例拿到
 * 0x20003000 再传给 brk；这里把 >=4GB 的初始 break 统一落到
 * 0x10000000（256MB）的空闲窗口，避开 basic 的 0x1000、栈
 * 0x30000000、SHM 0x28000000 和 PIE 主程序。
 */
#define BRK_BASE   0x10000000UL
#define BRK_32BIT_LIMIT 0x100000000UL
#define MMAP_BASE  0x200000000UL
#define MMAP_LIMIT (MMAP_BASE + 0x40000000UL)   /* 1GB 虚拟窗口 */

struct kstat_la {
    uint64 st_dev;
    uint64 st_ino;
    uint32 st_mode;
    uint32 st_nlink;
    uint32 st_uid;
    uint32 st_gid;
    uint64 st_rdev;
    uint64 __pad1;
    int64 st_size;
    int32 st_blksize;
    int32 __pad2;
    int64 st_blocks;
    int64 st_atime;
    uint64 st_atime_nsec;
    int64 st_mtime;
    uint64 st_mtime_nsec;
    int64 st_ctime;
    uint64 st_ctime_nsec;
    uint32 __unused4;
    uint32 __unused5;
};

static int strchr2(const char *p)
{
    while (*p) {
        if (*p == '/')
            return 1;
        p++;
    }
    return 0;
}

static void str_copy(char *dst, const char *src, int max)
{
    int i;

    for (i = 0; i < max - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = 0;
}

void fs_la_set_root(const char *path)
{
    char comp[16];
    int n = 0;

    while (*path == '/')
        path++;
    while (*path && *path != '/' && n < (int)sizeof(comp) - 1)
        comp[n++] = *path++;
    comp[n] = 0;
    /* 只有显式进入 glibc//musl/ 根才切换；exec /bin/xxx（applet）
     * 或 /tmp/xxx 不能把当前变体根清空，否则后面的 /bin/cat 等
     * 回退会去 /busybox 找而失败。 */
    if (strcmp(comp, "glibc") == 0 || strcmp(comp, "musl") == 0) {
        str_copy(la_test_root, comp, sizeof(la_test_root));
    }
}

const char *fs_la_root(void)
{
    return la_test_root;
}

/* 先按物理路径查；不存在且进程在某个变体根下时，映射成
 * <root>/<path> 再查（/lib/x -> glibc/lib/x）。 */
static int ext4_lookup_mapped(const char *path, uint32 *ino, uint8 *type,
                              uint64 *size)
{
    char cand[220];
    const char *p;
    int n = 0;

    if (ext4_lookup(path, ino, type, size) == 0)
        return 0;
    if (!la_test_root[0] || path[0] != '/')
        return -1;

    while (la_test_root[n] && n < 100) {
        cand[n] = la_test_root[n];
        n++;
    }
    if (n < 210)
        cand[n++] = '/';
    p = path;
    while (*p == '/')
        p++;
    while (*p && n < 218)
        cand[n++] = *p++;
    cand[n] = 0;
    if (ext4_lookup(cand, ino, type, size) == 0)
        return 0;

    /* 官方测试盘把运行库平铺在根 /lib、/lib64，没有 /usr；
     * glibc 动态加载器的默认搜索目录却是 /usr/lib64（LoongArch），
     * 不重定向的话 iozone/LTP 这类动态链接程序会报
     * "libc.so.6: cannot open shared object file"。 */
    if (strncmp(path, "/usr/lib", 8) == 0) {
        if (ext4_lookup(path + 4, ino, type, size) == 0)
            return 0;
    }

    /* /lib64/... 在盘上常常只建了 lib/... */
    if (path[0] == '/' && path[1] == 'l' && path[2] == 'i' &&
        path[3] == 'b' && path[4] == '6' && path[5] == '4' &&
        path[6] == '/') {
        n = 0;
        while (la_test_root[n] && n < 100) {
            cand[n] = la_test_root[n];
            n++;
        }
        if (n < 210)
            cand[n++] = '/';
        cand[n++] = 'l';
        cand[n++] = 'i';
        cand[n++] = 'b';
        cand[n++] = '/';
        p = path + 7;
        while (*p && n < 218)
            cand[n++] = *p++;
        cand[n] = 0;
        if (ext4_lookup(cand, ino, type, size) == 0)
            return 0;
    }

    /*
     * 动态链接器的默认搜索路径可能是 /usr/lib64、/usr/lib64/tls 等，
     * 而测试盘把库平铺在 <root>/lib。按 basename 再试一次。
     */
    if ((path[0] == '/' && path[1] == 'l' && path[2] == 'i' &&
         path[3] == 'b') ||
        (path[0] == '/' && path[1] == 'u' && path[2] == 's' &&
         path[3] == 'r' && path[4] == '/' && path[5] == 'l' &&
         path[6] == 'i' && path[7] == 'b')) {
        const char *b = path;

        for (p = path; *p; p++)
            if (*p == '/')
                b = p + 1;
        n = 0;
        while (la_test_root[n] && n < 100) {
            cand[n] = la_test_root[n];
            n++;
        }
        if (n < 210)
            cand[n++] = '/';
        cand[n++] = 'l';
        cand[n++] = 'i';
        cand[n++] = 'b';
        cand[n++] = '/';
        while (*b && n < 218)
            cand[n++] = *b++;
        cand[n] = 0;
        if (ext4_lookup(cand, ino, type, size) == 0)
            return 0;
    }
    return -1;
}

static void close_fd_entry(volatile struct la_fd *f, int fd);

static volatile struct la_fd *cur_fds(void)
{
    return fdtab[proc_owner_index()];
}

static char *cur_cwd(void)
{
    return cwd[proc_owner_index()];
}

void fs_la_set_brk(uint64 v)
{
    int pi = proc_owner_index();

    if (v == 0 || v >= BRK_32BIT_LIMIT)
        v = BRK_BASE;
    brk_cur[pi] = v;
    brk_base_tab[pi] = v;
}

static void mem_bootstrap(void);
static struct mem_node *mem_find(const char *path);
static int la_create_check(const char *path);
long fs_la_socket_io(int fd, uint64 buf, uint64 len, int flags, int is_send,
                     uint64 addr, uint64 addrlen);

void fs_la_init(void)
{
    int i;

    for (i = 0; i < LA_MAX_PROCS; i++)
        la_umask_tab[i] = 022;
    for (i = 0; i < 3; i++) {
        fdtab[0][i].used = 1;
        fdtab[0][i].kind = LA_FD_CONSOLE;
    }
    str_copy(cwd[0], "/", 128);
    mem_bootstrapping = 1;
    mem_bootstrap();
    mem_bootstrapping = 0;
}

void fs_la_after_fork(int parent, int child)
{
    int i;

    for (i = 0; i < LA_MAX_FDS; i++) {
        fdtab[child][i] = fdtab[parent][i];
        if (fdtab[child][i].used &&
            (fdtab[child][i].kind == LA_FD_PIPE_R || fdtab[child][i].kind == LA_FD_PIPE_W)) {
            int pi = fdtab[child][i].ino;

            if (pi < LA_MAX_PIPES) {
                if (fdtab[child][i].kind == LA_FD_PIPE_R)
                    pipes[pi].readers++;
                if (fdtab[child][i].kind == LA_FD_PIPE_W)
                    pipes[pi].writers++;
            }
        }
    }
    brk_cur[child] = brk_cur[parent];
    brk_base_tab[child] = brk_base_tab[parent];
    mmap_top[child] = mmap_top[parent];
    fd_limit[child] = fd_limit[parent];
    la_umask_tab[child] = la_umask_tab[parent];
    str_copy(cwd[child], cwd[parent], 128);
}

void fs_la_on_exec(void)
{
    int i;
    int pi = proc_owner_index();

    la_vm_clear_prot_none();
    la_vm_clear_shared();
    la_vm_clear_lazy_owner(pi);
    /* 新程序重新从 MMAP_BASE 起分配，避免同一进程槽反复 exec 后
     * mmap_top 一路涨到栈/共享内存区。 */
    mmap_top[pi] = 0;

    for (i = 3; i < LA_MAX_FDS; i++)
        if (fdtab[pi][i].used)
            close_fd_entry(&fdtab[pi][0], i);
}

void fs_la_close_owner(int idx)
{
    int i;

    if (idx < 0 || idx >= LA_MAX_PROCS)
        return;
    for (i = 0; i < LA_MAX_FDS; i++)
        if (fdtab[idx][i].used)
            close_fd_entry(&fdtab[idx][0], i);
    cwd[idx][0] = 0;
}

void fs_la_on_exit(void)
{
    fs_la_close_owner(proc_owner_index());
}

/* 别的进程被 SIGKILL：清它的 fd 表，避免管道读者/写者计数泄漏 */
void fs_la_kill_proc(int idx)
{
    fs_la_close_owner(idx);
}

static void copy_raw(char *dst, uint64 uva, int max)
{
    /* 一次按页批量拷贝再找 NUL：以前每字节 la_get_user 都要走三级
     * 页表，busybox find/LTP 的每次 stat/open 路径解析都白烧指令。 */
    la_copy_user(dst, uva, (uint64)(max - 1));
    dst[max - 1] = 0;
}

/*
 * 带校验的字符串拷贝：未映射地址 -> EFAULT，超长 -> ENAMETOOLONG。
 * symlink03 的 EFAULT/ENAMETOOLONG 用例依赖这个。
 */
static int copy_raw_chk(char *dst, uint64 uva, int max)
{
    int done = 0;

    if (!la_user_ok(uva))
        return -14;
    while (done < max - 1) {
        uint64 va = uva + (uint64)done;
        uint64 off = va & (PAGE_SIZE - 1);
        uint64 chunk = PAGE_SIZE - off;
        uint64 k;

        if (chunk > (uint64)(max - 1 - done))
            chunk = (uint64)(max - 1 - done);
        if (done && !la_user_ok(va))
            return -14;
        la_copy_user(dst + done, va, chunk);
        for (k = 0; k < chunk; k++) {
            if (!dst[done + (int)k])
                return 0;
        }
        done += (int)chunk;
    }
    dst[max - 1] = 0;
    return -36;
}

static void normalize_path(const char *src, char *dst, int max)
{
    char comps[16][64];
    int n = 0, i;
    const char *p = src;

    while (*p) {
        char c[64];
        int k = 0;

        while (*p == '/')
            p++;
        if (!*p)
            break;
        while (*p && *p != '/' && k < 63)
            c[k++] = *p++;
        c[k] = 0;
        if (c[0] == '.' && c[1] == 0)
            continue;
        if (c[0] == '.' && c[1] == '.' && c[2] == 0) {
            if (n > 0)
                n--;
            continue;
        }
        if (n < 16) {
            for (i = 0; i <= k; i++)
                comps[n][i] = c[i];
            n++;
        }
    }
    {
        int pos = 0;

        if (pos < max - 1)
            dst[pos++] = '/';
        for (i = 0; i < n; i++) {
            int k = 0;

            while (comps[i][k] && pos < max - 2)
                dst[pos++] = comps[i][k++];
            if (i != n - 1 && pos < max - 1)
                dst[pos++] = '/';
        }
        dst[pos] = 0;
    }
}

/* 相对路径按进程 cwd 解析 */
/*
 * 展开路径里的 symlink。follow_last=0 保留最后一个组件（lstat/readlink/
 * unlink 语义）。所有路径在进入这里之前已 normalize 成绝对路径。
 */
static int mem_resolve_links(char *path, int follow_last)
{
    int hop;

    for (hop = 0; hop < 10; hop++) {
        char prefix[200];
        char *p = path;
        int pl = 0;
        int changed = 0;

        while (*p) {
            char comp[128];
            int cl = 0, is_last;
            struct mem_node *m;

            while (*p == '/')
                p++;
            if (!*p)
                break;
            while (*p && *p != '/' && cl < 127)
                comp[cl++] = *p++;
            comp[cl] = 0;
            is_last = (*p == 0);

            prefix[pl++] = '/';
            for (int i = 0; i < cl && pl < 190; i++)
                prefix[pl++] = comp[i];
            prefix[pl] = 0;

            m = mem_find(prefix);
            if (m && m->ftype == 0120000 && (!is_last || follow_last)) {
                char rest[160], np[256], parent[200];
                int rl = 0, k, n = 0;
                const char *src;

                while (*p == '/')
                    p++;
                while (*p && rl < 150)
                    rest[rl++] = *p++;
                rest[rl] = 0;

                k = pl - 1;
                while (k > 0 && prefix[k] != '/')
                    k--;
                if (k <= 0) {
                    parent[0] = '/';
                    parent[1] = 0;
                } else {
                    for (int i = 0; i < k && i < 190; i++)
                        parent[i] = prefix[i];
                    parent[k] = 0;
                }

                if (m->target[0] == '/') {
                    src = m->target;
                } else {
                    src = parent;
                    while (*src && n < 150)
                        np[n++] = *src++;
                    np[n++] = '/';
                    src = m->target;
                }
                while (*src && n < 230)
                    np[n++] = *src++;
                if (rest[0]) {
                    np[n++] = '/';
                    for (int i = 0; rest[i] && n < 250; i++)
                        np[n++] = rest[i];
                }
                np[n] = 0;
                normalize_path(np, path, 160);
                changed = 1;
                break;
            }
        }
        if (!changed)
            return 0;
    }
    return -40;                        /* ELOOP */
}

/* /proc/<数字>/xxx -> /proc/self/xxx：LTP 会读自己 pid 的 stat/status/maps */
static void proc_pid_rewrite(char *path, int max)
{
    int i = 0, d0;

    if (strncmp(path, "/proc/", 6) != 0)
        return;
    d0 = i = 6;
    while (path[i] >= '0' && path[i] <= '9')
        i++;
    if (i == d0 || path[i] != '/')
        return;
    {
        char np[200];
        int n = 0, k;

        for (k = 0; k < 6 && n < 190; k++)
            np[n++] = path[k];
        np[n++] = 's'; np[n++] = 'e'; np[n++] = 'l'; np[n++] = 'f';
        for (k = i; path[k] && n < 198; k++)
            np[n++] = path[k];
        np[n] = 0;
        for (k = 0; k <= n && k < max; k++)
            path[k] = np[k];
    }
}

static void resolve_path(char *dst, int max, const char *raw)
{
    char joined[256];
    int n = 0;
    const char *c;

    if (raw[0] == '/') {
        normalize_path(raw, dst, max);
        proc_pid_rewrite(dst, max);
        return;
    }
    c = cur_cwd();
    while (*c && n < 200)
        joined[n++] = *c++;
    joined[n++] = '/';
    c = raw;
    while (*c && n < 250)
        joined[n++] = *c++;
    joined[n] = 0;
    normalize_path(joined, dst, max);
    proc_pid_rewrite(dst, max);
}

/* execve 用：把用户给的相对路径按当前 cwd 解析成 EXT4 绝对路径 */
void fs_la_resolve(const char *in, char *out, int max)
{
    resolve_path(out, max, in);
}

/*
 * 返回 path 是否为可执行 applet 路径（/bin/ls、/usr/bin/tr，以及
 * 变体根下的 /glibc/bin/cat、/musl/usr/bin/awk）。*base 指向 applet
 * 名。官方盘只读根里没有这些目录，实际由 <variant>/busybox 多调用
 * 二进制提供；busybox which / shell PATH 搜索都会落到这里。
 */
static int parse_applet(const char *path, const char **base)
{
    const char *p = path;

    if (!p || *p != '/')
        return 0;
    p++;
    /* 可选变体根 glibc/ 或 musl/ */
    if ((strncmp(p, "glibc/", 6) == 0) || (strncmp(p, "musl/", 5) == 0)) {
        while (*p && *p != '/')
            p++;
        while (*p == '/')
            p++;
    }
    if (strncmp(p, "bin/", 4) == 0)
        p += 4;
    else if (strncmp(p, "sbin/", 5) == 0)
        p += 5;
    else if (strncmp(p, "usr/bin/", 8) == 0)
        p += 8;
    else if (strncmp(p, "usr/sbin/", 9) == 0)
        p += 9;
    else
        return 0;
    if (!*p)
        return 0;
    for (const char *q = p; *q; q++)
        if (*q == '/')
            return 0;
    if (base)
        *base = p;
    return 1;
}

static int is_bin_applet(const char *path)
{
    return parse_applet(path, 0);
}

int fs_la_is_applet(const char *path)
{
    return parse_applet(path, 0);
}

/*
 * 找到 path 所属变体根对应的 busybox 磁盘路径（用于 exec/open
 * applet）。优先用 path 自己的 glibc/musl 前缀，否则用当前根。
 */
int fs_la_busybox_for(const char *path, char *out, int max)
{
    char root[16];
    const char *p = path;
    int n = 0;
    const char *rt;

    if (p && *p == '/')
        p++;
    if (p && (strncmp(p, "glibc/", 6) == 0 || strncmp(p, "musl/", 5) == 0)) {
        while (*p && *p != '/' && n < (int)sizeof(root) - 1)
            root[n++] = *p++;
    } else {
        rt = fs_la_root();
        while (rt[n] && n < (int)sizeof(root) - 1) {
            root[n] = rt[n];
            n++;
        }
    }
    root[n] = 0;

    if (root[0]) {
        int k = 0;

        for (int i = 0; root[i] && k < max - 1; i++)
            out[k++] = root[i];
        if (k < max - 1)
            out[k++] = '/';
        for (int i = 0; "busybox"[i] && k < max - 1; i++)
            out[k++] = "busybox"[i];
        out[k] = 0;
        if (ext4_lookup(out, 0, 0, 0) == 0)
            return 1;
    }
    {
        static const char *cands[2] = { "/busybox", "/bin/busybox" };

        for (int c = 0; c < 2; c++) {
            int k = 0;

            for (int i = 0; cands[c][i] && k < max - 1; i++)
                out[k++] = cands[c][i];
            out[k] = 0;
            if (ext4_lookup(out, 0, 0, 0) == 0)
                return 1;
        }
    }
    return 0;
}

/* ---------- 内存 overlay ---------- */

static struct mem_node *mem_find(const char *path)
{
    int i;

    for (i = 0; i < MEM_MAX; i++)
        if (mems[i].used && strcmp(mems[i].path, path) == 0)
            return &mems[i];
    return 0;
}

static struct mem_node *mem_create(const char *path, int isdir)
{
    int i;

    for (i = 0; i < MEM_MAX; i++) {
        if (!mems[i].used) {
            int k;

            mems[i].used = 1;
            mems[i].isdir = isdir;
            mems[i].size = 0;
            for (k = 0; k < MEM_IDX_PAGES; k++)
                mems[i].idx[k] = 0;
            mems[i].permanent = mem_bootstrapping;
            mems[i].atime_sec = 0;
            mems[i].atime_nsec = 0;
            mems[i].mtime_sec = 0;
            mems[i].mtime_nsec = 0;
            mems[i].mode = isdir ? 0755 : 0644;
            mems[i].ftype = 0;
            mems[i].nlink = 1;
            mems[i].target[0] = 0;
            mems[i].uid = proc_euid();
            mems[i].gid = proc_egid();
            for (k = 0; k < 127 && path[k]; k++)
                mems[i].path[k] = path[k];
            mems[i].path[k] = 0;
            return &mems[i];
        }
    }
    return 0;
}

static uint64 mem_new_page(void)
{
    uint64 p = pmm_alloc_page();

    if (!p)
        return 0;
    memset((void *)p, 0, PAGE_SIZE);
    return p;
}

/* 取第 blk 个数据页对应的索引项；alloc 时按需分配索引页 */
static uint64 *mem_index_slot(struct mem_node *m, uint32 blk, int alloc)
{
    uint32 ip = blk >> 9;
    uint32 slot = blk & 511;
    uint64 *idx;

    if (ip >= MEM_IDX_PAGES)
        return 0;
    if (!m->idx[ip]) {
        if (!alloc)
            return 0;
        m->idx[ip] = mem_new_page();
        if (!m->idx[ip])
            return 0;
    }
    idx = (uint64 *)m->idx[ip];
    return &idx[slot];
}

/* 返回 off 处字节的内核物理地址；alloc=0 时未写入的页返回 0 */
static unsigned char *mem_data(struct mem_node *m, uint32 off, int alloc)
{
    uint64 *slot;
    uint64 p;
    uint32 i;

    if (off >= MEM_FILE_CAP)
        return 0;
    i = off / PAGE_SIZE;
    if (i >= MEM_INDEX_MAX)
        return 0;
    slot = mem_index_slot(m, i, alloc);
    if (!slot)
        return 0;
    p = *slot;
    if (!p) {
        if (!alloc)
            return 0;
        p = mem_new_page();
        if (!p)
            return 0;
        *slot = p;
    }
    return (unsigned char *)(p + (off % PAGE_SIZE));
}

/* 两个节点是否共享同一份数据（硬链接） */
static int mem_share_data(const struct mem_node *a, const struct mem_node *b)
{
    int k;

    for (k = 0; k < MEM_IDX_PAGES; k++)
        if (a->idx[k] && a->idx[k] == b->idx[k])
            return 1;
    return 0;
}

static int mem_data_shared(struct mem_node *m)
{
    int i;

    for (i = 0; i < MEM_MAX; i++)
        if (mems[i].used && &mems[i] != m && mem_share_data(m, &mems[i]))
            return 1;
    return 0;
}

/* 归还一个节点的数据页和索引页；硬链接还有别的节点引用时只清自己的指针 */
static void mem_node_drop_data(struct mem_node *m)
{
    int ip, k;

    if (!m->idx[0]) {
        /* 可能只分配了高位索引页（lseek 后写） */
        int any = 0;

        for (k = 0; k < MEM_IDX_PAGES; k++)
            if (m->idx[k])
                any = 1;
        if (!any)
            return;
    }
    if (mem_data_shared(m)) {
        for (k = 0; k < MEM_IDX_PAGES; k++)
            m->idx[k] = 0;
        return;
    }
    for (ip = 0; ip < MEM_IDX_PAGES; ip++) {
        uint64 *idx;

        if (!m->idx[ip])
            continue;
        idx = (uint64 *)m->idx[ip];
        for (k = 0; k < 512; k++)
            if (idx[k])
                pmm_free_page(idx[k]);
        pmm_free_page(m->idx[ip]);
        m->idx[ip] = 0;
    }
}

/* O_TRUNC / ftruncate / truncate：缩小释放页，边界页清零；扩大保持稀疏为 0 */
static void mem_truncate_node(struct mem_node *m, uint32 newlen)
{
    uint32 old = m->size;
    int shared = mem_data_shared(m);

    if (newlen == old) {
        m->size = newlen;
        return;
    }
    if (newlen < old) {
        uint32 blk = newlen / PAGE_SIZE;
        uint64 *slot;

        if (newlen & (PAGE_SIZE - 1)) {
            slot = mem_index_slot(m, blk, 0);
            if (slot && *slot) {
                unsigned char *p = (unsigned char *)(*slot);

                for (uint32 x = newlen & (PAGE_SIZE - 1);
                     x < PAGE_SIZE; x++)
                    p[x] = 0;
            }
            blk++;
        }
        if (!shared) {
            for (uint32 b = blk; b < MEM_INDEX_MAX; b++) {
                uint32 ip = b >> 9;

                if (!m->idx[ip])
                    continue;
                slot = mem_index_slot(m, b, 0);
                if (slot && *slot) {
                    pmm_free_page(*slot);
                    *slot = 0;
                }
            }
            /* 尾部空索引页也还掉 */
            for (int ip = MEM_IDX_PAGES - 1; ip >= 0; ip--) {
                uint64 *idx;
                int any = 0;

                if (!m->idx[ip])
                    continue;
                idx = (uint64 *)m->idx[ip];
                for (int k = 0; k < 512; k++)
                    if (idx[k])
                        any = 1;
                if (!any) {
                    pmm_free_page(m->idx[ip]);
                    m->idx[ip] = 0;
                } else {
                    break;
                }
            }
        }
    } else {
        /* 扩展：若旧尾页已有部分数据，把旧 size 之后到新 size 之间的
         * 已分配区域清零，保证不会读到之前残留的字节。 */
        uint32 start = old;
        uint32 end = newlen;

        while (start < end) {
            uint32 blk = start / PAGE_SIZE;
            uint32 off = start & (PAGE_SIZE - 1);
            uint32 chunk = PAGE_SIZE - off;
            uint64 *slot;

            if (chunk > end - start)
                chunk = end - start;
            slot = mem_index_slot(m, blk, 0);
            if (slot && *slot) {
                unsigned char *p = (unsigned char *)(*slot);

                for (uint32 x = 0; x < chunk; x++)
                    p[off + x] = 0;
            }
            start += chunk;
        }
    }
    m->size = newlen;
}

/* 回收测试留下的 memfs 节点（保留 bootstrap 节点），由 runner 在用例间调用 */
void fs_la_gc(void)
{
    int i;

    for (i = 0; i < MEM_MAX; i++) {
        if (!mems[i].used || mems[i].permanent)
            continue;
        mem_node_drop_data(&mems[i]);
        mems[i].used = 0;
    }
}

/* busybox 的 df/free/ps/hwclock 需要的最小 /proc、/dev 节点 */
static void mem_mkfile(const char *path, const char *content)
{
    struct mem_node *m = mem_find(path);
    int n = (int)strlen(content);
    int i;

    if (!m)
        m = mem_create(path, 0);
    if (!m)
        return;
    for (i = 0; i < n; i++) {
        unsigned char *q = mem_data(m, (uint32)i, 1);

        if (!q)
            break;
        *q = (unsigned char)content[i];
    }
    m->size = (uint32)n;
}

static void mem_bootstrap(void)
{
    if (!mem_find("/proc"))
        mem_create("/proc", 1);
    if (!mem_find("/proc/self"))
        mem_create("/proc/self", 1);
    if (!mem_find("/dev"))
        mem_create("/dev", 1);
    if (!mem_find("/dev/misc"))
        mem_create("/dev/misc", 1);
    /* 临时目录：glibc tmpfile/mkstemp、LTP 都要用 */
    if (!mem_find("/tmp"))
        mem_create("/tmp", 1);
    /* lmbench 的脚本用 /var/tmp/{lmbench,XXX} 做 stat/mmap/fs 测试 */
    if (!mem_find("/var"))
        mem_create("/var", 1);
    if (!mem_find("/var/tmp"))
        mem_create("/var/tmp", 1);
    {
        struct mem_node *tp = mem_find("/tmp");

        if (tp) {
            tp->mode = 01777;          /* 带 sticky 的 /tmp，nobody 也能建临时目录 */
            tp->uid = 0;
            tp->gid = 0;
        }
    }

    /*
     * /etc/passwd、/etc/group：LTP 的 tst_test 一开跑就
     * getpwnam("nobody")，没有这两个文件 access/adjtimex/bind 等
     * 一批用例直接 TBROK。protocols/hosts 让 getprotobyname 和
     * getaddrinfo("127.0.0.1") 不走 DNS。
     */
    if (!mem_find("/etc"))
        mem_create("/etc", 1);
    if (!mem_find("/etc/passwd"))
        mem_mkfile("/etc/passwd",
                   "root:x:0:0:root:/root:/bin/sh\n"
                   "daemon:x:2:2:daemon:/sbin:/bin/false\n"
                   "nobody:x:65534:65534:nobody:/:/bin/false\n");
    if (!mem_find("/etc/group"))
        mem_mkfile("/etc/group",
                   "root:x:0:root\n"
                   "daemon:x:2:daemon\n"
                   "nogroup:x:65534:nobody\n");
    if (!mem_find("/etc/protocols"))
        mem_mkfile("/etc/protocols",
                   "ip 0 IP\n"
                   "hopopt 0 HOPOPT\n"
                   "icmp 1 ICMP\n"
                   "igmp 2 IGMP\n"
                   "tcp 6 TCP\n"
                   "udp 17 UDP\n"
                   "ipv6 41 IPv6\n"
                   "ipv6-icmp 58 IPv6-ICMP\n"
                   "sctp 132 SCTP\n");
    if (!mem_find("/etc/hosts"))
        mem_mkfile("/etc/hosts",
                   "127.0.0.1 localhost\n"
                   "::1 localhost ip6-localhost ip6-loopback\n");

    if (!mem_find("/proc/meminfo"))
        mem_mkfile("/proc/meminfo",
                   "MemTotal: 1048576 kB\n"
                   "MemFree: 524288 kB\n"
                   "MemAvailable: 524288 kB\n"
                   "Buffers: 0 kB\n"
                   "Cached: 0 kB\n"
                   "SwapTotal: 0 kB\n"
                   "SwapFree: 0 kB\n");
    if (!mem_find("/proc/mounts"))
        mem_mkfile("/proc/mounts",
                   "/dev/root / ext4 rw,relatime 0 0\n");
    if (!mem_find("/proc/self/mounts"))
        mem_mkfile("/proc/self/mounts",
                   "/dev/root / ext4 rw,relatime 0 0\n");
    if (!mem_find("/proc/self/stat"))
        mem_mkfile("/proc/self/stat",
                   "1 (xos) S 0 1 1 0 -1 4194560 0 0 0 0 0 0 0 0 20 0 1 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    if (!mem_find("/dev/misc/rtc"))
        mem_mkfile("/dev/misc/rtc", "");

    /*
     * tst_test/tst_memutils 会读这些 /proc 文件，缺一个就 TBROK，
     * 整个用例一条断言都跑不到。
     */
    if (!mem_find("/proc/sys"))
        mem_create("/proc/sys", 1);
    if (!mem_find("/proc/sys/kernel"))
        mem_create("/proc/sys/kernel", 1);
    if (!mem_find("/proc/sys/kernel/pid_max"))
        mem_mkfile("/proc/sys/kernel/pid_max", "32768\n");
    if (!mem_find("/proc/sys/kernel/tainted"))
        mem_mkfile("/proc/sys/kernel/tainted", "0\n");
    if (!mem_find("/proc/sys/kernel/ostype"))
        mem_mkfile("/proc/sys/kernel/ostype", "Linux\n");
    if (!mem_find("/proc/sys/kernel/osrelease"))
        mem_mkfile("/proc/sys/kernel/osrelease", "6.1.0-xos\n");
    if (!mem_find("/proc/self/status"))
        mem_mkfile("/proc/self/status",
                   "Name:\txos\n"
                   "State:\tS (sleeping)\n"
                   "Tgid:\t1\n"
                   "Pid:\t1\n"
                   "PPid:\t0\n"
                   "Uid:\t0\t0\t0\t0\n"
                   "Gid:\t0\t0\t0\t0\n"
                   "VmSize:\t  65536 kB\n"
                   "VmRSS:\t   4096 kB\n"
                   "VmPeak:\t  65536 kB\n"
                   "Threads:\t1\n");
    if (!mem_find("/proc/version"))
        mem_mkfile("/proc/version",
                   "Linux version 6.1.0-xos (xos@oscomp) "
                   "(gcc) #1 SMP loongarch64\n");
    if (!mem_find("/proc/self/maps"))
        mem_mkfile("/proc/self/maps",
                   "120000000-120100000 r-xp 00000000 00:00 0 [elf]\n"
                   "2ffff000-30000000 rw-p 00000000 00:00 0 [stack]\n");
    if (!mem_find("/proc/self/cmdline"))
        mem_mkfile("/proc/self/cmdline", "");
    if (!mem_find("/proc/self/comm"))
        mem_mkfile("/proc/self/comm", "xos\n");
    if (!mem_find("/proc/self/statm"))
        mem_mkfile("/proc/self/statm", "4096 1024 512 1 0 0 0\n");
    if (!mem_find("/proc/self/limits"))
        mem_mkfile("/proc/self/limits", "");
    if (!mem_find("/proc/uptime"))
        mem_mkfile("/proc/uptime", "1.00 1.00\n");
    if (!mem_find("/proc/loadavg"))
        mem_mkfile("/proc/loadavg", "0.00 0.00 0.00 1/1 1\n");

    /*
     * tst_kconfig 读 /proc/config.gz 或 /boot/config-<uname -r>；
     * 两处都没有就 TBROK。给一份文本配置。
     */
    if (!mem_find("/boot"))
        mem_create("/boot", 1);
    if (!mem_find("/boot/config-6.1.0-xos"))
        mem_mkfile("/boot/config-6.1.0-xos",
                   "CONFIG_64BIT=y\n"
                   "CONFIG_SMP=y\n"
                   "CONFIG_MMU=y\n"
                   "CONFIG_PROC_FS=y\n"
                   "CONFIG_SYSFS=y\n"
                   "CONFIG_TMPFS=y\n"
                   "CONFIG_SHMEM=y\n"
                   "CONFIG_EXT4_FS=y\n"
                   "CONFIG_SYSVIPC=y\n"
                   "CONFIG_FUTEX=y\n"
                   "CONFIG_AIO=y\n"
                   "CONFIG_NET=y\n"
                   "CONFIG_INET=y\n"
                   "CONFIG_UNIX=y\n"
                   "CONFIG_KEYS=y\n"
                   "CONFIG_SECCOMP=y\n"
                   "CONFIG_CHECKPOINT_RESTORE=y\n"
                   "CONFIG_BPF_SYSCALL=y\n"
                   "CONFIG_TRACEPOINTS=y\n"
                   "CONFIG_KALLSYMS=y\n"
                   "CONFIG_MODULES=y\n");
}

static int mem_parent_is(const struct mem_node *m, const char *dir)
{
    const char *slash = 0;
    int len = (int)strlen(dir);

    if (strcmp(dir, "/") == 0) {
        /* 根目录的直接孩子：路径里只有一个 '/' */
        const char *p = m->path + 1;

        while (*p) {
            if (*p == '/')
                return 0;
            p++;
        }
        return 1;
    }
    if (strncmp(m->path, dir, (size_t)len) != 0 || m->path[len] != '/')
        return 0;
    slash = m->path + len + 1;
    return strchr2(slash) == 0;
}

/* ---------- 文件描述符 ---------- */

void fs_la_set_nofile(int lim)
{
    if (lim > 0)
        fd_limit[proc_owner_index()] = lim;
}

int fs_la_get_nofile(void)
{
    int lim = fd_limit[proc_owner_index()];

    /* 默认值必须与 fd 表一致：dup03 用 sysconf(_SC_OPEN_MAX) 填满
     * 描述符表后要求 EMFILE；报 1024 会让它中途 SAFE_DUP 失败 TBROK。 */
    return lim > 0 ? lim : LA_MAX_FDS;
}

static int alloc_fd(void)
{
    volatile struct la_fd *f = cur_fds();
    int max = fd_limit[proc_owner_index()];
    int i;

    if (max <= 0 || max > LA_MAX_FDS)
        max = LA_MAX_FDS;
    for (i = 0; i < max; i++)
        if (!f[i].used) {
            f[i].used = 1;
            return i;
        }
    return -1;
}

static void close_fd_entry(volatile struct la_fd *f, int fd)
{
    if (f[fd].used && (f[fd].kind == LA_FD_PIPE_R || f[fd].kind == LA_FD_PIPE_W)) {
        int pi = f[fd].ino;

        if (pi < LA_MAX_PIPES) {
            if (f[fd].kind == LA_FD_PIPE_R && pipes[pi].readers > 0)
                pipes[pi].readers--;
            if (f[fd].kind == LA_FD_PIPE_W && pipes[pi].writers > 0)
                pipes[pi].writers--;
            if (!pipes[pi].readers && !pipes[pi].writers)
                pipes[pi].used = 0;
        }
    }
    f[fd].used = 0;
}

long fs_la_openat(int dirfd, uint64 path_uva, int flags, int mode)
{
    char raw[160], path[160];
    struct mem_node *m;
    uint32 ino;
    uint8 type;
    uint64 size;
    int fd;

    (void)dirfd;
    copy_raw(raw, path_uva, sizeof(raw));
    resolve_path(path, sizeof(path), raw);
    if (mem_resolve_links(path, 1) < 0)
        return -40;
    if (flags & 0x40) {                /* O_CREAT：父目录 W|X（nobody 用例） */
        long ce = la_create_check(path);

        if (ce < 0)
            return ce;
    }

    /*
     * /dev/null、/dev/zero：基本测例、libc-test、busybox 都会用到。
     * 盘上没有这两个节点，之前 open 直接 ENOENT（libc-test 的
     * syscall_sign_extend 就读 /dev/zero）。
     */
    if (strcmp(path, "/dev/null") == 0 ||
        strcmp(path, "/dev/zero") == 0) {
        fd = alloc_fd();
        if (fd < 0)
            return -24;
        {
            volatile struct la_fd *f = cur_fds();

            f[fd].kind = (path[5] == 'z') ? LA_FD_ZERO : LA_FD_NULL;
            f[fd].ino = 0;
            f[fd].off = 0;
            f[fd].size = 0;
            f[fd].isdir = 0;
            f[fd].flags = flags;
        }
        return fd;
    }

    /*
     * O_TMPFILE（glibc tmpfile 的首选路径）：在目标目录里造一个
     * 匿名内存文件。之前这里按 ENOENT 失败，glibc 的 tmpfile()
     * 直接返回 NULL（libc-test 的 fscanf/lseek_large 等一串用例
     * 都依赖它）。
     */
    if (flags & 0x400000) {
        static int tmp_seq;
        char tp[160];
        int n = 0, k;

        while (path[n] && n < 120) {
            tp[n] = path[n];
            n++;
        }
        if (n > 0 && tp[n - 1] != '/')
            tp[n++] = '/';
        tp[n++] = '.';
        tp[n++] = 'o';
        tp[n++] = 't';
        tp[n++] = 'm';
        tp[n++] = 'p';
        {
            char num[12];
            int d = 0, v = ++tmp_seq;

            do {
                num[d++] = (char)('0' + v % 10);
                v /= 10;
            } while (v && d < 11);
            while (d > 0 && n < 150)
                tp[n++] = num[--d];
        }
        tp[n] = 0;
        m = mem_create(tp, 0);
        if (!m)
            return -28;
        flags = (flags & ~0x400000) | 0x40;   /* 当作 O_CREAT 走后续流程 */
    } else {
        m = mem_find(path);
    }
    if (!m) {
        if (ext4_present() && ext4_lookup_mapped(path, &ino, &type, &size) == 0) {
            fd = alloc_fd();
            if (fd < 0)
                return -24;
            {
                volatile struct la_fd *f = cur_fds();

                f[fd].kind = LA_FD_EXT4;
                f[fd].ino = ino;
                f[fd].off = 0;
                f[fd].size = size;
                f[fd].isdir = (type == EXT4_FT_DIR);
                f[fd].flags = flags;
            }
            return fd;
        }
        if (fs_la_is_applet(path)) {
            char bb[160];

            if (fs_la_busybox_for(path, bb, (int)sizeof(bb)) &&
                ext4_lookup(bb, &ino, &type, &size) == 0) {
                fd = alloc_fd();
                if (fd < 0)
                    return -24;
                {
                    volatile struct la_fd *f = cur_fds();

                    f[fd].kind = LA_FD_EXT4;
                    f[fd].ino = ino;
                    f[fd].off = 0;
                    f[fd].size = size;
                    f[fd].isdir = 0;
                    f[fd].flags = flags;
                }
                return fd;
            }
        }
        if (!(flags & 0x40))             /* O_CREAT */
            return -2;
        m = mem_create(path, 0);
        if (!m)
            return -28;
        /* 新文件权限：open 的 mode 去掉 umask（LTP access 组依赖） */
        m->mode = (uint16)((mode & 07777) & ~la_umask_cur());
    } else if ((flags & 0x40) && (flags & 0x80)) {   /* O_CREAT|O_EXCL */
        return -17;
    }
    if (m->isdir && (flags & 3) != 0)
        return -21;
    if ((flags & 0x10000) && !m->isdir)  /* O_DIRECTORY */
        return -20;

    fd = alloc_fd();
    if (fd < 0)
        return -24;
    {
        volatile struct la_fd *f = cur_fds();

        f[fd].kind = LA_FD_MEM;
        f[fd].ino = (uint32)(m - mems);
        f[fd].off = 0;
        f[fd].size = m->size;
        f[fd].isdir = m->isdir;
        f[fd].flags = flags;
        if ((flags & 0x200) && !m->isdir)   /* O_TRUNC */
            mem_truncate_node(m, 0);
        f[fd].size = m->size;
        if (flags & 0x400)                   /* O_APPEND */
            f[fd].off = m->size;
    }
    return fd;
}

long fs_la_close(int fd)
{
    volatile struct la_fd *f = cur_fds();

    if (fd < 0 || fd >= LA_MAX_FDS)
        return -9;
    /*
     * close(0/1/2) 也要真正释放：libc-test 的 fflush_exit/rewind
     * 用例关闭 fd 1/0 后要求 dup() 返回最低空闲描述符。
     */
    if (!f[fd].used)
        return -9;
    close_fd_entry(f, fd);
    return 0;
}

/*
 * poll(2) 的最小实现（busybox ash 的 read 内建在 read 之前先 poll）：
 * 返回 revents，0 表示未就绪。调用方负责把值写回用户 pollfd。
 */
int fs_la_poll(int fd, int events)
{
    volatile struct la_fd *f = cur_fds();

    (void)events;
    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return 0x20;                          /* POLLNVAL */
    if (f[fd].kind == LA_FD_CONSOLE)
        return 0x1;                           /* POLLIN（控制台按可读） */
    if (f[fd].kind == LA_FD_PIPE_R) {
        struct pipe_s *pp = &pipes[f[fd].ino];

        if (pp->count > 0)
            return 0x1;
        if (pp->writers == 0)
            return 0x1 | 0x10;                /* POLLIN|POLLHUP */
        return 0;
    }
    if (f[fd].kind == LA_FD_PIPE_W) {
        struct pipe_s *pp = &pipes[f[fd].ino];

        if (pp->readers == 0)
            return 0x8;                       /* POLLERR */
        if (pp->count < PIPE_SIZE)
            return 0x4;                       /* POLLOUT */
        return 0;
    }
    /* 普通文件/内存文件/socket：总是可读写 */
    return 0x1 | 0x4;
}

long fs_la_read(int fd, uint64 buf_uva, uint64 len)
{
    volatile struct la_fd *f = cur_fds();
    static unsigned char bounce[4096] __attribute__((aligned(16)));
    uint64 i;

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;
    if (f[fd].kind == LA_FD_CONSOLE)
        return 0;                      /* 控制台 stdin：EOF */
    if (f[fd].kind == LA_FD_NULL)
        return 0;
    if (f[fd].kind == LA_FD_ZERO) {
        if (len > sizeof(bounce))
            len = sizeof(bounce);
        memset(bounce, 0, (uint32)len);
        la_put_user_buf(buf_uva, bounce, len);
        return (long)len;
    }
    if (f[fd].kind == LA_FD_SOCK)
        return fs_la_socket_io(fd, buf_uva, len, 0, 0, 0, 0);

    if (f[fd].kind == LA_FD_PIPE_R) {
        struct pipe_s *pp = &pipes[f[fd].ino];

        if (pp->count == 0) {
            if (pp->writers == 0)
                return 0;
            return LA_BLOCK;           /* 让 syscall 重新执行 */
        }
        if (len > (uint64)pp->count)
            len = (uint64)pp->count;
        {
            uint64 done = 0;

            while (done < len) {
                uint64 chunk = PIPE_SIZE - (uint64)pp->rpos;

                if (chunk > len - done)
                    chunk = len - done;
                la_put_user_buf(buf_uva + done, pp->buf + pp->rpos, chunk);
                pp->rpos = (pp->rpos + (int)chunk) % PIPE_SIZE;
                pp->count -= (int)chunk;
                done += chunk;
            }
        }
        proc_wake_blocked();
        return (long)len;
    }

    if (f[fd].kind == LA_FD_EXT4) {
        uint64 n;

        if (f[fd].isdir)
            return -21;
        if (len > sizeof(bounce))
            len = sizeof(bounce);
        n = (uint64)ext4_read(f[fd].ino, f[fd].off, bounce, (uint32)len);
        if ((int)n < 0)
            return -5;
        la_put_user_buf(buf_uva, bounce, n);
        f[fd].off += n;
        return (long)n;
    }

    if (f[fd].kind == LA_FD_MEM) {
        struct mem_node *m = &mems[f[fd].ino];
        uint64 n = m->size > f[fd].off ? m->size - f[fd].off : 0;

        if (n > len)
            n = len;
        {
            uint64 done = 0;

            while (done < n) {
                uint32 off = (uint32)(f[fd].off + done);
                uint64 poff = off & (PAGE_SIZE - 1);
                uint64 chunk = PAGE_SIZE - poff;
                unsigned char *q;

                if (chunk > n - done)
                    chunk = n - done;
                q = mem_data(m, off, 0);
                if (q) {
                    la_put_user_buf(buf_uva + done, q, chunk);
                } else {
                    memset(bounce, 0, (uint32)chunk);
                    la_put_user_buf(buf_uva + done, bounce, chunk);
                }
                done += chunk;
            }
        }
        f[fd].off += n;
        return (long)n;
    }
    return -9;
}

long fs_la_write(int fd, uint64 buf_uva, uint64 len)
{
    volatile struct la_fd *f = cur_fds();
    uint64 i;

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;

    if (f[fd].kind == LA_FD_CONSOLE) {
        static unsigned char cbuf[512] __attribute__((aligned(16)));
        uint64 done = 0;

        while (done < len) {
            uint64 chunk = len - done;

            if (chunk > sizeof(cbuf))
                chunk = sizeof(cbuf);
            la_copy_user(cbuf, buf_uva + done, chunk);
            for (i = 0; i < chunk; i++)
                uart_putc((char)cbuf[i]);
            done += chunk;
        }
        return (long)len;
    }
    if (f[fd].kind == LA_FD_NULL || f[fd].kind == LA_FD_ZERO)
        return (long)len;              /* 丢弃写入 */
    if (f[fd].kind == LA_FD_SOCK)
        return fs_la_socket_io(fd, buf_uva, len, 0, 1, 0, 0);

    if (f[fd].kind == LA_FD_PIPE_W) {
        struct pipe_s *pp = &pipes[f[fd].ino];
        uint64 done = 0;

        while (done < len) {
            int space = PIPE_SIZE - pp->count;

            if (pp->readers == 0)
                return done ? (long)done : -32;
            if (space <= 0) {
                if (done == 0)
                    return LA_BLOCK;
                break;
            }
            if ((uint64)space > len - done)
                space = (int)(len - done);
            {
                uint64 off = 0, rem = (uint64)space;

                while (rem) {
                    uint64 chunk = PIPE_SIZE - (uint64)pp->wpos;

                    if (chunk > rem)
                        chunk = rem;
                    la_copy_user(pp->buf + pp->wpos,
                                 buf_uva + done + off, chunk);
                    pp->wpos = (pp->wpos + (int)chunk) % PIPE_SIZE;
                    pp->count += (int)chunk;
                    off += chunk;
                    rem -= chunk;
                }
            }
            done += (uint64)space;
        }
        proc_wake_blocked();
        return (long)done;
    }

    if (f[fd].kind == LA_FD_MEM) {
        struct mem_node *m = &mems[f[fd].ino];
        uint64 off = f[fd].off;

        if (m->isdir)
            return -21;
        if (len == 0)
            return 0;                      /* 0 字节写不是 ENOSPC */
        if (off >= MEM_FILE_CAP)
            return -28;
        if (off + len > MEM_FILE_CAP)
            len = MEM_FILE_CAP - off;
        {
            uint64 done = 0;

            while (done < len) {
                uint32 o = (uint32)(off + done);
                uint64 poff = o & (PAGE_SIZE - 1);
                uint64 chunk = PAGE_SIZE - poff;
                unsigned char *q;

                if (chunk > len - done)
                    chunk = len - done;
                q = mem_data(m, o, 1);
                if (!q) {
                    if (done == 0)
                        return -28;
                    break;
                }
                la_copy_user(q, buf_uva + done, chunk);
                done += chunk;
            }
            len = done;
        }
        f[fd].off = off + len;
        if (f[fd].off > m->size)
            m->size = (uint32)f[fd].off;
        f[fd].size = m->size;
        return (long)len;
    }
    return -9;
}

long fs_la_lseek(int fd, int64 off, int whence)
{
    volatile struct la_fd *f = cur_fds();
    int64 base;

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;
    if (whence == 0)
        base = 0;
    else if (whence == 1)
        base = (int64)f[fd].off;
    else if (whence == 2)
        base = (int64)(f[fd].kind == LA_FD_MEM ?
                       mems[f[fd].ino].size : f[fd].size);
    else
        return -22;
    if (base + off < 0)
        return -22;
    f[fd].off = (uint64)(base + off);
    return (long)f[fd].off;
}

static void fill_stat(struct kstat_la *st, uint32 ino, int isdir, uint64 size)
{
    memset(st, 0, sizeof(*st));
    st->st_dev = 1;
    st->st_ino = ino;
    st->st_mode = isdir ? 0040755 : 0100644;
    st->st_nlink = isdir ? 2 : 1;
    st->st_size = (int64)size;
    st->st_blksize = 4096;
    st->st_blocks = (int64)((size + 511) / 512);
}

/* 内存节点的时间戳（utimensat/futimens + libc-test utime） */
static void fill_stat_mem(struct kstat_la *st, uint32 ino, int isdir,
                          uint64 size, const struct mem_node *m)
{
    fill_stat(st, ino, isdir, size);
    if (m) {
        st->st_mode = (m->ftype ? m->ftype :
                       (isdir ? 0040000 : 0100000)) | (m->mode & 07777);
        st->st_nlink = isdir ? 2 : (m->nlink ? m->nlink : 1);
        st->st_uid = m->uid;
        st->st_gid = m->gid;
        st->st_atime = (int64)m->atime_sec;
        st->st_atime_nsec = (uint64)m->atime_nsec;
        st->st_mtime = (int64)m->mtime_sec;
        st->st_mtime_nsec = (uint64)m->mtime_nsec;
    }
}

static void put_stat(uint64 uva, struct kstat_la *st)
{
    la_put_user_buf(uva, st, sizeof(*st));
}

long fs_la_fstat(int fd, uint64 st_uva)
{
    volatile struct la_fd *f = cur_fds();
    struct kstat_la st;

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;
    if (f[fd].kind == LA_FD_EXT4 || f[fd].kind == LA_FD_MEM) {
        if (f[fd].kind == LA_FD_MEM) {
            struct mem_node *m = &mems[f[fd].ino];

            /* size 必须读节点实时值：fstat02 写 1024 字节后 fstat */
            fill_stat_mem(&st, f[fd].ino, f[fd].isdir, m->size, m);
        } else {
            fill_stat(&st, f[fd].ino, f[fd].isdir, f[fd].size);
        }
    } else if (f[fd].kind == LA_FD_PIPE_R || f[fd].kind == LA_FD_PIPE_W) {
        memset(&st, 0, sizeof(st));
        st.st_mode = 0010600;          /* FIFO */
        st.st_nlink = 1;
        st.st_blksize = PIPE_SIZE;
    } else {
        memset(&st, 0, sizeof(st));
        st.st_mode = 0020620;
        st.st_nlink = 1;
        st.st_blksize = 4096;
    }
    put_stat(st_uva, &st);
    return 0;
}

/* statx(2) 使用的 256 字节结构（linux/stat.h 布局） */
struct statx_la {
    uint32 stx_mask;
    uint32 stx_blksize;
    uint64 stx_attributes;
    uint32 stx_nlink;
    uint32 stx_uid;
    uint32 stx_gid;
    uint16 stx_mode;
    uint16 __spare0;
    uint64 stx_ino;
    uint64 stx_size;
    uint64 stx_blocks;
    uint64 stx_attributes_mask;
    uint64 atime_sec;
    uint32 atime_nsec;
    int32  atime_res;
    uint64 btime_sec;
    uint32 btime_nsec;
    int32  btime_res;
    uint64 ctime_sec;
    uint32 ctime_nsec;
    int32  ctime_res;
    uint64 mtime_sec;
    uint32 mtime_nsec;
    int32  mtime_res;
    uint32 rdev_major;
    uint32 rdev_minor;
    uint32 dev_major;
    uint32 dev_minor;
    uint64 mnt_id;
    uint32 dio_mem_align;
    uint32 dio_offset_align;
    uint32 __spare3[24];
};

#define STATX_BASIC_STATS 0x000007ffU

static long put_statx(uint64 uva, uint32 ino, int isdir, uint64 size,
                      const struct mem_node *m)
{
    struct statx_la st;
    unsigned char *p = (unsigned char *)&st;
    uint64 i;

    memset(&st, 0, sizeof(st));
    st.stx_mask = STATX_BASIC_STATS;
    st.stx_blksize = 4096;
    st.stx_nlink = isdir ? 2 : 1;
    st.stx_mode = (uint16)(isdir ? 0040755 : 0100644);
    st.stx_ino = ino;
    st.stx_size = size;
    st.stx_blocks = (size + 511) / 512;
    if (!m && ino == 4242)
        st.stx_mode = 0100755;         /* /bin applet：busybox which 要检查可执行位 */
    if (m) {
        st.stx_mode = (uint16)((m->ftype ? m->ftype :
                                (isdir ? 0040000 : 0100000)) |
                               (m->mode & 07777));
        st.stx_nlink = isdir ? 2 : (m->nlink ? m->nlink : 1);
        st.stx_uid = m->uid;
        st.stx_gid = m->gid;
        st.atime_sec = m->atime_sec;
        st.atime_nsec = (uint32)m->atime_nsec;
        st.mtime_sec = m->mtime_sec;
        st.mtime_nsec = (uint32)m->mtime_nsec;
        st.ctime_sec = m->mtime_sec;
        st.ctime_nsec = (uint32)m->mtime_nsec;
    }
    (void)p;
    (void)i;
    la_put_user_buf(uva, &st, sizeof(st));
    return 0;
}

/*
 * glibc 的 fstat() 在 LoongArch 上编译成 statx(fd, "", AT_EMPTY_PATH,
 * STATX_BASIC_STATS, buf)。没有这个 syscall 时 test_fstat 直接拿到
 * -ENOSYS（日志里的 "fstat ret: -38"），test_mmap 也会因为 st_size=0
 * 而 mmap 失败。
 */
long fs_la_statx(int dirfd, uint64 path_uva, int flags, uint32 mask,
                 uint64 stx_uva)
{
    char raw[160], path[160];
    struct mem_node *m;
    uint32 ino;
    uint8 type;
    uint64 size;

    (void)mask;
    copy_raw(raw, path_uva, sizeof(raw));

    /* AT_EMPTY_PATH：直接 stat fd 指向的对象 */
    if ((flags & 0x1000) && raw[0] == 0) {
        volatile struct la_fd *f = cur_fds();

        if (dirfd < 0 || dirfd >= LA_MAX_FDS || !f[dirfd].used)
            return -9;
        if (f[dirfd].kind == LA_FD_CONSOLE)
            return put_statx(stx_uva, 0, 0, 0, 0);
        if (f[dirfd].kind == LA_FD_MEM)
            return put_statx(stx_uva, f[dirfd].ino, f[dirfd].isdir,
                             (uint64)mems[f[dirfd].ino].size,
                             &mems[f[dirfd].ino]);
        return put_statx(stx_uva, f[dirfd].ino, f[dirfd].isdir,
                         f[dirfd].size, 0);
    }

    resolve_path(path, sizeof(path), raw);
    if (mem_resolve_links(path, !(flags & 0x100)) < 0)
        return -40;
    /* /dev/null、/dev/zero 是字符设备（libc-test 的 stat 用例） */
    if (strcmp(path, "/dev/null") == 0 ||
        strcmp(path, "/dev/zero") == 0) {
        struct statx_la st;
        unsigned char *p = (unsigned char *)&st;
        uint64 i;

        memset(&st, 0, sizeof(st));
        st.stx_mask = STATX_BASIC_STATS;
        st.stx_blksize = 4096;
        st.stx_nlink = 1;
        st.stx_mode = 0020666;
        st.stx_ino = 1;
        (void)p;
        (void)i;
        la_put_user_buf(stx_uva, &st, sizeof(st));
        return 0;
    }
    m = mem_find(path);
    if (m)
        return put_statx(stx_uva, (uint32)(m - mems) + 1000, m->isdir,
                         m->size, m);
    if (ext4_present() && ext4_lookup_mapped(path, &ino, &type, &size) == 0)
        return put_statx(stx_uva, ino, type == EXT4_FT_DIR, size, 0);
    if (is_bin_applet(path))
        return put_statx(stx_uva, 4242, 0, 0, 0);
    return -2;
}

/* 内存节点的权限判定（与 Linux 一致：root R/W 放行，X 需要任一 x 位） */
static int la_inode_perm(const struct mem_node *m, uint32 uid, uint32 gid,
                         int is_root, int mask)
{
    int bits, need = 0;

    if (is_root) {
        if ((mask & 1) && !m->isdir && !(m->mode & 0111))
            return -13;
        return 0;
    }
    if (uid == m->uid)
        bits = (m->mode >> 6) & 7;
    else if (gid == m->gid)
        bits = (m->mode >> 3) & 7;
    else
        bits = m->mode & 7;
    if (mask & 4)
        need |= 4;
    if (mask & 2)
        need |= 2;
    if (mask & 1)
        need |= 1;
    return ((bits & need) == need) ? 0 : -13;
}

/*
 * 逐段检查路径：中间目录需要搜索(x)权限，最后一段按 mask 检查。
 * EXT4 盘是只读的 root:root 0755 文件，按“root 全放行、其他人只读”
 * 处理（LTP 的测例文件都在内存 overlay 里，走真实权限位）。
 */
static int la_path_perm(const char *path, int mask, uint32 uid, uint32 gid,
                        int is_root)
{
    char pre[160];
    int n = (int)strlen(path);
    int i;

    for (i = 1; i < n; i++) {
        struct mem_node *m;
        int r;

        if (path[i] != '/')
            continue;
        if (i >= (int)sizeof(pre))
            return -36;
        for (int k = 0; k < i; k++)
            pre[k] = path[k];
        pre[i] = 0;
        m = mem_find(pre);
        if (m) {
            if (!m->isdir)
                return -20;
            r = la_inode_perm(m, uid, gid, is_root, 1);
            if (r)
                return r;
        } else {
            uint32 ino;
            uint8 type;
            uint64 size;

            if (!ext4_present() ||
                ext4_lookup_mapped(pre, &ino, &type, &size) != 0) {
                /* /bin/ls 这类 applet 在只读盘上没有真实目录，按虚拟
                 * 目录放行（busybox which 会先逐段 stat/access）。 */
                if (is_bin_applet(path))
                    continue;
                return -2;
            }
            if (type != EXT4_FT_DIR)
                return -20;
        }
    }
    {
        struct mem_node *m = mem_find(path);

        if (m)
            return la_inode_perm(m, uid, gid, is_root, mask);
        uint32 ino;
        uint8 type;
        uint64 size;

        if (ext4_present() &&
            ext4_lookup_mapped(path, &ino, &type, &size) == 0) {
            if ((mask & 2) && !is_root)
                return -13;
            return 0;
        }
        if (is_bin_applet(path))
            return ((mask & 2) && !is_root) ? -13 : 0;
    }
    return -2;
}

/*
 * 创建节点前检查父目录：中间分量必须是目录（ENOTDIR），且当前
 * 用户对父目录有 W|X（EACCES）。root 按 POSIX 语义放行（位仍可写）。
 */
static int la_create_check(const char *path)
{
    char parent[160];
    int k = (int)strlen(path) - 1;
    int uid = (int)proc_uid();
    int gid = (int)proc_gid();

    while (k > 0 && path[k] != '/')
        k--;
    if (k <= 0) {
        parent[0] = '/';
        parent[1] = 0;
    } else {
        for (int i = 0; i < k; i++)
            parent[i] = path[i];
        parent[k] = 0;
    }
    {
        struct mem_node *pm = mem_find(parent);

        if (pm && !pm->isdir)
            return -20;                /* ENOTDIR：父路径是普通文件 */
    }
    return la_path_perm(parent, 3, (uint32)uid, (uint32)gid, uid == 0);
}

long fs_la_access(uint64 path_uva, int mode)
{
    char raw[160], path[160];
    uint32 uid, gid;
    int is_root;

    copy_raw(raw, path_uva, sizeof(raw));
    resolve_path(path, sizeof(path), raw);
    if (mem_resolve_links(path, 1) < 0)
        return -40;
    if (mode & ~7)
        return -22;
    uid = proc_uid();
    gid = proc_gid();
    is_root = (uid == 0);
    return la_path_perm(path, mode & 7, uid, gid, is_root);
}

long fs_la_statat(int dirfd, uint64 path_uva, uint64 st_uva, int flags)
{
    char raw[160], path[160];
    struct mem_node *m;
    uint32 ino;
    uint8 type;
    uint64 size;
    struct kstat_la st;

    (void)dirfd;
    copy_raw(raw, path_uva, sizeof(raw));
    resolve_path(path, sizeof(path), raw);
    if (mem_resolve_links(path, !(flags & 0x100)) < 0)
        return -40;

    if (strcmp(path, "/dev/null") == 0 ||
        strcmp(path, "/dev/zero") == 0) {
        memset(&st, 0, sizeof(st));
        st.st_dev = 1;
        st.st_ino = 1;
        st.st_mode = 0020666;
        st.st_nlink = 1;
        st.st_blksize = 4096;
        put_stat(st_uva, &st);
        return 0;
    }

    m = mem_find(path);
    if (m) {
        fill_stat_mem(&st, (uint32)(m - mems) + 1000, m->isdir, m->size, m);
        put_stat(st_uva, &st);
        return 0;
    }
    if (!ext4_present() ||
        ext4_lookup_mapped(path, &ino, &type, &size) != 0) {
        if (is_bin_applet(path)) {
            fill_stat(&st, 4242, 0, 0);
            st.st_mode = 0100755;
            put_stat(st_uva, &st);
            return 0;
        }
        return -2;
    }
    fill_stat(&st, ino, type == EXT4_FT_DIR, size);
    put_stat(st_uva, &st);
    return 0;
}

struct dent_ctx {
    unsigned char *buf;
    int cap;
    int used;
    int skip;
    int index;
    int emitted;
    int full;
};

static int dent_add(struct dent_ctx *c, const char *name, uint32 ino, int isdir)
{
    int nlen = (int)strlen(name);
    int reclen = (8 + 8 + 2 + 1 + nlen + 1 + 7) & ~7;
    int i;
    unsigned char *p;

    c->index++;
    if (c->skip > 0) {
        c->skip--;
        return 0;
    }
    if (c->used + reclen > c->cap) {
        c->full = 1;
        return 1;
    }
    p = c->buf + c->used;
    *(uint64 *)(p + 0) = ino;
    *(uint64 *)(p + 8) = (uint64)(c->index + 1);
    *(uint16 *)(p + 16) = (uint16)reclen;
    p[18] = isdir ? 4 : 8;
    for (i = 0; i < nlen; i++)
        p[19 + i] = (unsigned char)name[i];
    p[19 + nlen] = 0;
    for (i = 19 + nlen + 1; i < reclen; i++)
        p[i] = 0;
    c->used += reclen;
    c->emitted++;
    return 0;
}

static int ext4_dent_cb(const char *name, uint32 ino, uint8 type, void *arg)
{
    /*
     * 磁盘目录里的 "." / ".." 不能传给用户态。busybox find 会把它
     * 当成普通子目录递归进去（./dir/. -> ./dir/./. -> ...），永远
     * 走不到底，fd 很快耗尽，最后刷满 "Too many open files"。
     * RV 侧的 ext4_dents_cb 同样会过滤这两项。
     */
    if (name[0] == '.' &&
        (name[1] == 0 || (name[1] == '.' && name[2] == 0)))
        return 0;
    return dent_add((struct dent_ctx *)arg, name, ino,
                    type == EXT4_FT_DIR);
}

long fs_la_getdents64(int fd, uint64 buf_uva, uint64 len)
{
    volatile struct la_fd *f = cur_fds();
    static unsigned char bounce[4096] __attribute__((aligned(16)));
    struct dent_ctx c;
    char dir[160];
    uint64 i;

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;
    if (!f[fd].isdir)
        return -20;
    if (len > sizeof(bounce))
        len = sizeof(bounce);

    if (f[fd].kind == LA_FD_MEM) {
        struct mem_node *m = &mems[f[fd].ino];

        for (i = 0; i < 127 && m->path[i]; i++)
            dir[i] = m->path[i];
        dir[i] = 0;
    } else {
        dir[0] = '/';
        dir[1] = 0;
    }

    c.buf = bounce;
    c.cap = (int)len;
    c.used = 0;
    c.skip = (int)f[fd].off;
    c.index = 0;
    c.emitted = 0;
    c.full = 0;
    /*
     * 内存 overlay 的节点只属于内存目录。以前对 ext4 目录也把根
     * 下的 mem 节点混进每一条目录项里，busybox 的 ls/du/find 在
     * /glibc 下看到 ./proc、./dev 却打不开（实际路径在 /），全部
     * 报错并以非 0 退出。
     */
    if (f[fd].kind == LA_FD_MEM) {
        for (i = 0; i < MEM_MAX; i++) {
            if (mems[i].used && mem_parent_is(&mems[i], dir)) {
                const char *base = mems[i].path;
                const char *p = mems[i].path;

                while (*p) {
                    if (*p == '/')
                        base = p + 1;
                    p++;
                }
                if (dent_add(&c, base, (uint32)i + 1000,
                             mems[i].isdir))
                    goto out;
            }
        }
    }
    if (f[fd].kind == LA_FD_EXT4)
        ext4_iterate_dir(f[fd].ino, ext4_dent_cb, &c);
    else if (dir[0] == '/' && dir[1] == 0) {
        /* 根目录同时列出 ext4 根 */
        uint32 ino;
        uint8 type;
        uint64 size;

        if (ext4_present() &&
            ext4_lookup("/", &ino, &type, &size) == 0)
            ext4_iterate_dir(ino, ext4_dent_cb, &c);
    }

out:
    /*
     * 目录项偏移按“已消费条目数”前进。旧实现把 c.index（从 0 开始
     * 重新扫描整个目录的序号，包含本次跳过和因缓冲区满被拒绝的那
     * 一项）再累加到 f.off 上，二次调用时偏移翻倍，大目录（LTP
     * testcases/bin 这种几百项跨多块）会大片条目被跳过。
     */
    if (c.full)
        f[fd].off += (uint64)c.emitted;
    else
        f[fd].off = (uint64)c.index;
    la_put_user_buf(buf_uva, bounce, (uint64)c.used);
    return c.used;
}

/* ---------- 管道 / dup / fcntl / cwd ---------- */

long fs_la_pipe2(uint64 fds_uva, int flags)
{
    volatile struct la_fd *f = cur_fds();
    int pi, rf, wf;

    (void)flags;
    for (pi = 0; pi < LA_MAX_PIPES; pi++)
        if (!pipes[pi].used)
            break;
    if (pi == LA_MAX_PIPES)
        return -24;

    rf = alloc_fd();
    if (rf < 0)
        return -24;
    wf = alloc_fd();
    if (wf < 0) {
        f[rf].used = 0;
        return -24;
    }
    pipes[pi].used = 1;
    pipes[pi].readers = 1;
    pipes[pi].writers = 1;
    pipes[pi].rpos = pipes[pi].wpos = pipes[pi].count = 0;
    f[rf].kind = LA_FD_PIPE_R;
    f[rf].ino = (uint32)pi;
    f[wf].kind = LA_FD_PIPE_W;
    f[wf].ino = (uint32)pi;
    la_put_user(fds_uva, (uint64)rf, 4);
    la_put_user(fds_uva + 4, (uint64)wf, 4);
    return 0;
}

/* -------------------- 最小 socket 层 -------------------- */

/*
 * libc-test 的 socket 用例：AF_INET UDP 在本机回环里收发一个字节，
 * 然后 AF_INET TCP bind/listen/connect/accept。这里用一个很小的
 * 数据报队列和一个待 accept 监听者记录实现最小可用语义；
 * 不支持真正的 cross-process 网络语义。
 */
#define SOCK_DGRAM_Q   8
#define SOCK_MSG_MAX   256
static struct {
    int used;
    int dst_port;
    int len;
    unsigned char data[SOCK_MSG_MAX];
} sock_dq[SOCK_DGRAM_Q];
static int sock_pending_listener = -1;

static int sock_chk(int fd)
{
    volatile struct la_fd *f = cur_fds();

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;
    if (f[fd].kind != LA_FD_SOCK)
        return -88;                    /* ENOTSOCK */
    return 0;
}

long fs_la_socket(int domain, int type, int proto)
{
    volatile struct la_fd *f;
    int fd, t = type & 0xff;

    (void)proto;
    if (domain != 1 && domain != 2 && domain != 10 && domain != 16)
        return -97;                    /* EAFNOSUPPORT */
    if (t < 1 || t > 3)
        return -94;                    /* ESOCKTNOSUPPORT */
    fd = alloc_fd();
    if (fd < 0)
        return -24;
    f = cur_fds();
    f[fd].kind = LA_FD_SOCK;
    f[fd].ino = 0;
    f[fd].off = 0;
    f[fd].size = 0;
    f[fd].isdir = 0;
    f[fd].flags = (type & 0x800) ? 0x800 : 0;
    f[fd].sock_family = domain;
    f[fd].sock_type = t;
    f[fd].sock_listening = 0;
    f[fd].sock_bound = 0;
    f[fd].sock_port = 0;
    f[fd].cloexec = (type & 0x80000) ? 1 : 0;
    return fd;
}

long fs_la_socket_bind(int fd, uint64 addr, int len)
{
    volatile struct la_fd *f = cur_fds();
    int r = sock_chk(fd);
    uint32 fam;

    if (r)
        return r;
    if (!addr || !la_user_ok(addr))
        return -14;
    if (len < 2)
        return -22;
    fam = (uint32)la_get_user(addr, 2);
    if (fam != (uint32)f[fd].sock_family)
        return -97;                    /* EAFNOSUPPORT */
    if (fam == 2) {                    /* AF_INET */
        uint32 port, ip;

        if (len < 16)
            return -22;
        port = ((uint32)la_get_user(addr + 2, 1) << 8) |
               (uint32)la_get_user(addr + 3, 1);
        if (port != 0 && port < 1024 && proc_euid() != 0)
            return -13;                /* EACCES：非 root 绑特权端口 */
        ip = (uint32)la_get_user(addr + 4, 1) |
             ((uint32)la_get_user(addr + 5, 1) << 8) |
             ((uint32)la_get_user(addr + 6, 1) << 16) |
             ((uint32)la_get_user(addr + 7, 1) << 24);
        if (ip != 0 && ip != 0x0100007f)
            return -99;                /* EADDRNOTAVAIL */
        if (port == 0)
            port = 49152U + (uint32)(fd & 0x3fff);
        f[fd].sock_port = (int)port;
    } else if (fam == 1) {             /* AF_UNIX */
        if (len <= 2)
            return -22;
    }
    f[fd].sock_bound = 1;
    return 0;
}

long fs_la_socket_listen(int fd, int backlog)
{
    int r = sock_chk(fd);

    (void)backlog;
    if (r)
        return r;
    cur_fds()[fd].sock_listening = 1;
    return 0;
}

long fs_la_socket_accept(int fd, uint64 addr, uint64 alen, int flags)
{
    volatile struct la_fd *f = cur_fds();
    int r = sock_chk(fd);

    if (r)
        return r;
    if (flags & ~(0x800 | 0x80000))
        return -22;
    if (!f[fd].sock_listening)
        return -22;                    /* EINVAL：未 listen */
    if ((addr && !la_user_ok(addr)) || (alen && !la_user_ok(alen)))
        return -14;
    if (sock_pending_listener == fd) {
        int nfd = alloc_fd();

        if (nfd < 0)
            return -24;
        f = cur_fds();
        f[nfd].kind = LA_FD_SOCK;
        f[nfd].ino = 0;
        f[nfd].off = 0;
        f[nfd].size = 0;
        f[nfd].isdir = 0;
        f[nfd].flags = (flags & 0x800) ? 0x800 : 0;
        f[nfd].sock_family = f[fd].sock_family;
        f[nfd].sock_type = f[fd].sock_type;
        f[nfd].sock_listening = 0;
        f[nfd].sock_bound = 2;
        f[nfd].sock_port = 0;
        f[nfd].cloexec = (flags & 0x80000) ? 1 : 0;
        sock_pending_listener = -1;
        if (addr && alen) {
            int sl = (int)la_get_user(alen, 4);

            if (sl < 0)
                return -22;
            if (sl > 16)
                sl = 16;
            for (int i = 0; i < sl; i++)
                la_put_user(addr + (uint64)i, 0, 1);
            la_put_user(addr, 2, 2);
            la_put_user(alen, 16, 4);
        }
        return nfd;
    }
    /* 没有真实连接队列：监听队列为空，非阻塞返回 EAGAIN */
    return -11;
}

long fs_la_socket_connect(int fd, uint64 addr, int len)
{
    volatile struct la_fd *f = cur_fds();
    int r = sock_chk(fd);

    if (r)
        return r;
    if (!addr || !la_user_ok(addr) || len < 2)
        return -22;
    if (f[fd].sock_family == 2 && len >= 4 &&
        la_get_user(addr, 2) == 2) {
        uint32 dport = ((uint32)la_get_user(addr + 2, 1) << 8) |
                       (uint32)la_get_user(addr + 3, 1);

        if (f[fd].sock_type == 1) {    /* SOCK_STREAM：找监听者排队 */
            for (int j = 0; j < LA_MAX_FDS; j++) {
                if (f[j].used && f[j].kind == LA_FD_SOCK &&
                    f[j].sock_listening && f[j].sock_port == (int)dport) {
                    sock_pending_listener = j;
                    break;
                }
            }
        }
    }
    if (f[fd].sock_bound < 2)
        f[fd].sock_bound = 2;          /* 假装连上 */
    return 0;
}

long fs_la_socket_getname(int fd, uint64 addr, uint64 alen, int peer)
{
    volatile struct la_fd *f = cur_fds();
    int r = sock_chk(fd);
    int len, out;

    if (r)
        return r;
    if (!addr || !alen || !la_user_ok(addr) || !la_user_ok(alen))
        return -14;
    if (peer && f[fd].sock_bound < 2)
        return -107;                   /* ENOTCONN */
    len = (int)la_get_user(alen, 4);
    if (len < 0)
        return -22;
    out = f[fd].sock_family == 2 ? 16 :
          f[fd].sock_family == 10 ? 28 : 2;
    if (len < out)
        out = len;
    for (int i = 0; i < out; i++)
        la_put_user(addr + (uint64)i, 0, 1);
    la_put_user(addr, (uint64)f[fd].sock_family, 2);
    if (f[fd].sock_family == 2 && out >= 4) {
        uint32 port = (uint32)f[fd].sock_port;

        la_put_user(addr + 2, (port >> 8) & 0xff, 1);
        la_put_user(addr + 3, port & 0xff, 1);
    }
    la_put_user(alen, (uint64)(f[fd].sock_family == 2 ? 16 :
                               f[fd].sock_family == 10 ? 28 : 2), 4);
    return 0;
}

long fs_la_socket_opt(int fd, int level, int optname, uint64 val, uint64 len,
                      int get)
{
    int r = sock_chk(fd);

    if (r)
        return r;
    if (get) {
        volatile struct la_fd *f = cur_fds();

        if (!val || !len || !la_user_ok(val) || !la_user_ok(len))
            return -14;
        if (level == 1 && optname == 3) {    /* SOL_SOCKET/SO_TYPE */
            la_put_user(val, (uint64)f[fd].sock_type, 4);
            la_put_user(len, 4, 4);
            return 0;
        }
        la_put_user(val, 0, 4);
        la_put_user(len, 0, 4);
        return 0;
    }
    return 0;
}

/* sendto/recvfrom/send/recv：最小 UDP 本机队列 + TCP 接受后连接 */
long fs_la_socket_io(int fd, uint64 buf, uint64 len, int flags, int is_send,
                     uint64 addr, uint64 addrlen)
{
    volatile struct la_fd *f = cur_fds();
    int r = sock_chk(fd);

    (void)flags;
    if (r)
        return r;
    if (is_send) {
        if (!buf && len)
            return -14;
        if (len && !la_user_ok(buf))
            return -14;
        if (f[fd].sock_type == 2) {    /* SOCK_DGRAM */
            uint32 dport = 0;
            int slot = -1, i, n;

            if (addr && la_user_ok(addr) &&
                la_get_user(addr, 2) == 2 && addrlen >= 4) {
                dport = ((uint32)la_get_user(addr + 2, 1) << 8) |
                        (uint32)la_get_user(addr + 3, 1);
            }
            for (i = 0; i < SOCK_DGRAM_Q; i++)
                if (!sock_dq[i].used) {
                    slot = i;
                    break;
                }
            if (slot < 0)
                slot = 0;
            n = len > SOCK_MSG_MAX ? SOCK_MSG_MAX : (int)len;
            for (i = 0; i < n; i++)
                sock_dq[slot].data[i] =
                    (unsigned char)la_get_user(buf + (uint64)i, 1);
            sock_dq[slot].used = 1;
            sock_dq[slot].dst_port = (int)dport;
            sock_dq[slot].len = n;
            return (long)len;
        }
        return f[fd].sock_bound >= 2 ? (long)len : -107;
    }
    if (f[fd].sock_type == 2) {        /* SOCK_DGRAM */
        int i;

        for (i = 0; i < SOCK_DGRAM_Q; i++)
            if (sock_dq[i].used &&
                sock_dq[i].dst_port == f[fd].sock_port)
                break;
        if (i == SOCK_DGRAM_Q)
            return -11;                /* EAGAIN */
        {
            int n = (int)len < sock_dq[i].len ? (int)len : sock_dq[i].len;

            if (n && buf) {
                for (int k = 0; k < n; k++)
                    la_put_user(buf + (uint64)k, sock_dq[i].data[k], 1);
            }
            if (addr && addrlen) {
                int sl = (int)la_get_user(addrlen, 4);

                if (sl > 16)
                    sl = 16;
                for (int k = 0; k < sl; k++)
                    la_put_user(addr + (uint64)k, 0, 1);
                la_put_user(addr, 2, 2);
                la_put_user(addrlen, 16, 4);
            }
            sock_dq[i].used = 0;
            return n;
        }
    }
    return f[fd].sock_bound >= 2 ? 0 : -107;
}

long fs_la_dup(int fd)
{
    volatile struct la_fd *f = cur_fds();
    int nfd;

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;
    nfd = alloc_fd();
    if (nfd < 0)
        return -24;
    f[nfd] = f[fd];
    f[nfd].cloexec = 0;                /* F_DUPFD 清除 FD_CLOEXEC */
    if (f[fd].kind == LA_FD_PIPE_R && pipes[f[fd].ino].used)
        pipes[f[fd].ino].readers++;
    if (f[fd].kind == LA_FD_PIPE_W && pipes[f[fd].ino].used)
        pipes[f[fd].ino].writers++;
    return nfd;
}

long fs_la_dup2(int oldfd, int newfd)
{
    volatile struct la_fd *f = cur_fds();

    if (oldfd < 0 || oldfd >= LA_MAX_FDS || !f[oldfd].used)
        return -9;
    if (newfd < 0 || newfd >= LA_MAX_FDS)
        return -9;
    if (oldfd == newfd)
        return newfd;
    if (f[newfd].used)
        close_fd_entry(f, newfd);
    f[newfd] = f[oldfd];
    f[newfd].cloexec = 0;              /* dup2 默认清除 FD_CLOEXEC */
    if (f[oldfd].kind == LA_FD_PIPE_R && pipes[f[oldfd].ino].used)
        pipes[f[oldfd].ino].readers++;
    if (f[oldfd].kind == LA_FD_PIPE_W && pipes[f[oldfd].ino].used)
        pipes[f[oldfd].ino].writers++;
    return newfd;
}

long fs_la_fadvise(int fd, int advice)
{
    volatile struct la_fd *f = cur_fds();

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;                     /* EBADF */
    if (advice < 0 || advice > 5)
        return -22;                    /* EINVAL */
    if (f[fd].kind == LA_FD_PIPE_R || f[fd].kind == LA_FD_PIPE_W)
        return -29;                    /* ESPIPE */
    return 0;
}

long fs_la_fcntl(int fd, int cmd, int arg)
{
    volatile struct la_fd *f = cur_fds();

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;
    switch (cmd) {
    case 0:                            /* F_DUPFD */
    case 1030:                         /* F_DUPFD_CLOEXEC */
    {
        int nfd = fs_la_dup(fd);

        if (nfd < 0)
            return nfd;
        if (nfd < arg) {
            int r = (int)fs_la_dup2(nfd, arg);

            fs_la_close(nfd);
            return r < 0 ? r : arg;
        }
        return nfd;
    }
    case 1:                            /* F_GETFD */
        return f[fd].cloexec;
    case 2:                            /* F_SETFD */
        f[fd].cloexec = arg & 1;
        return 0;
    case 3:                            /* F_GETFL */
        return f[fd].flags & 0xC03;
    case 4:                            /* F_SETFL：只改可变位，保留访问模式 */
        f[fd].flags = (f[fd].flags & ~0xC00) | (arg & 0xC00);
        return 0;
    default:
        return -22;
    }
}

long fs_la_chdir(uint64 path_uva)
{
    char raw[160], path[160];
    struct mem_node *m;
    uint32 ino;
    uint8 type;
    uint64 size;

    copy_raw(raw, path_uva, sizeof(raw));
    resolve_path(path, sizeof(path), raw);
    if (mem_resolve_links(path, 1) < 0)
        return -40;
    m = mem_find(path);
    if (m && !m->isdir)
        return -20;
    if (!m) {
        if (!ext4_present() ||
            ext4_lookup_mapped(path, &ino, &type, &size) != 0 ||
            type != EXT4_FT_DIR)
            return -2;
    }
    str_copy(cur_cwd(), path, 128);
    return 0;
}

long fs_la_getcwd(uint64 buf_uva, uint64 len)
{
    const char *c = cur_cwd();
    uint64 n = (uint64)strlen(c) + 1;
    uint64 i;

    if (len < n)
        return -34;
    (void)i;
    la_put_user_buf(buf_uva, c, n);
    return (long)n;
}

long fs_la_mkdirat(int dirfd, uint64 path_uva, int mode)
{
    char raw[160], path[160];
    struct mem_node *m;

    (void)dirfd;
    copy_raw(raw, path_uva, sizeof(raw));
    resolve_path(path, sizeof(path), raw);
    if (mem_resolve_links(path, 0) < 0)
        return -40;
    {
        long ce = la_create_check(path);

        if (ce < 0)
            return ce;
    }
    if (mem_find(path))
        return -17;
    m = mem_create(path, 1);
    if (!m)
        return -28;
    m->mode = (uint16)((mode & 07777) & ~la_umask_cur());
    return 0;
}

/* mknodat：LTP 的 mknod01 和部分夹具用它建 FIFO/普通文件 */
long fs_la_mknodat(int dirfd, uint64 path_uva, int mode, int dev)
{
    char raw[160], path[160];
    struct mem_node *m;

    (void)dirfd;
    (void)dev;
    copy_raw(raw, path_uva, sizeof(raw));
    resolve_path(path, sizeof(path), raw);
    if (mem_resolve_links(path, 0) < 0)
        return -40;
    {
        long ce = la_create_check(path);

        if (ce < 0)
            return ce;
    }
    if (mem_find(path))
        return -17;
    m = mem_create(path, (mode & 0170000) == 0040000);
    if (!m)
        return -28;
    /* 记住文件类型位（FIFO/CHR/BLK/SOCK），stat 时原样上报 */
    m->ftype = (uint16)(mode & 0170000);
    m->mode = (uint16)(mode & 07777);
    return 0;
}

/* symlinkat：LTP 的 symlink01-03、readlink、access02 都依赖符号链接 */
long fs_la_symlinkat(uint64 target_uva, int dirfd, uint64 path_uva)
{
    char tgt[128], raw[160], path[160];
    struct mem_node *m;

    long e;

    (void)dirfd;
    e = copy_raw_chk(tgt, target_uva, sizeof(tgt));
    if (e)
        return e;
    e = copy_raw_chk(raw, path_uva, sizeof(raw));
    if (e)
        return e;
    if (!raw[0] || !tgt[0])
        return -2;
    resolve_path(path, sizeof(path), raw);
    e = la_create_check(path);
    if (e)
        return e;
    if (mem_resolve_links(path, 0) < 0)
        return -40;
    if (mem_find(path))
        return -17;
    m = mem_create(path, 0);
    if (!m)
        return -28;
    m->ftype = 0120000;
    m->mode = 0777;
    str_copy(m->target, tgt, sizeof(m->target));
    return 0;
}

/*
 * linkat：硬链接。两个节点共享同一张页索引表（数据页同源），
 * st_nlink 递增；link02 检查 link() 成功且两边 st_nlink 相等。
 */
long fs_la_linkat(int olddirfd, uint64 old_uva, int newdirfd, uint64 new_uva,
                  int flags)
{
    char oraw[160], nraw[160], op[160], np[160];
    struct mem_node *m, *n;
    long e;

    (void)olddirfd;
    (void)newdirfd;
    e = copy_raw_chk(oraw, old_uva, sizeof(oraw));
    if (e)
        return e;
    e = copy_raw_chk(nraw, new_uva, sizeof(nraw));
    if (e)
        return e;
    if (!oraw[0] || !nraw[0])
        return -2;
    resolve_path(op, sizeof(op), oraw);
    resolve_path(np, sizeof(np), nraw);
    /* AT_SYMLINK_FOLLOW=0x400；link() 默认不跟随旧路径的 symlink */
    if (mem_resolve_links(op, (flags & 0x400) != 0) < 0)
        return -40;
    if (mem_resolve_links(np, 0) < 0)
        return -40;
    m = mem_find(op);
    if (!m)
        return -2;
    if (m->isdir)
        return -1;                     /* EPERM：目录不能建硬链接 */
    e = la_create_check(np);
    if (e)
        return e;
    if (mem_find(np))
        return -17;
    n = mem_create(np, 0);
    if (!n)
        return -28;
    for (int k = 0; k < MEM_IDX_PAGES; k++)
        n->idx[k] = m->idx[k];
    n->size = m->size;
    n->mode = m->mode;
    n->ftype = m->ftype;
    n->uid = m->uid;
    n->gid = m->gid;
    n->atime_sec = m->atime_sec;
    n->atime_nsec = m->atime_nsec;
    n->mtime_sec = m->mtime_sec;
    n->mtime_nsec = m->mtime_nsec;
    str_copy(n->target, m->target, sizeof(n->target));
    {
        uint16 nl = (uint16)((m->nlink ? m->nlink : 1) + 1);

        m->nlink = nl;
        n->nlink = nl;
        for (int k = 0; k < MEM_MAX; k++)
            if (mems[k].used && &mems[k] != m && &mems[k] != n &&
                mem_share_data(&mems[k], m))
                mems[k].nlink = nl;
    }
    return 0;
}

long fs_la_readlinkat(int dirfd, uint64 path_uva, uint64 buf_uva, uint64 len)
{
    char raw[160], path[160];
    struct mem_node *m;
    int n;

    (void)dirfd;
    copy_raw(raw, path_uva, sizeof(raw));
    resolve_path(path, sizeof(path), raw);
    if (mem_resolve_links(path, 0) < 0)
        return -40;
    m = mem_find(path);
    if (!m)
        return -2;
    if (m->ftype != 0120000)
        return -22;
    n = (int)strlen(m->target);
    if ((uint64)n > len)
        n = (int)len;
    la_put_user_buf(buf_uva, m->target, (uint64)n);
    return n;
}

long fs_la_ftruncate(int fd, int64 len)
{
    volatile struct la_fd *f = cur_fds();
    struct mem_node *m;

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;
    if (len < 0)
        return -22;
    if (len > MEM_FILE_CAP)
        return -28;
    if (f[fd].kind != LA_FD_MEM)
        return 0;                  /* EXT4/设备：接受 */
    m = &mems[f[fd].ino];
    mem_truncate_node(m, (uint32)len);
    f[fd].size = m->size;
    return 0;
}

long fs_la_truncate(uint64 path_uva, int64 len)
{
    char raw[160], path[160];
    struct mem_node *m;
    uint32 ino;
    uint8 type;
    uint64 size;

    copy_raw(raw, path_uva, sizeof(raw));
    resolve_path(path, sizeof(path), raw);
    if (mem_resolve_links(path, 1) < 0)
        return -40;
    if (len < 0)
        return -22;
    if (len > MEM_FILE_CAP)
        return -28;
    m = mem_find(path);
    if (m) {
        mem_truncate_node(m, (uint32)len);
        return 0;
    }
    if (ext4_present() &&
        ext4_lookup_mapped(path, &ino, &type, &size) == 0)
        return 0;
    return -2;
}

long fs_la_fchmod(int fd, int mode)
{
    volatile struct la_fd *f = cur_fds();

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;
    if (f[fd].kind == LA_FD_MEM)
        mems[f[fd].ino].mode = (uint16)(mode & 07777);
    return 0;
}

long fs_la_fchmodat(int dirfd, uint64 path_uva, int mode)
{
    char raw[160], path[160];
    struct mem_node *m;
    uint32 ino;
    uint8 type;
    uint64 size;

    (void)dirfd;
    copy_raw(raw, path_uva, sizeof(raw));
    resolve_path(path, sizeof(path), raw);
    if (mem_resolve_links(path, 1) < 0)
        return -40;
    if (strcmp(path, "/dev/null") == 0 || strcmp(path, "/dev/zero") == 0)
        return 0;
    m = mem_find(path);
    if (m) {
        m->mode = (uint16)(mode & 07777);
        return 0;
    }
    if (ext4_present() &&
        ext4_lookup_mapped(path, &ino, &type, &size) == 0)
        return 0;                  /* EXT4 只读盘：接受 */
    return -2;
}

long fs_la_fchown(int fd, int uid, int gid)
{
    volatile struct la_fd *f = cur_fds();
    struct mem_node *m;

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;
    if (f[fd].kind != LA_FD_MEM)
        return 0;
    m = &mems[f[fd].ino];
    if (proc_euid() != 0 && proc_euid() != m->uid)
        return -1;
    if (uid != -1)
        m->uid = (uint32)uid;
    if (gid != -1)
        m->gid = (uint32)gid;
    return 0;
}

long fs_la_fchownat(int dirfd, uint64 path_uva, int uid, int gid, int flags)
{
    char raw[160], path[160];
    struct mem_node *m;
    uint32 ino;
    uint8 type;
    uint64 size;

    (void)dirfd;
    copy_raw(raw, path_uva, sizeof(raw));
    resolve_path(path, sizeof(path), raw);
    if (mem_resolve_links(path, !(flags & 0x100)) < 0)
        return -40;
    if (strcmp(path, "/dev/null") == 0 || strcmp(path, "/dev/zero") == 0)
        return 0;
    m = mem_find(path);
    if (m) {
        if (proc_euid() != 0 && proc_euid() != m->uid)
            return -1;
        if (uid != -1)
            m->uid = (uint32)uid;
        if (gid != -1)
            m->gid = (uint32)gid;
        return 0;
    }
    if (ext4_present() &&
        ext4_lookup_mapped(path, &ino, &type, &size) == 0)
        return 0;
    return -2;
}

int fs_la_umask(int mask)
{
    int i = proc_owner_index();
    int old = la_umask_tab[i] & 0777;

    if (mask >= 0)
        la_umask_tab[i] = mask & 0777;
    return old;
}

long fs_la_utimensat(int dirfd, uint64 path_uva, uint64 times_uva, int flags)
{
    char raw[160], path[160];
    struct mem_node *m = 0;
    uint64 as = 0, an = 0, ms = 0, mn = 0;
    int set_a = 1, set_m = 1;

    if (times_uva) {
        uint64 asec = la_get_user(times_uva, 8);
        uint64 ansec = la_get_user(times_uva + 8, 8);
        uint64 msec = la_get_user(times_uva + 16, 8);
        uint64 mnsec = la_get_user(times_uva + 24, 8);

        if (ansec == 0x3ffffffeULL) {          /* UTIME_OMIT */
            set_a = 0;
        } else if (ansec == 0x3fffffffULL) {   /* UTIME_NOW */
            as = la_now_sec();
            an = 0;
        } else {
            as = asec;
            an = ansec;
        }
        if (mnsec == 0x3ffffffeULL) {
            set_m = 0;
        } else if (mnsec == 0x3fffffffULL) {
            ms = la_now_sec();
            mn = 0;
        } else {
            ms = msec;
            mn = mnsec;
        }
    } else {
        as = ms = la_now_sec();
        an = mn = 0;
    }

    if (path_uva == 0) {                       /* futimens(fd) */
        volatile struct la_fd *f = cur_fds();

        if (dirfd < 0 || dirfd >= LA_MAX_FDS || !f[dirfd].used)
            return -9;
        if (f[dirfd].kind == LA_FD_MEM)
            m = &mems[f[dirfd].ino];
        else
            return 0;                          /* 只读盘/设备：接受 */
    } else {
        copy_raw(raw, path_uva, sizeof(raw));
        resolve_path(path, sizeof(path), raw);
        if (mem_resolve_links(path, !(flags & 0x100)) < 0)
            return -40;
        if (strcmp(path, "/dev/null") == 0 ||
            strcmp(path, "/dev/zero") == 0)
            return 0;
        if (strncmp(path, "/dev/null/", 10) == 0 ||
            strncmp(path, "/dev/zero/", 10) == 0)
            return -20;                        /* ENOTDIR（utime 用例） */
        m = mem_find(path);
        if (!m) {
            uint32 ino;
            uint8 type;
            uint64 size;

            if (ext4_present() &&
                ext4_lookup_mapped(path, &ino, &type, &size) == 0)
                return 0;                      /* EXT4 只读盘：接受 */
            return -2;
        }
    }
    if (!m)
        return 0;
    if (set_a) {
        m->atime_sec = as;
        m->atime_nsec = an;
    }
    if (set_m) {
        m->mtime_sec = ms;
        m->mtime_nsec = mn;
    }
    return 0;
}

long fs_la_unlinkat(uint64 path_uva, int flags)
{
    char raw[160], path[160];
    struct mem_node *m;

    copy_raw(raw, path_uva, sizeof(raw));
    resolve_path(path, sizeof(path), raw);
    if (mem_resolve_links(path, 0) < 0)
        return -40;
    {
        long ce = la_create_check(path);

        if (ce < 0)
            return ce;
    }
    m = mem_find(path);
    if (!m)
        return -30;                    /* ext4 只读 */
    if (flags & 0x200) {               /* AT_REMOVEDIR */
        if (!m->isdir)
            return -20;
    }
    if (m->nlink > 1 && !m->isdir) {
        m->nlink--;
        /* 共享数据的其它硬链接节点：链接数一起减 */
        for (int i = 0; i < MEM_MAX; i++)
            if (mems[i].used && &mems[i] != m && !mems[i].isdir &&
                mem_share_data(&mems[i], m) && mems[i].nlink > 1)
                mems[i].nlink--;
    }
    mem_node_drop_data(m);
    m->used = 0;
    return 0;
}

/* renameat/renameat2：目前只支持内存 overlay 里的节点 */
long fs_la_rename(uint64 old_uva, uint64 new_uva)
{
    char oraw[160], nraw[160], op[160], np[160];
    struct mem_node *m, *n;
    uint64 olen, nlen;
    int i;

    copy_raw(oraw, old_uva, sizeof(oraw));
    copy_raw(nraw, new_uva, sizeof(nraw));
    resolve_path(op, sizeof(op), oraw);
    resolve_path(np, sizeof(np), nraw);

    m = mem_find(op);
    if (!m) {
        uint32 ino;
        uint8 type;
        uint64 size;

        if (ext4_present() &&
            ext4_lookup_mapped(op, &ino, &type, &size) == 0)
            return -30;                /* ext4 只读 */
        return -2;
    }

    n = mem_find(np);
    if (n && n != m) {
        if (n->isdir)
            return -21;                /* EISDIR */
        mem_node_drop_data(n);
        n->used = 0;                   /* 覆盖已有文件 */
    }

    olen = (uint64)strlen(op);
    nlen = (uint64)strlen(np);
    for (i = 0; i < MEM_MAX; i++) {
        if (!mems[i].used || &mems[i] == m)
            continue;
        if (strncmp(mems[i].path, op, (size_t)olen) == 0 &&
            mems[i].path[olen] == '/') {
            char tmp[128];
            uint64 k = 0, j;

            for (j = 0; j < nlen && k < 127; j++)
                tmp[k++] = np[j];
            for (j = olen; mems[i].path[j] && k < 127; j++)
                tmp[k++] = mems[i].path[j];
            tmp[k] = 0;
            str_copy(mems[i].path, tmp, 128);
        }
    }
    str_copy(m->path, np, 128);
    return 0;
}

/* ---------- brk / mmap ---------- */

static void map_anon_pages(uint64 va, uint64 len)
{
    uint64 v;

    for (v = va & ~(PAGE_SIZE - 1); v < va + len; v += PAGE_SIZE) {
        uint64 pa;
        unsigned char *p;
        uint64 i;

        /* 已经映射过的页绝不能重新分配+清零：glibc 的 TLS 块和
         * 其他数据可能就在这一页里（曾经把 .tdata 清零导致静态
         * glibc 的 __ctype_init 崩溃）。 */
        if (la_pte_lookup(la_pgd_root, v))
            continue;
        pa = pmm_alloc_page();
        p = (unsigned char *)pa;
        memset(p, 0, PAGE_SIZE);
        la_map_page(la_pgd_root, v, pa, 3, 1);
    }
    __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory");
}

#define LA_BRK_MAX_GROW (256UL * 1024 * 1024)

uint64 fs_la_brk(uint64 addr)
{
    int pi = proc_owner_index();

    if (brk_cur[pi] == 0) {
        brk_cur[pi] = BRK_BASE;
        brk_base_tab[pi] = BRK_BASE;
    }
    if (addr == 0)
        return brk_cur[pi];
    /* 与 Linux/RV 一样限制 brk 用量：超出返回当前 break（glibc sbrk
     * 据此返回 -1/ENOMEM），避免 LTP sbrk02 之类传入超大值把我们
     * eager 映射循环到 PMM 耗尽。 */
    if (addr < brk_base_tab[pi] ||
        addr - brk_base_tab[pi] > LA_BRK_MAX_GROW)
        return brk_cur[pi];
    if (addr > brk_cur[pi]) {
        /*
         * brk_cur 可能落在页中间；该页在之前的 brk 里已经映射过，
         * 必须从下一个页边界开始。新增长区间按需分页（lazy），
         * 用户/内核第一次访问时再由缺页路径分配零页。
         */
        uint64 start = (brk_cur[pi] + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

        if (addr > start) {
            uint64 len = addr - start;

            if (!la_vm_mark_lazy(start, len))
                map_anon_pages(start, len);
        }
    }
    brk_cur[pi] = addr;
    return brk_cur[pi];
}

uint64 fs_la_mmap(uint64 addr, uint64 len, uint64 prot, uint64 flags,
                  int fd, uint64 off)
{
    int pi = proc_owner_index();
    uint64 va, rlen;
    int lazy_ok = 0;

    (void)prot;
    if (len == 0)
        return (uint64)-22;
    if (len > 0x40000000UL)         /* 超过 1GB 的请求直接 ENOMEM */
        return (uint64)-12;
    rlen = (len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (rlen < len)
        return (uint64)-12;
    if (mmap_top[pi] == 0)
        mmap_top[pi] = MMAP_BASE;
    if (addr && (flags & 0x10))
        va = addr & ~(PAGE_SIZE - 1);
    else if (addr)
        va = addr & ~(PAGE_SIZE - 1);
    else {
        va = mmap_top[pi];
        if (va < MMAP_BASE || va + rlen > MMAP_LIMIT || va + rlen < va)
            return (uint64)-12;
        mmap_top[pi] += rlen;
    }
    if (va + rlen < va)
        return (uint64)-12;

    /* MAP_FIXED 必须替换已有映射：glibc 加载器先用 PROT_NONE 预留整个
     * 对象范围，再用 MAP_FIXED 把代码/数据段和 BSS 覆盖上去。之前
     * map_anon_pages 会跳过“已映射”的页，BSS 区域保留了预留时从文件
     * 尾部拷贝进来的垃圾数据（锁字变成 2），libc 启动后在 futex 上
     * 永久等待。 */
    if ((flags & 0x10) && addr) {
        la_vm_unmap_range(va, len);
        __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory");
        la_tlb_prefill_kernel();
    }
    /*
     * MAP_STACK（glibc pthread 栈）、MAP_NORESERVE（大块预留）以及
     * 普通 MAP_PRIVATE 匿名映射都按需分页：Linux 也是缺页才分配，
     * LTP 的 mmap/sbrk 压力用例会映射几百 MB 但不全部触碰，eager
     * 映射会瞬间吃光 1GB 页池。MAP_SHARED 匿名映射保持 eager，
     * 保证父子 fork 前未触碰的页也指向同一物理页。文件映射稍后
     * 要把文件内容拷进页里，也必须 eager。区间表满时才退回 eager。
     */
    {
        int fd_valid = fd >= 0 && fd < LA_MAX_FDS &&
                       cur_fds()[fd].used &&
                       (cur_fds()[fd].kind == LA_FD_EXT4 ||
                        cur_fds()[fd].kind == LA_FD_MEM);
        int want_lazy = !fd_valid &&
                        ((flags & (0x20000 | 0x4000)) ||
                         !(flags & 0x1));       /* MAP_PRIVATE 匿名 */

        if (want_lazy && la_vm_mark_lazy(va, rlen))
            lazy_ok = 1;
        else
            map_anon_pages(va, len);
        (void)lazy_ok;
    }

    /*
     * MAP_SHARED（含 anonymous）：fork 后父子必须共享物理页。
     * LTP 的 tst_test 把结果计数器放在 MAP_SHARED|MAP_ANONYMOUS 页里，
     * forks_child 用例（access01 等）靠子进程写 TPASS；不共享会报
     * "Test N haven't reported results!"。RV 侧同一个坑（155037f）。
     */
    if (flags & 0x1)
        la_vm_mark_shared(va, rlen);
    if (prot == 0)
        la_vm_mark_prot_none(va, rlen);
    else
        la_vm_unmark_prot_none(va, rlen);

    /* 只要 fd 有效就是文件映射：官方测试用 MAP_FILE|MAP_SHARED(0x1)，
     * 之前只判断 MAP_PRIVATE(0x2)，导致拷贝完全不执行、映射内容全 0。 */
    if (fd >= 0 && fd < LA_MAX_FDS) {
        volatile struct la_fd *f = cur_fds();
        static unsigned char tmp[4096];

        if (f[fd].used && f[fd].kind == LA_FD_EXT4) {
            uint64 done = 0;

            while (done < len && (off + done) < f[fd].size) {
                uint64 chunk = len - done;

                if (chunk > sizeof(tmp))
                    chunk = sizeof(tmp);
                if ((int64)ext4_read(f[fd].ino, off + done, tmp,
                                     (uint32)chunk) < 0)
                    break;
                la_put_user_buf(va + done, tmp, chunk);
                done += chunk;
            }
        } else if (f[fd].used && f[fd].kind == LA_FD_MEM) {
            struct mem_node *m = &mems[f[fd].ino];
            uint64 done = 0;

            while (done < len && off + done < m->size) {
                uint64 o = off + done;
                uint64 chunk = PAGE_SIZE - (o & (PAGE_SIZE - 1));
                unsigned char *q = mem_data(m, (uint32)o, 0);

                if (chunk > len - done)
                    chunk = len - done;
                if (chunk > m->size - o)
                    chunk = m->size - o;
                if (q)
                    la_put_user_buf(va + done, q, chunk);
                done += chunk;
            }
        }
    }
    return va;
}

long fs_la_munmap(uint64 addr, uint64 len)
{
    if (!addr || !len)
        return -22;
    la_vm_unmap_range(addr, len);
    __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory");
    la_tlb_prefill_kernel();
    return 0;
}

/* ---------------- SysV 共享内存（iozone -t 4 需要） ---------------- */
#define SHM_MAX_SEGS  16
#define SHM_MAX_PAGES 512
#define SHM_BASE      0x28000000UL   /* 栈(0x30000000)下方，用户可写 */
#define SHM_STRIDE    0x100000UL

struct shm_seg {
    int used;
    uint64 npages;
    uint64 pa[SHM_MAX_PAGES];
};
static struct shm_seg shm_segs[SHM_MAX_SEGS];

long fs_la_shmget(int key, uint64 size, int flags)
{
    uint64 np, j;
    int i;

    (void)key;
    (void)flags;
    if (size == 0)
        return -22;
    np = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (np > SHM_MAX_PAGES)
        return -22;
    for (i = 0; i < SHM_MAX_SEGS; i++)
        if (!shm_segs[i].used)
            break;
    if (i == SHM_MAX_SEGS)
        return -28;
    for (j = 0; j < np; j++) {
        shm_segs[i].pa[j] = mem_new_page();
        if (!shm_segs[i].pa[j])
            return -12;
    }
    shm_segs[i].npages = np;
    shm_segs[i].used = 1;
    return i + 1;
}

uint64 fs_la_shmat(int shmid, uint64 addr, int flags)
{
    int idx = shmid - 1;
    uint64 va, i;

    (void)addr;
    (void)flags;
    if (idx < 0 || idx >= SHM_MAX_SEGS || !shm_segs[idx].used)
        return (uint64)-1;
    va = SHM_BASE + (uint64)idx * SHM_STRIDE;
    for (i = 0; i < shm_segs[idx].npages; i++)
        la_map_page(la_pgd_root, va + i * PAGE_SIZE,
                    shm_segs[idx].pa[i], 3, 1);
    __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory");
    la_tlb_prefill_kernel();
    la_vm_mark_shared(va, shm_segs[idx].npages * PAGE_SIZE);
    return va;
}

long fs_la_shmctl(int shmid, int cmd, uint64 buf)
{
    int idx = shmid - 1;

    (void)buf;
    if (idx < 0 || idx >= SHM_MAX_SEGS || !shm_segs[idx].used)
        return -22;
    /*
     * IPC_RMID(0)：iozone 在 shmat 之后立刻标记删除。已映射的页
     * 必须继续有效，但槽位要允许后续 shmget 复用，否则一次脚本
     * 跑 8 个 iozone 进程就把 8 个段号耗尽（表现为第 5 个以后
     * "Unable to get shared memory segment"）。
     */
    if (cmd == 0)
        shm_segs[idx].used = 0;
    return 0;
}
