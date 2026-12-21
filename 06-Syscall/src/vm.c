#include "vm.h"
#include "process.h"
#include "mm.h"
#include "riscv.h"
#include "string.h"
#include "print.h"

#define PTE_PPN_SHIFT 10
#define PTE_FLAGS_MASK 0x3ffUL

/*
 * 页表池：每个 4KB 页表页从这里分配，位图管理。
 * 1024 页 = 4MB，足够成百上千次 fork 复用。
 */
#define PAGE_TABLE_POOL 8192
#define PT_BITMAP_WORDS ((PAGE_TABLE_POOL + 63) / 64)

/*
 * 用户物理页池：位图分配，支持 fork 复制和进程退出回收。
 */
/*
 * 用户页池。iozone -t 4 的父进程会有 ~40MB 用户页（glibc malloc
 * 区 + 每进程缓冲），fork 4 份需要 >160MB；128MB 会在第一次
 * fork 就打满。平台 -m 1G，留出内核堆和页表后 320MB 足够。
 */
#define USER_POOL_SIZE (320 * 1024 * 1024)
#define USER_POOL_PAGES (USER_POOL_SIZE / 4096)

static uint64 boot_root[512] __attribute__((aligned(4096)));
static uint64 pt_pool[PAGE_TABLE_POOL][512] __attribute__((aligned(4096)));
static uint64 pt_bits[PT_BITMAP_WORDS];
static int pt_reserved_pages;
static uint64 *boot_l1;
static uint64 *load_root;

static uint8 user_pool[USER_POOL_SIZE] __attribute__((aligned(4096)));
static uint64 user_bits[USER_POOL_PAGES / 64];
/*
 * 每页引用计数：MAP_SHARED 的页可能同时映射在父子进程里，
 * 只有最后一个映射销毁时才真正归还页池。
 */
static uint8 user_ref[USER_POOL_PAGES];
static uint64 user_used_pages;

void vm_free_user_page(uint64 pa);

/* virtio-mmio 恒等映射所在的一级页表下标 */
#define MMIO_VA   0x10000000UL
#define MMIO_IDX  ((MMIO_VA >> 21) & 0x1ff)
#define MMIO_PTE  pte_make(MMIO_VA, PTE_V | PTE_R | PTE_W | PTE_A | PTE_D)

static inline uint64 pte_pa(uint64 pte)
{
    return (pte >> PTE_PPN_SHIFT) << 12;
}

static inline uint64 pte_make(uint64 pa, uint64 flags)
{
    return ((pa >> 12) << PTE_PPN_SHIFT) | flags;
}

static inline int bit_test(const uint64 *bm, uint64 i)
{
    return (int)((bm[i / 64] >> (i % 64)) & 1);
}

static inline void bit_set(uint64 *bm, uint64 i)
{
    bm[i / 64] |= (1ULL << (i % 64));
}

static inline void bit_clear(uint64 *bm, uint64 i)
{
    bm[i / 64] &= ~(1ULL << (i % 64));
}

static uint64 *pt_alloc(void)
{
    for (int i = 0; i < PAGE_TABLE_POOL; i++) {
        if (!bit_test(pt_bits, (uint64)i)) {
            bit_set(pt_bits, (uint64)i);
            memset(pt_pool[i], 0, 4096);
            return pt_pool[i];
        }
    }
    return 0;
}

static void pt_free(uint64 *p)
{
    int i = (int)((p - (uint64 *)pt_pool) / 512);

    if (i >= 0 && i < PAGE_TABLE_POOL)
        bit_clear(pt_bits, (uint64)i);
}

