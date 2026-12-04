#include "vm.h"
#include "riscv.h"
#include "string.h"
#include "print.h"

#define PTE_PPN_SHIFT 10
#define PTE_FLAGS_MASK 0x3ffUL

#define PAGE_TABLE_POOL 96
#define USER_POOL_SIZE (64 * 1024 * 1024)

static uint64 root_pt[512] __attribute__((aligned(4096)));
static uint64 pt_pool[PAGE_TABLE_POOL][512] __attribute__((aligned(4096)));
static int pt_used;
static int pt_reserved;
static uint64 *user_l1;

static uint8 user_pool[USER_POOL_SIZE] __attribute__((aligned(4096)));
static uint32 user_pool_used;

static inline uint64 pte_pa(uint64 pte)
{
    return (pte >> PTE_PPN_SHIFT) << 12;
}

static inline uint64 pte_make(uint64 pa, uint64 flags)
{
    return ((pa >> 12) << PTE_PPN_SHIFT) | flags;
}

static uint64 *pt_alloc(void)
{
    uint64 *p;

    if (pt_used >= PAGE_TABLE_POOL)
        return 0;
    p = pt_pool[pt_used++];
    memset(p, 0, 4096);
    return p;
}

/* 走到 va 对应的 PTE；alloc 非 0 时按需分配中间页表 */
static uint64 *walk(uint64 va, int alloc)
{
    uint64 *p = root_pt;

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

int vm_map_page(uint64 va, uint64 pa, uint64 flags)
{
    uint64 *pte;

    if (va & 0xfff)
        return -1;
    if (pa & 0xfff)
        return -1;

    pte = walk(va, 1);
    if (!pte)
        return -1;

    *pte = pte_make(pa, flags | PTE_V | PTE_A | PTE_D);
    return 0;
}

int vm_unmap_page(uint64 va)
{
    uint64 *pte;

    va &= ~0xfffUL;
    pte = walk(va, 0);
    if (!pte || !(*pte & PTE_V))
        return -1;
    *pte = 0;
    sfence_vma();
    return 0;
}

uint64 vm_alloc_user_page(void)
{
    return vm_alloc_user_pages(1);
}

static void map_kernel_identity(void)
{
    uint64 *l1;
    /* 内核页 U=0：S-mode 可执行；U-mode 不能访问内核地址空间 */
    const uint64 flags = PTE_V | PTE_R | PTE_W | PTE_X | PTE_A | PTE_D;

    l1 = pt_alloc();
    if (!l1)
        return;

    /* 恒等映射前 128MB：0x80000000..0x88000000，2MB 大页 */
    root_pt[(0x80000000UL >> 30) & 0x1ff] = pte_make((uint64)(uintptr)l1, PTE_V);
    for (int i = 0; i < 64; i++) {
        uint64 pa = 0x80000000UL + (uint64)i * (2 * 1024 * 1024);
        l1[i] = pte_make(pa, flags);
    }
}

static void map_mmio(void)
{
    uint64 *l1 = pt_alloc();
    uint64 idx;

    if (!l1)
        return;

    root_pt[0] = pte_make((uint64)(uintptr)l1, PTE_V);
    user_l1 = l1;

    /*
     * virtio-mmio 在 0x10001000..0x10008000。
     * 用 2MB 恒等映射覆盖 0x10000000..0x10200000，只读可写、不可执行。
     */
    idx = (0x10000000UL >> 21) & 0x1ff;
    l1[idx] = pte_make(0x10000000UL,
                       PTE_V | PTE_R | PTE_W | PTE_A | PTE_D);
}

/*
 * virtio-blk-pci 的 BAR4 被驱动分配在 0x40000000（QEMU virt 的
 * PCIe MMIO 窗口起点）。开启 Sv39 后必须让 S-mode 仍能访问这段
 * 物理地址，否则后续 ext4/runner 读盘会 page fault。
 * 只映射前 2MB（一个 2MB 大页），足够所有 virtio 寄存器。
 */
static void map_pci_mmio(void)
{
    uint64 *l1 = pt_alloc();

    if (!l1)
        return;

    root_pt[(0x40000000UL >> 30) & 0x1ff] =
        pte_make((uint64)(uintptr)l1, PTE_V);
    l1[(0x40000000UL >> 21) & 0x1ff] =
        pte_make(0x40000000UL, PTE_V | PTE_R | PTE_W | PTE_A | PTE_D);
}

void vm_init(void)
{
    memset(root_pt, 0, sizeof(root_pt));
    memset(pt_pool, 0, sizeof(pt_pool));
    pt_used = 0;
    user_pool_used = 0;

    map_kernel_identity();
    map_mmio();
    map_pci_mmio();
    pt_reserved = pt_used;

    /* S-mode 需要访问 U=1 的页（用户栈 / 用户缓冲区），打开 SUM */
    w_sstatus(r_sstatus() | SSTATUS_SUM);

    w_satp(MAKE_SATP(root_pt));
    sfence_vma();
    printf("vm: Sv39 enabled\n");
}

uint64 vm_alloc_user_pages(int npages)
{
    uint32 bytes;
    uint64 pa;

    if (npages <= 0)
        return 0;

    bytes = (uint32)npages * 4096;
    if (user_pool_used + bytes > USER_POOL_SIZE)
        return 0;

    pa = (uint64)(uintptr)(user_pool + user_pool_used);
    user_pool_used += bytes;
    memset(user_pool + user_pool_used - bytes, 0, bytes);
    return pa;
}

void vm_reset_user(void)
{
    /*
     * 清掉低地址用户映射（保留 MMIO 大页），释放用户页池和
     * 用户页表。下一个测试点重新建立映射。
     */
    if (user_l1) {
        memset(user_l1, 0, 4096);
        user_l1[(0x10000000UL >> 21) & 0x1ff] =
            pte_make(0x10000000UL,
                     PTE_V | PTE_R | PTE_W | PTE_A | PTE_D);
    }
    pt_used = pt_reserved;
    user_pool_used = 0;
}

uint64 vm_user_pool_size(void)
{
    return USER_POOL_SIZE;
}

uint64 vm_user_pool_used(void)
{
    return user_pool_used;
}
