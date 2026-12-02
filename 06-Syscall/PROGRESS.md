# 第 6 章进度记录（第 13 周）

- 记录日期：2026-12-01
- 目标：在已有前 6 章底座上，拿下 `open`、`read`、`write`、`close`、`getdents`
  这几个最基础的文件操作测例。
- 本周范围：**不碰 LoongArch，不做网络**。
- 约束：不抄袭、不引入外部实现，只在本目录现有代码上扩展。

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
