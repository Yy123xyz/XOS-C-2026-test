# LoongArch 移植（开发中）

**注意：这个目录叫 `la-dev/` 而不是 `la/`。**
顶层 Makefile 的 `la` 目标会在 `la/Makefile` 存在时执行它，一旦构建失败，
整个 `make all` 失败，连 `kernel-rv` 都不会生成。所以只有 LA 内核能稳定
构建、并且至少能启动之后，才把它改名为 `la/`。

## 已完成

### 1. hello + UART
### 2. EENTRY + 时钟中断 + 异常入口

- `$tp` 固定指向 `trap_ctx`（32 GPR + ERA/PRMD/ESTAT/BADV），
  `_trap_entry` 4K 对齐，保存/恢复全部通用寄存器后 `ertn`；
- 定时器 100ms（QEMU constant timer 的 TCFG 编码：bit[47:2]
  直接当 10ns 计数，写 `10000000` 而不是 `<<2`）；
- 中断里写 TICLR.bit0 清中断，每 10 次打印 `[tick] Ns`；
- `syscall 0` 的异常路径已验证（打印 a7 并 ERA+=4 继续）。

串口实测：

```
[XOS-C] LoongArch bring-up OK
[XOS-C] enabling timer trap...
[XOS-C] timer armed, idling
[syscall] a7=0x0000000000001234
[tick] 0x0000000000000001s
[tick] 0x0000000000000002s
```

> 本机运行要用 `-serial file:/tmp/ser.log -monitor none -display none`
> （`-nographic` 在管道/非 tty 环境下不会把 serial0 接到 stdio）。

## 最早的 bring-up 记录

- 用 `/opt/loongson-gnu-toolchain-8.3-.../loongarch64-linux-gnu-gcc`
  交叉编译，产出 `EM_LOONGARCH` 的 ELF；
- 启动入口 `boot.S`：设栈、清 bss、跳 C；
- `src/main.c`：初始化 NS16550（0x1fe001e0），打印
  `[XOS-C] LoongArch bring-up OK` 后死循环；
- 链接地址可用 `make BASE=...` 覆盖：
  - 默认 `0x200000`（QEMU `-kernel` 按 ELF p_paddr 加载并跳到 e_entry，
    LoongArch 复位在 DA 直址模式）；
  - 另一候选 `0x9000000000200000`（DMW 窗口，等 QEMU 实测确认）。

## 本地运行

```sh
# 构建（默认低地址）
make -C la-dev
# 或试高地址
make -C la-dev clean && make -C la-dev BASE=0x9000000000200000

# 运行（需要 QEMU >= 7.1；Ubuntu 22.04 自带的 6.2 不支持 LoongArch）
~/qemu-la/bin/qemu-system-loongarch64 \
    -machine virt -kernel la-dev/out/kernel.elf \
    -m 1G -nographic -smp 1 -no-reboot
```

预期串口输出：

```
[XOS-C] LoongArch bring-up OK
[XOS-C] UART 0x1fe001e0 alive, entering idle loop
```

如果 QEMU 没输出，先用高地址版本再试一次，并记录 QEMU 版本与现象。

## 与 RV 代码的复用关系

| 模块 | RV 文件 | LA 计划 |
|---|---|---|
| 启动 | kernel.S | 重写：无 SBI/OpenSBI，QEMU 直接跳 ELF 入口 |
| 串口 | sbi.c `console_putchar` | NS16550 @0x1fe001e0 轮询 |
| 异常入口 | trapentry.S | 重写：CSR.ERA/ESTAT/PRMD/CRMD，EENTRY 4K 对齐 |
| trap 逻辑 | trap.c | 复用主体，异常码映射改为 ESTAT.Ecode |
| 上下文切换 | context_switch.S | 重写：ra/sp/fp/s0-s8 |
| 定时器 | sbi_set_timer | TCFG/TVAL/TICLR one-shot；`rdtime.d` 读稳定计数器 |
| 页表 | vm.c | 重写为 LA 三级页表（PTE 位序不同）+ CSR.PGD/PGDH/ASID；mm/elf/process 的分配逻辑复用 |
| 磁盘 | virtio.c（MMIO） | virtio-pci：ECAM 0x20000000、BAR、PCI capability；avail/used ring 逻辑复用 |
| 系统调用 | syscall.c | 复用：LA 也用 asm-generic 调用号，a0-a5 参数、a7 号；信号 ucontext 布局要改 |
| ELF | elf.c | 复用：Machine=EM_LOONGARCH(258)，PT_INTERP 指向 LA 的 ld.so |
| FPU | fpr 保存 | EUEN.FPE + FCSR/fpr，trapframe 布局调整 |
| 网络 | 无 | 暂不做 |

## 里程碑

1. hello + UART ✅
2. EENTRY + 时钟中断 + 异常入口 ✅
3. 物理内存、页表（LA 三级页表 + CSR.PGD）、用户 ELF
4. virtio-pci 块设备 + ext4 只读
5. fork/exec/信号/wait4
6. 改名 `la/` 接入顶层 Makefile，跟着评测迭代

## 已知待确认

- QEMU loongarch virt 的 RAM 物理基址与 DMW 复位状态（决定 link base）；
- 定时器频率（QEMU virt 通常 100MHz，需用 CPUCFG 或实测确认）；
- 中断控制器：LA virt 用 EXTIOI + PCH-PIC，接 PCI virtio 时需要；
- 用户态信号的 sigcontext/ucontext 偏移（LA ABI 与 RV 完全不同）。
