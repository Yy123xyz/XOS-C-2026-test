/* LoongArch 版本的内存布局。
 * 初版直接用物理低地址 0x200000 加载（QEMU -kernel 按 ELF 的 p_paddr
 * 放置并跳到 e_entry；LoongArch 复位处于 DA 直址模式）。
 * 如果实测 QEMU 把内核放到 0x9000000000200000，只改 LOAD_ADDR 即可。
 */
OUTPUT_ARCH(loongarch)
ENTRY(_start)

SECTIONS
{
    /* 可用 --defsym=__base=... 覆盖；默认物理低地址 */
    . = DEFINED(__base) ? __base : 0x200000;

    .text : {
        *(.text.start)
        . = ALIGN(4096);
        *(.text.trap)
        *(.text .text.*)
    }

    .rodata : {
        *(.rodata .rodata.*)
    }

    .data : {
        *(.data .data.*)
    }

    . = ALIGN(8);
    __bss_start = .;
    .bss : {
        *(.bss .bss.*)
        *(COMMON)
    }
    . = ALIGN(16);
    __bss_end = .;

    . = ALIGN(16);
    . += 0x8000;                /* 32KB 启动栈 */
    boot_stack_top = .;

    kernel_end = .;
}
