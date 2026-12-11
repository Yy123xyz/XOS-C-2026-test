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
 */
#define LOW_PMM_START   0x400000UL
#define LOW_PMM_END     0x0f000000UL
#define HIGH_PMM_START  0x80000000UL
#define HIGH_PMM_END    0xb0000000UL

static uint64 next_page = LOW_PMM_START;

uint64 pmm_alloc_page(void)
{
    uint64 p;

    if (next_page >= LOW_PMM_END && next_page < HIGH_PMM_START)
        next_page = HIGH_PMM_START;
    if (next_page >= HIGH_PMM_END) {
        uart_puts("[pmm] out of memory\n");
        for (;;)
            ;
    }
    p = next_page;
    next_page += PAGE_SIZE;
    return p;
}
