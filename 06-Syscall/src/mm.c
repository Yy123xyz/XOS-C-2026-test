#include "mm.h"
#include "process.h"
#include "riscv.h"

/*
 * 因为当前内核没有开启分页（satp=0，U-mode 直接访问物理地址），
 * 这里用两块静态内存充当“用户可用的连续地址空间”：
 *
 *   brk_arena  ：按进程切片，支撑 brk/malloc；
 *   mmap_arena ：按页 bump 分配，支撑匿名 mmap。
 *
 * 两块内存都位于内核 .bss，U-mode 可以直接读写。
 */

static char brk_arena[BRK_ARENA_SIZE];
static char mmap_arena[MMAP_ARENA_SIZE];

static uint64 brk_arena_used;
static uint64 mmap_arena_used;

void mm_init(void)
{
    brk_arena_used = 0;
    mmap_arena_used = 0;
}

/*
 * 极简 brk：
 *   - 进程第一次调用时，从 brk_arena 切一块 USER_HEAP_PER_PROC 给它；
 *   - brk(0) 返回当前 break（用于 sbrk(0)）；
 *   - brk(new) 在 [base, base+size] 范围内移动 break；
 *   - 越界时保持 break 不变（Linux sys_brk 的语义）。
 */
int64 mm_brk(uint64 addr)
{
    pcb_t *p = curr_proc();

    if (p == 0)
        return -EINVAL;

    if (p->brk_limit == 0) {
        if (brk_arena_used + USER_HEAP_PER_PROC > BRK_ARENA_SIZE)
            return 0;
        p->brk_base = (uint64)brk_arena + brk_arena_used;
        p->brk_cur = p->brk_base;
        p->brk_limit = p->brk_base + USER_HEAP_PER_PROC;
        brk_arena_used += USER_HEAP_PER_PROC;
    }

    if (addr == 0)
        return (int64)p->brk_cur;

    if (addr < p->brk_base || addr > p->brk_limit)
        return (int64)p->brk_cur;

    p->brk_cur = addr;
    return (int64)p->brk_cur;
}

/*
 * 极简 mmap：
 *   - 只支持 MAP_ANONYMOUS | MAP_PRIVATE 的匿名映射；
 *   - 忽略 addr 提示（Linux 允许把 addr 当作 hint）；
 *   - 不支持 MAP_FIXED 和文件映射，直接返回错误；
 *   - 返回页对齐地址，内存已清零。
 */
uint64 mm_mmap(uint64 addr, uint64 length, int prot, int flags,
               int fd, int64 offset)
{
    uint64 base = (uint64)mmap_arena;
    uint64 start;

    (void)addr;
    (void)prot;
    (void)fd;
    (void)offset;

    if (length == 0)
        return (uint64)-EINVAL;
    if (!(flags & MAP_ANONYMOUS))
        return (uint64)-ENODEV;
    if (flags & MAP_FIXED)
        return (uint64)-EINVAL;

    length = PGROUNDUP(length);
    start = PGROUNDUP(base + mmap_arena_used);

    if (start + length > base + MMAP_ARENA_SIZE)
        return (uint64)-ENOMEM;

    mmap_arena_used = start + length - base;

    for (uint64 i = 0; i < length; i++)
        ((char *)start)[i] = 0;

    return start;
}
