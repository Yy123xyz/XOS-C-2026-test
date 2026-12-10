#include "la.h"

static uint64 next_page = PMM_START_ADDR;

uint64 pmm_alloc_page(void)
{
    uint64 p = next_page;

    next_page += PAGE_SIZE;
    if (next_page >= 0x0f000000UL) {
        uart_puts("[pmm] out of memory\n");
        for (;;)
            ;
    }
    return p;
}