/* 在指定根页表里走到 va 对应的 PTE；alloc 非 0 时按需分配中间页表 */
static uint64 *walk_in(uint64 *root, uint64 va, int alloc)
{
    uint64 *p = root;

    for (int level = 2; level > 0; level--) {
        uint64 idx = (va >> (12 + 9 * level)) & 0x1ff;
        uint64 *pte = &p[idx];

        if (!(*pte & PTE_V)) {
            uint64 *child;

            if (!alloc)
                return 0;
            child = pt_alloc();
            if (!child)
                return 0;
            *pte = pte_make((uint64)(uintptr)child, PTE_V);
        } else if (*pte & (PTE_R | PTE_W | PTE_X)) {
            /* 已经是大页叶子，不能再往下走 */
            return 0;
        }
        p = (uint64 *)(uintptr)pte_pa(*pte);
    }
    return &p[(va >> 12) & 0x1ff];
}

/* 当前应写入哪个页表：装载新进程时由外部指定，否则用当前进程的根 */
static uint64 *active_root(void)
{
    if (load_root)
        return load_root;
    if (current_process && current_process->vm_root)
        return current_process->vm_root;
    return boot_root;
}

int vm_map_page(uint64 va, uint64 pa, uint64 flags)
{
    uint64 *pte;

    if (va & 0xfff)
        return -1;
    if (pa & 0xfff)
        return -1;

    pte = walk_in(active_root(), va, 1);
    if (!pte)
        return -1;

    *pte = pte_make(pa, flags | PTE_V | PTE_A | PTE_D);
    return 0;
}

int vm_unmap_page(uint64 va)
{
    uint64 *pte;

    va &= ~0xfffUL;
    pte = walk_in(active_root(), va, 0);
    if (!pte || !(*pte & PTE_V))
        return -1;

    /*
     * munmap / MAP_FIXED 解除映射时必须把物理页还给用户页池。
     * 之前只清 PTE，页池位图里的 bit 永远不释放；libc-bench 的
     * 大块 malloc（mmap/munmap 反复）几十次就把 128MB 页池耗尽。
     */
    if (*pte & PTE_U)
        vm_free_user_page(pte_pa(*pte));

    *pte = 0;
    sfence_vma();
    return 0;
}

/*
 * 修改已映射页的权限。glibc 分配线程栈时先 mmap(PROT_NONE)，
 * 再 mprotect(PROT_READ|PROT_WRITE)；如果 mprotect 是空操作，
 * 线程一写栈就 store page fault。
 */
int vm_mprotect(uint64 va, uint64 len, int prot)
{
    uint64 start = va & ~0xfffUL;
    uint64 end = PGROUNDUP(va + len);

    for (uint64 v = start; v < end; v += PGSIZE) {
        uint64 *pte = walk_in(active_root(), v, 0);
        uint64 flags;

        if (!pte || !(*pte & PTE_V))
            continue;
        if (!(*pte & (PTE_R | PTE_W | PTE_X)) &&
            (*pte & PTE_V))
            continue;   /* 指向下一级页表，不是叶子 */

        if (*pte & PTE_COW) {
            /*
             * 共享的 COW 页不能直接把 W 放回 PTE，否则父子会同时写
             * 同一物理页。PROT_WRITE 只是记下 PTE_COW_W，等真正写时
             * 缺页再复制；去掉 PROT_WRITE 则同步清掉 COW_W。
             */
            flags = *pte & ~(PTE_R | PTE_W | PTE_X | PTE_COW_W);
            if (prot & PROT_WRITE) {
                flags |= PTE_R | PTE_COW_W;
            } else if (prot & PROT_READ) {
                flags |= PTE_R;
            }
            if (prot & PROT_EXEC)
                flags |= PTE_X;
            *pte = flags;
            continue;
        }
        flags = *pte & ~(PTE_R | PTE_W | PTE_X);
        if (prot & PROT_WRITE)
            flags |= PTE_R | PTE_W;   /* RISC-V：W=1 时 R 必须为 1 */
        else if (prot & PROT_READ)
            flags |= PTE_R;
        if (prot & PROT_EXEC)
            flags |= PTE_X;
        *pte = flags;
    }

    sfence_vma();
    return 0;
}

/* ---------------- 用户物理页池 ---------------- */

