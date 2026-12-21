#include "la.h"

/*
 * QEMU LoongArch virt 的内存布局（DTB）：
 *   memory@0          0x00000000 - 0x0fffffff  (256MB，低区)
 *   memory@80000000   0x80000000 - 0xafffffff  (768MB，高区)
 * 低区 0x10000000 以上是 PCIe/PIC/syscon MMIO，不能碰。
 *
 * busybox 组要 fork/exec 55 次，每次加载 ~3MB 的静态 busybox；旧 PMM
 * 只有 0x400000-0x0f000000（236MB）且没有释放，跑到第 31 个命令就
 * "out of memory"。用完低区后切到高区，总量约 1GB。
 * 0x600000-0x640000 是内核固定区、0x680000 是内嵌 runner，PMM 从
 * 0x800000 开始，避免覆盖这些区域。
 */
#define LOW_PMM_START   0x800000UL
#define LOW_PMM_END     0x0f000000UL
#define HIGH_PMM_START  0x80000000UL
#define HIGH_PMM_END    0xb0000000UL

static uint64 next_page = LOW_PMM_START;
static uint64 free_head;
static uint64 alloc_cnt;
static uint64 free_cnt;

/* 调试用：记录每个物理页是否已分配，抓双重释放 */
#define PMM_LOW_SLOTS  ((LOW_PMM_END - LOW_PMM_START) / PAGE_SIZE)
#define PMM_HIGH_SLOTS ((HIGH_PMM_END - HIGH_PMM_START) / PAGE_SIZE)
#define PMM_SLOTS      (PMM_LOW_SLOTS + PMM_HIGH_SLOTS)
static uint8 used_bits[(PMM_SLOTS + 7) / 8];
/* 每页引用计数：COW fork / 共享页时父子多个映射指向同一物理页。
 * 所有 pmm_alloc_page 出来的页初始计数 1，pmm_free_page 减到 0
 * 才真正挂回空闲链表。 */
static uint8 page_ref[PMM_SLOTS];

static int pmm_slot(uint64 p)
{
    if (p >= LOW_PMM_START && p < LOW_PMM_END)
        return (int)((p - LOW_PMM_START) / PAGE_SIZE);
    if (p >= HIGH_PMM_START && p < HIGH_PMM_END)
        return (int)(PMM_LOW_SLOTS + (p - HIGH_PMM_START) / PAGE_SIZE);
    return -1;
}

static int bit_test(int s)
{
    return (used_bits[s >> 3] >> (s & 7)) & 1;
}

static void bit_set(int s)
{
    used_bits[s >> 3] |= (uint8)(1 << (s & 7));
}

static void bit_clear(int s)
{
    used_bits[s >> 3] &= (uint8)~(1 << (s & 7));
}

static void pmm_err(const char *msg, uint64 p)
{
    static int shown;

    if (shown >= 3)
        return;
    shown++;
    uart_puts("[pmm] ");
    uart_puts(msg);
    uart_puthex(p);
    uart_puts("\n");
}

uint64 pmm_alloc_page(void)
{
    uint64 p;
    int s;

    if (free_head) {
        p = free_head;
        free_head = *(uint64 *)p;
        alloc_cnt++;
        s = pmm_slot(p);
        if (s >= 0) {
            if (bit_test(s))
                pmm_err("alloc of in-use page ", p);
            bit_set(s);
            page_ref[s] = 1;
        }
        return p;
    }
    if (next_page >= LOW_PMM_END && next_page < HIGH_PMM_START)
        next_page = HIGH_PMM_START;
    if (next_page >= HIGH_PMM_END) {
        uart_puts("[pmm] out of memory\n");
        for (;;)
            ;
    }
    p = next_page;
    next_page += PAGE_SIZE;
    alloc_cnt++;
    s = pmm_slot(p);
    if (s >= 0) {
        bit_set(s);
        page_ref[s] = 1;
    }
    return p;
}

/* COW/共享映射增加一个引用。 */
void pmm_ref_inc(uint64 p)
{
    int s;

    if (!p || (p & (PAGE_SIZE - 1)))
        return;
    s = pmm_slot(p);
    if (s < 0 || !bit_test(s))
        return;
    if (page_ref[s] < 255)
        page_ref[s]++;
}

uint64 pmm_ref_count(uint64 p)
{
    int s;

    if (!p || (p & (PAGE_SIZE - 1)))
        return 0;
    s = pmm_slot(p);
    if (s < 0 || !bit_test(s))
        return 0;
    return page_ref[s];
}

/*
 * 页回收：空闲页用自身前 8 字节串成链表。之前 PMM 只增不减，
 * fork 的深拷贝页和 exec 前的旧地址空间永远不归还；跑完
 * basic/lua/busybox 已接近 1GB，再跑 libctest/lmbench/iozone
 * 必然 OOM。
 */
void pmm_free_page(uint64 p)
{
    int s;

    if (!p || (p & (PAGE_SIZE - 1)))
        return;
    s = pmm_slot(p);
    if (s < 0) {
        pmm_err("free of non-RAM page ", p);
        return;
    }
    if (!bit_test(s)) {
        pmm_err("DOUBLE FREE ", p);
        return;
    }
    if (page_ref[s] > 1) {
        page_ref[s]--;
        return;
    }
    page_ref[s] = 0;
    bit_clear(s);
    *(uint64 *)p = free_head;
    free_head = p;
    free_cnt++;
}

void pmm_print_stats(void)
{
    uart_puts("[pmm] alloc=");
    uart_puthex(alloc_cnt);
    uart_puts(" free=");
    uart_puthex(free_cnt);
    uart_puts(" bump=");
    uart_puthex(next_page);
    uart_puts(" freelist=");
    uart_puthex(free_head);
    uart_puts("\n");
}
