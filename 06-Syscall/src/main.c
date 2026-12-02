#include "print.h"
#include "trap.h"
#include "pmm.h"
#include "process.h"
#include "syscall_user.h"
#include "mm.h"

static char io_buf[512];
static char dir_buf[512];

static void list_dir(const char *path)
{
    int fd = user_sys_open(path, O_DIRECTORY);
    int total = 0;
    int ret;

    user_printf("getdents on \"%s\":\n", (char *)path);
    if (fd < 0) {
        user_printf("  open failed: %d\n", fd);
        return;
    }

    while ((ret = user_sys_getdents(fd, dir_buf, (int)sizeof(dir_buf))) > 0) {
        int pos = 0;
        while (pos < ret) {
            struct linux_dirent64 *d = (struct linux_dirent64 *)(dir_buf + pos);
            user_printf("  name=%s type=%d reclen=%d\n",
                        d->d_name, (int)d->d_type, (int)d->d_reclen);
            total++;
            if (d->d_reclen == 0)
                break;
            pos += d->d_reclen;
        }
    }
    if (ret < 0)
        user_printf("  getdents failed: %d\n", ret);

    user_printf("  %d entries, close=%d\n", total, user_sys_close(fd));
}

static void test_file_io(void)
{
    int fd, n;

    /* 1. open + read + close 一个已经存在的文件 */
    fd = user_sys_open("hello.txt", O_RDONLY);
    user_printf("[1] open hello.txt -> %d\n", fd);
    if (fd >= 0) {
        n = user_sys_read(fd, io_buf, (int)sizeof(io_buf) - 1);
        user_printf("[2] read -> %d bytes:\n", n);
        if (n > 0) {
            io_buf[n] = 0;
            user_printf("%s", io_buf);
        }
        user_printf("[3] read again -> %d (expect 0)\n",
                    user_sys_read(fd, io_buf, 16));
        user_printf("[4] close -> %d\n", user_sys_close(fd));
    }

    /* 2. O_CREATE 新建文件 + write + 重新打开读回 */
    fd = user_sys_openat(AT_FDCWD, "test.txt", O_CREATE | O_RDWR, 0644);
    user_printf("[5] openat create test.txt -> %d\n", fd);
    if (fd >= 0) {
        n = user_sys_write(fd, "Hello XOS-C Syscall!\n", 21);
        user_printf("[6] write -> %d\n", n);
        user_printf("[7] close -> %d\n", user_sys_close(fd));
    }

    fd = user_sys_open("test.txt", O_RDONLY);
    user_printf("[8] reopen test.txt -> %d\n", fd);
    if (fd >= 0) {
        n = user_sys_read(fd, io_buf, (int)sizeof(io_buf) - 1);
        user_printf("[9] read back -> %d bytes: ", n);
        if (n > 0) {
            io_buf[n] = 0;
            user_printf("%s", io_buf);
        }
        user_sys_close(fd);
    }

    /* 3. 标准输出也走 write */
    user_sys_write(1, "[10] write(1, ...) works\n", 25);

    /* 4. 错误路径 */
    user_printf("[11] open missing -> %d (expect -2)\n",
                user_sys_open("missing.txt", O_RDONLY));
    user_printf("[12] open dir as writable -> %d (expect -21)\n",
                user_sys_open("docs", O_WRONLY));
    user_printf("[13] close bad fd -> %d (expect -9)\n", user_sys_close(99));
    user_printf("[14] read bad fd -> %d (expect -9)\n",
                user_sys_read(99, io_buf, 8));
}

static void list_nested(void)
{
    list_dir("docs");
}

static void test_mm(void)
{
    int64 cur = user_sys_brk(0);
    uint64 want;
    int64 got;
    int64 m;

    user_printf("[mm] brk(0) -> %p\n", (uint64)cur);

    if (cur > 0) {
        want = (uint64)cur + 4096;
        got = user_sys_brk((void *)want);
        user_printf("[mm] brk(+4096) -> %p (want %p)\n",
                    (uint64)got, want);
        if (got == (int64)want) {
            volatile char *p = (volatile char *)cur;
            p[0] = 'A';
            p[4095] = 'Z';
            user_printf("[mm] heap rw ok: %c.%c\n", p[0], p[4095]);
            user_printf("[mm] brk(shrink) -> %p\n",
                        (uint64)user_sys_brk((void *)cur));
        }
    }

    m = user_sys_mmap(0, 8192, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    user_printf("[mm] mmap 8192 -> %p\n", (uint64)m);
    if (m > 0) {
        volatile char *p = (volatile char *)m;
        p[0] = 'M';
        p[8191] = 'P';
        user_printf("[mm] mmap rw ok: %c.%c\n", p[0], p[8191]);
    }
}

static void test_process(void)
{
    int pid = user_sys_getpid();
    int child;

    user_printf("[proc] getpid -> %d\n", pid);

    child = user_sys_fork();
    if (child < 0) {
        user_printf("[proc] fork failed: %d\n", child);
        return;
    }

    if (child == 0) {
        user_printf("[proc] child: fork() = 0, getpid() = %d\n",
                    user_sys_getpid());
        /* 让父进程继续跑；之后本进程不再被调度 */
        user_sys_yield();
        while (1)
            task_delay(100000);
    }

    user_printf("[proc] parent: fork() = %d, getpid() = %d\n",
                child, user_sys_getpid());
    user_sys_yield();
    user_printf("[proc] parent: after yield\n");
}

uint64 test_syscall_task(void *arg)
{
    (void)arg;

    user_printf("\n--- Start testing file syscalls! ---\n");
    test_file_io();

    user_printf("\n--- Start testing getdents! ---\n");
    list_dir(".");
    list_nested();

    user_printf("\n--- Start testing memory management! ---\n");
    test_mm();

    user_printf("\n--- Start testing process syscalls! ---\n");
    test_process();

    user_printf("--- All tests finished! ---\n");

    while (1) {
        task_delay(100000);
    }
    return 0;
}

void init_and_create_test_processes(void)
{
    init_process_management();
    printf("init_and_create_test_processes\n");

    create_process(test_syscall_task, 0);
    printf("Ready to schedule!\n");

    scheduler();
}

void main(void)
{
    printf("Initializing PMM...\n");
    pmm_init();

    printf("Initializing file system...\n");
    fs_init();

    printf("Initializing user memory management...\n");
    mm_init();

    printf("Initializing interrupts...\n");
    init_interrupt();

    init_and_create_test_processes();

    while (1) {
    }
}
