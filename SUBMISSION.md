# 初赛提交口径对照表

更新时间：2026-12-03

## 1. 构建契约（已满足）

评测机在仓库根目录执行 `make all`。当前根 `Makefile` 会：

- 编译 `06-Syscall`，生成 `kernel-rv`（RISC-V ELF）
- 如果存在 `la/Makefile`，编译并生成 `kernel-la`
- 如果 `la/` 还不存在，生成一个**占位** `kernel-la`（当前是 RV ELF 的副本），
  保证 RV 构建和评分不被缺失的 LA 目录拖累

本地验证：

```bash
make clean
make all
file kernel-rv kernel-la
```

运行方式与评测机一致（QEMU 自带 OpenSBI）：

```bash
qemu-system-riscv64 -machine virt -kernel kernel-rv -m 1G \
  -nographic -smp 1 -bios default -no-reboot
```

已验证：

- OpenSBI v0.9（本机 QEMU 6.2）下自测全部通过
- `-smp 4` 下正常启动
- 测试结束后通过 SBI SRST（或 legacy shutdown）主动关机，QEMU 退出码 0
- 控制台优先使用 SBI DBCN，老固件自动回退 legacy EID 1；
  shutdown 优先 SRST，回退 legacy EID 8

## 2. 官方要求逐项对照

| 要求 | 状态 | 说明 |
|---|---|---|
| 根目录 `Makefile`，`make all` 可编译 | ✅ | 已验证 |
| 生成 ELF 格式 `kernel-rv` | ✅ | 真实 RISC-V 内核 |
| 生成 ELF 格式 `kernel-la` | ⚠️ | 当前为占位文件；仓库没有 LoongArch 移植，LA 测试点会失败 |
| 第三方工具/库以源码提交，不提交二进制 | ✅ | 已从 git 索引移除 5 个 RustSBI 固件和所有 `*/out/` 构建产物；改用 `-bios default` |
| 隐藏目录过滤后仍可构建 | ✅ | 构建不依赖 `.cargo` 等隐藏目录 |
| 可选生成 `disk.img` | — | 当前不生成，也不需要辅助磁盘 |
| 启动后扫描 EXT4 磁盘 | ❌ | 没有 virtio-blk 驱动，也没有 EXT4 解析 |
| 依次运行 `xxxx_testcode.sh` 测试点 | ❌ | 没有脚本解析器和测试调度器 |
| 加载并运行磁盘上的 ELF 测试程序 | ❌ | 没有 ELF loader；没有 Sv39 页表，用户程序无法映射到低地址 VA |
| 输出 `##### OS COMP TEST GROUP ... #####` 标记 | ❌ | 没有测试运行器 |
| 所有测试点结束后关机 | ⚠️ | 自测结束后会关机；官方测试点尚未接入 |
| 避免评测超时 | ⚠️ | 已主动关机；磁盘/测试运行部分未实现 |

## 3. 剩余硬缺口（按优先级）

### P0：让官方测试点能跑起来

1. **virtio-mmio block 驱动**
   - 探测 MMIO 窗口（QEMU virt 从 `0x10001000` 开始）
   - 现代 virtio 1.0：status/feature/queue 协商、split virtqueue、
     `QueueNotify`、轮询 used ring
   - `virtio_blk_read(sector, buf)` / `virtio_blk_write(...)`

2. **EXT4 只读解析**
   - superblock（偏移 1024）、block size、inode size
   - block group descriptor、inode table
   - extent tree（`ext4_extent_header/idx/leaf`）
   - 目录项（`ext4_dir_entry_2`）遍历
   - 路径解析：至少能读 `/xxxx_testcode.sh` 和测试 ELF

3. **ELF64 加载 + 页表**
   - Sv39 三级页表，用户 VA → 物理页映射
   - 解析 `PT_LOAD`，按 `p_vaddr/p_memsz/p_filesz` 复制并清零 BSS
   - 建立用户栈、设置 `sepc/sp/sstatus`，`sret` 进 U-mode
   - 当前内核 `satp=0`，必须补这一层，测试 ELF 才能运行

4. **脚本 / 测试调度器**
   - 扫描根目录 `*_testcode.sh`
   - 按脚本顺序串行执行测试 ELF
   - 每个测试点前后输出：
     ```
     ##### OS COMP TEST GROUP START basic #####
     ##### OS COMP TEST GROUP END basic #####
     ```
   - 全部结束后调用 SBI shutdown

5. **补齐测试需要的 syscall**
   - 已有：open/read/write/close/getdents、getpid/getppid、brk/mmap、
     fork、exit/exit_group、wait4、kill、rt_sigaction/rt_sigreturn
   - 可能还需要：`uname`、`clock_gettime`、`gettimeofday`、`nanosleep`、
     `fstat`、`lseek`、`execve`、`clone` 参数语义、`tgkill` 等

### P1：LoongArch

- 当前仓库历史里没有任何 LA 代码。
- 需要先有可启动的 LA 底座（入口、UART/时钟、trap、链接脚本），
  再把 `fs.c/process.c/syscall.c/mm.c` 等架构无关代码搬过去。
- `la/Makefile` 约定输出 `la/out/kernel.elf`，根 Makefile 会自动使用。

### P2：其它

- `disk.img` 目前不需要；如果后续需要 rootfs，再在 `make all` 里生成。
- 多 hart：已验证 `-smp 4` 可以启动；当前只有 boot hart 进入内核。
- QEMU 9.2 的 OpenSBI 版本比本机新，SBI 调用已做 DBCN/SRST 兼容，
  但建议最终用评测同款 QEMU 9.2.1 再回归一次。

## 4. 结论

当前提交可以**稳定编译、启动、跑完自测并关机**，但**还不能执行官方
磁盘上的测试点**。在补齐 virtio-blk + EXT4 + ELF loader + 页表 +
测试调度器之前，官方测例得分为 0；进程/信号 syscall 的完善只有在
测试程序能加载之后才会转化为分数。
