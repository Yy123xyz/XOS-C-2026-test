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

static int in_stack_range(uint64 addr, uint64 lo, uint64 hi)
{
    return addr >= lo && addr < hi;
}

/*
 * 把复制到子进程栈里的 trapframe / 栈帧链修正到新栈地址。
 *
 * trapframe 里 sp、s0 等寄存器可能指向父进程的用户栈；栈帧之间
 * 保存的 frame pointer（saved s0）也一样。子进程必须在自己的栈上
 * 继续运行，所以凡是落在父栈区间里的值，整体加上 delta。
 */
static void relocate_user_stack(struct trapframe *tf, uint64 old_lo,
                                uint64 old_hi, int64 delta)
{
    uintptr *gpr = (uintptr *)&tf->gpr;
    uint64 fp;

    for (int i = 1; i < 32; i++) {
        if (in_stack_range(gpr[i], old_lo, old_hi))
            gpr[i] = (uintptr)((int64)gpr[i] + delta);
    }

    /*
     * GCC 在 -fno-omit-frame-pointer 下生成的标准 prologue：
     *   addi sp, sp, -N; sd ra, N-8(sp); sd s0, N-16(sp); addi s0, sp, N
     * 因此上一帧的 frame pointer 保存在 [s0-16]。
     */
    fp = tf->gpr.s0;
    for (int guard = 0; guard < 128; guard++) {
        uint64 *saved;
        uint64 prev;

        /* fp 已经是新栈地址，减掉 delta 回到父栈区间再判断 */
        if (!in_stack_range(fp - (uint64)delta, old_lo, old_hi))
            break;

        saved = (uint64 *)(fp - 16);
        prev = *saved;
        if (!in_stack_range(prev, old_lo, old_hi))
            break;

        *saved = prev + (uint64)delta;
        fp = prev + (uint64)delta;
    }
}

/*
 * 极简 fork：
 *   - 分配一块新的用户栈，把父进程整块栈（含 trapframe）复制过去；
 *   - 修正副本里指向父栈的地址；
 *   - 子进程的返回值为 0，父进程拿到子进程 pid。
 *
 * 没有页表，所以 text/data 是天然共享的；这里至少让两个进程
 * 拥有各自的用户栈，避免互相踩栈。
 */
int fork_process(struct trapframe *parent_tf)
{
    uint64 stack_size = 8 * 1024;
    uint64 stack_addr;
    uint64 new_tf_addr;
    int64 delta;
    pcb_t *parent;
    pcb_t *child;

    if (next_pid >= MAX_PROCESSES)
        return -1;

    stack_addr = pm_alloc_pages(stack_size / PAGE_SIZE);
    if (!stack_addr)
        return -1;

    parent = current_process;
    child = &process_table[next_pid];

    for (uint64 i = 0; i < stack_size; i++)
        ((char *)stack_addr)[i] = ((char *)parent->stack_addr)[i];

    new_tf_addr = stack_addr + stack_size - sizeof(struct trapframe);
    delta = (int64)new_tf_addr - (int64)(uint64)parent_tf;

    child->trapframe = (struct trapframe *)new_tf_addr;
    relocate_user_stack(child->trapframe, parent->stack_addr,
                        parent->stack_addr + stack_size, delta);

    /* fork 在子进程里返回 0 */
    child->trapframe->gpr.a0 = 0;

    child->context.ra = (uint64)procret;
    child->context.sp = stack_addr;
    child->state = PROC_READY;
    child->pid = next_pid;
    child->stack_addr = stack_addr;
    child->stack_size = stack_size;

    /* 无 MMU，子进程和父进程共享同一块 brk 堆 */
    child->brk_base = parent->brk_base;
    child->brk_cur = parent->brk_cur;
    child->brk_limit = parent->brk_limit;

    printf("Process %d forked from %d\n", child->pid, parent->pid);
    next_pid++;
    return child->pid;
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