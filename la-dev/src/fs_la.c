#include "la.h"
#include "ext4.h"
#include "string.h"

enum { LA_FD_FREE, LA_FD_CONSOLE, LA_FD_EXT4 };

struct la_fd {
    int used;
    int kind;
    uint32 ino;
    uint64 off;
    uint64 size;
    int isdir;
    int flags;
};

static struct la_fd fdtab[LA_MAX_PROCS][LA_MAX_FDS];
static uint64 brk_cur[LA_MAX_PROCS];
static uint64 mmap_top[LA_MAX_PROCS];

#define BRK_BASE   0x140000000UL       /* 5GB，避开代码/栈 */
#define MMAP_BASE  0x200000000UL       /* 8GB */

/* 与 asm-generic kstat 对齐 */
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

static volatile struct la_fd *cur_fds(void)
{
    return fdtab[proc_index()];
}

void fs_la_set_brk(uint64 v)
{
    brk_cur[proc_index()] = v;
}

void fs_la_init(void)
{
    int i;

    for (i = 0; i < 3; i++) {
        fdtab[0][i].used = 1;
        fdtab[0][i].kind = LA_FD_CONSOLE;
    }
}

void fs_la_after_fork(int parent, int child)
{
    int i;

    for (i = 0; i < LA_MAX_FDS; i++)
        fdtab[child][i] = fdtab[parent][i];
    brk_cur[child] = brk_cur[parent];
    mmap_top[child] = mmap_top[parent];
}

void fs_la_on_exec(void)
{
    int i;
    int pi = proc_index();

    for (i = 3; i < LA_MAX_FDS; i++)
        fdtab[pi][i].used = 0;
}

void fs_la_on_exit(void)
{
    int i;
    int pi = proc_index();

    for (i = 0; i < LA_MAX_FDS; i++)
        fdtab[pi][i].used = 0;
}

/* 把 "a/../b"、"./x" 这类路径规范化成绝对形式 */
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

static void copy_path(char *dst, uint64 uva, int max)
{
    int i;

    for (i = 0; i < max - 1; i++) {
        dst[i] = (char)la_get_user(uva + i, 1);
        if (!dst[i])
            return;
    }
    dst[max - 1] = 0;
}

static int alloc_fd(void)
{
    volatile struct la_fd *f = cur_fds();
    int i;

    for (i = 0; i < LA_MAX_FDS; i++)
        if (!f[i].used) {
            f[i].used = 1;
            return i;
        }
    return -1;
}

