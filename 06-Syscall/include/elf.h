#ifndef ELF_H
#define ELF_H

#include "types.h"

/*
 * 从 EXT4 读取 ELF64 静态可执行文件，按 PT_LOAD 映射到用户地址空间，
 * 并建立用户栈。返回入口地址和初始 sp。
 *
 * 限制：只支持 64 位小端、RISC-V (EM_RISCV=243)、ET_EXEC/ET_DYN；
 * 用户 VA 必须 < 1GB；暂不处理动态链接。
 */
int elf_load_from_ext4(const char *path, uint64 *entry, uint64 *sp);

#endif /* ELF_H */
