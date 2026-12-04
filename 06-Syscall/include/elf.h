#ifndef ELF_H
#define ELF_H

#include "types.h"

/*
 * 从 EXT4 读取 ELF64 静态可执行文件，按 PT_LOAD 映射到用户地址空间，
 * 并建立带 argc/argv/envp/auxv 的初始用户栈。返回入口地址和初始 sp。
 *
 * argv/argc 为传给程序的参数（argv[0] 通常是程序名）；传 NULL/0 时
 * 退化为 argc=0。
 *
 * 限制：只支持 64 位小端、RISC-V (EM_RISCV=243)、ET_EXEC/ET_DYN；
 * 用户 VA 必须 < 1GB；动态链接（PT_INTERP）返回 -2。
 * 返回 0 成功，-1 加载失败，-2 动态 ELF 暂不支持。
 */
int elf_load_from_ext4(const char *path, char **argv, int argc,
                       uint64 *entry, uint64 *sp);

#endif /* ELF_H */
