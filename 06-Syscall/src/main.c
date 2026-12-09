#include "print.h"
#include "trap.h"
#include "pmm.h"
#include "process.h"
#include "syscall_user.h"
#include "mm.h"
#include "virtio.h"
#include "ext4.h"
#include "vm.h"
#include "elf.h"
#include "runner.h"
#include "sbi.h"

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
    int child, w, status = 0;

    user_printf("[proc] getpid -> %d, getppid -> %d\n",
                pid, user_sys_getppid());

    child = user_sys_fork();
    if (child < 0) {
        user_printf("[proc] fork failed: %d\n", child);
        return;
    }

    if (child == 0) {
        user_printf("[proc] child: fork() = 0, getpid() = %d, getppid() = %d\n",
                    user_sys_getpid(), user_sys_getppid());
        /* 让父进程先跑，然后自己退出变成僵尸 */
        user_sys_yield();
        user_sys_exit(42);
    }

    user_printf("[proc] parent: fork() = %d, getpid() = %d\n",
                child, user_sys_getpid());
    user_sys_yield();
    user_printf("[proc] parent: after yield\n");

    w = user_sys_waitpid(child, &status, 0);
    user_printf("[proc] waitpid(%d) -> %d, status=0x%x exit=%d\n",
                child, w, status, (status >> 8) & 0xff);
}

static volatile int sig_seen;

static void on_sigusr1(int sig)
{
    sig_seen = sig;
    user_printf("[sig] handler running, sig=%d\n", sig);
}

static void on_sigusr1_exit(int sig)
{
    user_sys_exit(20 + sig);
}

static void test_lifecycle(void)
{
    int status = 0;
    int pid, w, i;

    user_printf("\n--- Start testing exit/wait/kill/signal ---\n");

    /* 1. kill 一个一直 yield 的子进程，父进程 wait 回收 */
    pid = user_sys_fork();
    if (pid == 0) {
        while (1)
            user_sys_yield();
    }
    user_printf("[kill] target=%d, kill(SIGTERM) -> %d\n",
                pid, user_sys_kill(pid, SIGTERM));
    w = user_sys_waitpid(pid, &status, 0);
    user_printf("[kill] waitpid -> %d, status=0x%x\n", w, status);

    /* 2. 极简信号：自己给自己发 SIGUSR1 */
    sig_seen = 0;
    user_printf("[sig] sigaction(SIGUSR1) -> %d\n",
                user_sys_signal(SIGUSR1, on_sigusr1));
    user_sys_kill(user_sys_getpid(), SIGUSR1);
    user_printf("[sig] back from handler, sig_seen=%d\n", sig_seen);

    /* 3. 父进程给子进程发信号：子进程在 handler 里 exit */
    user_sys_signal(SIGUSR1, on_sigusr1_exit);
    pid = user_sys_fork();
    if (pid == 0) {
        while (1)
            user_sys_yield();
    }
    user_printf("[sig] kill child %d -> %d\n",
                pid, user_sys_kill(pid, SIGUSR1));
    w = user_sys_waitpid(pid, &status, 0);
    user_printf("[sig] child waitpid -> %d, status=0x%x exit=%d\n",
                w, status, (status >> 8) & 0xff);
    user_sys_signal(SIGUSR1, SIG_DFL);

    /* 4. 循环 fork/wait 40 次，验证槽位和栈能回收 */
    for (i = 0; i < 40; i++) {
        pid = user_sys_fork();
        if (pid == 0)
            user_sys_exit(i);
        if (pid < 0) {
            user_printf("[loop] fork failed at %d\n", i);
            break;
        }
        w = user_sys_waitpid(pid, &status, 0);
        if (w != pid) {
            user_printf("[loop] wait failed at %d: %d\n", i, w);
            break;
        }
    }
    user_printf("[loop] fork/wait x40 done (i=%d)\n", i);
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
    test_lifecycle();

    user_printf("--- All tests finished! ---\n");
    user_printf("[shutdown] powering off QEMU\n");
    user_sys_shutdown();

    while (1) {
        task_delay(100000);
    }
    return 0;
}

static uint64 disk_test_task(void *arg)
{
    (void)arg;

    printf("\n--- Disk test runner ---\n");
    run_tests_from_disk();

    printf("[shutdown] powering off QEMU\n");
    shutdown();

    while (1)
        task_delay(100000);
    return 0;
}