uint64 vm_alloc_user_pages(int npages)
{
    uint64 start = 0, i = 0;

    if (npages <= 0 || npages > USER_POOL_PAGES)
        return 0;

    /* 先在已使用区间里找一段连续空闲页（回收后的空洞） */
    while (i + (uint64)npages <= user_used_pages) {
        if (bit_test(user_bits, i)) {
            i++;
            continue;
        }
        {
            uint64 j = i;

            while (j < i + (uint64)npages && !bit_test(user_bits, j))
                j++;
            if (j == i + (uint64)npages) {
                start = i;
                goto found;
            }
            i = j + 1;
        }
    }

    /* 没有空洞，从高水位往后扩展 */
    if ((uint64)npages > USER_POOL_PAGES - user_used_pages) {
        /* fork 压力用例会反复失败，不能刷屏把平台 1MB 日志截断 */
        return 0;
    }
    start = user_used_pages;
    user_used_pages += (uint64)npages;

found:
    for (i = 0; i < (uint64)npages; i++) {
        bit_set(user_bits, start + i);
        user_ref[start + i] = 1;
    }

    {
        uint64 pa = (uint64)(uintptr)(user_pool + start * 4096);

        memset((void *)(uintptr)pa, 0, (uint64)npages * 4096);
        return pa;
    }
}

uint64 vm_alloc_user_page(void)
{
    return vm_alloc_user_pages(1);
}

static void user_page_ref_inc(uint64 pa)
{
    uint64 base = (uint64)(uintptr)user_pool;

    if (pa < base || pa >= base + USER_POOL_SIZE)
        return;
    if (user_ref[(pa - base) / 4096] < 255)
        user_ref[(pa - base) / 4096]++;
}

void vm_free_user_page(uint64 pa)
{
    uint64 base = (uint64)(uintptr)user_pool;
    uint64 idx;

    if (pa < base || pa >= base + USER_POOL_SIZE)
        return;
    idx = (pa - base) / 4096;
    if (user_ref[idx] > 1) {
        user_ref[idx]--;   /* 还有别的地址空间映射着这一页 */
        return;
    }
    if (user_ref[idx] == 1) {
        user_ref[idx] = 0;
        bit_clear(user_bits, idx);
    }
}

/* ---------------- 根页表 ---------------- */

static void map_kernel_identity(void)
{
    uint64 *l1;
    /* 内核页 U=0：S-mode 可执行；U-mode 不能访问内核地址空间 */
    const uint64 flags = PTE_V | PTE_R | PTE_W | PTE_X | PTE_A | PTE_D;

    l1 = pt_alloc();
    if (!l1)
        return;

    /*
     * 恒等映射整段 0x80000000..0xC0000000（1GB，2MB 大页）。
     * 用户页池 / 页表池都在内核 .bss 里，必须让 S-mode 能访问；
     * 同时对未来扩大的内核堆留足余量。
     */
    boot_root[(0x80000000UL >> 30) & 0x1ff] =
        pte_make((uint64)(uintptr)l1, PTE_V);
    for (int i = 0; i < 512; i++) {
        uint64 pa = 0x80000000UL + (uint64)i * (2 * 1024 * 1024);

        l1[i] = pte_make(pa, flags);
    }
}

static void map_mmio(void)
{
    boot_l1 = pt_alloc();
    if (!boot_l1)
        return;

    boot_root[0] = pte_make((uint64)(uintptr)boot_l1, PTE_V);
    boot_l1[MMIO_IDX] = MMIO_PTE;
}

static void map_pci_mmio(void)
{
    uint64 *l1 = pt_alloc();

    if (!l1)
        return;

    boot_root[(0x40000000UL >> 30) & 0x1ff] =
        pte_make((uint64)(uintptr)l1, PTE_V);
    l1[(0x40000000UL >> 21) & 0x1ff] =
        pte_make(0x40000000UL, PTE_V | PTE_R | PTE_W | PTE_A | PTE_D);
}

