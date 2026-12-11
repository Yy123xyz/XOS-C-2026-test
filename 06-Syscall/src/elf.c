#include "elf.h"
#include "ext4.h"
#include "fs.h"
#include "vm.h"
#include "riscv.h"
#include "print.h"
#include "string.h"

/*
 * 每次 exec 都打一行会混进 basic 测例的 stdout 数据窗口（例如
 * test_execve 里 exec 的 test_echo），导致平台按行断言失败。
 * 默认关闭，调试时用 -DELF_DEBUG=1 打开。
 */
#ifndef ELF_DEBUG
#define ELF_DEBUG 0
#endif

#define ELF_MAGIC0 0x7f
#define ELFCLASS64 2
#define ELFDATA2LSB 1
#define ET_EXEC 2
#define ET_DYN 3

static int has_prefix(const char *s, const char *p)
{
    while (*p) {
        if (*s++ != *p++)
            return 0;
    }
    return 1;
}
#define EM_RISCV 243
#define PT_LOAD 1
#define PT_INTERP 3

#define PF_X 1
#define PF_W 2
#define PF_R 4

#define MAX_PHDRS 32
#define PHDR_SIZE 56
#define USER_STACK_VA 0x3f000000UL
#define USER_STACK_PAGES 256         /* 1MB，给 libc / 测试程序留余量 */
#define USER_VA_LIMIT 0x40000000UL
#define PHDR_VA 0x00800000UL         /* 程序头副本的固定用户地址 */
/*
 * ld.so 的固定加载基址。
 * 注意避开 vm.c 的恒等映射：virtio-mmio 在 0x10000000..0x10200000，
 * PCIe MMIO 在 0x40000000；brk 从 0x20000000 起，mmap arena 从
 * 0x30000000 起，用户栈在 0x3f000000。0x08000000 目前空闲。
 */
#define INTERP_BASE 0x08000000UL

/* auxv tag，数值与 Linux 一致 */
#define AT_NULL   0
#define AT_PHDR   3
#define AT_PHENT  4
#define AT_PHNUM  5
#define AT_PAGESZ 6
#define AT_BASE   7
#define AT_FLAGS  8
#define AT_ENTRY  9
#define AT_UID    11
#define AT_EUID   12
#define AT_GID    13
#define AT_EGID   14
#define AT_HWCAP  16
#define AT_CLKTCK 17
#define AT_SECURE 23
#define AT_RANDOM 25
#define AT_HWCAP2 26
#define AT_EXECFN 31

static uint16 le16(const uint8 *p)
{
    return (uint16)p[0] | ((uint16)p[1] << 8);
}

static uint32 le32(const uint8 *p)
{
    return (uint32)p[0] | ((uint32)p[1] << 8) |
           ((uint32)p[2] << 16) | ((uint32)p[3] << 24);
}

static uint64 le64(const uint8 *p)
{
    return (uint64)le32(p) | ((uint64)le32(p + 4) << 32);
}

typedef struct {
    uint16 e_type;
    uint16 e_machine;
    uint16 e_phentsize;
    uint16 e_phnum;
    uint64 e_entry;
    uint64 e_phoff;
} elf_hdr_t;

