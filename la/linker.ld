OUTPUT_ARCH(loongarch)
ENTRY(_start)

SECTIONS
{
    . = 0x200000;
    .text.start : { *(.text.start) }

    . = 0x201000;
    .text.trap : { *(.text.trap) }

    . = 0x202000;
    .text.tlbr : { *(.text.tlbr) }

    . = 0x203000;
    .text : { *(.text .text.*) }

    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.*) }
    .got : { *(.got) *(.got.*) }

    /*
     * 0x218000-0x240000 是内核运行时固定区域（汇编/C 通过常量地址访问）：
     *   0x218000 trapframe 数组（每个进程 0x200 字节）
     *   0x21c000 TLB refill 上下文
     *   0x220000 用户页表根
     *   0x228000 / 0x22c000 / 0x240000 trap/refill/boot 栈（向下生长）
     * 这些地址不能放任何 C 全局变量。之前 .bss 紧接着 .data 排
     * （0x20d840 起），mems[]/pipes[]/fdtab 正好压在 trapframe 和栈上，
     * 每写一次 memfs/管道就会踩坏进程上下文或页表根，表现为
     * 随机 SIGSEGV、SP=0、fd 表出现幽灵项。BSS 必须整体后移到
     * 0x240000 之后。
     */
    . = 0x240000;
    __bss_start = .;
    .bss : { *(.bss .bss.*) *(COMMON) }
    . = ALIGN(16);
    __bss_end = .;
    kernel_end = .;

    ASSERT(kernel_end <= 0x300000, "kernel BSS overlaps userbin at 0x300000")

    /* 内嵌用户 ELF：固定 3MB，避开 QEMU 的 boot_info(0-1MB) 和 FDT(1-2MB) */
    . = 0x300000;
    .userbin : { *(.userbin) }
}
