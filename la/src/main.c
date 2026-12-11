#include "la.h"
#include "virtio_pci.h"
#include "ext4.h"

static char filebuf[256];

static unsigned char secbuf[512];



static void uart_init(void)
{
    volatile unsigned char *u = (volatile unsigned char *)UART_BASE;

    u[1] = 0x00;   /* IER: 轮询，不开中断 */
    u[3] = 0x03;   /* LCR: 8n1 */
    u[2] = 0x07;   /* FCR: 清 FIFO */
}

void la_main(void)
{
    unsigned long long cfg;

    uart_init();
    uart_puts("\n[XOS-C] LoongArch bring-up OK\n");
    uart_puts("[XOS-C] enabling timer trap...\n");

    csr_write(CSR_ECFG, ECFG_TIMER);

    /*
     * 100ms 周期。QEMU 的 constant timer 把 TCFG 的 bit[47:2]
     * 直接当成 10ns 计数（CONSTANT_TIMER_TICK_MASK 后乘 10ns），
     * 所以这里写 10,000,000 而不是 <<2。
     */
    cfg = (TIMER_HZ / 10) | TCFG_PERIODIC | TCFG_EN;
    csr_write(CSR_TCFG, cfg);

    /* 打开 CRMD.IE，开始收中断 */
    csr_xchg(CSR_CRMD, CRMD_IE, CRMD_IE);

    uart_puts("[XOS-C] timer armed, idling\n");


    /* 验证异常入口：ecall 应该被 trap 打印并跳过 */
    __asm__ volatile("li.w $a7, 0x1234\n\tsyscall 0");

    /* 块设备自测：读 ext4 超级块（magic 在 0x438） */
    if (virtio_blk_init() == 0 && virtio_blk_read(2, secbuf, 1) == 0) {
        unsigned int magic = secbuf[0x38] | (secbuf[0x39] << 8);

        uart_puts("[blk] superblock magic=");
        uart_puthex(magic);
        uart_puts(magic == 0xef53 ? " (ext4 ok)\n" : " (bad)\n");
    } else {
        uart_puts("[blk] read failed\n");
    }

    if (ext4_init() != 0) {
        uart_puts("[ext4] init failed\n");
    } else {
        uint32 n = 0;

        if (ext4_read_file("/hello.txt", filebuf, sizeof(filebuf) - 1,
                           &n) == 0) {
            filebuf[n] = 0;
            uart_puts("[ext4] /hello.txt: ");
            uart_puts(filebuf);
        } else {
            uart_puts("[ext4] read /hello.txt failed\n");
        }
    }

    /* 先把定时器停掉，隔离用户态问题 */
    csr_write(CSR_ECFG, 0);
    csr_write(CSR_TCFG, 0);

    if (ext4_present()) {
        uint64 root, entry, phdr_va = 0, sp, brk_end = 0;
        uint64 at_base = 0, at_entry = 0;
        int phnum = 0, phent = 0;

        if (la_load_elf_ext4("/bin/init", &root, &entry, &phdr_va,
                             &phnum, &phent, &brk_end, &at_base,
                             &at_entry) == 0) {
            proc_init(root, entry);
            fs_la_set_brk(brk_end);
            sp = proc_boot_stack(root, entry, phdr_va, phnum, phent,
                                 at_base, at_entry, "/bin/init");
            uart_puts("[exec] /bin/init entry=");
            uart_puthex(entry);
            uart_puts("\n");
            la_enter_user(root, entry, sp);
        }
    }
    la_run_user((const void *)USERBIN_ADDR, USERBIN_MAX);

    for (;;)
        __asm__ volatile("idle 0");
}
