#ifndef PROCESS_H
#define PROCESS_H

#include "trap.h"
// 定义每个进程的状态
typedef enum {
    PROC_READY,
    PROC_RUNNING,
    PROC_BLOCKED,
    PROC_EXITED
} proc_state_t;


// 上下文结构体
struct context {
    uint64 ra;
    uint64 sp;

    // callee-saved
    uint64 s0;
    uint64 s1;
    uint64 s2;
    uint64 s3;
    uint64 s4;
    uint64 s5;
    uint64 s6;
    uint64 s7;
    uint64 s8;
    uint64 s9;
    uint64 s10;
    uint64 s11;
};


// 进程控制块 (PCB)
typedef struct pcb_s {
    struct trapframe *trapframe; // 指向中断帧的指针
    struct context context;      // 保存的上下文
    proc_state_t state;          // 进程状态
    int pid;                     // 进程ID
    uint64 stack_addr;           // 栈地址
    uint64 stack_size;           // 栈大小

    /* brk 堆的状态（由 mm_brk 惰性初始化） */
    uint64 brk_base;
    uint64 brk_cur;
    uint64 brk_limit;
} pcb_t;

typedef uint64 (*proc_func_t)(void*);

void init_process_management(void);
int create_process(proc_func_t entry, void *arg);
int fork_process(struct trapframe *parent_tf);
void yield(void);
void scheduler(void);
void context_switch_to_idle(void);
void task_delay(volatile int count);

void context_switch(struct context *, struct context *);

#define MAX_PROCESSES 16
extern pcb_t *curr_proc();
extern int current_pid;



extern int yield_sign;

#endif /* PROCESS_H */
