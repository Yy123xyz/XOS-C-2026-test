RISCV_TOOLCHAIN = riscv64-unknown-elf-
CC = $(RISCV_TOOLCHAIN)gcc
AS = $(RISCV_TOOLCHAIN)gcc
LD = $(RISCV_TOOLCHAIN)gcc
OBJCOPY = $(RISCV_TOOLCHAIN)objcopy

# 确保启用了 zicsr 扩展
CFLAGS = -march=rv64imac -mabi=lp64 -nostdlib -fno-builtin -Wall -Werror -O2
ASFLAGS = -march=rv64imac -mabi=lp64 -nostdlib -fno-builtin -Wall -Werror -O2 -march=rv64imafdc_zicsr
LDFLAGS = -T linker.ld -march=rv64imac -mabi=lp64 -nostdlib -fno-builtin -Wall -Werror -O2

# 定义构建目录
OUT_DIR = out

all: $(OUT_DIR)/bootloader.bin

$(OUT_DIR)/bootloader.bin: $(OUT_DIR)/boot.o
	$(LD) $(LDFLAGS) -o $(OUT_DIR)/bootloader.elf $(OUT_DIR)/boot.o
	$(OBJCOPY) -O binary $(OUT_DIR)/bootloader.elf $(OUT_DIR)/bootloader.bin

$(OUT_DIR)/boot.o: boot.S
	@mkdir -p $(OUT_DIR)
	$(AS) $(ASFLAGS) -c boot.S -o $(OUT_DIR)/boot.o

clean:
	rm -rf $(OUT_DIR)

run:
	qemu-system-riscv64 -machine virt -nographic -bios none -kernel $(OUT_DIR)/bootloader.bin -smp 4