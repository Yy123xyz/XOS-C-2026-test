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

    /* 0x218000-0x240000 是内核运行时固定区域（汇编/C 通过常量地址
     * 访问）：trapframe 数组、TLB refill 上下文、页表根、trap/refill
     * 栈。可加载段绝不能落进来。代码段必须在此之前结束。 */
    ASSERT(. <= 0x218000, "kernel .text overlaps fixed trap area 0x218000")

    /*
     * .rodata/.data/.got 放到 0x240000 之后（与 .bss 一起）。之前它们
     * 紧跟在 .text 后，.data 停在 0x216fc0~0x219180，距离 trapframe
     * 区只有几十字节；内核代码稍一增长（或换编译器/加调试字符串）就会
     * 压进 trapframe 槽 8/9，把 next_page/next_pid 等全局变量和用户
     * 寄存器互相覆盖，表现为随机 SIGSEGV、页分配器返回用户地址、
     * clone 子进程 PC 乱飞、iozone 在 exec 时内核异常。
     */
    . = 0x240000;
    .rodata : { *(.rodata .rodata.*) }
    .eh_frame : { *(.eh_frame .eh_frame.*) }
    .data : { *(.data .data.*) *(.sdata .sdata.*) }
    .got : { *(.got) *(.got.*) }
    __bss_start = .;
    .bss : { *(.bss .bss.*) *(.sbss .sbss.*) *(COMMON) }
    . = ALIGN(16);
    __bss_end = .;
    kernel_end = .;

    ASSERT(kernel_end <= 0x300000, "kernel BSS overlaps userbin at 0x300000")

    /* 内嵌用户 ELF：固定 3MB，避开 QEMU 的 boot_info(0-1MB) 和 FDT(1-2MB) */
    . = 0x300000;
    .userbin : { *(.userbin) }
    ASSERT(SIZEOF(.userbin) <= 0x10000, "embedded runner exceeds USERBIN_MAX")
}