void vm_init(void)
{
    memset(boot_root, 0, sizeof(boot_root));
    memset(pt_pool, 0, sizeof(pt_pool));
    memset(pt_bits, 0, sizeof(pt_bits));
    memset(user_bits, 0, sizeof(user_bits));
    memset(user_ref, 0, sizeof(user_ref));
    user_used_pages = 0;
    load_root = 0;

    map_kernel_identity();
    map_mmio();
    map_pci_mmio();
    pt_reserved_pages = 3;   /* kernel l1 / boot user l1 / PCIe l1 */

    /* S-mode 需要访问 U=1 的页（用户栈 / 用户缓冲区），打开 SUM */
    w_sstatus(r_sstatus() | SSTATUS_SUM);

    w_satp(MAKE_SATP(boot_root));
    sfence_vma();
    printf("vm: Sv39 enabled (per-process roots)\n");
}

/*
 * 用户态信号返回 trampoline：libc 的 handler return 后要执行
 * rt_sigreturn(139)。RISC-V Linux 通常用 VDSO/restorer 提供，
 * 我们的内核把它映射到每个用户页表的固定地址。
 *
 *   addi a7, zero, 139   ; SYS_rt_sigreturn
 *   ecall
 *   j .                  ; 正常不会回来
 */
#define SIGTRAMP_VA 0x07000000UL
static uint32 sigtramp_page[1024] __attribute__((aligned(4096)));

static void map_sigtramp(uint64 *root);

uint64 vm_sigreturn_trampoline(void)
{
    return SIGTRAMP_VA;
}

/*
 * exec 会 vm_free_user() 清掉用户页（包括 trampoline 所在的
 * 页表项），装完新程序后必须补回来，否则信号 handler 一
 * return 就在 U-mode 取指 fault。
 */
void vm_remap_sigreturn_trampoline(uint64 *root)
{
    map_sigtramp(root);
}

static void map_sigtramp(uint64 *root)
{
    uint64 *save = load_root;

    if (sigtramp_page[0] == 0) {
        sigtramp_page[0] = 0x08b00893;   /* addi a7, zero, 139 */
        sigtramp_page[1] = 0x00000073;   /* ecall */
        sigtramp_page[2] = 0x0000006f;   /* j . */
    }
    load_root = root;
    vm_map_page(SIGTRAMP_VA, (uint64)(uintptr)sigtramp_page,
                PTE_R | PTE_X | PTE_U);
    load_root = save;
}

uint64 *vm_new_root(void)
{
    uint64 *root = pt_alloc();
    uint64 *l1 = root ? pt_alloc() : 0;

    if (!root || !l1) {
        if (root)
            pt_free(root);
        if (l1)
            pt_free(l1);
        return 0;
    }

    root[0] = pte_make((uint64)(uintptr)l1, PTE_V);
    root[1] = boot_root[1];
    root[2] = boot_root[2];
    l1[MMIO_IDX] = MMIO_PTE;
    map_sigtramp(root);
    return root;
}

void vm_set_load_root(uint64 *root)
{
    load_root = root;
}

void vm_switch(struct pcb_s *p)
{
    uint64 *root = (p && p->vm_root) ? p->vm_root : boot_root;

    w_satp(MAKE_SATP(root));
    sfence_vma();
    /* 复制出来的代码页换了物理页，刷新指令缓存 */
    asm volatile("fence.i" ::: "memory");
}

void vm_switch_to_boot(void)
{
    w_satp(MAKE_SATP(boot_root));
    sfence_vma();
}

