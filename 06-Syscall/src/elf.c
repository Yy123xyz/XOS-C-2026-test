#include "elf.h"
#include "ext4.h"
#include "vm.h"
#include "riscv.h"
#include "print.h"
#include "string.h"

#define ELF_MAGIC0 0x7f
#define ELFCLASS64 2
#define ELFDATA2LSB 1
#define ET_EXEC 2
#define ET_DYN 3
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

/*
 * 构造 Linux/RISC-V 的初始用户栈：
 *   argc, argv[0..argc-1], NULL, envp NULL, auxv..., 字符串
 * 真实的 libc（glibc/musl）启动时会读 argv 和 auxv，
 * 只放 argc=0/AT_NULL 会让它们在 _start 阶段就崩溃。
 */
static void build_initial_stack(uint64 stk_pa, uint64 top_va,
                                char **argv, int argc,
                                uint64 entry, uint64 phdr_va,
                                uint16 phnum, uint64 *sp_out)
{
    uint8 *stk = (uint8 *)(uintptr)stk_pa;
    uint64 top_off = (uint64)USER_STACK_PAGES * PGSIZE;
    uint64 off = top_off;
    uint64 argv_va[MAX_PHDRS];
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

    /* 指针区域 16 字节对齐 */
    off &= ~(uint64)15;

    {
        static const uint64 auxv[] = {
            AT_PHDR,   0,       /* 下面填 */
            AT_PHENT,  PHDR_SIZE,
            AT_PHNUM,  0,       /* 下面填 */
            AT_PAGESZ, 4096,
            AT_BASE,   0,
            AT_FLAGS,  0,
            AT_ENTRY,  0,       /* 下面填 */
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

        words = 1 + (uint64)argc + 1 /* argv NULL */ + 1 /* envp NULL */ +
                naux;
        off = (off - words * 8) & ~(uint64)15;

        p = (uint64 *)(stk + off);
        *p++ = (uint64)argc;
        for (int i = 0; i < argc; i++)
            *p++ = argv_va[i];
        *p++ = 0;   /* argv NULL */
        *p++ = 0;   /* envp NULL */
        for (uint64 i = 0; i < naux; i += 2) {
            *p++ = auxv[i];
            if (auxv[i] == AT_PHDR)
                *p++ = phdr_va;
            else if (auxv[i] == AT_PHNUM)
                *p++ = (uint64)phnum;
            else if (auxv[i] == AT_ENTRY)
                *p++ = entry;
            else if (auxv[i] == AT_RANDOM)
                *p++ = random_va;
            else if (auxv[i] == AT_EXECFN)
                *p++ = execfn_va;
            else
                *p++ = auxv[i + 1];
        }
    }

    *sp_out = top_va - (top_off - off);
}

int elf_load_from_ext4(const char *path, char **argv, int argc,
                       uint64 *entry, uint64 *sp)
{
    uint32 ino;
    uint8 type;
    uint64 fsize;
    uint8 eh[64];
    static uint8 phdrs[MAX_PHDRS * PHDR_SIZE] __attribute__((aligned(16)));
    uint16 e_type, e_machine, e_phentsize, e_phnum;
    uint64 e_entry, e_phoff;
    uint64 base = 0;
    uint64 phdr_va = 0;
    int dynamic = 0;

    if (!entry || !sp)
        return -1;

    if (ext4_lookup(path, &ino, &type, &fsize) != 0)
        return -1;
    if (type != EXT4_FT_REG_FILE)
        return -1;

    if (ext4_read(ino, 0, eh, sizeof(eh)) != (int)sizeof(eh))
        return -1;

    if (eh[0] != ELF_MAGIC0 || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F')
        return -1;
    if (eh[4] != ELFCLASS64 || eh[5] != ELFDATA2LSB)
        return -1;

    e_type = le16(eh + 16);
    e_machine = le16(eh + 18);
    e_entry = le64(eh + 24);
    e_phoff = le64(eh + 32);
    e_phentsize = le16(eh + 54);
    e_phnum = le16(eh + 56);

    if (e_machine != EM_RISCV)
        return -1;
    if (e_phentsize != PHDR_SIZE || e_phnum == 0 || e_phnum > MAX_PHDRS)
        return -1;

    if (e_type == ET_DYN) {
        /* 简单静态 PIE：统一加载到 0x10000 */
        base = 0x10000;
    } else if (e_type != ET_EXEC) {
        return -1;
    }

    if (ext4_read(ino, e_phoff, phdrs, (uint32)e_phnum * PHDR_SIZE) !=
        (int)((uint32)e_phnum * PHDR_SIZE))
        return -1;

    for (uint16 i = 0; i < e_phnum; i++) {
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

        if (p_type == PT_INTERP)
            dynamic = 1;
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
        if (e_phoff >= p_offset &&
            e_phoff + (uint64)e_phnum * PHDR_SIZE <= p_offset + p_filesz)
            phdr_va = base + le64(ph + 16) + (e_phoff - p_offset);
    }

    if (dynamic) {
        /*
         * 动态链接需要先加载 PT_INTERP（ld-linux / ld-musl）并支持
         * 文件映射。当前还没有实现，明确报出来，避免静默跑飞。
         */
        printf("elf: %s is dynamically linked (PT_INTERP unsupported)\n",
               path);
        return -2;
    }

    /*
     * 没有 PT_PHDR/未被 PT_LOAD 覆盖时，把程序头复制到一个固定的
     * 用户页，供 libc 通过 AT_PHDR 查找 PT_TLS 等信息。
     */
    if (phdr_va == 0) {
        uint64 pa = vm_alloc_user_page();

        if (!pa)
            return -1;
        if (vm_map_page(PHDR_VA, pa,
                        PTE_U | PTE_R | PTE_A | PTE_D) != 0)
            return -1;
        memset((void *)(uintptr)pa, 0, PGSIZE);
        memcpy((void *)(uintptr)pa, phdrs,
               (uint64)e_phnum * PHDR_SIZE);
        phdr_va = PHDR_VA;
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
                            e_entry + base, phdr_va, e_phnum, sp);
    }

    *entry = e_entry + base;
    printf("elf: %s entry=%p sp=%p argc=%d\n", path, *entry, *sp, argc);
    return 0;
}
