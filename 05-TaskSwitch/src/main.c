#include "print.h"
#include "trap.h"
#include "pmm.h"
#include "process.h"

extern void print_string_uart(char *str_uart);

// 
// 简单的任务函数
uint64 task1(void *arg) {
    while (1) {
        print_string_uart("hello, I'm task1\n");
        yield();
    }
    return 0; 
}
 
uint64 task2(void *arg) {
    while (1) {
        print_string_uart("hello, I'm task2\n");
        yield();
    }
    return 0; 
}


uint64 task3(void *arg) {
    while (1) {
        print_string_uart("hello, I'm task3\n");
        yield();
    }
    return 0; 
}


// 初始化并创建测试进程
void init_and_create_test_processes(void) {
    init_process_management();
    // test_pmm();
    printf("init_and_create_test_processes\n");
    // 创建三个测试进程
    create_process(task1,NULL);  // Task 1
    create_process(task2,NULL);  // Task 2
    create_process(task3,NULL);  // Task 2
    // 启动调度器
    scheduler();
}

void main(void) {

    print_string("RISC-V Bootloader\n");
    print_string("Hello XOS!\n");
    pmm_init();
    init_interrupt();

    init_and_create_test_processes();
    printf("Goodbye XOS!\n");
    
    // 进入无限循环
    while (1) {
        // 无限循环
    }
}