void init_and_create_test_processes(void)
{
    init_process_management();
    printf("init_and_create_test_processes\n");

    if (runner_has_tests()) {
        printf("boot: found test scripts/ELF on disk\n");
        create_process(disk_test_task, 0);
    } else {
        /*
         * 找不到测例时不再静默跑内置自测：那会让“磁盘布局不对”
         * 看起来像“评测跑了但 0 分”，误导过两次。这里打印
         * 醒目标记后直接关机，日志里一眼能定位问题。
         */
        printf("\n");
        printf("!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!\n");
        printf("!!! ERROR: NO TEST SCRIPTS FOUND ON DISK\n");
        printf("!!! expected /<variant>/*_testcode.sh (e.g. glibc/, musl/)\n");
        printf("!!! check the virtio-blk / ext4 lines above\n");
        printf("!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!\n");
        printf("\n");
        printf("[shutdown] powering off QEMU (no tests)\n");
        shutdown();
        while (1)
            task_delay(100000);
    }
    printf("Ready to schedule!\n");

    scheduler();
}

static void test_virtio_blk(void)
{
    static uint8 sector[512] __attribute__((aligned(16)));

    if (virtio_blk_init() != 0) {
        printf("virtio-blk: no block device\n");
        return;
    }

    if (virtio_blk_read(0, sector, 1) != 0) {
        printf("virtio-blk: sector 0 read failed\n");
        return;
    }
    printf("virtio-blk: sector 0 read ok\n");

#ifdef VIRTIO_BLK_SELFTEST
    /*
     * 本地自检：磁盘是手工构造的，前两个扇区是可读文本。
     * 默认构建不打印磁盘内容，避免把官方 fs 的二进制打到评测输出里。
     */
    sector[64] = 0;
    printf("  [selftest] sector0: %s\n", (char *)sector);
    if (virtio_blk_read(1, sector, 1) == 0) {
        sector[64] = 0;
        printf("  [selftest] sector1: %s\n", (char *)sector);
    }

    /* EXT4 superblock 在字节偏移 1024，magic 在 superblock + 0x38 */
    static uint8 sb[1024] __attribute__((aligned(16)));
    if (virtio_blk_read(2, sb, 2) == 0) {
        uint16 magic = *(uint16 *)(sb + 0x38);
        printf("  [selftest] ext4 magic: 0x%x\n", (int)magic);
    }
#endif
}

#ifdef VIRTIO_BLK_SELFTEST
static int ext4_dump_cb(const char *name, uint32 ino, uint8 type, void *arg)
{
    int *count = (int *)arg;

    if (*count < 12)
        printf("  [ext4] %s (ino=%d type=%d)\n", (char *)name,
               (int)ino, (int)type);
    (*count)++;
    return 0;
}
#endif

static void test_ext4(void)
{
    if (ext4_init() != 0) {
        printf("ext4: no ext4 filesystem\n");
        return;
    }

    printf("ext4: ready, block size=%d\n", (int)ext4_block_size());

#ifdef VIRTIO_BLK_SELFTEST
    {
        int count = 0;
        static uint8 filebuf[512];
        uint32 n = 0;

        printf("ext4: root entries:\n");
        ext4_iterate_dir(EXT4_ROOT_INO, ext4_dump_cb, &count);
        printf("ext4: %d entries\n", count);

        if (ext4_read_file("hello.txt", filebuf, sizeof(filebuf) - 1, &n) == 0) {
            filebuf[n] = 0;
            printf("ext4: hello.txt (%d bytes): %s\n", (int)n,
                   (char *)filebuf);
        } else {
            printf("ext4: hello.txt not found/read failed\n");
        }
    }
#endif
}

void main(void)
{
    printf("Initializing PMM...\n");
    pmm_init();

    printf("Initializing file system...\n");
    fs_init();

    printf("Initializing user memory management...\n");
    mm_init();

    test_virtio_blk();
    test_ext4();

    printf("Enabling Sv39 paging...\n");
    vm_init();

    printf("Initializing interrupts...\n");
    init_interrupt();

    init_and_create_test_processes();

    while (1) {
    }
}
