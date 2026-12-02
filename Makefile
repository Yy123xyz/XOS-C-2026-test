# 顶层 Makefile
#
# 评测平台会在提交目录根部执行 `make` / `make all`，所以这里必须提供
# all 目标。当前主线是第 6 章，构建工作委托给 06-Syscall。
#
# 构建完成后会把内核复制到仓库根目录的 kernel.elf / kernel.bin，
# 兼容“在根目录查找内核镜像”的评测脚本；原产物仍保留在
# 06-Syscall/out/kernel.elf。

CHAPTER   ?= 06-Syscall
BUILDDIR  := $(CHAPTER)/out
KERNEL    := $(BUILDDIR)/kernel.elf

ROOT_ELF  := kernel.elf
ROOT_BIN  := kernel.bin

CROSS     ?= riscv64-unknown-elf-
OBJCOPY   := $(CROSS)objcopy

QEMU       ?= qemu-system-riscv64
BOOTLOADER := $(CHAPTER)/lib/rustsbi-qemu/rustsbi-qemu.bin

.PHONY: all build run debug clean

# 平台默认入口
all: build

build:
	$(MAKE) -C $(CHAPTER) all
	cp -f $(KERNEL) $(ROOT_ELF)
	$(OBJCOPY) -O binary $(ROOT_ELF) $(ROOT_BIN)

# 本地运行（交互式串口）
run: build
	$(QEMU) -machine virt -bios $(BOOTLOADER) -kernel $(ROOT_ELF) -nographic

# 调试：QEMU 在 12345 端口等待 gdb
debug: build
	$(QEMU) -machine virt -bios $(BOOTLOADER) -kernel $(ROOT_ELF) \
	-nographic -S -s

clean:
	$(MAKE) -C $(CHAPTER) clean
	rm -f $(ROOT_ELF) $(ROOT_BIN)
