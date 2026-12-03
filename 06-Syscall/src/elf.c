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

#define PF_X 1
#define PF_W 2
#define PF_R 4

#define MAX_PHDRS 32
#define PHDR_SIZE 56
#define USER_STACK_VA 0x3f000000UL
#define USER_STACK_PAGES 4
#define USER_VA_LIMIT 0x40000000UL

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

int elf_load_from_ext4(const char *path, uint64 *entry, uint64 *sp)
{
    uint32 ino;
    uint8 type;
    uint64 fsize;
    uint8 eh[64];
    static uint8 phdrs[MAX_PHDRS * PHDR_SIZE] __attribute__((aligned(16)));
    uint16 e_type, e_machine, e_phentsize, e_phnum;
    uint64 e_entry, e_phoff;
    uint64 base = 0;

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
    }

    /* 用户栈 */
    {
        uint64 stk_pa = vm_alloc_user_pages(USER_STACK_PAGES);
        uint64 top_va = USER_STACK_VA + (uint64)USER_STACK_PAGES * 4096;
        uint64 top_pa;
        uint64 *init_sp;

        if (!stk_pa)
            return -1;

        for (int j = 0; j < USER_STACK_PAGES; j++) {
            if (vm_map_page(USER_STACK_VA + (uint64)j * 4096,
                            stk_pa + (uint64)j * 4096,
                            PTE_U | PTE_R | PTE_W | PTE_A | PTE_D) != 0)
                return -1;
        }

        /*
         * 在栈顶放一个最小的初始栈：argc=0, argv[0]=NULL,
         * envp[0]=NULL, auxv AT_NULL。freestanding 程序可直接忽略。
         */
        top_pa = stk_pa + (uint64)USER_STACK_PAGES * 4096;
        init_sp = (uint64 *)(uintptr)(top_pa - 64);
        memset(init_sp, 0, 64);

        *sp = top_va - 64;
    }

    *entry = e_entry + base;
    printf("elf: %s entry=%p sp=%p\n", path, *entry, *sp);
    return 0;
}
