#include "sbi.h"
#include "types.h"
enum sbi_call_type {
    SBI_SET_TIMER = 0,
    SBI_CONSOLE_PUTCHAR = 1,
    SBI_CONSOLE_GETCHAR = 2,
    SBI_CLEAR_IPI = 3,
    SBI_SEND_IPI = 4,
    SBI_REMOTE_FENCE_I = 5,
    SBI_REMOTE_SFENCE_VMA = 6,
    SBI_REMOTE_SFENCE_VMA_ASID = 7,
    SBI_SHUTDOWN = 8
};

int inline sbi_call(enum sbi_call_type which, uint64 arg0, uint64 arg1, uint64 arg2)
{
	register uint64 a0 asm("a0") = arg0;
	register uint64 a1 asm("a1") = arg1;
	register uint64 a2 asm("a2") = arg2;
	register uint64 a7 asm("a7") = which;
	int ret;
	asm volatile("ecall"
		     : "=r"(ret)
		     : "r"(a0), "r"(a1), "r"(a2), "r"(a7)
		     : "memory");
	if (ret < 0) {
        // 处理错误情况
        return -1; // 或者其他适当的错误处理方式
    }
    return ret;
}

/* SBI v0.2+ 扩展编号 */
#define SBI_EXT_TIME  0x54494D45ULL
#define SBI_EXT_DBCN  0x4442434EULL   /* Debug Console */
#define SBI_EXT_SRST  0x53525354ULL   /* System Reset */

static int sbi_call_ext(uint64 eid, uint64 fid, uint64 arg0, uint64 arg1);

void console_putchar(int c)
{
	/*
	 * 新固件（OpenSBI 1.x / RustSBI 0.4）优先走 DBCN；
	 * 老固件不支持时回退到 legacy EID 1。
	 *
	 * DBCN 的 FID 编号（SBI v1.0/v2.0）：
	 *   0 = write（a0=长度, a1=缓冲区低地址, a2=高地址）
	 *   1 = read
	 *   2 = write_byte（a0=字节）
	 * 这里用 2，a0 传字符；用 0 会把字符值当成长度去读缓冲区。
	 */
	if (sbi_call_ext(SBI_EXT_DBCN, 2, (uint64)(unsigned char)c, 0) != 0)
		sbi_call(SBI_CONSOLE_PUTCHAR, c, 0, 0);
}

int console_getchar()
{
	return sbi_call(SBI_CONSOLE_GETCHAR, 0, 0, 0);
}

void shutdown()
{
	/* SRST: type=0 (shutdown), reason=0 */
	sbi_call_ext(SBI_EXT_SRST, 0, 0, 0);

	/* 老固件回退 */
	sbi_call(SBI_SHUTDOWN, 0, 0, 0);

	while (1)
		;
}

static int sbi_call_ext(uint64 eid, uint64 fid, uint64 arg0, uint64 arg1)
{
	register uint64 a0 asm("a0") = arg0;
	register uint64 a1 asm("a1") = arg1;
	register uint64 a6 asm("a6") = fid;
	register uint64 a7 asm("a7") = eid;

	asm volatile("ecall"
		     : "+r"(a0)
		     : "r"(a1), "r"(a6), "r"(a7)
		     : "memory");
	return (int)a0;
}

void sbi_set_timer(uint64 stime_value)
{
	/*
	 * RustSBI 0.4 声明兼容 SBI v2.0，优先用 TIME 扩展；
	 * legacy EID 0 在新固件上不一定被实现。
	 */
	sbi_call_ext(SBI_EXT_TIME, 0, stime_value, 0);
}