int vm_copy_user(uint64 *dst, uint64 *src, const uint64 *shared_bits)
{
    uint64 *sl1, *dl1;

    if (!dst || !src || !(src[0] & PTE_V) || !(dst[0] & PTE_V))
        return -1;

    sl1 = (uint64 *)(uintptr)pte_pa(src[0]);
    dl1 = (uint64 *)(uintptr)pte_pa(dst[0]);

    for (int i = 0; i < 512; i++) {
        uint64 se = sl1[i];

        if (i == MMIO_IDX) {
            dl1[i] = se;
            continue;
        }
        if (!(se & PTE_V))
            continue;
        if (se & (PTE_R | PTE_W | PTE_X)) {
            /* 非用户大页（只可能是内核/MMIO），共享即可 */
            dl1[i] = se;
            continue;
        }

        {
            uint64 *sl0 = (uint64 *)(uintptr)pte_pa(se);
            uint64 *dl0;

            /*
             * vm_new_root 预先为 sigtramp 建了一张 l0 页表（挂在
             * l1[0x38]）；这里 copy 覆盖该槽位前必须把旧表归还，
             * 否则每次 fork 泄漏一页页表，cgroup 的 fork 压力用例
             * 跑几千次后页表池耗尽，后续 fork 全部失败。
             */
            if ((dl1[i] & PTE_V) &&
                !(dl1[i] & (PTE_R | PTE_W | PTE_X)))
                pt_free((uint64 *)(uintptr)pte_pa(dl1[i]));
            dl0 = pt_alloc();
            if (!dl0)
                return -1;

            for (int j = 0; j < 512; j++) {
                uint64 le = sl0[j];

                if (!(le & PTE_V))
                    continue;

                if (le & PTE_U) {
                    uint64 va = ((uint64)i << 21) | ((uint64)j << 12);
                    uint64 old_pa = pte_pa(le);
                    uint64 nf;

                    /*
                     * SysV shm 区间：父子进程共享同一物理页
                     * （iozone -t 4 用共享内存传递子进程 pid）。
                     * 这些页来自内核 pm_alloc_pages，不在用户页池里。
                     */
                    if (va >= SHM_VA_BASE && va < SHM_VA_BASE + SHM_VA_SIZE) {
                        dl0[j] = le;
                        continue;
                    }

                    /*
                     * MAP_SHARED 匿名页：不复制，父子共享同一物理页
                     * （LTP 的 tst_test 用 MAP_SHARED 计数器汇总子进程
                     * 的 TPASS/TFAIL，不共享就永远是 Summary: 0）。
                     */
                    if (shared_bits &&
                        va >= MMAP_VA_BASE &&
                        va < MMAP_VA_BASE + MMAP_VA_SLOT) {
                        uint64 pg = (va - MMAP_VA_BASE) >> 12;

                        if (pg < MMAP_SLOT_PAGES &&
                            ((shared_bits[pg >> 6] >> (pg & 63)) & 1)) {
                            dl0[j] = le;
                            user_page_ref_inc(old_pa);
                            continue;
                        }
                    }

                    /*
                     * COW fork：不再急切复制整块地址空间（cgroup 的
                     * fork 压力用例会瞬间 fork 上百个子进程，320MB
                     * 页池 eager copy 必爆）。父子共享物理页并加引用
                     * 计数；原来可写的页清 W、打 COW 标记，写时缺页
                     * 再复制成私有页。只读页共享后直接把页面内容
                     * 作为只读访问；mprotect 加写时再打 COW_W。
                     */
                    nf = le & ~(PTE_W | PTE_COW | PTE_COW_W);
                    nf |= PTE_COW;
                    if (le & (PTE_W | PTE_COW_W))
                        nf |= PTE_COW_W;
                    sl0[j] = nf;
                    dl0[j] = nf;
                    user_page_ref_inc(old_pa);
                } else {
                    dl0[j] = le;
                }
            }
            dl1[i] = pte_make((uint64)(uintptr)dl0, PTE_V);
        }
    }
    sfence_vma();
    return 0;
}

void vm_free_user(uint64 *root)
{
    uint64 *l1;

    if (!root || !(root[0] & PTE_V))
        return;

    l1 = (uint64 *)(uintptr)pte_pa(root[0]);
    for (int i = 0; i < 512; i++) {
        uint64 e = l1[i];

        if (i == MMIO_IDX || !(e & PTE_V))
            continue;
        if (e & (PTE_R | PTE_W | PTE_X)) {
            l1[i] = 0;
            continue;
        }

        {
            uint64 *l0 = (uint64 *)(uintptr)pte_pa(e);

            for (int j = 0; j < 512; j++) {
                uint64 le = l0[j];

                if ((le & PTE_V) && (le & PTE_U))
                    vm_free_user_page(pte_pa(le));
            }
            pt_free(l0);
            l1[i] = 0;
        }
    }
}

