/*
 * LoongArch 启动入口。
 * QEMU -kernel 直接跳到 ELF 入口，此时：
 *   - CRMD.DA=1（直接地址模式），PLV=0，IE=0
 *   - 没有固件、没有 SBI，栈/GP 都要自己设
 */
    .section .text.start, "ax", @progbits
    .globl _start
_start:
    /* 先给自己一个栈，C 代码之前必须 */
    la.local $sp, boot_stack_top

    /* 清 .bss（页表、PCB、堆都在里面，QEMU 不保证非零之外是 0） */
    la.local $t0, __bss_start
    la.local $t1, __bss_end
1:
    bgeu $t0, $t1, 2f
    st.d $zero, $t0, 0
    addi.d $t0, $t0, 8
    b 1b
2:
    bl la_main

3:
    b 3b
