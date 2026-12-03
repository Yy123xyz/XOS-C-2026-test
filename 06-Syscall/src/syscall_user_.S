.section .text
.global syscall_user_
syscall_user_:
    mv a7, a0
    mv a0, a1
    mv a1, a2
    mv a2, a3
    mv a3, a4
    mv a4, a5
    .word 0x00100073

/*
 * 信号处理函数的返回跳板：
 * 用户 handler 的 ra 被设到这里，handler return 后执行
 * rt_sigreturn，由内核恢复进入 handler 前的完整现场。
 * 内核任务用 ebreak；U-mode 测试 ELF 的 ecall 路径同样会进 syscall。
 */
.section .text
.global sigreturn_trampoline
sigreturn_trampoline:
    li a7, 139
    .word 0x00100073
    ret
