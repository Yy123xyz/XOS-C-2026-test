#include "mm.h"
#include "process.h"
#include "riscv.h"
#include "vm.h"
#include "print.h"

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
#define USER_VA_LIMIT   0x40000000UL

/*
 * 每个进程有独立页表，不同进程使用相同 VA 不会冲突；
 * fork 复制地址空间时子进程也必须沿用父进程的布局。
 * 因此这里用固定基址，而不是按 pid 分槽——按 pid 分槽会让
 * fork 出来的子进程 mmap_top 和基址不匹配（越界失败）。
 */
static uint64 brk_base_of(pcb_t *p)
{
    (void)p;
    return BRK_VA_BASE;
}

/*
 * mmap 虚拟地址用位图分配（每个进程/线程组一份，线程共用 leader 的）。
 * 不能只用 bump 指针：pthread_create/join 每轮都会 munmap 线程栈，
 * libc-bench 要循环 2500 次，64MB 槽位不复用很快就耗尽。
 */
static int mbit_test(const uint64 *bm, int i)
{
    return (int)((bm[i / 64] >> (i % 64)) & 1);
}

static void mbit_set(uint64 *bm, int i)
{
    bm[i / 64] |= 1ULL << (i % 64);
}

static void mbit_clear(uint64 *bm, int i)
{
    bm[i / 64] &= ~(1ULL << (i % 64));
}

static uint64 mmap_alloc_va(pcb_t *p, int npages)
{
    for (int i = 0; i + npages <= MMAP_SLOT_PAGES; ) {
        if (mbit_test(p->mmap_bits, i)) {
            i++;
            continue;
        }
        {
            int j = i;

            while (j < i + npages && !mbit_test(p->mmap_bits, j))
                j++;
            if (j == i + npages) {
                for (int k = i; k < i + npages; k++)
                    mbit_set(p->mmap_bits, k);
                return MMAP_VA_BASE + (uint64)i * PGSIZE;
            }
            i = j + 1;
        }
    }
    return 0;
}

static void mmap_mark(pcb_t *p, uint64 va, int npages)
{
    if (va < MMAP_VA_BASE || va + (uint64)npages * PGSIZE >
        MMAP_VA_BASE + MMAP_VA_SLOT)
        return;
    {
        int start = (int)((va - MMAP_VA_BASE) / PGSIZE);

        for (int i = 0; i < npages; i++)
            mbit_set(p->mmap_bits, start + i);
    }
}

static void mmap_unmark(pcb_t *p, uint64 va, int npages)
{
    if (va < MMAP_VA_BASE || va >= MMAP_VA_BASE + MMAP_VA_SLOT)
        return;
    {
        int start = (int)((va - MMAP_VA_BASE) / PGSIZE);
        int n = npages;

        if (start + n > MMAP_SLOT_PAGES)
            n = MMAP_SLOT_PAGES - start;
        for (int i = 0; i < n; i++)
            mbit_clear(p->mmap_bits, start + i);
    }
}

/*
 * MAP_SHARED 位图：fork 时 vm_copy_user 据此把对应页改成共享，
 * 父子的写操作落在同一块物理页上（LTP 的 results 计数器）。
 */
static void mmap_shared_mark(pcb_t *p, uint64 va, int npages)
{
    int start;

    if (!p || va < MMAP_VA_BASE || va >= MMAP_VA_BASE + MMAP_VA_SLOT)
        return;
    start = (int)((va - MMAP_VA_BASE) / PGSIZE);
    for (int i = 0; i < npages && start + i < MMAP_SLOT_PAGES; i++)
        mbit_set(p->mmap_shared, start + i);
}

static void mmap_shared_unmark(pcb_t *p, uint64 va, int npages)
{
    int start;

    if (!p || va < MMAP_VA_BASE || va >= MMAP_VA_BASE + MMAP_VA_SLOT)
        return;
    start = (int)((va - MMAP_VA_BASE) / PGSIZE);
    for (int i = 0; i < npages && start + i < MMAP_SLOT_PAGES; i++)
        mbit_clear(p->mmap_shared, start + i);
}

static int mmap_prot_index(uint64 va)
{
    if (va < MMAP_VA_BASE || va >= MMAP_VA_BASE + MMAP_VA_SLOT)
        return -1;
    return (int)((va - MMAP_VA_BASE) / PGSIZE);
}

static void mmap_set_prot(pcb_t *p, uint64 va, int npages, int prot)
{
    int start = mmap_prot_index(va);

    if (!p || start < 0)
        return;
    for (int i = 0; i < npages && start + i < (int)MMAP_SLOT_PAGES; i++)
        p->mmap_prot[start + i] = (uint8)(prot & 7);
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
    /* 线程共享地址空间：brk 状态统一用进程 leader 那份 */
    pcb_t *p = process_mm_owner(curr_proc());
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
    /* 线程共享地址空间：mmap_top 必须共用，否则线程栈会重叠 */
    pcb_t *p = process_mm_owner(curr_proc());
    uint64 len, va, pa, pgflags;
    uint64 fsize = 0;
    int npages;
    int file_backed = !(flags & MAP_ANONYMOUS);

    /* 用户态 mmap 失败统一返回 MAP_FAILED(-1)（课程 libc 直接比较 -1） */
    if (p == 0 || length == 0)
        return (uint64)-1;

    /*
     * 文件映射：动态链接器用 open(ld.so/libc) + mmap(fd, offset)
     * 把共享库加载进进程地址空间；basic 的 mmap 测例映射内存 FS 文件。
     */
    if (file_backed) {
        if (fd < 0 || offset < 0 || (offset & 0xfff) != 0)
            return (uint64)-1;
        if (fs_fd_file_size(fd, &fsize) != 0)
            return (uint64)-1;
    }

    len = PGROUNDUP(length);
    npages = (int)(len / PGSIZE);

    if (flags & MAP_FIXED) {
        va = PGROUNDDOWN(addr);
        if (va < 0x10000UL || va + len > USER_VA_LIMIT)
            return (uint64)-1;
        /* MAP_FIXED 语义：覆盖已有映射，先解除旧页 */
        for (int i = 0; i < npages; i++)
            vm_unmap_page(va + (uint64)i * PGSIZE);
    } else {
        va = mmap_alloc_va(p, npages);
        if (va == 0)
            return (uint64)-1;
    }

    if (flags & MAP_FIXED)
        mmap_mark(p, va, npages);
    mmap_set_prot(p, va, npages, prot);
    if (flags & MAP_SHARED)
        mmap_shared_mark(p, va, npages);
    else
        mmap_shared_unmark(p, va, npages);

    /*
     * 只对 pthread 栈（MAP_STACK）做按需分页：保留 VA 和 prot，
     * 首次访问时由 mm_page_fault() 分配零页。否则 pthread_create
     * 的 8MB 栈会被立即分配+清零，8 个线程就要 64MB、启动几十
     * 毫秒，直接把 cyclictest 的首次采样 Max 拉到 30ms。
     * 普通匿名 mmap（malloc、iozone/lmbench 缓冲）保持急切映射，
     * 避免内核 copy_to_user 落在惰性页上触发嵌套 S-mode 缺页。
     */
    if (!file_backed && (flags & MAP_STACK))
        return va;

    pa = vm_alloc_user_pages(npages);
    if (!pa) {
        mmap_unmark(p, va, npages);
        mmap_shared_unmark(p, va, npages);
        mmap_set_prot(p, va, npages, 0);
        return (uint64)-1;
    }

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
            goto fail;
    }

    if (file_backed) {
        for (int i = 0; i < npages; i++) {
            uint64 off = (uint64)offset + (uint64)i * PGSIZE;
            uint64 dst = pa + (uint64)i * PGSIZE;
            uint32 n;

            if (off >= fsize)
                break;   /* 剩余页保持 allocator 清零后的内容（.bss） */
            n = (fsize - off > PGSIZE) ? PGSIZE : (uint32)(fsize - off);
            if (fs_read_at(fd, off, (void *)(uintptr)dst, n) != (int)n)
                goto fail;
        }
    }

    return va;

fail:
    /* 映射/读取中途失败：解除已映射页并归还物理页，别留下泄漏 */
    for (int i = 0; i < npages; i++)
        vm_unmap_page(va + (uint64)i * PGSIZE);
    mmap_unmark(p, va, npages);
    mmap_shared_unmark(p, va, npages);
    mmap_set_prot(p, va, npages, 0);
    return (uint64)-1;
}

int64 mm_munmap(uint64 addr, uint64 length)
{
    pcb_t *p = process_mm_owner(curr_proc());
    uint64 start, end;

    if (length == 0)
        return -EINVAL;

    start = PGROUNDDOWN(addr);
    end = PGROUNDUP(addr + length);

    for (uint64 va = start; va < end; va += PGSIZE)
        vm_unmap_page(va);
    mmap_unmark(p, start, (int)((end - start) / PGSIZE));
    mmap_shared_unmark(p, start, (int)((end - start) / PGSIZE));
    if (p)
        mmap_set_prot(p, start, (int)((end - start) / PGSIZE), 0);
    return 0;
}

