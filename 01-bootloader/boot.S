.section .text
.globl _start

_start:
    # 设置栈指针
    la sp, _stack_top

    # 读取 mhartid 寄存器，获取当前核心 ID
    csrr t0, mhartid

    # 检查是否为核心 0
    beqz t0, core0_entry

    la a0, start_message_other
    call print_string

    # 对于非核心 0，进入空循环
    1:
    j 1b

core0_entry:
    # 核心 0 的初始化代码

    # 初始化串口
    call init_uart

    # 打印启动信息
    la a0, start_message_0
    call print_string

    # 进入无限循环（模拟内核入口点）
    j infinite_loop

infinite_loop:
    j infinite_loop

    # 填充栈空间
    .section .bss
    .align 4
_stack_bottom:
    .space 4096
_stack_top:

    # 字符串常量
    .section .rodata
start_message_0:
    .asciz "RISC-V Bootloader: Core 0 Starting\n"
start_message_other:
    .asciz "RISC-V Bootloader: Core other Starting\n"

    # 串口初始化函数s
    .section .text
init_uart:
    # 假设 UART 基地址为 0x10000000
    li t0, 0x10000000
    li t1, 0x00000001
    sw t1, 0(t0)  # 设置 UART 使能位
    ret

    # 打印字符串函数
print_string:
    li t0, 0x10000000  # UART 基地址
1:
    lb t1, (a0)        # 读取字符
    beqz t1, 2f        # 如果字符为 0，结束打印
    sb t1, 0(t0)       # 发送字符到 UART
    addi a0, a0, 1     # 移动到下一个字符
    j 1b
2:
    ret