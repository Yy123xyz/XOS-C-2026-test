/*
 * LoongArch 异常/中断入口。
 *
 * 约定：内核态始终让 $tp 指向 trap_ctx（32 个 GPR + 4 个 CSR）。
 * 这样入口不需要额外 scratch 寄存器，就能保存所有通用寄存器。
 * 以后用户态进来时，再用 CSR.SAVE0 把 $tp 从用户值切到这里。
 */
    .section .text.trap, "ax"
    .align 12
    .globl _trap_entry
_trap_entry:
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
    st.d $t0, $tp, 96
    st.d $t1, $tp, 104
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

    bl la_trap_c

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
    ld.d $t0, $tp, 96
    ertn
