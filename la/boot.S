/*
 * LoongArch 启动入口。
 * QEMU -kernel 直接跳到 ELF 入口（0x200000），CRMD.DA=1，PLV=0，IE=0。
 * 所有与汇编共享的内核数据结构都用固定物理地址，避开工具链的
 * 符号重定位问题。
 */
    .section .text.start, "ax", @progbits
    .globl _start
_start:
    li.d $sp, 0x240000

    /* QEMU 直接把 ELF 装进清零的 RAM，.bss 不需要再清 */
    /* $tp = trap_ctx；SAVE2/SAVE3 预置为内核指针，供入口交换 */
    li.d $tp, 0x218000
    li.d $t0, 0x218000
    li.d $t1, -1
    csrxchg $t0, $t1, 0x32
    li.d $t0, 0x218000       /* csrxchg 会把 t0 换成旧值，必须重装 */
    csrxchg $t0, $t1, 0x31
    li.d $t0, 0x21c000
    csrxchg $t0, $t1, 0x33

    /* STLB 页大小 = 4K：tlbfill 走 2048 项的组相联 STLB，
     * 而不是随机 MTLB（否则内核/用户页会互相踢） */
    li.d $t0, 12
    csrwr $t0, 0x1e

    /* EENTRY / TLBRENTRY 固定在链接脚本安排的 4K 对齐地址 */
    li.d $t0, 0x201000
    csrwr $t0, 0xc
    li.d $t0, 0x202000
    csrwr $t0, 0x88

    bl la_main
3:
    b 3b
