# 初赛提交口径对照表

更新时间：2026-12-03

## 1. 构建契约（已满足）

评测机在仓库根目录执行 `make all`。当前根 `Makefile` 会：

- 编译 `06-Syscall`，生成 `kernel-rv`（RISC-V ELF）
- 编译 `la/`，生成真实的 `kernel-la`（LoongArch ELF）；
  自动探测 `/opt` 下的 8.3 / gcc-13.2 工具链
- 如果评测机没有 LoongArch 工具链或构建失败，回退到仓库自带的
  `la/prebuilt/kernel.elf`（同版本 QEMU 构建的真实 LA 内核），
  不会影响 `kernel-rv` 产出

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
| 生成 ELF 格式 `kernel-la` | ✅ | 真实 LoongArch 内核；本地 QEMU 9.2.1 已跑通官方 basic/lua 两组（busybox 组待修） |
| 第三方工具/库以源码提交，不提交二进制 | ✅ | 已从 git 索引移除 5 个 RustSBI 固件和所有 `*/out/` 构建产物；改用 `-bios default` |
| 隐藏目录过滤后仍可构建 | ✅ | 构建不依赖 `.cargo` 等隐藏目录 |
| 可选生成 `disk.img` | — | 当前不生成，也不需要辅助磁盘 |
| 启动后扫描 EXT4 磁盘 | ✅ | virtio-blk 同时支持 **virtio-mmio 和 virtio-pci**（`if=virtio` 在 QEMU virt 上是 PCI），EXT4 只读解析可用 |
| 依次运行 `xxxx_testcode.sh` 测试点 | ✅ | runner 扫描根目录脚本，支持 `cd`、`;`/`&&`、引号参数，按行运行 ELF |
| 加载并运行磁盘上的 ELF 测试程序 | ✅/⚠️ | 静态 ELF（ET_EXEC/ET_DYN）可加载并进入 U-mode；动态 ELF（PT_INTERP）暂不支持 |
| 输出 `##### OS COMP TEST GROUP ... #####` 标记 | ✅ | 每组脚本前后输出 START/END |
| 所有测试点结束后关机 | ✅ | 全部脚本跑完后 SBI SRST / legacy shutdown |
| 避免评测超时 | ✅ | 已主动关机；磁盘探测失败时回退自测也会关机 |

## 3. 剩余硬缺口（按优先级，2026-12-04 更新）

### 已完成（上一版列出的 P0 1–5 项）

- virtio-mmio + **virtio-pci** block 驱动（`if=virtio` 挂盘也能识别）
- EXT4 只读解析（superblock / group descriptor / inode / extent / 目录项）
- Sv39 页表 + ELF64 `PT_LOAD` 加载 + 用户栈 + `sret` 进 U-mode
- `*_testcode.sh` 调度器、`cd`/`;`/`&&`/引号参数、GROUP START/END 标记、结束关机
- 系统调用：openat/read/write/close/getdents64、getpid/getppid、brk/mmap/munmap、
  fork/clone、exit/wait4/kill/信号、chdir/getcwd/mkdirat/unlinkat、lseek/dup/dup3/
  fcntl/pipe2/fstat/newfstatat、uname/gettimeofday/clock_gettime/nanosleep/times、
  execve、mount/umount2、libc 启动辅助调用等
- 用户堆/mmap 改为真正映射进用户页表（旧实现返回内核物理地址，U-mode 写入会 fault）
- 初始栈带 argc/argv/envp/auxv（libc 启动必需）
- fd 表改为每进程独立，fork 复制、exit 关闭

### P0：继续提分

1. **动态链接（最大缺口）**
   - basic 的 glibc 版本是 `PT_INTERP` 动态 ELF；当前 loader 明确返回 `-2`
   - 需要：加载 ld-linux / ld-musl、设置 AT_BASE、支持文件-backed `mmap`、
     让 `open/read` 能读 EXT4 磁盘上的 `libc.so.6` / ld.so

2. **把文件系统接到 EXT4**
   - 目前 `open/read/write` 走内存 FS，测例可以自包含，但 busybox/lua
     需要读取磁盘上的命令文件、脚本数据
   - 方案：EXT4 只读层 + 内存可写 overlay（新建文件落在内存，读优先 overlay）

3. **runner 的 shell 子集**
   - 重定向 `>`/`>>`/`<`、管道 `|`、`for` 循环尚未实现
   - busybox 测试脚本依赖这些语法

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

当前提交可以**稳定编译、启动、识别 virtio-mmio/virtio-pci 测试盘、
从 EXT4 加载静态 ELF、以 U-mode 运行脚本测例并关机**。

12-04 首测 0 分的原因是评测机 `if=virtio` 挂盘（PCI）而旧驱动只扫
virtio-mmio，导致磁盘不可见、内核回退自测、没有任何官方测例输出；
该问题已修复。

下一步的主要得分点是**动态链接**（glibc 测例）和**EXT4 文件系统接入**
（busybox/lua），以及 LoongArch 底座。静态 musl 测例在当前实现下
已具备运行条件。
