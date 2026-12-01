#include "defs.h"
#include "trap.h"
#include "process.h"
#include "syscall.h"

// 极简内存文件系统
#define MAX_FILE_SIZE 4096
char mem_file[MAX_FILE_SIZE];
int file_size = 0;
int file_opened = 0;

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

// 极简 open 实现
uint64 syscall_open(const char *path, int flags)
{
    // 不管路径是什么，只要打开就返回固定的文件描述符 3
    file_opened = 1;
    return 3; 
}

// 极简 close 实现
uint64 syscall_close(int fd)
{
    if (fd == 3) {
        file_opened = 0;
        return 0;
    }
    return -1;
}

// 极简 write 实现：把用户态数据拷到内核数组
uint64 syscall_write(int fd, const char *buf, int count)
{
    if (fd != 3 || !file_opened) return -1;
    
    // 限制最大写入长度
    if (file_size + count > MAX_FILE_SIZE) {
        count = MAX_FILE_SIZE - file_size;
    }
    
    // 注意：这里简化了用户态内存检查，直接按指针拷贝
    for (int i = 0; i < count; i++) {
        mem_file[file_size++] = buf[i];
    }
    
    // 顺便打印一下，方便你在终端看到写进去了什么
    printf("Wrote %d bytes to file.\n", count);
    return count;
}

// 极简 read 实现：把内核数组拷回用户态
uint64 syscall_read(int fd, char *buf, int count)
{
    if (fd != 3 || !file_opened) return -1;
    
    // 简单模拟读取：读到文件末尾就返回0
    if (file_size == 0) return 0; 
    
    int read_count = (count < file_size) ? count : file_size;
    for (int i = 0; i < read_count; i++) {
        buf[i] = mem_file[i];
    }
    
    // 清空当前文件，模拟读取完毕
    file_size = 0; 
    return read_count;
}


void syscall()
{
    struct trapframe *trapframe=curr_proc()->trapframe;
	int id = trapframe->gpr.a7;
    int ret;
	uint64 args[5] = { trapframe->gpr.a1, trapframe->gpr.a2, trapframe->gpr.a3,
			   trapframe->gpr.a4, trapframe->gpr.a5};
			   
	switch (id) {
        case SYSCALL_sched_yield:
            ret = syscall_sched_yield();
            break;
		case SYSCALL_PutChar:
		    ret = syscall_putchar(args[0]);
			break;
            
        // 加入新的文件系统调用
        case SYSCALL_open:
            ret = syscall_open((const char *)args[0], args[1]);
            break;
        case SYSCALL_close:
            ret = syscall_close(args[0]);
            break;
        case SYSCALL_read:
            ret = syscall_read(args[0], (char *)args[1], args[2]);
            break;
        case SYSCALL_write:
            ret = syscall_write(args[0], (const char *)args[1], args[2]);
            break;
            
        default:
            ret = -1;
            printf("unknown syscall %d\n", id);
        }
        trapframe->gpr.a0 = ret;
}