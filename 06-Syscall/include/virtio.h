#ifndef VIRTIO_H
#define VIRTIO_H

#include "types.h"

/*
 * 极简 virtio-mmio block 驱动。
 *
 * 只实现现代 virtio 1.0 (MMIO version 2) + split virtqueue，
 * 单请求轮询模式，够用来读官方 EXT4 镜像。
 */

#define VIRTIO_SECTOR_SIZE 512

/* 初始化，找到 block 设备返回 0，否则 -1 */
int virtio_blk_init(void);

/* 是否已找到设备 */
int virtio_blk_present(void);

/* 磁盘容量（512 字节扇区数） */
uint64 virtio_blk_capacity(void);

/* 按扇区读写，成功返回 0，失败 -1 */
int virtio_blk_read(uint64 sector, void *buf, uint32 nsectors);
int virtio_blk_write(uint64 sector, const void *buf, uint32 nsectors);

#endif /* VIRTIO_H */
