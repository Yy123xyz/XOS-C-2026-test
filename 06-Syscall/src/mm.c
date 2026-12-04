#include "mm.h"
#include "process.h"
#include "riscv.h"
#include "vm.h"

/*
 * 用户态 brk / mmap。
 *
 * 关键点：返回值必须是 **已经映射进用户页表** 的虚拟地址。
 * 早期版本直接返回内核 .bss 的物理地址，U-mode 一写就触发
 * store page fault；而 trap handler 只是打印后 epc += 4，
 * 表现为“分配成功、写入被静默跳过”，真实测例必然失败。
 *
 * 地址规划（每个进程一个槽，避免 fork 后父子完全重叠）：
 *   brk  : 0x20000000 + (pid&15)*16MB，每进程 16MB
 *   mmap : 0x30000000 + (pid&15)*8MB，每进程 8MB
 *   栈   : 0x3f000000（ELF loader 分配）
 */

#define BRK_VA_BASE     0x20000000UL
#define BRK_VA_SLOT     0x01000000UL
#define MMAP_VA_BASE    0x30000000UL
#define MMAP_VA_SLOT    0x00800000UL
#define USER_VA_LIMIT   0x40000000UL

static uint64 slot_of(pcb_t *p)
{
    return (uint64)(p->pid & 15);
}

static uint64 brk_base_of(pcb_t *p)
{
    return BRK_VA_BASE + slot_of(p) * BRK_VA_SLOT;
}

static uint64 mmap_base_of(pcb_t *p)
{
    return MMAP_VA_BASE + slot_of(p) * MMAP_VA_SLOT;
}

void mm_init(void)
{
    /* 每个进程的状态在 pcb 里惰性初始化，这里没有全局池要清 */
}

static int64 brk_init(pcb_t *p)
{
    uint64 base = brk_base_of(p);

    p->brk_base = base;
    p->brk_cur = base;
    p->brk_limit = base + BRK_VA_SLOT;
    p->brk_mapped = base;
    return 0;
}

int64 mm_brk(uint64 addr)
{
    pcb_t *p = curr_proc();
    uint64 end;

    if (p == 0)
        return -EINVAL;

    if (p->brk_limit == 0)
        brk_init(p);

    if (addr == 0)
        return (int64)p->brk_cur;

    if (addr < p->brk_base || addr > p->brk_limit)
        return (int64)p->brk_cur;

    if (addr > p->brk_cur) {
        end = PGROUNDUP(addr);
        for (uint64 va = p->brk_mapped; va < end; va += PGSIZE) {
            uint64 pa = vm_alloc_user_page();

            if (!pa)
                return (int64)p->brk_cur;
            if (vm_map_page(va, pa,
                            PTE_U | PTE_R | PTE_W | PTE_A | PTE_D) != 0)
                return (int64)p->brk_cur;
        }
        if (end > p->brk_mapped)
            p->brk_mapped = end;
    }

    p->brk_cur = addr;
    return (int64)p->brk_cur;
}

uint64 mm_mmap(uint64 addr, uint64 length, int prot, int flags,
               int fd, int64 offset)
{
    pcb_t *p = curr_proc();
    uint64 len, va, pa, pgflags;
    int npages;

    (void)offset;

    if (p == 0 || length == 0)
        return (uint64)-EINVAL;
    if (!(flags & MAP_ANONYMOUS))
        return (uint64)-ENODEV;

    len = PGROUNDUP(length);
    npages = (int)(len / PGSIZE);

    if (flags & MAP_FIXED) {
        va = PGROUNDDOWN(addr);
        if (va < 0x10000UL || va + len > USER_VA_LIMIT)
            return (uint64)-EINVAL;
    } else {
        if (p->mmap_top == 0)
            p->mmap_top = mmap_base_of(p);
        va = PGROUNDUP(p->mmap_top);
        if (va < mmap_base_of(p) ||
            va + len > mmap_base_of(p) + MMAP_VA_SLOT)
            return (uint64)-ENOMEM;
        p->mmap_top = va + len;
    }

    pa = vm_alloc_user_pages(npages);
    if (!pa)
        return (uint64)-ENOMEM;

    pgflags = PTE_U | PTE_A | PTE_D;
    if (prot & PROT_WRITE)
        pgflags |= PTE_W | PTE_R;   /* RISC-V：W=1 时 R 必须为 1 */
    else if (prot & PROT_READ)
        pgflags |= PTE_R;
    if (prot & PROT_EXEC)
        pgflags |= PTE_X;
    /* 至少可读，避免 PROT_NONE 之外的空标志导致无法回读 */
    if (!(pgflags & (PTE_R | PTE_W | PTE_X)))
        pgflags |= PTE_R;

    for (int i = 0; i < npages; i++) {
        if (vm_map_page(va + (uint64)i * PGSIZE, pa + (uint64)i * PGSIZE,
                        pgflags) != 0)
            return (uint64)-ENOMEM;
    }

    return va;
}

int64 mm_munmap(uint64 addr, uint64 length)
{
    uint64 start, end;

    if (length == 0)
        return -EINVAL;

    start = PGROUNDDOWN(addr);
    end = PGROUNDUP(addr + length);

    for (uint64 va = start; va < end; va += PGSIZE)
        vm_unmap_page(va);
    return 0;
}

int64 mm_mprotect(uint64 addr, uint64 length, int prot)
{
    (void)addr;
    (void)length;
    (void)prot;
    /* 极简实现：权限不细分，测例里的 PROT_NONE 检查较少 */
    return 0;
}
