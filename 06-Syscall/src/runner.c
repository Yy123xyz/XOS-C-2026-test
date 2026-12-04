#include "runner.h"
#include "ext4.h"
#include "elf.h"
#include "vm.h"
#include "process.h"
#include "print.h"
#include "string.h"

#define MAX_SCRIPTS 8
#define SCRIPT_NAME_MAX 64
#define SCRIPT_BUF_SIZE (64 * 1024)

#define MAX_ARGS 24
#define ARG_MAX 192

static char scripts[MAX_SCRIPTS][SCRIPT_NAME_MAX];
static int nscripts;
static uint8 script_buf[SCRIPT_BUF_SIZE];

/* 脚本里的虚拟 cwd："" 表示根目录，否则是相对根目录的前缀 */
static char script_cwd[SCRIPT_NAME_MAX];

static void copy_bounded(char *dst, const char *src, int max)
{
    int i = 0;
    while (src[i] && i < max - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static int collect_script(const char *name, uint32 ino, uint8 type, void *arg)
{
    int len = (int)strlen(name);

    (void)ino;
    (void)arg;
    (void)type;

    if (len <= 12)
        return 0;
    if (strcmp(name + len - 12, "_testcode.sh") != 0)
        return 0;

    if (nscripts < MAX_SCRIPTS)
        copy_bounded(scripts[nscripts++], name, SCRIPT_NAME_MAX);
    return 0;
}

int runner_has_tests(void)
{
    uint32 ino;
    uint8 type;
    uint64 size;

    if (!ext4_present())
        return 0;

    if (ext4_lookup("test.elf", &ino, &type, &size) == 0)
        return 1;

    nscripts = 0;
    ext4_iterate_dir(EXT4_ROOT_INO, collect_script, 0);
    return nscripts > 0;
}

static int file_is_elf(const char *path)
{
    uint8 hdr[4];
    uint32 n = 0;

    if (ext4_read_file(path, hdr, 4, &n) != 0 || n < 4)
        return 0;
    return hdr[0] == 0x7f && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F';
}

static int path_join(char *out, int max, const char *cwd, const char *name)
{
    int n = 0;

    while (*name == '/')
        name++;

    if (cwd[0]) {
        while (cwd[n] && n < max - 1) {
            out[n] = cwd[n];
            n++;
        }
        if (n < max - 1)
            out[n++] = '/';
    }
    while (*name && n < max - 1)
        out[n++] = *name++;
    out[n] = 0;
    return n;
}

/* 把脚本里的相对路径解析成相对 ext4 根目录的路径 */
static void resolve_path(char *out, int max, const char *name)
{
    const char *p = name;

    if (*p == '/') {
        while (*p == '/')
            p++;
        copy_bounded(out, p, max);
        return;
    }
    while (p[0] == '.' && p[1] == '/')
        p += 2;
    path_join(out, max, script_cwd, p);
}

static void script_chdir(const char *dir)
{
    char tmp[SCRIPT_NAME_MAX];
    int n;

    if (dir[0] == '/') {
        copy_bounded(script_cwd, dir + 1, SCRIPT_NAME_MAX);
        return;
    }
    if (strcmp(dir, ".") == 0)
        return;
    if (strcmp(dir, "..") == 0) {
        n = (int)strlen(script_cwd);
        while (n > 0 && script_cwd[n - 1] != '/')
            n--;
        if (n > 0)
            n--;
        script_cwd[n] = 0;
        return;
    }

    n = (int)strlen(script_cwd);
    if (n == 0)
        copy_bounded(script_cwd, dir, SCRIPT_NAME_MAX);
    else {
        tmp[0] = 0;
        copy_bounded(tmp, script_cwd, SCRIPT_NAME_MAX);
        if (n + 1 + (int)strlen(dir) < SCRIPT_NAME_MAX) {
            script_cwd[n] = '/';
            copy_bounded(script_cwd + n + 1, dir,
                         SCRIPT_NAME_MAX - n - 1);
        }
    }
}

static int run_one(const char *path, char **argv, int argc)
{
    uint64 entry = 0, sp = 0;
    int pid, status = 0, w;
    int r;

    printf("\n--- RUN %s ---\n", path);

    r = elf_load_from_ext4(path, argv, argc, &entry, &sp);
    if (r != 0) {
        printf("runner: elf load failed: %s (%d)\n", path, r);
        return -1;
    }

    pid = create_user_process(entry, sp);
    if (pid < 0) {
        printf("runner: create user process failed\n");
        return -1;
    }

    w = wait_process(pid, &status, 0);
    printf("--- END %s: waitpid=%d status=0x%x ---\n",
           path, w, status);

    /* 回收这个测试点的用户页和页表，给下一个测试点复用 */
    vm_reset_user();
    return 0;
}

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

static int is_quote(char c)
{
    return c == '"' || c == '\'';
}

/*
 * 执行脚本中的一行。
 *
 * 目前实现的是测试脚本真正用到的子集：
 *   - 按 ';' 拆分多条命令；
 *   - 支持 cd（虚拟 cwd，路径最终相对 ext4 根目录解析）；
 *   - 支持单/双引号参数；
 *   - 忽略 echo/printf（输出标记由内核统一打印）；
 *   - 找到第一个能解析为 EXT4 ELF 的 token，把它和后续参数一起
 *     exec 成用户进程（argv[0] 是脚本里写的路径）。
 * 重定向和管道暂未实现。
 */
static void run_line(char *line)
{
    char *seg = line;

    while (seg && *seg) {
        char *seg_end = seg;
        char *s;
        char *tokens[MAX_ARGS];
        char argbuf[MAX_ARGS][ARG_MAX];
        int ntok = 0;
        int cmd_index = -1;
        char path[ARG_MAX];

        /* 按 ';' / '&&' / '||' 拆分命令 */
        while (*seg_end && *seg_end != ';' && *seg_end != '&')
            seg_end++;
        if (*seg_end) {
            char sep = *seg_end;

            *seg_end = 0;
            seg_end++;
            if (sep == '&' && *seg_end == '&')
                seg_end++;
        } else {
            seg_end = 0;   /* 最后一段 */
        }

        s = seg;
        while (is_space(*s))
            s++;
        if (*s == 0 || *s == '#') {
            seg = seg_end;
            continue;
        }

        /* 切 token；遇到重定向/管道就停止收集参数 */
        while (*s) {
            int n = 0;
            int quote = 0;

            while (is_space(*s))
                s++;
            if (*s == 0)
                break;
            if (*s == '>' || *s == '<' || *s == '|' || *s == '&')
                break;

            if (is_quote(*s)) {
                quote = *s++;
                while (*s && *s != quote) {
                    if (n < ARG_MAX - 1)
                        argbuf[ntok][n++] = *s;
                    s++;
                }
                if (*s == quote)
                    s++;
            } else {
                while (*s && !is_space(*s) &&
                       *s != '>' && *s != '<' && *s != '|' && *s != '&') {
                    if (n < ARG_MAX - 1)
                        argbuf[ntok][n++] = *s;
                    s++;
                }
            }
            argbuf[ntok][n] = 0;
            tokens[ntok] = argbuf[ntok];
            if (ntok < MAX_ARGS - 1)
                ntok++;
            if (ntok >= MAX_ARGS)
                break;
        }

        if (ntok == 0) {
            seg = seg_end;
            continue;
        }

        /* 内建 cd */
        if (strcmp(tokens[0], "cd") == 0) {
            if (ntok > 1)
                script_chdir(tokens[1]);
            seg = seg_end;
            continue;
        }

        /* 脚本自己的 echo/printf 不执行（标记由内核打印） */
        if (strcmp(tokens[0], "echo") == 0 ||
            strcmp(tokens[0], "printf") == 0) {
            seg = seg_end;
            continue;
        }

        /* 找到第一个真实存在的 ELF（允许前面有 env 赋值等前缀） */
        for (int i = 0; i < ntok; i++) {
            resolve_path(path, ARG_MAX, tokens[i]);
            if (file_is_elf(path)) {
                cmd_index = i;
                break;
            }
        }

        if (cmd_index >= 0) {
            char *argv[MAX_ARGS];
            int argc = 0;

            for (int i = cmd_index; i < ntok; i++)
                argv[argc++] = tokens[i];
            run_one(path, argv, argc);
        }

        seg = seg_end;
    }
}

static void run_script(const char *script)
{
    uint32 len = 0;
    char *p;

    if (ext4_read_file(script, script_buf, SCRIPT_BUF_SIZE - 1, &len) != 0) {
        printf("runner: read script failed: %s\n", script);
        return;
    }
    script_buf[len] = 0;
    script_cwd[0] = 0;
    p = (char *)script_buf;

    while (*p) {
        char *line = p;

        while (*p && *p != '\n')
            p++;
        if (*p)
            *p++ = 0;

        run_line(line);
    }
}

void run_tests_from_disk(void)
{
    if (nscripts == 0) {
        if (runner_has_tests() == 0) {
            printf("runner: no test scripts\n");
            return;
        }
        if (nscripts == 0) {
            /* 没有 *_testcode.sh，但根目录有 test.elf：直接跑它 */
            char *argv[1];

            argv[0] = (char *)"test.elf";
            run_one("test.elf", argv, 1);
            return;
        }
    }

    for (int i = 0; i < nscripts; i++) {
        char group[SCRIPT_NAME_MAX];
        int len = (int)strlen(scripts[i]) - 12;
        int j;

        for (j = 0; j < len && j < SCRIPT_NAME_MAX - 1; j++)
            group[j] = scripts[i][j];
        group[j] = 0;

        printf("##### OS COMP TEST GROUP START %s #####\n", group);
        run_script(scripts[i]);
        printf("##### OS COMP TEST GROUP END %s #####\n", group);
    }

    vm_reset_user();
}