int64 mm_mprotect(uint64 addr, uint64 length, int prot)
{
    pcb_t *p = process_mm_owner(curr_proc());
    uint64 start, end;

    if (length == 0)
        return -EINVAL;
    start = PGROUNDDOWN(addr);
    end = PGROUNDUP(addr + length);
    /* 未分配的按需页没有 PTE，prot 要记在数组里给缺页路径用 */
    if (p) {
        for (uint64 va = start; va < end; va += PGSIZE) {
            int idx = mmap_prot_index(va);

            if (idx >= 0)
                p->mmap_prot[idx] = (uint8)(prot & 7);
        }
    }
    vm_mprotect(addr, length, prot);
    return 0;
}

static int mm_map_lazy_page(uint64 page, int prot)
{
    uint64 pa, flags;

    pa = vm_alloc_user_page();
    if (!pa)
        return -1;

    flags = PTE_U | PTE_A | PTE_D;
    if (prot & PROT_WRITE)
        flags |= PTE_W | PTE_R;
    else if (prot & PROT_READ)
        flags |= PTE_R;
    if (prot & PROT_EXEC)
        flags |= PTE_X;
    if (!(flags & (PTE_R | PTE_W | PTE_X)))
        flags |= PTE_R;

    if (vm_map_page(page, pa, flags) != 0) {
        vm_free_user_page(pa);
        return -1;
    }
    return 0;
}

/*
 * 用户态缺页：只处理匿名 mmap 保留区间里尚未分配 PTE 的页。
 * 已映射页的权限错误返回 -1，交回 trap.c 按 SIGSEGV 投递。
 */
int mm_page_fault(uint64 va, int write, int exec)
{
    pcb_t *p = process_mm_owner(curr_proc());
    uint64 page;
    int idx, prot;

    if (!p || !p->vm_root)
        return -1;
    page = PGROUNDDOWN(va);
    /* COW 页（fork 共享的私有页）在写缺页时复制成私有可写页 */
    if (write && vm_cow_fault(p->vm_root, page) == 0)
        return 0;
    idx = mmap_prot_index(page);
    if (idx < 0 || idx >= (int)MMAP_SLOT_PAGES)
        return -1;
    if (!mbit_test(p->mmap_bits, idx))
        return -1;
    if (vm_user_page_mapped(p->vm_root, page))
        return -1;

    prot = p->mmap_prot[idx] & 7;
    if (write) {
        if (!(prot & PROT_WRITE))
            return -1;
    } else if (exec) {
        if (!(prot & PROT_EXEC))
            return -1;
    } else {
        if (!(prot & (PROT_READ | PROT_WRITE)))
            return -1;
    }
    return mm_map_lazy_page(page, prot);
}

/*
 * 内核即将读写用户缓冲区时调用：把范围内尚未映射的惰性页补好。
 * 目前惰性页只来自 MAP_STACK（pthread 栈）；普通匿名 mmap 是
 * 急切映射的，所以这里对它们直接跳过。
 */
int mm_touch_user(uint64 addr, uint64 len, int write)
{
    pcb_t *p = process_mm_owner(curr_proc());
    uint64 start, end;

    if (!p || !p->vm_root || len == 0)
        return 0;
    if (addr + len < addr)      /* 溢出：由各 syscall 的校验返回 EFAULT */
        return 0;
    start = PGROUNDDOWN(addr);
    end = PGROUNDUP(addr + len);
    if (start >= USER_VA_LIMIT)
        return 0;
    if (end > USER_VA_LIMIT)
        end = USER_VA_LIMIT;

    /*
     * 内核直接写用户缓冲区不能依赖 S-mode 缺页（trapentry 不支持
     * 嵌套），先在这里把 fork 后的 COW 页拆成私有可写页。限制扫描
     * 长度，避免 LTP 传入 (size_t)-1 这类参数时白扫几 GB。
     */
    if (write) {
        uint64 cow_end = end;

        if (cow_end - start > 64ULL * 1024 * 1024)
            cow_end = start + 64ULL * 1024 * 1024;
        for (uint64 va = start; va < cow_end; va += PGSIZE)
            vm_cow_fault(p->vm_root, va);
    }

    /* 按需分页的 MAP_STACK 只存在于匿名 mmap 区间 */
    for (uint64 va = start; va < end; va += PGSIZE) {
        int idx = mmap_prot_index(va);
        int prot;

        if (idx < 0)
            break;
        if (idx >= (int)MMAP_SLOT_PAGES)
            break;
        if (!mbit_test(p->mmap_bits, idx))
            continue;
        if (vm_user_page_mapped(p->vm_root, va))
            continue;
        prot = p->mmap_prot[idx] & 7;
        if (write) {
            if (!(prot & PROT_WRITE))
                continue;
        } else {
            if (!(prot & (PROT_READ | PROT_WRITE)))
                continue;
        }
        mm_map_lazy_page(va, prot);
    }
    return 0;
}
