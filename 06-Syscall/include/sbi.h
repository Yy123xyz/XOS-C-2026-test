#include "types.h"

void console_putchar(int);
int console_getchar();
void shutdown();

/* 设置下一次 S-mode 定时器中断的绝对时间（time 计数值） */
void sbi_set_timer(uint64 stime_value);