long fs_la_openat(int dirfd, uint64 path_uva, int flags, int mode)
{
    char path[160];
    uint32 ino;
    uint8 type;
    uint64 size;
    int fd;

    (void)dirfd;
    (void)mode;
    {
        char raw[160];

        copy_path(raw, path_uva, sizeof(raw));
        normalize_path(raw, path, sizeof(path));
    }

    /* 标准输入输出：0/1/2 已初始化，其它路径按 ext4 解析 */
    if (!ext4_present() || ext4_lookup(path, &ino, &type, &size) != 0)
        return -2;                     /* ENOENT */

    fd = alloc_fd();
    if (fd < 0)
        return -24;                    /* EMFILE */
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

long fs_la_close(int fd)
{
    volatile struct la_fd *f = cur_fds();

    if (fd < 0 || fd >= LA_MAX_FDS)
        return -9;
    if (fd <= 2) {                     /* 关闭标准流后保留占位 */
        return 0;
    }
    if (!f[fd].used)
        return -9;
    f[fd].used = 0;
    return 0;
}

long fs_la_read(int fd, uint64 buf_uva, uint64 len)
{
    volatile struct la_fd *f = cur_fds();
    static unsigned char bounce[4096] __attribute__((aligned(16)));
    uint64 n, i;

    if (fd == 0)
        return 0;                      /* stdin：EOF */
    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;
    if (f[fd].kind != LA_FD_EXT4)
        return -9;
    if (f[fd].isdir)
        return -21;
    if (len > sizeof(bounce))
        len = sizeof(bounce);

    /* ext4_read 的内部缓冲只有 4KB，按块读 */
    n = (uint64)ext4_read(f[fd].ino, f[fd].off, bounce, (uint32)len);
    if ((int)n < 0)
        return -5;
    for (i = 0; i < n; i++)
        la_put_user(buf_uva + i, bounce[i], 1);
    f[fd].off += n;
    return (long)n;
}

long fs_la_write(int fd, uint64 buf_uva, uint64 len)
{
    uint64 i;

    if (fd != 1 && fd != 2)
        return -9;                     /* 只支持控制台输出 */
    for (i = 0; i < len; i++)
        uart_putc((char)la_get_user(buf_uva + i, 1));
    return (long)len;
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
        base = (int64)f[fd].size;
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
    st->st_uid = 0;
    st->st_gid = 0;
    st->st_size = (int64)size;
    st->st_blksize = 4096;
    st->st_blocks = (int64)((size + 511) / 512);
}

static void put_stat(uint64 uva, struct kstat_la *st)
{
    unsigned char *p = (unsigned char *)st;
    uint64 i;

    for (i = 0; i < sizeof(*st); i++)
        la_put_user(uva + i, p[i], 1);
}

long fs_la_fstat(int fd, uint64 st_uva)
{
    volatile struct la_fd *f = cur_fds();
    struct kstat_la st;

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;
    if (f[fd].kind != LA_FD_EXT4) {
        memset(&st, 0, sizeof(st));
        st.st_mode = 0020620;          /* 字符设备 */
        st.st_nlink = 1;
        st.st_blksize = 4096;
    } else {
        fill_stat(&st, f[fd].ino, f[fd].isdir, f[fd].size);
    }
    put_stat(st_uva, &st);
    return 0;
}

static int is_bin_applet(const char *path)
{
    const char *rest = 0;

    if (strncmp(path, "/bin/", 5) == 0)
        rest = path + 5;
    else if (strncmp(path, "/sbin/", 6) == 0)
        rest = path + 6;
    else if (strncmp(path, "/usr/bin/", 9) == 0)
        rest = path + 9;
    else if (strncmp(path, "/usr/sbin/", 10) == 0)
        rest = path + 10;
    if (!rest || !*rest)
        return 0;
    while (*rest) {
        if (*rest == '/')
            return 0;                  /* 只能有一层名字 */
        rest++;
    }
    return 1;
}

long fs_la_access(uint64 path_uva, int mode)
{
    char path[160], raw[160];
    uint32 ino;
    uint8 type;
    uint64 size;

    (void)mode;
    copy_path(raw, path_uva, sizeof(raw));
    normalize_path(raw, path, sizeof(path));
    if (ext4_present() && ext4_lookup(path, &ino, &type, &size) == 0)
        return 0;
    if (is_bin_applet(path))
        return 0;
    return -2;
}

long fs_la_statat(int dirfd, uint64 path_uva, uint64 st_uva, int flags)
{
    char path[160];
    uint32 ino;
    uint8 type;
    uint64 size;
    struct kstat_la st;

    (void)dirfd;
    (void)flags;
    {
        char raw[160];

        copy_path(raw, path_uva, sizeof(raw));
        normalize_path(raw, path, sizeof(path));
    }
    if (!ext4_present() || ext4_lookup(path, &ino, &type, &size) != 0) {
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
    uint64 buf;
    int cap;
    int used;
    int skip;
    int index;
};

static int dent_cb(const char *name, uint32 ino, uint8 type, void *arg)
{
    struct dent_ctx *c = (struct dent_ctx *)arg;
    int nlen = (int)strlen(name);
    int reclen = (8 + 8 + 2 + 1 + nlen + 1 + 7) & ~7;
    int pos, i;
    uint8 *p;

    c->index++;
    if (c->skip > 0) {
        c->skip--;
        return 0;
    }
    if (c->used + reclen > c->cap)
        return 1;                      /* 缓冲满 */

    p = (uint8 *)c->buf + c->used;
    /* struct linux_dirent64 */
    *(uint64 *)(p + 0) = ino;
    *(uint64 *)(p + 8) = (uint64)(c->index + 1);
    *(uint16 *)(p + 16) = (uint16)reclen;
    p[18] = (type == EXT4_FT_DIR) ? 4 : 8;
    for (i = 0; i < nlen; i++)
        p[19 + i] = (uint8)name[i];
    p[19 + nlen] = 0;
    for (i = 19 + nlen + 1; i < reclen; i++)
        p[i] = 0;
    c->used += reclen;
    return 0;
}

long fs_la_getdents64(int fd, uint64 buf_uva, uint64 len)
{
    volatile struct la_fd *f = cur_fds();
    static unsigned char bounce[4096] __attribute__((aligned(16)));
    struct dent_ctx c;
    uint64 i;

    if (fd < 0 || fd >= LA_MAX_FDS || !f[fd].used)
        return -9;
    if (f[fd].kind != LA_FD_EXT4 || !f[fd].isdir)
        return -20;

    if (len > sizeof(bounce))
        len = sizeof(bounce);
    c.buf = (uint64)bounce;
    c.cap = (int)len;
    c.used = 0;
    c.skip = (int)f[fd].off;
    c.index = 0;
    ext4_iterate_dir(f[fd].ino, dent_cb, &c);
    f[fd].off += (uint64)(c.index - c.skip);

    for (i = 0; i < (uint64)c.used; i++)
        la_put_user(buf_uva + i, bounce[i], 1);
    return c.used;
}

static void map_anon_pages(uint64 va, uint64 len)
{
    uint64 v;

    for (v = va & ~(PAGE_SIZE - 1); v < va + len; v += PAGE_SIZE) {
        uint64 pa = pmm_alloc_page();
        unsigned char *p = (unsigned char *)pa;
        uint64 i;

        for (i = 0; i < PAGE_SIZE; i++)
            p[i] = 0;
        /* ld.so 会先 mmap 再 mprotect 成可执行；我们的 mprotect 是
         * 空实现，所以匿名页统一映射成可执行。 */
        la_map_page(la_pgd_root, v, pa, 3, 1);
    }
    /* 新映射可能补上之前 refill 里填成 invalid 的奇偶页，必须刷 TLB */
    __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory");
}

uint64 fs_la_brk(uint64 addr)
{
    int pi = proc_index();

    if (brk_cur[pi] == 0)
        brk_cur[pi] = BRK_BASE;
    if (addr == 0)
        return brk_cur[pi];
    if (addr > brk_cur[pi])
        map_anon_pages(brk_cur[pi], addr - brk_cur[pi]);
    brk_cur[pi] = addr;
    return brk_cur[pi];
}

uint64 fs_la_mmap(uint64 addr, uint64 len, uint64 prot, uint64 flags,
                  int fd, uint64 off)
{
    int pi = proc_index();
    uint64 va;

    (void)prot;
    if (mmap_top[pi] == 0)
        mmap_top[pi] = MMAP_BASE;
    if (addr && (addr & (PAGE_SIZE - 1)) == 0)
        va = addr;
    else if (flags & 0x10) {           /* MAP_FIXED */
        va = addr & ~(PAGE_SIZE - 1);
    } else {
        va = mmap_top[pi];
        mmap_top[pi] += (len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    }

    map_anon_pages(va, len);

    /* 文件映射：把文件内容读进匿名页（够 cat/ld.so 只读用） */
    if (fd >= 0 && fd < LA_MAX_FDS && flags & 0x2) {   /* MAP_PRIVATE */
        volatile struct la_fd *f = cur_fds();
        static unsigned char tmp[4096] __attribute__((aligned(16)));
        uint64 done = 0;

        while (done < len && f[fd].used && f[fd].kind == LA_FD_EXT4) {
            uint64 chunk = len - done;
            uint64 i;

            if (chunk > sizeof(tmp))
                chunk = sizeof(tmp);
            if ((int64)ext4_read(f[fd].ino, off + done, tmp,
                                 (uint32)chunk) < 0)
                break;
            for (i = 0; i < chunk; i++) {
                uint64 pa = la_va_to_pa(va + done + i);

                if (pa)
                    *(unsigned char *)pa = tmp[i];
            }
            done += chunk;
        }
    }
    return va;
}
