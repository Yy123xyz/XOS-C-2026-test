
#include "defs.h"
#include "trap.h"
#include "process.h"
#include "syscall.h"


uint64 syscall_sched_yield()
{
	yield();
	return 0;
}

uint64 syscall_putchar(int c)
{
	console_putchar(c);
	return 0;
}

void syscall()
{
    struct trapframe *trapframe=curr_proc()->trapframe;
	int id = trapframe->gpr.a7;
    int ret;
	uint64 args[5] = { trapframe->gpr.a1, trapframe->gpr.a2, trapframe->gpr.a3,
			   trapframe->gpr.a4, trapframe->gpr.a5};
	// printf("syscall %d args = [%x, %x, %x, %x, %x]", id, args[0],
	//        args[1], args[2], args[3], args[4]);
	/*
	* LAB1: you may need to update syscall counter for task info here
	*/
	switch (id) {
        case SYSCALL_sched_yield:
            ret = syscall_sched_yield();
            break;
		case SYSCALL_PutChar:
		    ret = syscall_putchar(args[0]);
			break;
        default:
            ret = -1;
            printf("unknown syscall %d", id);
        }
        trapframe->gpr.a0 = ret;
}

