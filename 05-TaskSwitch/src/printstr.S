    .section .text
    .global print_string_uart


print_string_uart:
    li t0, 0x10000000  # UART 基地址
1:
    lb t1, (a0)        # 读取字符
    beqz t1, 2f        # 如果字符为 0，结束打印
    sb t1, 0(t0)       # 发送字符到 UART
    addi a0, a0, 1     # 移动到下一个字符
    j 1b
2:
    ret


