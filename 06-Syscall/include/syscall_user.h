#ifndef SYSCALL_USER_H
#define SYSCALL_USER_H

#include "syscall_id.h"


int user_sys_yield(void);
void user_print_char(char c);
void user_printf(char *fmt, ...);
void user_panic(char *s);
#endif // SYSCALL_USER_H