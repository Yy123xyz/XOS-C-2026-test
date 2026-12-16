# LoongArch 移植。顶层 `make all` 会调用这里产出 kernel-la；
# 评测机可能只有 gcc-13.2.0 工具链，所以按顺序探测多个安装路径。
.DEFAULT_GOAL := all

LA_TOOLCHAIN_DIRS := \
    /opt/loongson-gnu-toolchain-8.3-x86_64-loongarch64-linux-gnu-rc1.4/bin/ \
    /opt/gcc-13.2.0-loongarch64-linux-gnu/bin/ \
    /opt/loongarch64-linux-gnu/bin/

TOOLPREFIX ?= $(firstword $(foreach d,$(LA_TOOLCHAIN_DIRS),\
    $(if $(wildcard $(d)loongarch64-linux-gnu-gcc),$(d)loongarch64-linux-gnu-)))
ifeq ($(strip $(TOOLPREFIX)),)
$(error no loongarch64-linux-gnu toolchain found)
endif

CC  = $(TOOLPREFIX)gcc
LD  = $(TOOLPREFIX)ld
OBJCOPY = $(TOOLPREFIX)objcopy

BUILDDIR = out
C_SRCS  = src/main.c src/trap.c src/pmm.c src/vm.c src/virtio_pci.c src/ext4.c src/string.c src/proc.c src/fs_la.c
AS_SRCS = boot.S trap.S
OBJS = $(addprefix $(BUILDDIR)/, $(addsuffix .o, $(basename $(C_SRCS) $(AS_SRCS))))
USER_ELFS = user/hello user/ptest user/init user/runner
USER_ELF = user/runner
USER_OBJ = $(BUILDDIR)/userbin.o
OBJS += $(USER_OBJ)

$(USER_ELFS): %: %.c
	$(CC) -nostdlib -static -O1 -e _start -Wl,-z,max-page-size=0x1000 -o $@ $<

$(USER_OBJ): $(USER_ELF)
	$(OBJCOPY) -I binary -O elf64-loongarch -B loongarch64 --rename-section .data=.userbin $< $@

BASE ?= 0x200000

CFLAGS  = -march=loongarch64 -mabi=lp64d -mcmodel=normal
CFLAGS += -Wall -Werror -O -fno-omit-frame-pointer -ggdb
CFLAGS += -ffreestanding -fno-builtin -fno-pic -nostdlib
CFLAGS += -Iinclude -Wno-unused-variable
CFLAGS += -MMD -MP

all: $(BUILDDIR)/kernel.elf $(USER_ELFS)
-include $(OBJS:.o=.d)

$(BUILDDIR)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILDDIR)/%.o: %.S
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILDDIR)/kernel.elf: $(OBJS) linker.ld
	$(LD) --no-relax -T linker.ld -nostdlib -o $@ $(OBJS)

clean:
	rm -rf $(BUILDDIR)
