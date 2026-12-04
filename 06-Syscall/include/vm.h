#ifndef VM_H
#define VM_H

#include "types.h"

/*
 * 极简 Sv39 内存管理：
 *   - 内核/现有的 U-mode 任务继续使用恒等映射（VA == PA）；
 *   - 为后续用户 ELF 提供 4K 页映射和一段静态用户物理页池。
 */

#define PTE_A (1UL << 6)
#define PTE_D (1UL << 7)

/* 建立内核页表并打开分页 */
void vm_init(void);

/* 把 va 映射到 pa，flags 用 PTE_R/W/X/U 等；成功 0，失败 -1 */
int vm_map_page(uint64 va, uint64 pa, uint64 flags);

/* 解除 va 的映射；成功 0，未映射 -1 */
int vm_unmap_page(uint64 va);

/* 从用户页池分配 n 个连续物理页，返回物理地址；失败 0 */
uint64 vm_alloc_user_pages(int npages);

/* 从用户页池分配 1 页（已清零），返回物理地址；失败 0 */
uint64 vm_alloc_user_page(void);

/* 重置用户页池（运行下一个测试点前调用） */
void vm_reset_user(void);

/* 用户页池统计 */
uint64 vm_user_pool_size(void);
uint64 vm_user_pool_used(void);

#endif /* VM_H */
