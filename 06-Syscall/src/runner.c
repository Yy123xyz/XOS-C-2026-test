#include "runner.h"
#include "ext4.h"
#include "elf.h"
#include "vm.h"
#include "process.h"
#include "print.h"
#include "string.h"

#define MAX_SCRIPTS 8
#define SCRIPT_NAME_MAX 64
#define SCRIPT_BUF_SIZE (16 * 1024)

static char scripts[MAX_SCRIPTS][SCRIPT_NAME_MAX];
static int nscripts;
static uint8 script_buf[SCRIPT_BUF_SIZE];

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

    if (type != EXT4_FT_REG_FILE || len <= 12)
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

static int run_one(const char *path)
{
    uint64 entry = 0, sp = 0;
    int pid, status = 0, w;

    printf("\n--- RUN %s ---\n", path);

    if (elf_load_from_ext4(path, &entry, &sp) != 0) {
        printf("runner: elf load failed: %s\n", path);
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

static int is_sep(char c)
{
    return c == ';' || c == '|' || c == '&' || c == '>' || c == '<' ||
           c == '(' || c == ')';
}

static int starts_with(const char *s, const char *prefix)
{
    return strncmp(s, prefix, strlen(prefix)) == 0;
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
    p = (char *)script_buf;

    while (*p) {
        char *line = p;
        char *s;

        while (*p && *p != '\n')
            p++;
        if (*p)
            *p++ = 0;

        s = line;
        while (is_space(*s))
            s++;
        if (*s == 0 || *s == '#')
            continue;

        /* echo/printf 行只用于脚本输出，不当作命令扫描 */
        if (starts_with(s, "echo") || starts_with(s, "printf"))
            continue;

        /*
         * 把整行按 shell 分隔符切成 token，找到第一个能解析为
         * EXT4 普通文件且带 ELF magic 的 token，运行它。
         */
        while (*s) {
            char tok[160];
            int ti = 0;
            char *path;

            while (is_space(*s) || is_sep(*s))
                s++;
            if (!*s)
                break;

            while (*s && !is_space(*s) && !is_sep(*s)) {
                if (*s != '"' && *s != '\'' && ti < (int)sizeof(tok) - 1)
                    tok[ti++] = *s;
                s++;
            }
            tok[ti] = 0;

            path = tok;
            if (path[0] == '.' && path[1] == '/')
                path += 2;
            if (*path == 0)
                continue;

            if (file_is_elf(path)) {
                run_one(path);
                break;
            }
        }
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
            run_one("test.elf");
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
