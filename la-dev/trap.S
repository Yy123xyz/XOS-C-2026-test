/*
 * LoongArch 异常/中断入口。
 *
 * 用 CSR.SAVE2 保存进入前的 $tp，并把它换成内核的 trap_ctx 指针：
 *   csrwr $tp, SAVE2   // SAVE2 预置为 &trap_ctx
 * 这样无论 trap 来自内核（tp=&trap_ctx）还是用户（tp=TLS），
 * 出口再做一次同样的交换即可恢复。
 */

    .section .text.trap, "ax"
    .align 12
    .globl _trap_entry
_trap_entry:
    csrwr $tp, 0x32            /* tp = &tf (SAVE2), SAVE2 = 被打断的 tp */
    st.d $t0, $tp, 96          /* 先保存原 t0，再用它记录 tp */
    st.d $t1, $tp, 104         /* t1 马上会被 csrxchg 当 mask 用，先存 */
    csrrd $t0, 0x32
    st.d $t0, $tp, 16          /* tf[2] = 被打断的 tp */

    /* 内核处理 trap 时切回 DA（DA=1,PG=0），不再依赖内核 TLB */
    li.d $t0, 0x8
    li.d $t1, 0x18
    csrxchg $t0, $t1, 0x0

    st.d $ra, $tp, 8
    st.d $sp, $tp, 24
    st.d $a0, $tp, 32
    st.d $a1, $tp, 40
    st.d $a2, $tp, 48
    st.d $a3, $tp, 56
    st.d $a4, $tp, 64
    st.d $a5, $tp, 72
    st.d $a6, $tp, 80
    st.d $a7, $tp, 88
    st.d $t2, $tp, 112
    st.d $t3, $tp, 120
    st.d $t4, $tp, 128
    st.d $t5, $tp, 136
    st.d $t6, $tp, 144
    st.d $t7, $tp, 152
    st.d $t8, $tp, 160
    st.d $r21, $tp, 168
    st.d $fp, $tp, 176
    st.d $s0, $tp, 184
    st.d $s1, $tp, 192
    st.d $s2, $tp, 200
    st.d $s3, $tp, 208
    st.d $s4, $tp, 216
    st.d $s5, $tp, 224
    st.d $s6, $tp, 232
    st.d $s7, $tp, 240
    st.d $s8, $tp, 248

    csrrd $t0, 0x6            /* ERA */
    st.d $t0, $tp, 256
    csrrd $t0, 0x1            /* PRMD */
    st.d $t0, $tp, 264
    csrrd $t0, 0x5            /* ESTAT */
    st.d $t0, $tp, 272
    csrrd $t0, 0x7            /* BADV */
    st.d $t0, $tp, 280

    /* trap 可能来自用户态：$sp 是用户虚拟地址，而入口在 DA 模式
     * 下只能访问物理地址，必须切到内核 trap 栈再调 C。 */
    li.d $t0, 0x228000
    move $sp, $t0

    bl la_trap_c

    /* 调度器可能把我们切到别的进程：先以 SAVE1 选定要返回的 tf，
     * 再从这个 tf 恢复 ERA/PRMD/GPR，否则 ertn 会回到旧进程。 */
    csrrd $tp, 0x31

    ld.d $t0, $tp, 256
    csrwr $t0, 0x6            /* ERA */
    ld.d $t0, $tp, 264
    csrwr $t0, 0x1            /* PRMD */

    ld.d $ra, $tp, 8
    ld.d $sp, $tp, 24
    ld.d $a0, $tp, 32
    ld.d $a1, $tp, 40
    ld.d $a2, $tp, 48
    ld.d $a3, $tp, 56
    ld.d $a4, $tp, 64
    ld.d $a5, $tp, 72
    ld.d $a6, $tp, 80
    ld.d $a7, $tp, 88
    ld.d $t1, $tp, 104
    ld.d $t2, $tp, 112
    ld.d $t3, $tp, 120
    ld.d $t4, $tp, 128
    ld.d $t5, $tp, 136
    ld.d $t6, $tp, 144
    ld.d $t7, $tp, 152
    ld.d $t8, $tp, 160
    ld.d $r21, $tp, 168
    ld.d $fp, $tp, 176
    ld.d $s0, $tp, 184
    ld.d $s1, $tp, 192
    ld.d $s2, $tp, 200
    ld.d $s3, $tp, 208
    ld.d $s4, $tp, 216
    ld.d $s5, $tp, 224
    ld.d $s6, $tp, 232
    ld.d $s7, $tp, 240
    ld.d $s8, $tp, 248

    /* 按保存的 PPLV 决定返回模式：用户 PG=1/DA=0，内核 DA=1/PG=0。
     * （QEMU 的 PRMD 只保存 PLV/IE，不含 DA/PG。） */
    ld.d $t0, $tp, 264
    andi $t0, $t0, 0x3
    bnez $t0, 1f
    li.d $t0, 0x8
    b 2f
1:
    li.d $t0, 0x10
2:
    li.d $t1, 0x18
    csrxchg $t0, $t1, 0x0
    ld.d $t0, $tp, 96
    ld.d $t1, $tp, 104

    csrwr $tp, 0x32           /* SAVE2 = &tf，tp = 旧的 SAVE2 */
    csrrd $tp, 0x31           /* tp = &tf */
    ld.d $tp, $tp, 16         /* tp = 该进程保存的用户 tp */
    ertn

/*
 * TLB refill 入口：QEMU/硬件不做页表遍历，miss 时跳到 TLBRENTRY。
 * 我们在 C 里用普通 load 遍历自己的页表，填 TLBEHI/LO0/LO1 后
 * 执行 tlbfill。
 *   SAVE3 预置为 &refill_ctx，交换后 $tp 可用作基址。
 */
    .section .text.tlbr, "ax"
    .align 12
    .globl _tlbr_entry
_tlbr_entry:
    csrwr $tp, 0x33

    st.d $ra, $tp, 0
    st.d $sp, $tp, 8
    st.d $a0, $tp, 16
    st.d $a1, $tp, 24
    st.d $a2, $tp, 32
    st.d $a3, $tp, 40
    st.d $a4, $tp, 48
    st.d $a5, $tp, 56
    st.d $a6, $tp, 64
    st.d $a7, $tp, 72
    st.d $t0, $tp, 80
    st.d $t1, $tp, 88
    st.d $t2, $tp, 96
    st.d $t3, $tp, 104
    st.d $t4, $tp, 112
    st.d $t5, $tp, 120
    st.d $t6, $tp, 128
    st.d $t7, $tp, 136
    st.d $t8, $tp, 144

    li.d $t0, 0x22c000
    move $sp, $t0
    bl la_tlb_refill_c

    ld.d $sp, $tp, 8
    ld.d $ra, $tp, 0
    ld.d $a0, $tp, 16
    ld.d $a1, $tp, 24
    ld.d $a2, $tp, 32
    ld.d $a3, $tp, 40
    ld.d $a4, $tp, 48
    ld.d $a5, $tp, 56
    ld.d $a6, $tp, 64
    ld.d $a7, $tp, 72
    ld.d $t0, $tp, 80
    ld.d $t1, $tp, 88
    ld.d $t2, $tp, 96
    ld.d $t3, $tp, 104
    ld.d $t4, $tp, 112
    ld.d $t5, $tp, 120
    ld.d $t6, $tp, 128
    ld.d $t7, $tp, 136
    ld.d $t8, $tp, 144

    csrwr $tp, 0x33
    ertn