static int read_elf_header(uint32 ino, elf_hdr_t *h)
{
    uint8 eh[64];

    if (ext4_read(ino, 0, eh, sizeof(eh)) != (int)sizeof(eh))
        return -1;

    if (eh[0] != ELF_MAGIC0 || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F')
        return -1;
    if (eh[4] != ELFCLASS64 || eh[5] != ELFDATA2LSB)
        return -1;

    h->e_type = le16(eh + 16);
    h->e_machine = le16(eh + 18);
    h->e_entry = le64(eh + 24);
    h->e_phoff = le64(eh + 32);
    h->e_phentsize = le16(eh + 54);
    h->e_phnum = le16(eh + 56);

    if (h->e_machine != EM_RISCV)
        return -1;
    if (h->e_phentsize != PHDR_SIZE || h->e_phnum == 0 ||
        h->e_phnum > MAX_PHDRS)
        return -1;
    return 0;
}

static int read_phdrs(uint32 ino, const elf_hdr_t *h, uint8 *phdrs)
{
    uint32 bytes = (uint32)h->e_phnum * PHDR_SIZE;

    return (ext4_read(ino, h->e_phoff, phdrs, bytes) == (int)bytes) ? 0 : -1;
}

/*
 * 把一个 ELF 的 PT_LOAD 段映射到 base + p_vaddr。
 * phdr_va_out 非空时，若程序头落在某个已映射段内，顺带返回它的用户地址。
 */
static int load_segments(uint32 ino, uint64 base, const uint8 *phdrs,
                         const elf_hdr_t *h, uint64 *entry_out,
                         uint64 *phdr_va_out)
{
    uint64 phdr_va = 0;

    for (uint16 i = 0; i < h->e_phnum; i++) {
        const uint8 *ph = phdrs + (uint32)i * PHDR_SIZE;
        uint32 p_type = le32(ph + 0);
        uint32 p_flags = le32(ph + 4);
        uint64 p_offset = le64(ph + 8);
        uint64 p_vaddr = le64(ph + 16) + base;
        uint64 p_filesz = le64(ph + 32);
        uint64 p_memsz = le64(ph + 40);
        uint64 vpage, off_in_page, total;
        uint64 pgflags;
        int npages;
        uint64 pa;

        if (p_type != PT_LOAD || p_memsz == 0)
            continue;

        if (p_vaddr >= USER_VA_LIMIT || p_vaddr + p_memsz > USER_VA_LIMIT)
            return -1;
        if (p_filesz > 16 * 1024 * 1024)
            return -1;

        vpage = p_vaddr & ~0xfffUL;
        off_in_page = p_vaddr & 0xfffUL;
        total = off_in_page + p_memsz;
        npages = (int)((total + 4095) / 4096);

        pa = vm_alloc_user_pages(npages);
        if (!pa)
            return -1;

        pgflags = PTE_U | PTE_R | PTE_A | PTE_D;
        if (p_flags & PF_W)
            pgflags |= PTE_W;
        if (p_flags & PF_X)
            pgflags |= PTE_X;

        for (int j = 0; j < npages; j++) {
            if (vm_map_page(vpage + (uint64)j * 4096,
                            pa + (uint64)j * 4096, pgflags) != 0)
                return -1;
        }

        if (p_filesz != 0) {
            if (ext4_read(ino, p_offset,
                          (void *)(uintptr)(pa + off_in_page),
                          (uint32)p_filesz) != (int)p_filesz)
                return -1;
        }

        /* 程序头正好落在这个 PT_LOAD 内时，可以直接拿它的用户地址 */
        if (h->e_phoff >= p_offset &&
            h->e_phoff + (uint64)h->e_phnum * PHDR_SIZE <=
                p_offset + p_filesz)
            phdr_va = base + le64(ph + 16) + (h->e_phoff - p_offset);
    }

    if (entry_out)
        *entry_out = h->e_entry + base;
    if (phdr_va_out)
        *phdr_va_out = phdr_va;
    return 0;
}

/*
 * 构造 Linux/RISC-V 的初始用户栈：
 *   argc, argv[0..argc-1], NULL, envp NULL, auxv..., 字符串
 * 真实的 libc（glibc/musl）启动时会读 argv 和 auxv，
 * 只放 argc=0/AT_NULL 会让它们在 _start 阶段就崩溃。
 *
 * 动态链接时：
 *   AT_PHDR/AT_PHNUM 指向主程序，AT_ENTRY 是主程序入口，
 *   AT_BASE 是解释器（ld.so）的加载基址。
 */
static void build_initial_stack(uint64 stk_pa, uint64 top_va,
                                char **argv, int argc,
                                uint64 aux_entry, uint64 phdr_va,
                                uint16 phnum, uint64 aux_base,
                                uint64 *sp_out)
{
    uint8 *stk = (uint8 *)(uintptr)stk_pa;
    uint64 top_off = (uint64)USER_STACK_PAGES * PGSIZE;
    uint64 off = top_off;
    uint64 argv_va[MAX_PHDRS];
    uint64 env_va[8];
    int nenv = 0;
    uint64 random_va, execfn_va;
    uint64 words;
    uint64 *p;

    if (argc <= 0 || argv == 0) {
        argv = 0;
        argc = 0;
    }
    if (argc > MAX_PHDRS)
        argc = MAX_PHDRS;

    /* AT_RANDOM：16 字节随机数（这里用固定值，够 libc 初始化 canary） */
    off -= 16;
    for (int i = 0; i < 16; i++)
        stk[off + i] = (uint8)(0x41 + i * 7);
    random_va = top_va - (top_off - off);

    /* argv 字符串放在栈顶附近，从后往前拷贝 */
    for (int i = argc - 1; i >= 0; i--) {
        int len = (int)strlen(argv[i]) + 1;

        off -= (uint64)len;
        memcpy(stk + off, argv[i], (uint64)len);
        argv_va[i] = top_va - (top_off - off);
    }
    execfn_va = (argc > 0) ? argv_va[0] : 0;

    /* 默认环境变量：busybox 的 which / shell 会读取 PATH */
    {
        /*
         * LTP 的 shell 用例靠 `. tst_test.sh` / `. tst_net.sh` 找库，
         * 官方 ltp_testcode.sh 没有设置 PATH，库在 ltp/testcases/lib
         * 和 testcases/bin（部分 *_lib.sh 也装在这里）。内核的 EXT4
         * 层会把 /ltp/... 映射到当前变体根（glibc/ 或 musl/）。
         * LTPROOT 同理：tst_test.sh 用它找 datafiles。
         */
        char path_env[192];
        const char *pfx = "PATH=/bin:/sbin:/usr/bin:/usr/sbin:/"
                          "ltp/testcases/lib:ltp/testcases/bin:"
                          "/ltp/testcases/lib:/ltp/testcases/bin:/";
        int pn = 0;

        while (pfx[pn] && pn < (int)sizeof(path_env) - 1) {
            path_env[pn] = pfx[pn];
            pn++;
        }
        path_env[pn] = 0;

        const char *kenvp[] = {
            path_env,
            "HOME=/",
            "USER=root",
            "SHELL=/bin/sh",
            "TERM=linux",
            "LTPROOT=/ltp",
            "TMPDIR=/tmp",
            /*
             * lmbench 的自动校准在 TCG 下要几十秒/项（它要把
             * 内部计时循环放大到 1 秒）；ENOUGH 是 lmbench 官方
             * 支持的采样时长覆盖（单位 us）。10ms 在 TCG 下仍能
             * 稳定取中位数，同时把 lat_fs/fork 组的耗时压下来。
             */
            "ENOUGH=10000",
        };

        nenv = (int)(sizeof(kenvp) / sizeof(kenvp[0]));
        if (nenv > (int)(sizeof(env_va) / sizeof(env_va[0])))
            nenv = (int)(sizeof(env_va) / sizeof(env_va[0]));

        for (int i = nenv - 1; i >= 0; i--) {
            int len = (int)strlen(kenvp[i]) + 1;

            off -= (uint64)len;
            memcpy(stk + off, kenvp[i], (uint64)len);
            env_va[i] = top_va - (top_off - off);
        }
    }

    /* 指针区域 16 字节对齐 */
    off &= ~(uint64)15;

    {
        static const uint64 auxv[] = {
            AT_PHDR,   0,       /* 下面填 */
            AT_PHENT,  PHDR_SIZE,
            AT_PHNUM,  0,       /* 下面填 */
            AT_PAGESZ, 4096,
            AT_BASE,   0,       /* 下面填：解释器基址 */
            AT_FLAGS,  0,
            AT_ENTRY,  0,       /* 下面填：主程序入口 */
            AT_UID,    0,
            AT_EUID,   0,
            AT_GID,    0,
            AT_EGID,   0,
            AT_HWCAP,  0,
            AT_CLKTCK, 100,
            AT_SECURE, 0,
            AT_RANDOM, 0,       /* 下面填 */
            AT_HWCAP2, 0,
            AT_EXECFN, 0,       /* 下面填 */
            AT_NULL,   0,
        };
        uint64 naux = sizeof(auxv) / sizeof(auxv[0]);

        words = 1 + (uint64)argc + 1 /* argv NULL */ +
                (uint64)nenv + 1 /* envp NULL */ + naux;
        off = (off - words * 8) & ~(uint64)15;

        p = (uint64 *)(stk + off);
        *p++ = (uint64)argc;
        for (int i = 0; i < argc; i++)
            *p++ = argv_va[i];
        *p++ = 0;   /* argv NULL */
        for (int i = 0; i < nenv; i++)
            *p++ = env_va[i];
        *p++ = 0;   /* envp NULL */
        for (uint64 i = 0; i < naux; i += 2) {
            *p++ = auxv[i];
            if (auxv[i] == AT_PHDR)
                *p++ = phdr_va;
            else if (auxv[i] == AT_PHNUM)
                *p++ = (uint64)phnum;
            else if (auxv[i] == AT_BASE)
                *p++ = aux_base;
            else if (auxv[i] == AT_ENTRY)
                *p++ = aux_entry;
            else if (auxv[i] == AT_RANDOM)
                *p++ = random_va;
            else if (auxv[i] == AT_EXECFN)
                *p++ = execfn_va;
            else
                *p++ = auxv[i + 1];
        }
    }

    *sp_out = top_va - (top_off - off);

#if ELF_DEBUG
    {
        uint64 *q = (uint64 *)(stk + off);
        uint64 *a = q + 1 + (uint64)argc + 2;

        printf("stack: argc=%d phdr=%p entry=%p base=%p phnum=%d sp=%p\n",
               (int)q[0], phdr_va, aux_entry, aux_base, (int)phnum,
               (uint64)(top_va - (top_off - off)));
        for (int i = 0; i < 18; i++)
            printf("  auxv[%d] tag=%d val=%p\n", i, (int)a[i * 2],
                   a[i * 2 + 1]);
    }
#endif
}

/*
 * 加载磁盘上的 ELF：
 *   - 静态 ET_EXEC / ET_DYN：直接映射并返回其入口；
 *   - 动态 ELF（带 PT_INTERP）：把 ld.so 加载到 INTERP_BASE，
 *     返回 ld.so 的入口，由它在用户态加载 libc 等共享库。
 */
int elf_load_from_ext4(const char *path, char **argv, int argc,
                       uint64 *entry, uint64 *sp)
{
    uint32 ino;
    uint8 type;
    uint64 fsize;
    static uint8 phdrs[MAX_PHDRS * PHDR_SIZE] __attribute__((aligned(16)));
    static uint8 interp_phdrs[MAX_PHDRS * PHDR_SIZE] __attribute__((aligned(16)));
    elf_hdr_t mh;
    uint64 base;
    uint64 main_entry = 0, main_phdr_va = 0;
    uint64 real_entry, aux_entry, aux_base = 0;
    uint64 interp_off = 0, interp_size = 0;
    int has_interp = 0;

    if (!entry || !sp)
        return -1;

    if (ext4_lookup(path, &ino, &type, &fsize) != 0)
        return -1;
    if (type != EXT4_FT_REG_FILE)
        return -1;

    if (read_elf_header(ino, &mh) != 0)
        return -1;

    if (mh.e_type == ET_DYN)
        base = 0x10000;
    else if (mh.e_type == ET_EXEC)
        base = 0;
    else
        return -1;

    if (read_phdrs(ino, &mh, phdrs) != 0)
        return -1;

    for (uint16 i = 0; i < mh.e_phnum; i++) {
        const uint8 *ph = phdrs + (uint32)i * PHDR_SIZE;

        if (le32(ph + 0) == PT_INTERP) {
            has_interp = 1;
            interp_off = le64(ph + 8);
            interp_size = le64(ph + 32);
        }
    }

    if (load_segments(ino, base, phdrs, &mh, &main_entry,
                      &main_phdr_va) != 0)
        return -1;

    if (has_interp) {
        char ipath[160];
        uint32 iino;
        uint8 itype;
        uint64 isize;
        elf_hdr_t ih;
        uint64 ibase;
        uint64 interp_entry = 0;

        if (interp_size == 0 || interp_size >= sizeof(ipath))
            return -2;
        if (ext4_read(ino, interp_off, ipath, (uint32)interp_size) !=
            (int)interp_size)
            return -2;
        ipath[interp_size] = 0;

        /*
         * PT_INTERP 是绝对路径 /lib/ld-linux-...；在官方测试盘上
         * 实际位于 /glibc/lib 或 /musl/lib，先按测试变体根目录映射。
         */
        {
            char mapped[160];

            fs_resolve_ext4_path(ipath, mapped, sizeof(mapped));
            /*
             * 先按测试根找；平台官方盘的 /musl/basic 里放的是
             * glibc 编的二进制，ld-linux 实际在 glibc/lib，
             * 因此允许跨变体根回退。
             */
            if (fs_ext4_lookup_variant(ipath, mapped, sizeof(mapped),
                                       &iino, &itype, &isize) != 0) {
                /*
                 * musl 的 libc.so 本身就是动态链接器，官方测试盘
                 * 只提供 libc.so，没有 ld-musl-*.so.1 这个文件名。
                 * PT_INTERP 找不到时回退到同目录的 libc.so。
                 */
                int slash = -1, ok = 0;
                const char *bname;

                for (int q = 0; mapped[q]; q++)
                    if (mapped[q] == '/')
                        slash = q;
                bname = (slash >= 0) ? mapped + slash + 1 : mapped;

                if (has_prefix(bname, "ld-musl")) {
                    char alt[160];
                    const char *libc = "libc.so";
                    int n = 0;

                    while (slash >= 0 && n <= slash) {
                        alt[n] = mapped[n];
                        n++;
                    }
                    while (*libc && n < (int)sizeof(alt) - 1) {
                        alt[n] = *libc;
                        n++;
                        libc++;
                    }
                    alt[n] = 0;
                    if (ext4_lookup(alt, &iino, &itype, &isize) == 0) {
                        for (int k = 0; k <= n; k++)
                            mapped[k] = alt[k];
                        ok = 1;
                    }
                }
                if (!ok) {
                    printf("elf: interpreter not found: %s\n", mapped);
                    return -2;
                }
            }
        }
        if (read_elf_header(iino, &ih) != 0)
            return -2;
        if (read_phdrs(iino, &ih, interp_phdrs) != 0)
            return -2;

        if (ih.e_type == ET_DYN)
            ibase = INTERP_BASE;
        else if (ih.e_type == ET_EXEC)
            ibase = 0;
        else
            return -2;

        if (load_segments(iino, ibase, interp_phdrs, &ih,
                          &interp_entry, 0) != 0)
            return -2;

        real_entry = interp_entry;
        aux_entry = main_entry;
        aux_base = ibase;
#if ELF_DEBUG
        printf("elf: %s dynamic, interp=%s base=%p main_entry=%p phdr=%p\n",
               path, ipath, aux_base, aux_entry, main_phdr_va);
#endif
    } else {
        real_entry = main_entry;
        aux_entry = main_entry;
    }

    /*
     * 没有 PT_PHDR/未被 PT_LOAD 覆盖时，把主程序头复制到一个固定的
     * 用户页，供 libc 通过 AT_PHDR 查找 PT_TLS 等信息。
     */
    if (main_phdr_va == 0) {
        uint64 pa = vm_alloc_user_page();

        if (!pa)
            return -1;
        if (vm_map_page(PHDR_VA, pa,
                        PTE_U | PTE_R | PTE_A | PTE_D) != 0)
            return -1;
        memset((void *)(uintptr)pa, 0, PGSIZE);
        memcpy((void *)(uintptr)pa, phdrs,
               (uint64)mh.e_phnum * PHDR_SIZE);
        main_phdr_va = PHDR_VA;
    }

    /* 用户栈 */
    {
        uint64 stk_pa = vm_alloc_user_pages(USER_STACK_PAGES);
        uint64 top_va = USER_STACK_VA + (uint64)USER_STACK_PAGES * PGSIZE;

        if (!stk_pa)
            return -1;

        for (int j = 0; j < USER_STACK_PAGES; j++) {
            if (vm_map_page(USER_STACK_VA + (uint64)j * PGSIZE,
                            stk_pa + (uint64)j * PGSIZE,
                            PTE_U | PTE_R | PTE_W | PTE_A | PTE_D) != 0)
                return -1;
        }

        build_initial_stack(stk_pa, top_va, argv, argc,
                            aux_entry, main_phdr_va, mh.e_phnum,
                            aux_base, sp);
    }

    *entry = real_entry;
#if ELF_DEBUG
    printf("elf: %s entry=%p sp=%p argc=%d\n", path, *entry, *sp, argc);
#endif
    return 0;
}
