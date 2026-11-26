#include "syscall_user.h"
#include "types.h"
#include <stdarg.h>

#define MAX_ARGS            5

static inline int syscall_user_new(int num, ...) {
    va_list ap;
    va_start(ap, num);
    uint64 a[MAX_ARGS];
    int i, ret;
    for (i = 0; i < MAX_ARGS; i ++) {
        a[i] = va_arg(ap, uint64);
    }
    va_end(ap);

    asm volatile (
        "ld a7, %1\n"
        "ld a1, %2\n"
        "ld a2, %3\n"
        "ld a3, %4\n"
        "ld a4, %5\n"
    	"ld a5, %6\n"
        "ecall\n"
        "sd a0, %0"
        : "=m" (ret)
        : "m"(num), "m"(a[0]), "m"(a[1]), "m"(a[2]), "m"(a[3]), "m"(a[4])
        :"memory");
    return ret;
}


int user_sys_yield(void) {
    int d= syscall_user_new(SYSCALL_sched_yield,0,0,0,0,0);
    return d;
}

int user_sys_putchar(int c) {
    int d= syscall_user_new(SYSCALL_PutChar,c,0,0,0,0);
    return d;
}




void user_print_char(char c) {
    user_sys_putchar(c);
}

static char digits[] = "0123456789abcdef";

static void user_printint(int xx, int base, int sign)
{
	char buf[16];
	int i;
	uint x;

	if (sign && (sign = xx < 0))
		x = -xx;
	else
		x = xx;

	i = 0;
	do {
		buf[i++] = digits[x % base];
	} while ((x /= base) != 0);

	if (sign)
		buf[i++] = '-';

	while (--i >= 0)
		user_print_char(buf[i]);
}

static void user_printptr(uint64 x)
{
	int i;
	user_print_char('0');
	user_print_char('x');
	for (i = 0; i < (sizeof(uint64) * 2); i++, x <<= 4)
		user_print_char(digits[x >> (sizeof(uint64) * 8 - 4)]);
}

// Print to the console. only understands %d, %x, %p, %s.
void user_printf(char *fmt, ...)
{
	va_list ap;
	int i, c;
	char *s;

	if (fmt == 0)
		user_panic("null fmt");

	va_start(ap, fmt);
	for (i = 0; (c = fmt[i] & 0xff) != 0; i++) {
		if (c != '%') {
			user_print_char(c);
			continue;
		}
		c = fmt[++i] & 0xff;
		if (c == 0)
			break;
		switch (c) {
		case 'd':
			user_printint(va_arg(ap, int), 10, 1);
			break;
		case 'x':
			user_printint(va_arg(ap, int), 16, 1);
			break;
		case 'p':
			user_printptr(va_arg(ap, uint64));
			break;
		case 's':
			if ((s = va_arg(ap, char *)) == 0)
				s = "(null)";
			for (; *s; s++)
				user_print_char(*s);
			break;
		case '%':
			user_print_char('%');
			break;
		default:
			// Print unknown % sequence to draw attention.
			user_print_char('%');
			user_print_char(c);
			break;
		}
	}
}


void user_panic(char *s)
{
	user_printf("panic: ");
	user_printf(s);
	user_printf("\n");
	while(1){};
}


