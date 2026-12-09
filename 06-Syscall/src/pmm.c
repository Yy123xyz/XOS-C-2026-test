#include "types.h"
#include "defs.h"
#include "pmm.h"
#include "string.h"
#include <stdbool.h>

typedef struct {
    bool free;
    bool split;  // 新增split标记
} BlockHeader;

BlockHeader memory[MAX_ORDER][1 << (MAX_ORDER - 1)]; 
int num_blocks[MAX_ORDER];

extern uint64 TEXT_START;
extern uint64 TEXT_END;
extern uint64 DATA_START;
extern uint64 DATA_END;
extern uint64 RODATA_START;
extern uint64 RODATA_END;
extern uint64 BSS_START;
extern uint64 BSS_END;
extern uint64 HEAP_START;
extern uint64 HEAP_SIZE;

static inline uint64 align_page(uint64 address)
{
	uint64 order = (1 << PAGE_SHIFT) - 1;
	return (address + order) & (~order);
}
/*
 * 简单页位图分配器。
 *
 * 原来的 buddy 实现在反复 alloc/free 4 页内核栈时会出错/泄漏：
 * libc-bench 的 create/join 2500 线程测试会打出几千条
 * "kernel stack alloc failed"。内核栈大小固定、数量大，用位图
 * 做 first-fit 连续分配既简单又不会碎片泄漏。
 */
#define PM_HEAP_PAGES 16384
static uint64 pm_bits[PM_HEAP_PAGES / 64];
static uint64 pm_heap_base;
static int pm_heap_pages;

static int pm_bit(int i)
{
    return (int)((pm_bits[i / 64] >> (i % 64)) & 1);
}

static void pm_set(int i, int v)
{
    if (v)
        pm_bits[i / 64] |= 1ULL << (i % 64);
    else
        pm_bits[i / 64] &= ~(1ULL << (i % 64));
}

// 初始化物理内存管理
void pmm_init(void) {
    uint64 _heap_start_aligned = align_page(HEAP_START);
    uint64 _alloc_start=_heap_start_aligned;
    // uint64 _num_pages = (HEAP_SIZE - (_heap_start_aligned - HEAP_START))/ PAGE_SIZE;
    uint64 _num_pages = 16384;


    uint64 _alloc_end = _alloc_start + (PAGE_SIZE * _num_pages);

    pm_heap_base = _alloc_start;
    pm_heap_pages = (int)_num_pages;
    memset(pm_bits, 0, sizeof(pm_bits));

	printf("HEAP_START = %p(aligned to %p), HEAP_SIZE = %p,\n"
	       "num of pages to be allocated for heap = %d\n",
	       HEAP_START, _heap_start_aligned, HEAP_SIZE,
	       _num_pages);

	printf("_alloc_start = %p, _alloc_end = %p\n",
	       _alloc_start, _alloc_end);

    printf("TEXT:   %p -> %p\n", TEXT_START, TEXT_END);
    printf("RODATA: %p -> %p\n", RODATA_START, RODATA_END);
    printf("DATA:   %p -> %p\n", DATA_START, DATA_END);
    printf("BSS:    %p -> %p\n", BSS_START, BSS_END);

    // 初始化 num_blocks 数组
    uint64 remaining_pages = _num_pages;
    // 找到最大可能的阶数
    int max_order = 0;
    while ((1ULL << (max_order + 1)) <= remaining_pages && max_order < MAX_ORDER - 1) {
        max_order++;
    }

    // 初始化所有阶的块数为0
    for (int i = 0; i < MAX_ORDER; i++) {
        num_blocks[i] = 0;
    }

    // 初始化最高阶的块
    num_blocks[max_order] = 1;
    memory[max_order][0].free = 1;
    memory[max_order][0].split = false;

}


static uint64 get_block_address(int order, int index) {
    uint64 base = align_page(HEAP_START);
    uint64 block_size = PAGE_SIZE * (1ULL << order);
    return base + (index * block_size);
}

uint64 alloc_block(int order) {
    if (order >= MAX_ORDER) return 0;
    
    for (int i = 0; i < num_blocks[order]; i++) {
        if (memory[order][i].free && !memory[order][i].split) {
            memory[order][i].free = false;
            return get_block_address(order, i);
        }
    }
    return 0;
}

