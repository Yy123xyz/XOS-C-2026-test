#ifndef EXT4_H
#define EXT4_H

#include "types.h"

/*
 * 极简 EXT4 只读解析：superblock / group descriptor / inode /
 * extent tree / 目录项。只支持 block size <= 4096、inode <= 256。
 */

#define EXT4_ROOT_INO       2
#define EXT4_NAME_MAX       255
#define EXT4_MAX_BLOCK_SIZE 4096
#define EXT4_MAX_INODE_SIZE 256

/* 目录项 file_type 数值与 ext4 一致 */
#define EXT4_FT_REG_FILE 1
#define EXT4_FT_DIR      2

/* 初始化，成功返回 0 */
int ext4_init(void);
int ext4_present(void);
uint32 ext4_block_size(void);

/*
 * 查找路径（支持 "a/b/c"，前导 '/' 可省略）。
 * 成功返回 0，并填 ino/type/size；type 用 EXT4_FT_*。
 */
int ext4_lookup(const char *path, uint32 *ino, uint8 *type, uint64 *size);

/* 读取 inode 数据，返回实际读取字节数，失败 -1 */
int ext4_read(uint32 ino, uint64 offset, void *buf, uint32 len);

/* 目录遍历；cb 返回非 0 时提前停止并返回该值 */
typedef int (*ext4_dir_cb)(const char *name, uint32 ino, uint8 type, void *arg);
int ext4_iterate_dir(uint32 ino, ext4_dir_cb cb, void *arg);

/* 便捷接口：读整个文件到 buf */
int ext4_read_file(const char *path, void *buf, uint32 maxlen, uint32 *outlen);

#endif /* EXT4_H */
