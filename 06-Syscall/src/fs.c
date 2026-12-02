#include "fs.h"
#include "sbi.h"
#include "print.h"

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

typedef struct {
    int used;
    int node;
    int offset;
    int flags;
} fs_fd;

static fs_node nodes[FS_MAX_NODES];
static int node_count;

static fs_fd fd_table[FS_MAX_FDS];
static int cwd_node = 0;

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
    for (int i = 0; i < FS_MAX_FDS; i++)
        fd_table[i].used = 0;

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
static int fs_create_path(int start, const char *path)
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

    return fs_create_node(parent, leaf, FS_FILE);
}

static int fs_alloc_fd(void)
{
    for (int i = 3; i < FS_MAX_FDS; i++) {
        if (!fd_table[i].used)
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
    if (dirfd >= 0 && dirfd < FS_MAX_FDS && fd_table[dirfd].used)
        return fd_table[dirfd].node;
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
        node = fs_create_path(start, path);
        if (node < 0)
            return -ENOSPC;
    }

    if ((flags & O_DIRECTORY) && nodes[node].type != FS_DIR)
        return -ENOTDIR;
    if (nodes[node].type == FS_DIR && (flags & (O_WRONLY | O_RDWR)))
        return -EISDIR;

    fd = fs_alloc_fd();
    if (fd < 0)
        return -EMFILE;

    fd_table[fd].used = 1;
    fd_table[fd].node = node;
    fd_table[fd].offset = 0;
    fd_table[fd].flags = flags;
    return fd;
}

int fs_close(int fd)
{
    if (fd < 0 || fd >= FS_MAX_FDS)
        return -EBADF;

    /* 0/1/2 是标准输入输出，允许 close 但不真正释放 */
    if (fd < 3)
        return 0;

    if (!fd_table[fd].used)
        return -EBADF;

    fd_table[fd].used = 0;
    return 0;
}

int fs_read(int fd, void *buf, int count)
{
    fs_node *node;
    int n;

    if (fd == 0)
        return 0; /* 没有键盘输入，读标准输入返回 0 */
    if (fd < 0 || fd >= FS_MAX_FDS || !fd_table[fd].used || buf == 0 || count < 0)
        return -EBADF;

    node = &nodes[fd_table[fd].node];
    if (node->type == FS_DIR)
        return -EISDIR;

    n = node->size - fd_table[fd].offset;
    if (n < 0)
        n = 0;
    if (n > count)
        n = count;

    for (int i = 0; i < n; i++)
        ((unsigned char *)buf)[i] = node->data[fd_table[fd].offset + i];

    fd_table[fd].offset += n;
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
    if (fd < 0 || fd >= FS_MAX_FDS || !fd_table[fd].used)
        return -EBADF;

    node = &nodes[fd_table[fd].node];
    if (node->type == FS_DIR)
        return -EISDIR;

    n = count;
    if (fd_table[fd].offset + n > FS_FILE_MAX)
        n = FS_FILE_MAX - fd_table[fd].offset;
    if (n < 0)
        return -ENOSPC;

    for (int i = 0; i < n; i++)
        node->data[fd_table[fd].offset + i] = ((const unsigned char *)buf)[i];

    fd_table[fd].offset += n;
    if (fd_table[fd].offset > node->size)
        node->size = fd_table[fd].offset;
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

static int fs_put_dirent(char *buf, int max, int pos, int ino,
                         const char *name, int type)
{
    int namelen = str_len(name);
    int reclen = (19 + namelen + 1 + 7) & ~7;
    struct linux_dirent64 *d;

    if (pos + reclen > max)
        return -1;

    d = (struct linux_dirent64 *)(buf + pos);
    d->d_ino = (uint64)ino;
    d->d_off = 0;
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

    if (fd < 0 || fd >= FS_MAX_FDS || !fd_table[fd].used || buf == 0 || count <= 0)
        return -EINVAL;

    dir = fd_table[fd].node;
    if (nodes[dir].type != FS_DIR)
        return -ENOTDIR;

    start_offset = fd_table[fd].offset;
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

        n = fs_put_dirent((char *)buf, count, pos, child + 1, name, type);
        if (n < 0) {
            /* 缓冲区放不下下一条了：第一次就放不下则报错，否则返回已填好的部分 */
            if (idx == start_offset)
                return -EINVAL;
            break;
        }
        pos += n;
        idx++;
    }

    fd_table[fd].offset = idx;
    return pos;
}
