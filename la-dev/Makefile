# LoongArch 移植（开发中）。只有这里能构建出 kernel.elf 之后，
# 才会把目录改名为 la/ 并接入顶层 Makefile 的 la 目标。
TOOLPREFIX ?= /opt/loongson-gnu-toolchain-8.3-x86_64-loongarch64-linux-gnu-rc1.4/bin/loongarch64-linux-gnu-
CC  = $(TOOLPREFIX)gcc
LD  = $(TOOLPREFIX)ld
OBJCOPY = $(TOOLPREFIX)objcopy

BUILDDIR = out
C_SRCS  = src/main.c src/trap.c
AS_SRCS = boot.S trap.S
OBJS = $(addprefix $(BUILDDIR)/, $(addsuffix .o, $(basename $(C_SRCS) $(AS_SRCS))))

BASE ?= 0x200000

CFLAGS  = -march=loongarch64 -mabi=lp64d -mcmodel=normal
CFLAGS += -Wall -Werror -O -fno-omit-frame-pointer -ggdb
CFLAGS += -ffreestanding -fno-builtin -fno-pic -nostdlib
CFLAGS += -Iinclude -Wno-unused-variable

all: $(BUILDDIR)/kernel.elf

$(BUILDDIR)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILDDIR)/%.o: %.S
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILDDIR)/kernel.elf: $(OBJS) linker.ld
	$(LD) --defsym=__base=$(BASE) -T linker.ld -nostdlib -o $@ $(OBJS)

clean:
	rm -rf $(BUILDDIR)
