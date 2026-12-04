#include "fs.h"
#include "sbi.h"
#include "print.h"
#include "process.h"

/*
 * 节点：目录或文件。
 * parent 指向父目录的节点下标，根目录的 parent 为 -1。
 * 目录的 data/size 不使用，直接用 parent 字段把所有节点串成树。
 */
typedef struct {
    int  used;
    int  type;
    int  parent;
    char name[FS_NAME_MAX];
    int  size;
    unsigned char data[FS_FILE_MAX];
} fs_node;

#define FS_MAX_PIPES 8
#define FS_PIPE_SIZE 4096

typedef struct {
    int used;
    int readers;
    int writers;
    int rpos;
    int wpos;
    int count;
    unsigned char buf[FS_PIPE_SIZE];
} fs_pipe;

static fs_node nodes[FS_MAX_NODES];
static int node_count;

static int cwd_node = 0;

/* 当前进程的 fd 表 */
static fs_fd *fdt(void)
{
    return current_process ? current_process->fds : 0;
}

static fs_pipe pipes[FS_MAX_PIPES];

static int str_equal(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a != *b)
            return 0;
        a++;
        b++;
    }
    return *a == *b;
}

static int str_len(const char *s)
{
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static void str_copy(char *dst, const char *src, int max)
{
    int i = 0;
    while (src[i] && i < max - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static int fs_alloc_node(void)
{
    if (node_count >= FS_MAX_NODES)
        return -1;
    return node_count++;
}

static int fs_create_node(int parent, const char *name, int type)
{
    int idx = fs_alloc_node();
    if (idx < 0)
        return -1;

    nodes[idx].used = 1;
    nodes[idx].type = type;
    nodes[idx].parent = parent;
    nodes[idx].size = 0;
    str_copy(nodes[idx].name, name, FS_NAME_MAX);
    return idx;
}

static int fs_find_child(int dir, const char *name)
{
    for (int i = 0; i < node_count; i++) {
        if (nodes[i].used && nodes[i].parent == dir &&
            str_equal(nodes[i].name, name))
            return i;
    }
    return -1;
}

/* 把一个文件内容写进初始节点 */
static void fs_set_file_data(int node, const char *text)
{
    int n = str_len(text);
    if (n > FS_FILE_MAX)
        n = FS_FILE_MAX;
    for (int i = 0; i < n; i++)
        nodes[node].data[i] = (unsigned char)text[i];
    nodes[node].size = n;
}

void fs_init(void)
{
    node_count = 0;

    for (int i = 0; i < FS_MAX_NODES; i++) {
        nodes[i].used = 0;
        nodes[i].parent = -1;
        nodes[i].size = 0;
    }
    if (current_process) {
        for (int i = 0; i < FS_MAX_FDS; i++) {
            current_process->fds[i].used = 0;
            current_process->fds[i].kind = FD_KIND_NODE;
            current_process->fds[i].pipe = -1;
        }
    }
    for (int i = 0; i < FS_MAX_PIPES; i++) {
        pipes[i].used = 0;
        pipes[i].readers = 0;
        pipes[i].writers = 0;
        pipes[i].rpos = 0;
        pipes[i].wpos = 0;
        pipes[i].count = 0;
    }

    /* 根目录 */
    fs_create_node(-1, "/", FS_DIR);
    cwd_node = 0;

    /* 预置一个只读文件，用来测试 open + read */
    int hello = fs_create_node(0, "hello.txt", FS_FILE);
    fs_set_file_data(hello, "Hello XOS-C!\nThis is a memory file.\n");

    /* 预置一个子目录，用来测试目录操作和 getdents */
    int docs = fs_create_node(0, "docs", FS_DIR);
    int about = fs_create_node(docs, "about.txt", FS_FILE);
    fs_set_file_data(about, "XOS-C file system demo.\n");

    /* 再放一个空文件，测试不带 O_CREATE 打开已存在文件 */
    fs_create_node(0, "empty.txt", FS_FILE);
}

/*
 * 路径解析。start 是起点（当前工作目录或某个目录 fd 对应的节点）。
 * 支持绝对路径、相对路径、"." 和 ".."。
 * 返回节点下标，失败返回 -1。
 */
static int fs_lookup(int start, const char *path)
{
    int cur;
    const char *p = path;

    if (path == 0 || *path == 0)
        return -1;

    cur = (path[0] == '/') ? 0 : start;

    while (*p) {
        char comp[FS_NAME_MAX];
        int n = 0;

        while (*p == '/')
            p++;
        if (*p == 0)
            break;

        while (*p && *p != '/' && n < FS_NAME_MAX - 1)
            comp[n++] = *p++;
        comp[n] = 0;

        while (*p && *p != '/')
            p++;

        if (str_equal(comp, "."))
            continue;
        if (str_equal(comp, "..")) {
            if (nodes[cur].parent >= 0)
                cur = nodes[cur].parent;
            continue;
        }

        cur = fs_find_child(cur, comp);
        if (cur < 0)
            return -1;
    }

    return cur;
}

/*
 * 在 start 目录下创建 path 指定的文件。
 * path 的最后一段是文件名，前面的部分是父目录。
 */
static int fs_create_path(int start, const char *path, int type)
{
    char parent_path[FS_PATH_MAX];
    char leaf[FS_NAME_MAX];
    const char *p = path;
    const char *slash = 0;
    int len = 0;
    int parent;

    if (str_len(path) >= FS_PATH_MAX)
        return -1;

    while (*p) {
        if (*p == '/')
            slash = p;
        p++;
        len++;
    }

    if (slash) {
        int plen = (int)(slash - path);
        if (plen == 0)
            plen = 1; /* 绝对路径，父目录是 "/" */
        str_copy(parent_path, path, plen + 1);
        parent_path[plen] = 0;
        if (parent_path[0] == 0) {
            parent_path[0] = '/';
            parent_path[1] = 0;
        }
        str_copy(leaf, slash + 1, FS_NAME_MAX);
        parent = fs_lookup(start, parent_path);
    } else {
        str_copy(leaf, path, FS_NAME_MAX);
        parent = start;
    }

    if (parent < 0 || nodes[parent].type != FS_DIR)
        return -1;
    if (leaf[0] == 0 || str_equal(leaf, ".") || str_equal(leaf, ".."))
        return -1;

    return fs_create_node(parent, leaf, type);
}

static int fs_alloc_fd(void)
{
    for (int i = 3; i < FS_MAX_FDS; i++) {
        if (!fdt()[i].used)
            return i;
    }
    return -1;
}

static int fs_resolve_dirfd(int dirfd, const char *path)
{
    if (path[0] == '/')
        return 0;
    if (dirfd == AT_FDCWD)
        return cwd_node;
    if (dirfd >= 0 && dirfd < FS_MAX_FDS && fdt()[dirfd].used)
        return fdt()[dirfd].node;
    return -1;
}

int fs_openat(int dirfd, const char *path, int flags, int mode)
{
    int start, node, fd;

    (void)mode;

    if (path == 0 || path[0] == 0)
        return -ENOENT;

    start = fs_resolve_dirfd(dirfd, path);
    if (start < 0)
        return -EBADF;

    node = fs_lookup(start, path);
    if (node < 0) {
        if (!(flags & O_CREATE))
            return -ENOENT;
        node = fs_create_path(start, path, FS_FILE);
        if (node < 0)
            return -ENOSPC;
    } else if ((flags & O_CREATE) && (flags & O_EXCL)) {
        return -EEXIST;
    }

    if ((flags & O_DIRECTORY) && nodes[node].type != FS_DIR)
        return -ENOTDIR;
    if (nodes[node].type == FS_DIR && (flags & (O_WRONLY | O_RDWR)))
        return -EISDIR;

    fd = fs_alloc_fd();
    if (fd < 0)
        return -EMFILE;

    fdt()[fd].used = 1;
    fdt()[fd].node = node;
    fdt()[fd].offset = 0;
    fdt()[fd].flags = flags;
    fdt()[fd].kind = FD_KIND_NODE;
    fdt()[fd].pipe = -1;

    if (nodes[node].type == FS_FILE) {
        if ((flags & O_TRUNC) && (flags & (O_WRONLY | O_RDWR)))
            nodes[node].size = 0;
        if (flags & O_APPEND)
            fdt()[fd].offset = nodes[node].size;
    }

    return fd;
}

int fs_close(int fd)
{
    if (fd < 0 || fd >= FS_MAX_FDS)
        return -EBADF;

    /* 0/1/2 是标准输入输出，允许 close 但不真正释放 */
    if (fd < 3)
        return 0;

    if (!fdt()[fd].used)
        return -EBADF;

    if (fdt()[fd].kind != FD_KIND_NODE) {
        int pi = fdt()[fd].pipe;

        if (pi >= 0 && pi < FS_MAX_PIPES) {
            if (fdt()[fd].kind == FD_KIND_PIPE_R && pipes[pi].readers > 0)
                pipes[pi].readers--;
            if (fdt()[fd].kind == FD_KIND_PIPE_W && pipes[pi].writers > 0)
                pipes[pi].writers--;
            if (pipes[pi].readers == 0 && pipes[pi].writers == 0)
                pipes[pi].used = 0;
        }
    }

    fdt()[fd].used = 0;
    return 0;
}

int fs_read(int fd, void *buf, int count)
{
    fs_node *node;
    int n;

    if (fd == 0)
        return 0; /* 没有键盘输入，读标准输入返回 0 */
    if (fd < 0 || fd >= FS_MAX_FDS || !fdt()[fd].used || buf == 0 || count < 0)
        return -EBADF;

    if (fdt()[fd].kind != FD_KIND_NODE) {
        int pi = fdt()[fd].pipe;
        fs_pipe *pp;
        int spins = 0;

        if (fdt()[fd].kind != FD_KIND_PIPE_R || pi < 0 || pi >= FS_MAX_PIPES)
            return -EBADF;
        pp = &pipes[pi];
        while (pp->count == 0) {
            if (pp->writers == 0)
                return 0;
            yield();
            if (++spins > 100000)
                return -EAGAIN;
        }
        n = count < pp->count ? count : pp->count;
        for (int i = 0; i < n; i++) {
            ((unsigned char *)buf)[i] = pp->buf[pp->rpos];
            pp->rpos = (pp->rpos + 1) % FS_PIPE_SIZE;
        }
        pp->count -= n;
        return n;
    }

    node = &nodes[fdt()[fd].node];
    if (node->type == FS_DIR)
        return -EISDIR;
    if ((fdt()[fd].flags & O_ACCMODE) == O_WRONLY)
        return -EBADF;

    n = node->size - fdt()[fd].offset;
    if (n < 0)
        n = 0;
    if (n > count)
        n = count;

    for (int i = 0; i < n; i++)
        ((unsigned char *)buf)[i] = node->data[fdt()[fd].offset + i];

    fdt()[fd].offset += n;
    return n;
}

int fs_write(int fd, const void *buf, int count)
{
    fs_node *node;
    int n;

    if (count < 0)
        return -EINVAL;
    if (buf == 0)
        return -EINVAL;

    /* 标准输出/标准错误直接打印到串口 */
    if (fd == 1 || fd == 2) {
        for (int i = 0; i < count; i++)
            console_putchar(((const char *)buf)[i]);
        return count;
    }
    if (fd == 0)
        return -EBADF;
    if (fd < 0 || fd >= FS_MAX_FDS || !fdt()[fd].used)
        return -EBADF;

    if (fdt()[fd].kind != FD_KIND_NODE) {
        int pi = fdt()[fd].pipe;
        fs_pipe *pp;
        int spins = 0;

        if (fdt()[fd].kind != FD_KIND_PIPE_W || pi < 0 || pi >= FS_MAX_PIPES)
            return -EBADF;
        pp = &pipes[pi];
        while (pp->count + count > FS_PIPE_SIZE) {
            if (pp->readers == 0)
                return -EPIPE;
            yield();
            if (++spins > 100000)
                return -EAGAIN;
        }
        for (int i = 0; i < count; i++) {
            pp->buf[pp->wpos] = ((const unsigned char *)buf)[i];
            pp->wpos = (pp->wpos + 1) % FS_PIPE_SIZE;
        }
        pp->count += count;
        return count;
    }

    node = &nodes[fdt()[fd].node];
    if (node->type == FS_DIR)
        return -EISDIR;
    if ((fdt()[fd].flags & O_ACCMODE) == O_RDONLY)
        return -EBADF;
    if (fdt()[fd].flags & O_APPEND)
        fdt()[fd].offset = node->size;

    n = count;
    if (fdt()[fd].offset + n > FS_FILE_MAX)
        n = FS_FILE_MAX - fdt()[fd].offset;
    if (n < 0)
        return -ENOSPC;

    for (int i = 0; i < n; i++)
        node->data[fdt()[fd].offset + i] = ((const unsigned char *)buf)[i];

    fdt()[fd].offset += n;
    if (fdt()[fd].offset > node->size)
        node->size = fdt()[fd].offset;
    return n;
}

/* 取目录 dir 的第 n 个子节点（n 从 0 开始） */
static int fs_child_at(int dir, int n)
{
    int seen = 0;
    for (int i = 0; i < node_count; i++) {
        if (nodes[i].used && nodes[i].parent == dir) {
            if (seen == n)
                return i;
            seen++;
        }
    }
    return -1;
}

static int fs_put_dirent(char *buf, int max, int pos, int ino, int next,
                         const char *name, int type)
{
    int namelen = str_len(name);
    int reclen = (19 + namelen + 1 + 7) & ~7;
    struct linux_dirent64 *d;

    if (pos + reclen > max)
        return -1;

    d = (struct linux_dirent64 *)(buf + pos);
    d->d_ino = (uint64)ino;
    d->d_off = (int64)next;
    d->d_reclen = (uint16)reclen;
    d->d_type = (uint8)type;
    for (int i = 0; i <= namelen; i++)
        d->d_name[i] = name[i];
    for (int i = 19 + namelen + 1; i < reclen; i++)
        buf[pos + i] = 0;

    return reclen;
}

int fs_getdents64(int fd, void *buf, int count)
{
    int dir, pos = 0, idx;
    int start_offset;

    if (fd < 0 || fd >= FS_MAX_FDS || !fdt()[fd].used || buf == 0 || count <= 0)
        return -EINVAL;

    dir = fdt()[fd].node;
    if (nodes[dir].type != FS_DIR)
        return -ENOTDIR;

    start_offset = fdt()[fd].offset;
    idx = start_offset;

    while (1) {
        int child, n;
        const char *name;
        int type;

        if (idx == 0) {
            name = ".";
            type = DT_DIR;
            child = dir;
        } else if (idx == 1) {
            name = "..";
            type = DT_DIR;
            child = nodes[dir].parent >= 0 ? nodes[dir].parent : dir;
        } else {
            child = fs_child_at(dir, idx - 2);
            if (child < 0)
                break;
            name = nodes[child].name;
            type = (nodes[child].type == FS_DIR) ? DT_DIR : DT_REG;
        }

        n = fs_put_dirent((char *)buf, count, pos, child + 1, idx + 1,
                          name, type);
        if (n < 0) {
            /* 缓冲区放不下下一条了：第一次就放不下则报错，否则返回已填好的部分 */
            if (idx == start_offset)
                return -EINVAL;
            break;
        }
        pos += n;
        idx++;
    }

    fdt()[fd].offset = idx;
    return pos;
}

/* -------------------- 目录 / 元数据 / fd 操作 -------------------- */

#define ENOTEMPTY 39
#define ESPIPE    29

int fs_chdir(const char *path)
{
    int node;

    if (path == 0 || path[0] == 0)
        return -ENOENT;

    node = fs_lookup(cwd_node, path);
    if (node < 0)
        return -ENOENT;
    if (nodes[node].type != FS_DIR)
        return -ENOTDIR;

    cwd_node = node;
    return 0;
}

int fs_getcwd(char *buf, int size)
{
    int chain[FS_MAX_NODES];
    int n = 0, len = 0;
    int cur = cwd_node;

    if (buf == 0 || size <= 0)
        return -EINVAL;

    while (cur >= 0 && cur != 0 && n < FS_MAX_NODES) {
        chain[n++] = cur;
        cur = nodes[cur].parent;
    }

    if (len < size)
        buf[len++] = '/';

    for (int i = n - 1; i >= 0; i--) {
        const char *name = nodes[chain[i]].name;
        int nl = str_len(name);

        for (int j = 0; j < nl; j++) {
            if (len < size - 1)
                buf[len++] = name[j];
        }
        if (i > 0 && len < size - 1)
            buf[len++] = '/';
    }

    if (len > size - 1)
        return -ERANGE;
    buf[len] = 0;
    return len + 1;   /* 包含结尾 NUL，与 Linux 一致 */
}

int fs_mkdirat(int dirfd, const char *path, int mode)
{
    int start, node;

    (void)mode;
    if (path == 0 || path[0] == 0)
        return -ENOENT;

    start = fs_resolve_dirfd(dirfd, path);
    if (start < 0)
        return -EBADF;

    node = fs_lookup(start, path);
    if (node >= 0)
        return -EEXIST;

    node = fs_create_path(start, path, FS_DIR);
    if (node < 0)
        return -ENOSPC;
    return 0;
}

int fs_unlinkat(int dirfd, const char *path, int flags)
{
    int start, node;

    if (path == 0 || path[0] == 0)
        return -ENOENT;

    start = fs_resolve_dirfd(dirfd, path);
    if (start < 0)
        return -EBADF;

    node = fs_lookup(start, path);
    if (node < 0)
        return -ENOENT;
    if (node == 0)
        return -EACCES;

    if (nodes[node].type == FS_DIR) {
        if (!(flags & AT_REMOVEDIR))
            return -EISDIR;
        /* 目录必须为空（"." 和 ".." 不算） */
        for (int i = 0; i < node_count; i++) {
            if (nodes[i].used && nodes[i].parent == node)
                return -ENOTEMPTY;
        }
    } else if (flags & AT_REMOVEDIR) {
        return -ENOTDIR;
    }

    nodes[node].used = 0;
    return 0;
}

int fs_lseek(int fd, int64 offset, int whence)
{
    fs_node *node;
    int64 base, newpos;

    if (fd < 0 || fd >= FS_MAX_FDS || !fdt()[fd].used)
        return -EBADF;
    if (fdt()[fd].kind != FD_KIND_NODE)
        return -ESPIPE;

    node = &nodes[fdt()[fd].node];
    if (node->type == FS_DIR)
        return -EISDIR;

    if (whence == SEEK_SET)
        base = 0;
    else if (whence == SEEK_CUR)
        base = fdt()[fd].offset;
    else if (whence == SEEK_END)
        base = node->size;
    else
        return -EINVAL;

    newpos = base + offset;
    if (newpos < 0)
        return -EINVAL;

    fdt()[fd].offset = (int)newpos;
    return (int)newpos;
}

static int fs_fd_copy(int dst, int src)
{
    fdt()[dst] = fdt()[src];
    fdt()[dst].used = 1;

    if (fdt()[dst].kind == FD_KIND_PIPE_R) {
        int pi = fdt()[dst].pipe;
        if (pi >= 0 && pi < FS_MAX_PIPES)
            pipes[pi].readers++;
    } else if (fdt()[dst].kind == FD_KIND_PIPE_W) {
        int pi = fdt()[dst].pipe;
        if (pi >= 0 && pi < FS_MAX_PIPES)
            pipes[pi].writers++;
    }
    return dst;
}

int fs_dup(int fd)
{
    int nfd;

    if (fd < 0 || fd >= FS_MAX_FDS || !fdt()[fd].used)
        return -EBADF;

    nfd = fs_alloc_fd();
    if (nfd < 0)
        return -EMFILE;
    return fs_fd_copy(nfd, fd);
}

int fs_dup3(int oldfd, int newfd, int flags)
{
    (void)flags;

    if (oldfd < 0 || oldfd >= FS_MAX_FDS || !fdt()[oldfd].used)
        return -EBADF;
    if (newfd < 0 || newfd >= FS_MAX_FDS)
        return -EBADF;
    if (oldfd == newfd)
        return -EINVAL;

    if (fdt()[newfd].used)
        fs_close(newfd);
    return fs_fd_copy(newfd, oldfd);
}

int fs_fstat(int fd, struct kstat *st)
{
    fs_node *node;

    if (st == 0)
        return -EINVAL;
    if (fd < 0 || fd >= FS_MAX_FDS)
        return -EBADF;

    if (fd < 3) {
        for (unsigned int i = 0; i < sizeof(*st); i++)
            ((unsigned char *)st)[i] = 0;
        st->st_mode = 0020620;   /* S_IFCHR | rw------- */
        st->st_nlink = 1;
        st->st_blksize = 512;
        return 0;
    }

    if (!fdt()[fd].used)
        return -EBADF;

    for (unsigned int i = 0; i < sizeof(*st); i++)
        ((unsigned char *)st)[i] = 0;

    if (fdt()[fd].kind != FD_KIND_NODE) {
        st->st_mode = 0010600;   /* S_IFIFO | rw------- */
        st->st_nlink = 1;
        st->st_blksize = FS_PIPE_SIZE;
        return 0;
    }

    node = &nodes[fdt()[fd].node];
    st->st_ino = (uint64)(fdt()[fd].node + 1);
    st->st_nlink = 1;
    st->st_blksize = FS_FILE_MAX;
    if (node->type == FS_DIR) {
        st->st_mode = 0040755;
        st->st_nlink = 2;
        st->st_size = 0;
    } else {
        st->st_mode = 0100644;
        st->st_size = node->size;
        st->st_blocks = (node->size + 511) / 512;
    }
    return 0;
}

int fs_pipe2(int *fds, int flags)
{
    int rfd, wfd, pi;

    (void)flags;
    if (fds == 0)
        return -EINVAL;

    for (pi = 0; pi < FS_MAX_PIPES; pi++) {
        if (!pipes[pi].used)
            break;
    }
    if (pi >= FS_MAX_PIPES)
        return -EMFILE;

    rfd = fs_alloc_fd();
    if (rfd < 0)
        return -EMFILE;
    fdt()[rfd].used = 1;
    fdt()[rfd].kind = FD_KIND_PIPE_R;
    fdt()[rfd].pipe = pi;
    fdt()[rfd].offset = 0;
    fdt()[rfd].flags = 0;

    wfd = fs_alloc_fd();
    if (wfd < 0) {
        fdt()[rfd].used = 0;
        return -EMFILE;
    }
    fdt()[wfd].used = 1;
    fdt()[wfd].kind = FD_KIND_PIPE_W;
    fdt()[wfd].pipe = pi;
    fdt()[wfd].offset = 0;
    fdt()[wfd].flags = 0;

    pipes[pi].used = 1;
    pipes[pi].readers = 1;
    pipes[pi].writers = 1;
    pipes[pi].rpos = 0;
    pipes[pi].wpos = 0;
    pipes[pi].count = 0;

    fds[0] = rfd;
    fds[1] = wfd;
    return 0;
}

/* fork：把父进程 fd 表复制给子进程，管道两端引用计数各加一 */
void fs_copy_fds(struct pcb_s *dst, struct pcb_s *src)
{
    if (!dst || !src)
        return;

    for (int i = 0; i < FS_MAX_FDS; i++) {
        dst->fds[i] = src->fds[i];
        if (!dst->fds[i].used || dst->fds[i].kind == FD_KIND_NODE)
            continue;
        {
            int pi = dst->fds[i].pipe;

            if (pi < 0 || pi >= FS_MAX_PIPES)
                continue;
            if (dst->fds[i].kind == FD_KIND_PIPE_R)
                pipes[pi].readers++;
            else if (dst->fds[i].kind == FD_KIND_PIPE_W)
                pipes[pi].writers++;
        }
    }
}

/* 进程退出：关闭它打开的 fd，并把管道引用计数减回去 */
void fs_close_all(struct pcb_s *p)
{
    if (!p)
        return;

    for (int i = 3; i < FS_MAX_FDS; i++) {
        if (!p->fds[i].used)
            continue;
        if (p->fds[i].kind != FD_KIND_NODE) {
            int pi = p->fds[i].pipe;

            if (pi >= 0 && pi < FS_MAX_PIPES) {
                if (p->fds[i].kind == FD_KIND_PIPE_R && pipes[pi].readers > 0)
                    pipes[pi].readers--;
                if (p->fds[i].kind == FD_KIND_PIPE_W && pipes[pi].writers > 0)
                    pipes[pi].writers--;
                if (pipes[pi].readers == 0 && pipes[pi].writers == 0)
                    pipes[pi].used = 0;
            }
        }
        p->fds[i].used = 0;
    }
}
