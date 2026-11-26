ENTRY(_start)

SECTIONS
{
    . = 0x80000000;  # 假设 bootloader 加载地址为 0x80000000

    .text :
    {
        *(.text)
    }

    .rodata :
    {
        *(.rodata)
    }

    .data :
    {
        *(.data)
    }

    .bss :
    {
        *(.bss)
        _stack_bottom = .;
        . += 4096;  # 栈大小为 4KB
        _stack_top = .;
    }
}