# LoongArch 移植

现在已改名为 `la/` 并接入顶层 Makefile。为了保护 RV 构建：
- 顶层 `la` 目标在 `la/Makefile` 构建失败或工具链缺失时，会回退到
  `la/prebuilt/kernel.elf`（本地 QEMU 9.2.1 构建的真实 LA ELF）；
- 只有连预编译产物都没有时才退回 RV 占位，`make all` 不会因 LA 失败。

## 当前状态（2026-12-11）

- 官方 LoongArch 测试盘上的 **basic** 与 **lua** 两组已能在 LA 内核上跑通：
  - `user/runner.c` 是嵌进内核的最小用户态驱动，按官方 `run-all.sh`
    顺序 fork/exec `/glibc/basic/*` 和 `/glibc/*.lua`，输出格式与
    官方脚本一致（`Testing xxx :` / `testcase lua xxx success`）；
  - 跑完 1 号进程退出时通过 QEMU LoongArch virt 的 syscon
    （`0x100e001c` 写 `0x34`）关机，不会吃满平台超时；
  - 暂未接 busybox 组（静态 glibc busybox 在启动阶段还有问题）。

### TLB/低地址修复

- 官方 LA basic 测试链接在 `VA 0/0x1000`，refill 不能把所有低地址
  都当内核恒等映射：先查用户页表，未命中才 identity map 内核物理区；
- TLBR 入口在保存任何寄存器之前就切到 DA（DA=1/PG=0），C 里遍历
  页表；恢复完 GPR 后才切回 PG=1，避免 invltlb 之后的嵌套缺页；
- 只预填 TLBR 入口页 `0x202000` 一项（QEMU TLB 容量小，填多了会
  把入口页自己挤掉），每次 refill 结束再补一次。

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
make -C la
# 或试高地址
make -C la clean && make -C la BASE=0x9000000000200000

# 运行（需要 QEMU >= 7.1；Ubuntu 22.04 自带的 6.2 不支持 LoongArch）
~/qemu-la/bin/qemu-system-loongarch64 \
    -machine virt -kernel la/out/kernel.elf \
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
3. 物理内存、页表、用户 ELF ✅（静态 ELF + write/exit，含软件 TLB refill）
4. virtio-blk-pci + ext4 只读 + 从磁盘 exec ELF ✅
5. 进程/调度/fork/exec/wait ✅（信号待做）
6. 改名 `la/` 接入顶层 Makefile，跟着评测迭代

## 已知待确认

- QEMU loongarch virt 的 RAM 物理基址与 DMW 复位状态（决定 link base）；
- 定时器频率（QEMU virt 通常 100MHz，需用 CPUCFG 或实测确认）；
- 中断控制器：LA virt 用 EXTIOI + PCH-PIC，接 PCI virtio 时需要；
- 用户态信号的 sigcontext/ucontext 偏移（LA ABI 与 RV 完全不同）。


## 里程碑 3 踩到/解决的坑（2026-12-11）

- **QEMU 不做硬件页表遍历**：TLB miss 时抛 PIL/PIS/PIF 并把
  `TLBRERA.ISTLBR=1`，跳 `CSR.TLBRENTRY`（0x88），必须由软件
  `lddir/ldpte/tlbfill` 或自己遍历页表后 `tlbfill`。我们采用后者：
  `la_tlb_refill_c()` 在 DA 模式下用普通 load 遍历自己的三级页表，
  填 `TLBREHI/LO0/LO1` 后 `tlbfill`。
- **TLB 一项覆盖 8KB 奇偶页对**：LO0 是 `badv & ~0x1fff` 页，
  LO1 是 +0x1000，不是从 `badv & ~0xfff` 开始。
- **普通 `ertn` 只恢复 PLV/IE**，不会把 CRMD 从 DA=1/PG=0 切到
  分页模式。首次进入用户态借用 TLBR 的 ertn 路径：
  `TLBRERA=(entry&~3)|1; TLBRPRMD=PLV3|IE; ertn`，QEMU 会自动
  `CRMD.DA=0, PG=1`。
- **用户态异常进入内核时 CRMD.PG 保持 1**（只清 PLV/IE），所以
  trap 入口是在"开分页的 PLV0"下跑的：用户页表里必须能映射
  内核代码、固定数据区和 UART；`la_tlb_refill_c` 对
  `badv < 0x0f000000` 直接做 PLV0 恒等映射（内核物理区）。
- **老 LoongArch GCC 8.3 在自定义链接脚本下有符号重定位 bug**：
  `la.local`/GOT 取到的全局符号地址会偏几十到几百字节，
  导致 trap_ctx、栈、GOT 全错。解决办法：
  - 和汇编共享的数据结构全部用固定物理地址（la.h 里的
    `TRAP_CTX_ADDR` 等），不经过符号；
  - C 里只保留 static 全局；
  - 链接脚本里 `. = 0x201000` 这种赋值在 output section *内部*
    是相对节首的，必须在节外用绝对赋值（见 linker.ld）。
- **内存布局**：QEMU 把 boot_info 放 0-1MB、FDT 放 1-2MB，
  内核从 0x200000 开始；固定数据区 0x218000-0x230000；
  boot 栈 0x240000；内嵌用户 ELF 0x300000；PMM 从 0x400000。


## 里程碑 4（进行中）：virtio-blk-pci

已完成：
- PCIe ECAM 0x20000000 扫描、BAR 分配（64 位 BAR 低/高半分开处理）、
  使能 memory space + bus master；
- 解析 virtio modern PCI capabilities（common/notify/ISR/device），
  协商 VIRTIO_F_VERSION_1；
