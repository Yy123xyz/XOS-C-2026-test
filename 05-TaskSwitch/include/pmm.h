#ifndef PMM_H
#define PMM_H

#include "types.h"
#include "memlayout.h"

// 物理内存管理相关的常量和宏定义
#define MAX_ORDER 10 // 最大块大小为 2^10 * PAGE_SIZE = 4MB
#define PAGE_SHIFT 12 // 4KB page size (2^12)
#define PAGE_SIZE (1 << PAGE_SHIFT) // 页面大小
#define MIN_BLOCK_SIZE (1 << PAGE_SHIFT)// 最小块大小

// #define MIN_BLOCK_SIZE (1 << (MAX_ORDER + PAGE_SHIFT)) // 最小块大小

// 物理内存管理相关的函数声明
void pmm_init(void);
uint64 pm_alloc_pages(int npages);
void pm_free_pages(uint64 addr, int npages);
void test_pmm(void);

#endif // PMM_H

