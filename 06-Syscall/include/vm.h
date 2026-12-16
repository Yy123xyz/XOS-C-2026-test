#ifndef VM_H
#define VM_H

#include "types.h"

/*
 * 极简 Sv39 内存管理：
 *   - 内核恒等映射，MMIO 恒等映射；
 *   - 每个用户进程一个独立的页表根（satp 在上下文切换时切换）；
 *   - 用户物理页来自静态页池，用位图分配/回收。
 */

#define PTE_A (1UL << 6)
#define PTE_D (1UL << 7)
/*
 * 软件使用的 RSW 位（RISC-V PTE bit 8/9，硬件忽略）：
 * fork 后父子共享同一物理页，写时复制。PTE_COW 表示该页被共享，
 * PTE_COW_W 表示它原本可写；缺页时只有后者才复制成私有可写页。
 */
#define PTE_COW   (1UL << 8)
#define PTE_COW_W (1UL << 9)

struct pcb_s;

/* 建立内核页表并打开分页 */
void vm_init(void);

/* 把 va 映射到 pa，flags 用 PTE_R/W/X/U 等；成功 0，失败 -1。
 * 目标页表：优先 vm_set_load_root 指定的根，其次当前进程的根。 */
/*
 * SysV 共享内存固定映射区。注意 0x10000000 是 virtio-mmio 的
 * 2MB 大页映射，不能占用；0x0c000000-0x0e000000 在 ld.so 之后、
 * brk(0x20000000) 之前，是空的。
 * fork 时该区间的 PTE 不复制物理页，父子共享同一块内存，
 * iozone -t 4 依赖这个语义。
 */
#define SHM_VA_BASE    0x0c000000UL
#define SHM_MAX_SEGS   32
#define SHM_SEG_SIZE   0x00100000UL       /* 每段最多 1MB */
#define SHM_VA_SIZE    (SHM_MAX_SEGS * SHM_SEG_SIZE)

int vm_map_page(uint64 va, uint64 pa, uint64 flags);

/* 解除 va 的映射；成功 0，未映射 -1 */
int vm_unmap_page(uint64 va);

/* 修改 [va, va+len) 已映射页的 R/W/X 权限（prot 用 PROT_* 位） */
int vm_mprotect(uint64 va, uint64 len, int prot);

/* 从用户页池分配 n 个连续物理页，返回物理地址；失败 0 */
uint64 vm_alloc_user_pages(int npages);

/* 从用户页池分配 1 页（已清零），返回物理地址；失败 0 */
uint64 vm_alloc_user_page(void);

/* ---------------- 每进程地址空间 ---------------- */

/* 新建一个页表根：复制内核/MMIO 映射，用户区为空。失败返回 0 */
uint64 *vm_new_root(void);

/* 用户态 rt_sigreturn trampoline 的固定用户 VA */
uint64 vm_sigreturn_trampoline(void);
/* exec 清空用户页后重新映射 trampoline */
void vm_remap_sigreturn_trampoline(uint64 *root);

/* 临时把 vm_map_page 的目标页表切到 root（装载新进程时用）；传 0 恢复 */
void vm_set_load_root(uint64 *root);

/* 上下文切换时切到 p 的地址空间（p 为 0 或内核任务时用 boot 根） */
void vm_switch(struct pcb_s *p);

/*
 * 复制 src 地址空间的全部用户页到 dst（fork 用）。
 * shared_bits 指向父进程的 MAP_SHARED 位图（可为 0）：位图中标记
 * 的 mmap 页不复制，父子共享同一物理页（引用计数 +1）。
 */
int vm_copy_user(uint64 *dst, uint64 *src, const uint64 *shared_bits);

/* 把 satp 切回 boot 根（销毁当前进程地址空间前调用） */
void vm_switch_to_boot(void);

/* 释放 root 里映射的所有用户物理页（不释放页表本身），并清空用户映射 */
void vm_free_user(uint64 *root);

/* 释放 root 的全部用户页和页表页 */
void vm_destroy_root(uint64 *root);

/* 重置用户页池和页表池（两个测试点之间、确认无用户进程时调用） */
void vm_reset_user(void);

/* 释放一个用户物理页（按需分页建 PTE 失败时回滚） */
void vm_free_user_page(uint64 pa);

/* 查询用户 VA 所在页是否已映射（exit 清 clear_child_tid 前用） */
int vm_user_page_mapped(uint64 *root, uint64 va);
/*
 * 检查 [va, va+len) 是否全部映射且具备读/写权限。
 * LTP 会把参数指向 PROT_NONE 守卫页，内核直接解引用会触发
 * S-mode 缺页把用例 TBROK；用它就能返回 EFAULT。
 */
int vm_user_range_ok(uint64 *root, uint64 va, uint64 len, int write);

/* 处理写时复制缺页：把 va 所在 COW 页复制成私有可写页；成功 0 */
int vm_cow_fault(uint64 *root, uint64 va);

/* 用户页池统计 */
uint64 vm_user_pool_size(void);
uint64 vm_user_pool_used(void);

#endif /* VM_H */