void vm_destroy_root(uint64 *root)
{
    uint64 *l1;

    if (!root || root == boot_root || !(root[0] & PTE_V))
        return;

    l1 = (uint64 *)(uintptr)pte_pa(root[0]);
    vm_free_user(root);
    pt_free(l1);
    root[0] = 0;
    root[1] = 0;
    root[2] = 0;
    pt_free(root);
}

void vm_reset_user(void)
{
    /*
     * 只在确认没有存活用户进程时调用（测试点之间）。
     * 清空用户页池、页表池和 boot 根的用户映射。
     */
    memset(user_bits, 0, sizeof(user_bits));
    memset(user_ref, 0, sizeof(user_ref));
    user_used_pages = 0;

    memset(pt_bits, 0, sizeof(pt_bits));
    for (int i = 0; i < pt_reserved_pages; i++)
        bit_set(pt_bits, (uint64)i);

    if (boot_l1) {
        memset(boot_l1, 0, 4096);
        boot_l1[MMIO_IDX] = MMIO_PTE;
    }

    /*
     * 页表内容已经改变，必须刷新 TLB。否则上一个测试点留下的
     * 旧翻译会继续命中，新测试点读写到已复用的物理页（表现为
     * 静态测例之后跑动态测例时跳到 0 / 随机指令异常）。
     */
    sfence_vma();
}

int vm_cow_fault(uint64 *root, uint64 va)
{
    uint64 page = va & ~(uint64)(PGSIZE - 1);
    uint64 *pte;
    uint64 old_pa, new_pa, flags;

    if (!root)
        return -1;
    pte = walk_in(root, page, 0);
    if (!pte || !(*pte & PTE_V) || !(*pte & PTE_U))
        return -1;
    if (!(*pte & PTE_COW) || !(*pte & PTE_COW_W))
        return -1;

    old_pa = pte_pa(*pte);
    new_pa = vm_alloc_user_page();
    if (!new_pa)
        return -1;
    memcpy((void *)(uintptr)new_pa, (void *)(uintptr)old_pa, PGSIZE);

    flags = (*pte & PTE_FLAGS_MASK) &
            ~(PTE_W | PTE_COW | PTE_COW_W);
    flags |= PTE_R | PTE_W | PTE_A | PTE_D;
    *pte = pte_make(new_pa, flags);
    vm_free_user_page(old_pa);
    sfence_vma();
    return 0;
}

int vm_user_page_mapped(uint64 *root, uint64 va)
{
    uint64 *pte;

    if (!root)
        return 0;
    pte = walk_in(root, va, 0);
    return pte && (*pte & PTE_V) && (*pte & PTE_U);
}

int vm_user_range_ok(uint64 *root, uint64 va, uint64 len, int write)
{
    uint64 end, page;

    if (!root || len == 0)
        return 1;
    end = va + len;
    if (end < va)          /* 溢出 */
        return 0;

    for (page = va & ~(uint64)(PGSIZE - 1); page < end; page += PGSIZE) {
        uint64 *pte = walk_in(root, page, 0);

        if (!pte || !(*pte & PTE_V) || !(*pte & PTE_U))
            return 0;
        if (write) {
            if (*pte & PTE_COW) {
                if (!(*pte & PTE_COW_W))
                    return 0;             /* 原本只读，写它应 SIGSEGV */
                if (vm_cow_fault(root, page) != 0)
                    return 0;
                pte = walk_in(root, page, 0);
                if (!pte)
                    return 0;
            }
            if (!(*pte & PTE_W))
                return 0;
        } else if (!(*pte & (PTE_R | PTE_X))) {
            return 0;
        }
    }
    return 1;
}

uint64 vm_user_pool_size(void)
{
    return USER_POOL_SIZE;
}

uint64 vm_user_pool_used(void)
{
    return user_used_pages * 4096;
}
