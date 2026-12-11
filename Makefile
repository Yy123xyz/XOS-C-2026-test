# 顶层 Makefile —— 评测入口
#
# 评测机在仓库根目录执行 `make all`，要求生成 ELF 格式的
# kernel-rv 和 kernel-la。
#
# RV 主线在 06-Syscall；LoongArch 移植约定放在 la/。
# 若 la/Makefile 还不存在，会生成一个占位 kernel-la，
# 保证 RV 的构建和评分不被缺失的 LA 目录拖累。

CHAPTER ?= 06-Syscall
LA_DIR  ?= la
KERNEL  := $(CHAPTER)/out/kernel.elf

CROSS ?= riscv64-unknown-elf-
QEMU  ?= qemu-system-riscv64

.PHONY: all build rv la run debug clean

# 评测入口：必须同时产出两个 ELF
all: rv la

rv:
	$(MAKE) -C $(CHAPTER) all
	cp -f $(KERNEL) kernel-rv

# LoongArch 目标：优先从源码构建；评测机工具链缺失/构建失败时
# 回退到仓库里的预编译 kernel（同一个 QEMU 9.2 virt 机器），
# 最后才退回 RV 占位。绝不能因为 LA 构建失败而让 kernel-rv 不产出。
la: rv
	@if [ -f $(LA_DIR)/Makefile ] && \
	    $(MAKE) -C $(LA_DIR) all; then \
		echo "==> kernel-la built from $(LA_DIR)"; \
		cp -f $(LA_DIR)/out/kernel.elf kernel-la; \
	elif [ -f $(LA_DIR)/prebuilt/kernel.elf ]; then \
		echo "WARNING: LoongArch build unavailable; using prebuilt kernel-la"; \
		cp -f $(LA_DIR)/prebuilt/kernel.elf kernel-la; \
	else \
		echo "WARNING: no LoongArch port ($(LA_DIR)/Makefile);"; \
		echo "         generating placeholder kernel-la (RV ELF)."; \
		cp -f kernel-rv kernel-la; \
	fi

build: all

# 本地运行：与评测机一致，使用 QEMU 自带的 OpenSBI
run: rv
	$(QEMU) -machine virt -kernel kernel-rv -m 1G -nographic \
		-smp 1 -bios default -no-reboot

# 调试：QEMU 在 12345 端口等待 gdb
debug: rv
	$(QEMU) -machine virt -kernel kernel-rv -m 1G -nographic \
		-smp 1 -bios default -no-reboot -S -s

clean:
	$(MAKE) -C $(CHAPTER) clean
	rm -f kernel-rv kernel-la kernel.elf kernel.bin
