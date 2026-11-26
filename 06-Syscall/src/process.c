#include "defs.h"
#include "trap.h"
#include "pmm.h"
#include "process.h"
#include <string.h>
#include <stdint.h>
#include <unistd.h>

pcb_t process_table[MAX_PROCESSES];
int next_pid = 1;
int current_pid = -1;
int exclude_idle_pid=0;
pcb_t *current_process=NULL;

int yield_sign=0;

extern void procrets();
extern struct trapframe *procsaves(void);
static void procret(void) {
    procrets(current_process->trapframe);
}

pcb_t * curr_proc(){
    return current_process;
}
void idle_process(void) {
    scheduler();
}



// 创建空闲进程（0号进程）
void create_idle_process(void) {
    uint64 stack_size = 8 * 1024;
    uint64 stack_addr = pm_alloc_pages(stack_size / PAGE_SIZE);
    if (!stack_addr) return;
    pcb_t *idle_pcb = &process_table[0];

    // 分配 trapframe 内存
    idle_pcb->trapframe = (struct trapframe *)(stack_addr+stack_size-sizeof(struct trapframe));
    idle_pcb->trapframe->epc= (uint64 )idle_process;

    idle_pcb->trapframe->gpr.sp= (uintptr)idle_pcb->trapframe;
    idle_pcb->context.ra = (uint64)procret;

    idle_pcb->context.sp = (uintptr)stack_addr;
    idle_pcb->state = PROC_RUNNING;
    idle_pcb->pid = 0;
    idle_pcb->stack_addr = stack_addr;
    idle_pcb->stack_size = stack_size;
    current_process = idle_pcb;
    current_pid = 0;
}

void init_process_management(void) {
    for (int i = 0; i < MAX_PROCESSES; ++i) {
        process_table[i].state = PROC_EXITED;
        process_table[i].trapframe = NULL;
    }
    create_idle_process();
}

int create_process(proc_func_t entry, void *arg) {
    if (next_pid >= MAX_PROCESSES) return -1;

    uint64 stack_size = 8 * 1024;
    uint64 stack_addr = pm_alloc_pages(stack_size / PAGE_SIZE);
    if (!stack_addr) return -1;

    // uint64 *stack = (uint64 *)(stack_addr + stack_size);
    // *(--stack) = (uint64)arg;  // 参数
    // *(--stack) = (uint64)entry; // 函数入口地址

    pcb_t *pcb = &process_table[next_pid];
        // 分配 trapframe 内存
    pcb->trapframe = (struct trapframe *)(stack_addr+stack_size-sizeof(struct trapframe));


    pcb->trapframe->epc= (uint64 )entry;

    pcb->trapframe->gpr.sp= (uintptr)pcb->trapframe;

    pcb->context.sp = (uintptr)stack_addr;
    pcb->context.ra = (uint64)procret;

    
    pcb->state = PROC_READY;
    pcb->pid = next_pid;
    pcb->stack_addr = stack_addr;
    pcb->stack_size = stack_size;
    next_pid=next_pid+1;
    printf("Process %d created with state PROC_READY\n", pcb->pid); 
    return pcb->pid;
}

void yield(void) {
    // task_delay(10000);

    if (current_pid!=0){
        exclude_idle_pid=current_pid;
    }
    context_switch_to_idle();

}

void context_switch_to_idle(void) {
    if (current_process) {
        current_process->state = PROC_READY;
    }
    pcb_t *old_pcb=current_process;
    current_process = &process_table[0];
    current_pid = 0;
    printf("scheduler: switch from process %d\n", old_pcb->pid);
    printf("scheduler: switch to process %d\n", current_pid);

    context_switch( &old_pcb->context,&process_table[0].context);

}
void task_delay(volatile int count)
{
	count *= 50000;
	while (count--);
}
void scheduler(void) {
    while (1) {

        int found_ready_process = 0;

        for (int i = 1; i < MAX_PROCESSES; ++i) {
            pcb_t *next_pcb = &process_table[(exclude_idle_pid + i) % MAX_PROCESSES];

            if (next_pcb->state == PROC_READY && next_pcb != current_process) {
                if (current_process && current_process->pid != 0) {
                    current_process->state = PROC_READY;
                }
                pcb_t *old_pcb=current_process;
                // 更新当前进程信息
                current_pid = next_pcb->pid;
                current_process = next_pcb;
                current_process->state = PROC_RUNNING;
                printf("scheduler: switch from process %d\n", old_pcb->pid);
                printf("scheduler: switch to process %d\n", current_pid);

                // 正确传递上下文指针
                // printf("scheduler: switch to %p\n", &next_pcb->trapframe->epc);
                context_switch(&old_pcb->context, &next_pcb->context);

                found_ready_process = 1;
                break;  // 找到并切换后退出循环
            }
        }

        if (!found_ready_process) {
            printf("No ready processes found, switching to idle\n");
            yield();
        }
    }
}