- queue 0（256 项）desc/avail/used + 请求/数据/状态页；
- `virtio_blk_read(sector, buf, count)`：读请求成功，
  从磁盘读到 ext4 超级块 magic 0xef53。

踩坑：
- 读数据描述符必须带 `VIRTQ_DESC_F_WRITE`，否则 QEMU 完成请求但
  不写数据（status=0、used 前进、数据全 0）。
- CAP 里 name/offset 是**非对齐的 32 位小端字段**，拼高位时要用
  `hi << (32 - 8*sh)`，不是 `hi << (32 - sh)`。
- 64 位 BAR 的基址要记在低半部分的索引上。

下一步：把 RV 的 ext4.c（读只读）接上 `virtio_blk_read`，再做
fs 路径/exec，最后 port process/scheduler/fork。


## 里程碑 4 完成：ext4 + 从磁盘 exec

- 直接复用 RV 的 `ext4.c`（507 行，架构无关），接上
  `virtio_blk_read`；`/hello.txt` 内容读取成功。
- 新增 `la_exec_ext4(path)`：不把整个 ELF 读进内核缓冲，而是
  读 ehdr/phdr 后按页 `ext4_read` 到新分配的物理页，省内存。
- 本地实测：`/bin/hello`（LA static ELF）从 ext4 加载并跑出
  "hello from LA user mode"。
- 内核 `.bss` 现在到 ~0x20c900，固定数据区仍在 0x218000 以上，
  不冲突。


## 里程碑 5（第一版）：进程、调度、fork/exec/wait

- 每进程 trapframe 放在固定区 0x218000 + i*0x200；CSR.SAVE1 指向
  当前 tf，trap 入口用 SAVE2 交换、退出以 SAVE1 为准恢复
  （调度器切换进程就是改 SAVE1/PGDL 并 invtlb）。
- 处理 trap 时把 CRMD 切到 DA（DA=1,PG=0），内核不再消耗 TLB；
  返回时按保存的 PRMD.PPLV 恢复：用户 PG=1/DA=0，内核 DA=1/PG=0。
- fork：遍历 3 级页表复制 PLV=3 的用户页；子进程 ERA+=4、a0=0。
- exec：从 ext4 按页加载新镜像，重写 tf（ERA/PRMD=0x17/SP）。
- wait：无可回收子进程时置 BLOCKED；子进程 exit 时直接填父进程
  tf 的 a0/status 并唤醒（父进程从 ecall 后继续）。
- 关键坑：
  - 普通 ertn 只恢复 PLV/IE，DA/PG 要自己按 PPLV 设；
  - PRMD 不保存 DA/PG（QEMU 只存 PLV/IE）；
  - proc_exit 调度后不能 idle，必须返回让 trap.S 用新 tf ertn；
  - trap.S 必须先按 SAVE1 选 tf，再写 ERA/PRMD，否则会回到旧进程。

串口实测：ptest fork 后子进程 exec /bin/hello 并退出，
父进程 wait4 返回后继续打印。

## 2026-12-11：向 busybox / glibc 用户态推进

- 已用 Loongson 工具链交叉编译出 **LA static busybox**（glibc，静态）。
- 内核侧已补齐：每进程 fd 表、ext4 openat/read/lseek/fstat/
  getdents64、brk、mmap、readv/writev、clock_gettime、getrandom、
  prlimit64、futex、sigaction/sigprocmask 等；exec 构造
  argc/argv/envp/auxv 初始栈（含 AT_PHDR/AT_ENTRY/AT_RANDOM）。
- 修了两个关键 bug：
  - trap 入口 t1 在保存前被 csrxchg 当 mask 用掉 → 用户 t1 每次
    trap 被写坏；
  - 初始栈的 16 字节对齐 padding 插到了 argc 和 argv 之间，
    glibc 把 padding 当 argv[0]。
- 现状：raw syscall 程序（fork/exec/wait、open/read）全部正常；
  **glibc static** 程序（含 busybox）在 `__ctype_init` 访问 TLS
  时崩溃，`_dl_phdr/_dl_phnum` 已正确（auxv 没问题），怀疑是
  老工具链静态 glibc 的 TLS/locale 初始化对启动环境有额外要求。
- 官方镜像的 glibc/musl 二进制基本都是**动态链接**（带 ld.so），
  所以下一步优先实现 **PT_INTERP**（加载解释器、AT_BASE/AT_ENTRY、
  把主程序的信息传给 ld.so），这也是拿 LA 分的必经之路。

## 2026-12-11：PT_INTERP 动态链接 + 动态 busybox 跑通 shell

- 从主程序 PT_INTERP 读解释器路径（如 /lib64/ld.so.1），从 ext4
  加载 ET_DYN 到固定基址 0x400000000，入口改为解释器入口；
  auxv 增加 AT_BASE，AT_ENTRY 指主程序入口、AT_PHDR 指主程序 phdr。
- fs 路径先做 "."/".." 规范化（ld.so 会 open
  "/usr/lib/../lib64/libc.so.6"）。
- mmap 页面统一可执行（ld.so 依赖 mprotect，而我们目前是空实现）。
- /bin/<applet> 不存在时 execve 回退到 /bin/busybox（argv[0] 保持
  applet 名），access/stat 对 /bin/* 返回存在。
- 本机实测：
  - 动态 helloworld 经 ld.so 输出 "dynamic hello from ld.so"；
  - 动态 busybox `sh -c "echo sh-ok; cat /hello.txt; ls /"`：
    echo 内建、cat 读 ext4 文件、ls 列目录都正常。

下一步：pipe2/dup/fcntl（管道与重定向）、可写内存 overlay
（O_CREAT/write，basic 和 busybox 组都需要）、信号投递（LA ucontext）。
