#ifndef VIRTIO_PCI_H
#define VIRTIO_PCI_H

#include "la.h"

#define PCI_ECAM_BASE  0x20000000UL
#define PCI_MMIO_BASE  0x40000000UL
#define PCI_MMIO_SIZE  0x40000000UL

/* PCI 配置空间 */
uint32 pci_read32(int bus, int dev, int fn, int off);
void pci_write32(int bus, int dev, int fn, int off, uint32 val);

/* 找 virtio-blk-pci 并初始化；成功返回 0 */
int virtio_blk_init(void);
int virtio_blk_present(void);

#define VIRTIO_SECTOR_SIZE 512
/* 读 count 个 512B 扇区到 buf（物理地址/恒等地址） */
int virtio_blk_read(uint64 sector, void *buf, uint32 count);

#endif
