    .section .text.entry
    .global _start

_start:
    // 清空 BSS 段
    la t0, _bss_start       // t0 = _bss_start
    la t1, _bss_end         // t1 = _bss_end
    beq t0, t1, bss_done    // 如果 _bss_start == _bss_end，跳转到 bss_done

clear_bss:
    sd zero, 0(t0)          // 将 0 存储到 t0 指向的地址
    addi t0, t0, 8          // t0 += 8
    blt t0, t1, clear_bss   // 如果 t0 < t1，继续清空

bss_done:

    // 设置栈指针
    la sp, _stack_top       // sp = _stack_top

    // 调用 main 函数
    call main

    .section .bss.stack
    .globl _stack_bottom
_stack_bottom:
    .space 4096 * 16
    .globl _stack_top
_stack_top: