# 第 6 章进度记录（第 13–14 周）

- 记录日期：2026-12-01（第 13 周）；2026-12-02 追加第 14 周内容
- 目标：在已有前 6 章底座上，先拿下文件操作测例，再补内存管理和进程管理地基。
- 本周范围：**不碰 LoongArch，不做网络**。
- 约束：不抄袭、不引入外部实现，只在本目录现有代码上扩展。

## 当前进度快照（2026-12-02）

- 已实现系统调用：`open/openat`、`read`、`write`、`close`、`getdents64`、
  `getpid`、`getppid`、`brk`、`mmap`、`fork`、`sched_yield`，以及进程
  生命周期 `exit/exit_group`、`wait4`、`kill` 和极简信号
  `rt_sigaction/rt_sigreturn`（2026-12-03 补齐，见第十节）。
- 调度方式：定时器时间片轮转（100ms）+ 保留显式 `sched_yield`。
- 构建：`cd 06-Syscall && make`，GCC 10.2、`-march=rv64imafdc` 实测通过；
  已移除对 `/usr/lib/picolibc/...` 的本地路径依赖。
- 运行：QEMU virt + RustSBI，文件系统 / mm / 进程测试全部输出正常。
- 详细改动见第八节（brk/mmap、getpid/fork）和第九节（时间片轮转）。

## 一、当前状态：已跑通

在 QEMU（virt + RustSBI）上实测通过，五个系统调用的正常路径和错误路径
均有输出验证：

- `open/openat`：打开已有文件、`O_CREATE` 新建、`O_DIRECTORY` 限制、
  目录按可写方式打开返回 `-EISDIR`。
- `read`：顺序读取、读完再读返回 0、目录读取返回 `-EISDIR`。
- `write`：写入文件、`fd=1/2` 直接输出到串口。
- `close`：正常关闭、`fd 0/1/2` 允许关闭、非法 fd 返回 `-EBADF`。
- `getdents64`：根目录和子目录都能列出 `.`、`..` 及子项，
  记录格式为 `linux_dirent64`，支持分多次调用继续遍历。

## 二、本次改动清单

| 文件 | 状态 | 内容 |
|---|---|---|
| `include/fs.h` | 新增 | 文件系统接口、`O_*` 标志、errno、`struct linux_dirent64` |
| `src/fs.c` | 新增 | 内存文件系统实现（节点树、路径解析、fd 表、读写、目录遍历） |
| `include/syscall_id.h` | 修改 | 系统调用号改为 RISC-V Linux 标准编号 |
| `include/syscall_user.h` | 修改 | 声明全部文件操作用户态封装 |
| `src/syscall_user.c` | 修改 | 标准 ABI 的内联汇编 `ecall` + 各封装函数 |
| `src/syscall.c` | 修改 | 按 `a7` 分发到 `fs_*`，结果写回 `a0` |
| `src/main.c` | 修改 | 调用 `fs_init()`、`init_interrupt()`，新增完整测试任务 |
| `Makefile` | 修改 | `C_SRCS` 加入 `src/fs.c` |
| `Readme` | 修改 | 补充本章新增内容说明 |

未改动的关键文件：`src/process.c`、`src/context_switch.S`、`src/trapentry.S`
保持提交版本（见下面的“坑”）。

## 三、关键约定（下次改代码前务必先看）

1. **系统调用 ABI**：`a7` = 调用号，`a0~a5` = 参数，`a0` = 返回值。
2. **系统调用号**：`PutChar=1`、`openat/open=56`、`close=57`、
   `getdents64=61`、`read=63`、`write=64`、`sched_yield=124`。
3. **trapframe 不变量**：`pcb->trapframe->gpr.sp == (uintptr)pcb->trapframe`。
   用户态一开始 `sp` 就指向栈顶的 trapframe，进入 trap 时 `sscratch`
   与 `sp` 交换；破坏这个关系会导致第一次 `ecall` 后卡死。
4. **必须调用 `init_interrupt()`**：它设置 `stvec = trap_vector` 并开中断。
   漏掉它时内核能调度到进程，但第一次系统调用会跳到非法 `stvec` 卡死。
5. `syscall_user.h` 必须包含 `syscall_id.h` 和 `fs.h`，否则用户态封装编译失败。
6. 所有任务当前实际运行在 **U-mode**（trapframe->status 初始为 0），
   所以 `ecall` 的 cause 是 `UserEnvCall = 8`，不是 `SupervisorEnvCall`。

## 四、已知坑与排查经验

- 工作区里 `process.c` / `context_switch.S` 曾有一版重构（把 `gpr.sp` 改成对齐地址、
  `context_switch` 里加 `mv a0, sp`），破坏了第 3 条不变量，表现为调度到进程后无输出。
  **已还原为提交版本，不要重新引入。**
- 遗留的 `main.c` 曾删掉 `init_interrupt()`，是“调度后卡死”的根因。
- 工具链限制：GCC 10.2 下 `-march=rv64imafdc_zicsr` 会报 ABI 错误，
  Makefile 使用 `-march=rv64imafdc` 即可。
- `linker.ld` 不能 `#include "memlayout.h"`，工作区版本已改为直接写
  `ORIGIN = 0x80200000`。
- 观察输出建议用串口文件，见下方命令；直接管道接 `-nographic` 有时看不到输出。
- 堆页来自 QEMU 启动时的零初始化内存，trapframe 的 `status` 未显式初始化，
  目前依赖这一行为；后续如复用页面需要显式清零。

## 五、构建与验证

```bash
cd 06-Syscall
make

timeout --signal=KILL 6 qemu-system-riscv64 \
  -machine virt \
  -bios ./lib/rustsbi-qemu/rustsbi-qemu.bin \
  -kernel out/kernel.elf \
  -serial file:/tmp/qemu_serial.log \
  -display none

cat /tmp/qemu_serial.log
```

预期关键输出：

```
[1] open hello.txt -> 3
[2] read -> 36 bytes:
Hello XOS-C!
This is a memory file.
[5] openat create test.txt -> 3
[6] write -> 21
[9] read back -> 21 bytes: Hello XOS-C Syscall!
getdents on ".":
  name=. type=4 ...
  name=hello.txt type=8 ...
  name=docs type=4 ...
```

## 六、内存文件系统布局

`src/fs.c` 预置节点：

```
/                 (FS_DIR)
├── hello.txt     "Hello XOS-C!\nThis is a memory file.\n"
├── docs/         (FS_DIR)
│   └── about.txt "XOS-C file system demo.\n"
└── empty.txt     (空文件)
```

- 上限：`FS_MAX_NODES=16`、`FS_FILE_MAX=4096`、`FS_MAX_FDS=16`、`FS_NAME_MAX=32`。
- fd 从 3 开始分配；`0/1/2` 作为标准输入输出特殊处理。
- `cwd_node` 固定为根目录，`AT_FDCWD=-100`。
- `getdents64` 用 fd 的 `offset` 作为“下一条目录项索引”来支持续读。

## 七、下一步 / 未完成

- [ ] 提交当前改动（尚未 commit）。
- [ ] 如果评测要求直接跑 oscomp 官方 `basic` 测试 ELF，需要继续补：
  - ELF 加载器（把测试 ELF 映射到 0x1000 起并跳转）；
  - virtio-blk 驱动 + ext4（或 FAT）只读解析，用来提供真实磁盘上的测试程序；
  - `getdents64` 的 `d_off` 语义、目录项顺序等细节按官方测例补齐；
  - 可能需要独立的用户地址空间开关（`sstatus.SUM` 等）。
- [ ] 多进程同时读写时的 fd 表隔离：当前 fd 表是全局的，只有一个测试进程时够用。
- [ ] 补充 `open` 的 `O_TRUNC`、`O_APPEND` 等标志（按测例需要再实现）。

## 八、追加：brk / mmap 与 getpid / fork（2026-12-02）

本轮在文件系统调用之上补齐内存管理与进程管理的地基：

- **brk（214）**：进程首次调用时从全局 `brk_arena`（16MB）切走 2MB，
  `brk(0)` 返回当前 break，`brk(new)` 在该切片内移动 break，越界保持原值。
  典型 `malloc`/`sbrk` 测例可直接跑。
- **mmap（222）**：只支持 `MAP_PRIVATE | MAP_ANONYMOUS` 匿名映射，
  从全局 `mmap_arena`（8MB）按页 bump 分配并清零；忽略 addr 提示，
  不支持 `MAP_FIXED` 和文件映射。
- **getpid（172）**：直接返回 `current_pid`。
- **fork（220，同时兼容 clone 编号）**：分配新用户栈，整块复制父进程
  栈（含 trapframe），修正副本中指向父栈的寄存器与 frame pointer 链，
  子进程 `a0 = 0`，父进程拿到子进程 pid。

### 本轮改动

| 文件 | 内容 |
|---|---|
| `include/mm.h`、`src/mm.c` | 新增：brk/mmap 的极简实现与 PROT/MAP 常量 |
| `include/syscall_id.h` | 新增 getpid/brk/fork(clone)/mmap 编号 |
| `include/process.h` | pcb 增加 `brk_base/brk_cur/brk_limit`，声明 `fork_process` |
| `src/process.c` | 新增 `fork_process`、栈复制与指针重定位 |
| `src/syscall.c` | 分发 getpid/brk/fork/mmap，补充读取 a4/a5 |
| `src/syscall_user.c` | 新增四个用户态封装；`user_printf` 支持 `%c` |
| `src/main.c` | 调用 `mm_init()`，新增 mm 与进程测试 |
| `src/trapentry.S` | **修正 `procrets` 中 sscratch 的设置顺序** |
| `Makefile` | `C_SRCS` 加入 `src/mm.c` |

### 关键坑：fork 后第一次系统调用会重新 fork

原 `procrets` 是 `restore_all` 之后才 `csrw sscratch, sp`，此时 sp 已经是
用户栈指针。第一次进入进程时用户 sp 恰好等于 trapframe，所以文件系统
测例一直没暴露问题；但 fork 出来的子进程是在栈中间恢复的，sscratch 被
设成了普通用户栈地址，下一次 `ecall` 的 `csrrw sp, sscratch, sp` 会把
trapframe 写到用户栈上，而内核仍去读旧的 trapframe（a7 还是 fork 的编号），
表现为子进程再次执行 fork。

修正方法与 `__trapret` 一致：**在 `restore_all` 之前**让 sscratch 指向
trapframe。修改后子进程能正常从 fork 返回 0。

### 实测输出（QEMU virt + RustSBI）

```
--- Start testing memory management! ---
[mm] brk(0) -> 0x0000000080a27ae0
[mm] brk(+4096) -> 0x0000000080a28ae0 (want 0x0000000080a28ae0)
[mm] heap rw ok: A.Z
[mm] brk(shrink) -> 0x0000000080a27ae0
[mm] mmap 8192 -> 0x0000000080228000
[mm] mmap rw ok: M.P

--- Start testing process syscalls! ---
[proc] getpid -> 1
Process 2 forked from 1
[proc] parent: fork() = 2, getpid() = 1
...
[proc] child: fork() = 0, getpid() = 2
...
[proc] parent: after yield
--- All tests finished! ---
```

### 已知限制 / 后续

- 没有页表，brk/mmap 返回的是内核 `.bss` 里的物理地址，用户与内核共享
  地址空间；fork 的堆、全局变量、fd 表也都是共享的。
- fork 只重定位了栈上的指针，`malloc` 堆里的绝对指针在 fork 后仍指向
  同一份堆（与无 MMU 的共享语义一致）。真正隔离需要页表 + COW。
- 尚未实现 `exit` / `wait` / `clone` 的参数语义；fork 子进程目前只能靠
  自己不再 yield 来“退出”调度。
- `brk_arena` 每个进程 2MB、最多 8 个独立堆；若官方测例需要更大堆，
  调大 `USER_HEAP_PER_PROC` 或改成按页惰性映射。
- fd 表仍是全局的，多进程同时打开文件会互相影响。

## 九、时间片轮转调度（2026-12-02）

在原有协作式调度（只有 `sched_yield` 才切换）之上加入定时器抢占，
改成时间片轮转。

### 实现方式

1. **定时器来源**：RustSBI 0.4 声明兼容 SBI v2.0，legacy EID 0（set_timer）
   实测不生效；改用 SBI v0.2 TIME 扩展：
   - EID `0x54494D45`，FID 0，`a0 = 绝对时间`
   - 时间从 `rdtime`（`r_time()`）读取，QEMU virt 频率 10MHz
2. **时间片**：`TIMER_INTERVAL = 1,000,000` ticks ≈ 100ms（`src/trap.c`）。
3. **中断使能策略**：
   - `sie.STIE = 1`（`kernel_trap_init`）；
   - **S-mode 永远保持 `sstatus.SIE = 0`**。用户态通过任务的
     `trapframe->status = SSTATUS_SPIE`，在 `sret` 时自动打开中断；
   - idle 的 status 保持 0，保证调度器本身不会被时间片递归抢占。
4. **中断处理**：`handle_interrupt()` 收到 `SupervisorTimer` 时：
   - 先 `sbi_set_timer(r_time() + TIMER_INTERVAL)` 重装定时器，避免 STIP
     一直 pending 导致中断风暴；
   - 再 `yield()` 触发轮转。
5. **调度器**：删除 `exclude_idle_pid`，改为轮转游标：
   - 每次从上次选中 pid 的下一个开始扫描；
   - 扫描 `MAX_PROCESSES - 1` 个用户槽位，最后一轮自然绕回自己；
   - 单进程时会被自己再次选中，不会出现 “No ready processes found” 空转；
   - pid 0（idle）不参与轮转。
6. **调试开关**：`src/process.c` 中 `SCHED_DEBUG`，默认 0；置 1 时打印
   每次进程切换。编译时可加 `-DSCHED_DEBUG=1`。

### 实测

- 10ms 时间片调试运行 3 秒：569 次切换，单进程阶段可见
  `1 -> idle -> 1`，fork 后可见 `1 / 2` 交替。
- 100ms 时间片调试运行 5 秒：103 行切换日志，约 20 次/秒。
- 默认关闭日志后，原有文件系统 / mm / 进程测试输出保持不变，
  无 `Exception` 或中断风暴。

### 注意事项

- trap handler 仍然运行在用户栈上；时间片可能在用户栈较深的位置打断，
  没有独立内核栈和 guard page，深栈用户程序存在踩到相邻物理页的风险。
- 多进程同时打印时，输出可能在字符/行之间交错；对精确输出比对的测例
  需要注意。
- `exit` / 阻塞态已在第十节补齐；现在“无就绪进程”只会在父子都阻塞时短暂出现。
- `06-Syscall/Makefile` 已统一为 `-march=rv64imafdc`；GCC 10.2 下
  默认 `make` 可直接构建，不需要再覆盖 CFLAGS。

## 十、进程生命周期与极简信号（2026-12-03）

本轮把“进程能创建但退不出去、等不回来”补齐成最小闭环，并为省赛
进程/信号测例留出接口。

### 新增系统调用（RISC-V Linux 编号）

| 调用 | 编号 | 语义 |
|---|---|---|
| exit / exit_group | 93 / 94 | 当前进程变僵尸，唤醒父进程，切回调度器 |
| wait4 | 260 | 回收僵尸子进程；无僵尸时父进程 BLOCKED；支持 `WNOHANG`、`pid<=0` |
| kill | 129 | `sig=0` 做存在性检查；有 handler 则投递；否则目标变僵尸（SIGKILL 不可忽略） |
| getppid | 173 | 返回 `parent_pid` |
| rt_sigaction | 134 | 只保存 handler，忽略 mask/flags |
| rt_sigreturn | 139 | 从 `pcb->saved_tf` 恢复现场 |

### 关键实现

- 进程表增加 `PROC_FREE` / `PROC_ZOMBIE`；槽位改为扫描复用，pid 单调递增，
  不再把 pid 当数组下标。
- `exit_process()`：编码 wait 状态（正常退出 `code<<8`，信号退出为信号号）、
  把活子进程过继给 idle、直接回收已僵尸子进程、唤醒阻塞的父进程，
  然后切回 idle 且不再返回用户态。
- `wait_process()`：扫描僵尸子进程 → 有则 `free_proc()`（释放 2 页用户栈并
  清空槽位）；无子进程返回 `-ECHILD`；否则父进程 `PROC_BLOCKED` 并 `yield()`。
- 修掉调度器两处“复活”逻辑：只有 `PROC_RUNNING` 的进程才会在切换时变回
  `PROC_READY`，否则僵尸/阻塞进程会被重新调度。
- 信号投递：保存完整 trapframe 到 `pcb->saved_tf`，`epc=handler`，
  `ra=sigreturn_trampoline`。**不能只改 `ra=epc`**：ecall 所在的 C 函数依赖
  原 ra 返回，覆盖后会在 epilogue `ret` 自跳，并把 sp 一路抬高直到 RAM 末尾。
- `sigreturn_trampoline` 放在 `.text`（U-mode 可执行），执行 `ecall(139)`；
  内核整块恢复 `saved_tf`，`a0` 不再被 syscall 出口覆盖。
- 构建清理：删除 `-I/usr/lib/picolibc/...`、`<stdlib.h>`、`<unistd.h>`，
  只保留 GCC 自带 freestanding 头文件；`trap.h` 去掉对 `defs.h` 的反向依赖，
  避免 `process.h` 里内嵌 `struct trapframe` 时出现循环包含。

### 实测（QEMU virt + RustSBI）

```
[proc] getpid -> 1, getppid -> 0
[proc] child: fork() = 0, getpid() = 2, getppid() = 1
[proc] waitpid(2) -> 2, status=0x2a00 exit=42
[kill] target=3, kill(SIGTERM) -> 0
[kill] waitpid -> 3, status=0xf
[sig] handler running, sig=10
[sig] back from handler, sig_seen=10
[sig] child waitpid -> 4, status=0x1e00 exit=30
[loop] fork/wait x40 done (i=40)
--- All tests finished! ---
```

- 40 次 `fork/wait` 远超 16 个进程槽位，全部成功，说明槽位和用户栈都在回收。
- 全量回归无 `Exception`。

### 已知限制

- 信号只保存一个 handler，没有 signal mask、嵌套信号、`SA_RESTART`；
  handler 必须正常 return（走 trampoline）。
- `wait4` 的 rusage 未填；`pid<-1`（进程组）按“任意子进程”处理。
- 无页表，fork 出的进程仍共享 text/data/brk heap；fd 表仍是全局的。
- 孤儿进程过继给 idle 后不会被回收，特殊测例可能积累僵尸。

## 十一、能力域自评（待与评测口径核对）

| 能力域 | 现状 | 自评 |
|---|---|---|
| 文件系统 | 内存 FS，open/read/write/close/getdents 正常/错误路径 | 2（完整） |
| 进程管理 | fork/exit/wait4/kill/getpid/getppid + 僵尸回收 | 1（基础） |
| 内存管理 | brk/mmap 匿名映射，无页表/COW | 1 |
| 双架构 | 本仓库历史中没有任何 LoongArch 代码 | 0（未启动） |

> LoongArch 不是“同步 C 文件”就能补的：需要先有可启动的 LA trap/SBI 底座。
> 当前 `git log` 的提交信息虽写了“双架构”，但 01–06 目录和所有历史树里
> 都没有 la 代码。

## 十二、初赛提交口径适配（2026-12-03）

按官方提交说明做的硬性适配，详见根目录 `SUBMISSION.md`：

- 根 `Makefile` 的 `make all` 现在产出 `kernel-rv` 和 `kernel-la`；
  无 `la/` 时生成占位 `kernel-la`，避免拖累 RV。
- 本地运行改为评测同款 `-bios default`（QEMU 自带 OpenSBI），
  不再依赖仓库内的 RustSBI 固件二进制。
- SBI 控制台优先 DBCN、关机优先 SRST，老固件自动回退 legacy；
  解决新 QEMU/OpenSBI 可能不支持 legacy 调用的风险。
- 自测结束后主动 `shutdown()`，避免评测机等待超时。
- 已从 git 索引移除 5 个 RustSBI 固件和所有 `*/out/` 构建产物，
  并加入 `.gitignore`，满足“不提交二进制”的要求。

**仍未实现**：virtio-blk、EXT4 只读解析、ELF loader、Sv39 页表、
`xxxx_testcode.sh` 调度器、OS COMP TEST GROUP 标记、LoongArch 底座。
在这些补齐之前，官方磁盘上的测试点无法运行，得分仍为 0。

## 十三、12-04 评测 0 分根因与修复

### 根因

`测评记录.md` 的首次评测（12-04 09:22）41 秒跑完、四列全 0。本地复现后确认：

- 评测机用 `-drive file=...,if=virtio` 挂载测试盘时，QEMU virt 实际创建的是
  **virtio-blk-pci**（00:01.0，1af4:1001），BAR 由 guest 自行分配；
- 旧驱动只扫描 virtio-mmio（0x10001000 起的 8 个槽位），于是打印
  `virtio-blk: no block device`；
- `ext4_init()` 随之失败，`runner_has_tests()` 返回 0，内核回退到内置自测，
  打印完自测就关机——**没有任何官方测例输出**，评测方自然全判 0。
  41 秒 ≈ 11 个测试组 × 4 种配置各自启动一次自测后关机。

### 已修复

| 类别 | 改动 |
|---|---|
| 磁盘 | `virtio.c` 新增 **virtio-pci** 传输层：PCIe ECAM 枚举、BAR0/4 sizing 与分配、modern virtio-pci capability（common/notify/device）、队列 enable；mmio 路径保留 |
| 分页 | `vm.c` 把 PCIe MMIO 窗口 0x40000000 恒等映射进内核页表；用户页池扩到 64MB |
| 用户堆 | `mm.c` 重写：brk/mmap 通过 `vm_alloc_user_pages + vm_map_page` 返回**真正映射进用户页表**的 VA。旧实现返回内核 .bss 物理地址，U-mode 写入触发 store page fault，被 trap handler 静默 `epc+=4` 跳过 |
| 初始栈 | `elf.c` 构造 argc/argv/envp/auxv（AT_PHDR/PHENT/PHNUM/PAGESZ/ENTRY/RANDOM/EXECFN 等），栈扩到 1MB；PT_INTERP 明确报 `-2` |
| fd 表 | 从全局改为**每进程**（pcb->fds），fork 复制并维护管道引用计数，exit 关闭 |
| 系统调用 | 新增 getcwd/chdir/mkdirat/unlinkat/lseek/dup/dup3/fcntl/pipe2/fstat/newfstatat/ioctl/mount/umount2/execve/munmap/mprotect/uname/gettimeofday/clock_gettime/nanosleep/times/getuid..gettid/set_tid_address/prlimit64/getrandom 等 |
| 文件语义 | O_TRUNC/O_APPEND/O_EXCL、读写权限检查、管道读写（空/满时 yield）、getdents 的 d_off |
| 脚本 | runner 支持 `;`/`&&` 拆命令、`cd` 虚拟 cwd、引号参数、把整条命令作为 argv 传给 ELF（`busybox ls` 这类） |

### 本地验证

自建 ext4 镜像（`mkfs.ext4` + `debugfs write`）覆盖 basic 组测点，
在三种挂盘方式下均通过：

```
-drive ...,if=virtio                       # PCI，修复前失败
-device virtio-blk-device,drive=hd0        # MMIO
（无盘）                                     # 回退内置自测，无回归
```

综合测例输出（节选）：

```
[stack] argc=3 argv0=./utest2 argv1=alpha
[OK] auxv AT_PAGESZ=4096
[OK] chdir docs / getcwd / read in docs dir
[OK] mkdir / getdents / rmdir
[OK] creat / write / lseek / read / fstat
[OK] dup / pipe2 / uname / gettimeofday / times / nanosleep
[OK] mmap rw / munmap
[OK] fork/wait exit=7
[OK] clone thread exit=11
```

### 仍未打通（下一优先级）

1. **动态链接**：basic 的 glibc 版本是 PT_INTERP 动态 ELF，目前直接报错；
   需要加载 ld.so、从磁盘读 libc.so、支持文件-backed mmap。
2. **文件系统仍是内存 FS**：`open/read/write` 不落 ext4。basic 自包含测例可以，
   但 busybox/lua 需要读写磁盘上的文件，需要 ext4 只读层 + 可写 overlay。
3. **脚本子集有限**：重定向 `>`、管道 `|`、`for` 循环尚未实现；
   busybox 测试依赖这些语法。
4. **LoongArch**：仍无 `la/`，`kernel-la` 是 RV ELF 占位，LA 四列结构性地为 0。
