#ifndef MM_H
#define MM_H

#include "types.h"
#include "fs.h"   /* 复用 fs.h 里的 errno 定义 */

/*
 * 极简用户内存管理：brk + mmap。
 *
 * 本内核没有页表（satp=0，裸机直接寻址），所以“分配”只是在
 * 内核 .bss 里预留的大块内存中切出一段连续的物理地址返回给用户。
 * 用户态和内核态看到的是同一份地址，读写直接生效。
 */

/* brk 堆：全局预留 16MB，每个进程首次 brk 时切走 2MB */
#define BRK_ARENA_SIZE       (16 * 1024 * 1024)
#define USER_HEAP_PER_PROC   (2 * 1024 * 1024)

/* mmap 匿名映射：全局预留 8MB，按页向后 bump */
#define MMAP_ARENA_SIZE      (8 * 1024 * 1024)

/* mmap 的 prot / flags，数值与 Linux 保持一致 */
#define PROT_NONE       0x0
#define PROT_READ       0x1
#define PROT_WRITE      0x2
#define PROT_EXEC       0x4

#define MAP_SHARED      0x01
#define MAP_PRIVATE     0x02
#define MAP_FIXED       0x10
#define MAP_ANONYMOUS   0x20
#define MAP_STACK       0x20000   /* pthread 栈；只对这种映射做惰性分页 */

/*
 * 用户 mmap 的虚拟地址窗口（每个进程相同基址，页表私有）。
 * fork 复制地址空间时，MAP_SHARED 的页不复制物理页而是共享，
 * 由 pcb->mmap_shared 位图记录（LTP 的结果计数器就靠这个跨
 * fork 传递，否则 Summary 永远是 passed 0）。
 */
#define MMAP_VA_BASE    0x30000000UL
#define MMAP_VA_SLOT    0x04000000UL
#define MMAP_SLOT_PAGES 16384

/* errno */
#define ENOMEM  12
#define ENODEV  19

void mm_init(void);

/* 返回新的 program break；失败时返回当前 break（与 Linux brk 语义一致） */
int64 mm_brk(uint64 addr);

/* 成功返回页对齐的地址；失败返回 (uint64)-errno */
uint64 mm_mmap(uint64 addr, uint64 length, int prot, int flags,
               int fd, int64 offset);

/* 用户态缺页：如果 VA 属于匿名 mmap 的保留区间就分配零页并建 PTE */
int mm_page_fault(uint64 va, int write, int exec);

/* 内核在访问用户缓冲区前调用：把该范围里的惰性页补好 */
int mm_touch_user(uint64 addr, uint64 len, int write);

/* munmap / mprotect */
int64 mm_munmap(uint64 addr, uint64 length);
int64 mm_mprotect(uint64 addr, uint64 length, int prot);

#endif /* MM_H */