void split_block(int order) {
    if (order <= 0) return;
    for (int i = 0; i < num_blocks[order]; i++) {
        if (memory[order][i].free && !memory[order][i].split) {
            memory[order][i].split = true;
            int lower_order = order - 1;
            int lower_idx = i * 2;
            // 仅扩展num_blocks如果当前容量不足
            if (lower_idx + 2 > num_blocks[lower_order]) {
                num_blocks[lower_order] = lower_idx + 2;
            }
            // 确保初始状态正确
            if (lower_idx >= num_blocks[lower_order]) {
                num_blocks[lower_order] = lower_idx + 2;
            }
            memory[lower_order][lower_idx].free = true;
            memory[lower_order][lower_idx].split = false;
            memory[lower_order][lower_idx + 1].free = true;
            memory[lower_order][lower_idx + 1].split = false;
            return;
        }
    }
}

void merge_blocks(int order, int index) {
    while (order < MAX_ORDER - 1) {
        int buddy_index = index ^ 1;
        if (buddy_index >= num_blocks[order] || 
            !memory[order][index].free || 
            !memory[order][buddy_index].free ||
            memory[order][index].split ||
            memory[order][buddy_index].split) break;

        int higher_order = order + 1;
        int higher_index = index / 2;
        num_blocks[order] = (index < buddy_index) ? index : buddy_index;
        
        memory[order][index].free = false;
        memory[order][buddy_index].free = false;
        memory[higher_order][higher_index].free = true;
        memory[higher_order][higher_index].split = false;
        
        index = higher_index;
        order = higher_order;
    }
}

void free_block(uint64 addr) {
    uint64 base = align_page(HEAP_START);
    if (addr < base || addr >= base + HEAP_SIZE) return;
    
    uint64 offset = addr - base;
    int page_number = offset / PAGE_SIZE;
    
    for (int order = 0; order < MAX_ORDER; order++) {
        int block_size = 1 << order;
        if (page_number % block_size != 0) continue;
        
        int index = page_number / block_size;
        if (index >= num_blocks[order]) continue;
        
        if (!memory[order][index].free) {
            memory[order][index].free = true;
            merge_blocks(order, index);
            return;
        }
    }
}

uint64 pm_alloc_pages(int npages) {
    if (npages <= 0 || npages > pm_heap_pages)
        return 0;

    for (int i = 0; i + npages <= pm_heap_pages; ) {
        if (pm_bit(i)) {
            i++;
            continue;
        }
        {
            int j = i;

            while (j < i + npages && !pm_bit(j))
                j++;
            if (j == i + npages) {
                uint64 pa = pm_heap_base + (uint64)i * PAGE_SIZE;

                for (int k = i; k < i + npages; k++)
                    pm_set(k, 1);
                memset((void *)(uintptr)pa, 0,
                       (uint64)npages * PAGE_SIZE);
                return pa;
            }
            i = j + 1;
        }
    }
    return 0;
}

void pm_free_pages(uint64 addr, int npages) {
    int i;

    if (npages <= 0 || addr < pm_heap_base ||
        addr >= pm_heap_base + (uint64)pm_heap_pages * PAGE_SIZE)
        return;
    i = (int)((addr - pm_heap_base) / PAGE_SIZE);
    if ((addr - pm_heap_base) % PAGE_SIZE != 0 || i + npages > pm_heap_pages)
        return;
    for (int k = 0; k < npages; k++)
        pm_set(i + k, 0);
}

// 输出当前内存状态
void print_memory_status() {
    printf("\nMemory Status:\n");
    for (int order = 0; order < MAX_ORDER; ++order) {
        int free_count = 0;
        for (int i = 0; i < num_blocks[order]; ++i)
            if (memory[order][i].free) free_count++;
        printf("Order %d: Total=%d Free=%d\n", order, num_blocks[order], free_count);
    }
}
// 测试函数



void test_pmm() {
    pmm_init();

    printf("\nTesting PMM...\n");
    print_memory_status();

    uint64 addr1 = pm_alloc_pages(1);
    printf("Allocated 1 page at: %p", addr1);
    print_memory_status();

    uint64 addr2 = pm_alloc_pages(2);
    printf("Allocated 2 pages at: %p", addr2);
    print_memory_status();

    uint64 addr3 = pm_alloc_pages(4);
    printf("Allocated 4 pages at: %p", addr3);
    print_memory_status();

    pm_free_pages(addr2, 2);
    printf("Freed 2 pages at: %p", addr2);
    print_memory_status();

    uint64 addr4 = pm_alloc_pages(2);
    printf("Allocated 2 pages at: %p", addr4);
    print_memory_status();

    pm_free_pages(addr1, 1);
    printf("Freed 1 page at: %p", addr1);
    print_memory_status();

    pm_free_pages(addr3, 4);
    printf("Freed 4 pages at: %p", addr3);
    print_memory_status();

    pm_free_pages(addr4, 2);
    printf("Freed 2 pages at: %p", addr4);
    print_memory_status();

    printf("PMM tests completed.\n");
}
