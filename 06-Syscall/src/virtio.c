#include "virtio.h"
#include "print.h"

/*
 * 极简 virtio-blk 驱动，支持两种传输层：
 *
 *   1. virtio-mmio：QEMU virt 的 8 个槽位（0x10001000 起）。
 *      - 评测/本地若用 `-device virtio-blk-device,drive=x0` 会走这里；
 *      - 同时兼容 legacy（version 1）和现代（version 2）。
 *
 *   2. virtio-pci：`-drive if=virtio` 在 QEMU virt 上实际创建的是
 *      virtio-blk-pci（00:01.0，1af4:1001，transitional）。
 *      旧版驱动只扫 MMIO，遇到这种挂法会报 “no block device”，
 *      整个磁盘测例链路直接失效。这里通过 PCIe ECAM 枚举设备、
 *      自己给 BAR4 分配 MMIO 地址，再用现代 virtio-pci capability
 *      访问 common/notify/device 配置区。
 *
 * 单请求轮询模式，够用来读官方 EXT4 镜像。
 */

#define VIRTIO_MMIO_BASE    0x10001000UL
#define VIRTIO_MMIO_STRIDE  0x1000UL
#define VIRTIO_MMIO_COUNT   8

#define VIRTIO_MMIO_MAGIC_VALUE 0x74726976
#define VIRTIO_VERSION_LEGACY   1
#define VIRTIO_VERSION_MODERN   2
#define VIRTIO_ID_BLOCK         2

/* 通用 MMIO 寄存器偏移 */
#define VIRTIO_MMIO_MAGIC           0x000
#define VIRTIO_MMIO_VERSION_REG     0x004
#define VIRTIO_MMIO_DEVICE_ID       0x008
#define VIRTIO_MMIO_DEVICE_FEATURES 0x010
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014
#define VIRTIO_MMIO_DRIVER_FEATURES 0x020
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024
#define VIRTIO_MMIO_QUEUE_SEL       0x030
#define VIRTIO_MMIO_QUEUE_NUM_MAX   0x034
#define VIRTIO_MMIO_QUEUE_NUM       0x038
#define VIRTIO_MMIO_QUEUE_NOTIFY    0x050
#define VIRTIO_MMIO_INTERRUPT_STATUS 0x060
#define VIRTIO_MMIO_INTERRUPT_ACK   0x064
#define VIRTIO_MMIO_STATUS          0x070
#define VIRTIO_MMIO_CONFIG          0x100

/* 现代 virtio-mmio 额外寄存器 */
#define VIRTIO_MMIO_QUEUE_READY     0x044
#define VIRTIO_MMIO_QUEUE_DESC_LOW  0x080
#define VIRTIO_MMIO_QUEUE_DESC_HIGH 0x084
#define VIRTIO_MMIO_QUEUE_AVAIL_LOW 0x090
#define VIRTIO_MMIO_QUEUE_AVAIL_HIGH 0x094
#define VIRTIO_MMIO_QUEUE_USED_LOW  0x0a0
#define VIRTIO_MMIO_QUEUE_USED_HIGH 0x0a4

/* legacy virtio-mmio 额外寄存器 */
#define VIRTIO_MMIO_GUEST_PAGE_SIZE 0x028
#define VIRTIO_MMIO_QUEUE_ALIGN     0x03c
#define VIRTIO_MMIO_QUEUE_PFN       0x040

/* device status */
#define VIRTIO_STATUS_ACKNOWLEDGE 1
#define VIRTIO_STATUS_DRIVER      2
#define VIRTIO_STATUS_DRIVER_OK   4
#define VIRTIO_STATUS_FEATURES_OK 8
#define VIRTIO_STATUS_FAILED      128

/* feature bits */
#define VIRTIO_F_VERSION_1 32

/* descriptor flags */
#define VRING_DESC_F_NEXT  1
#define VRING_DESC_F_WRITE 2

/* block request types */
#define VIRTIO_BLK_T_IN  0
#define VIRTIO_BLK_T_OUT 1

#define QUEUE_SIZE 8
#define VQ_MEM_SIZE 8192

/* ---- PCIe ECAM（QEMU virt） ---- */
#define PCI_ECAM_BASE   0x30000000UL
#define PCI_MMIO_BASE   0x40000000UL
#define PCI_MMIO_SIZE   0x00200000UL    /* 只映射前 2MB，BAR 分配在范围内 */

#define PCI_VENDOR_ID   0x00
#define PCI_DEVICE_ID   0x02
#define PCI_COMMAND     0x04
#define PCI_STATUS      0x06
#define PCI_REVISION    0x08
#define PCI_HEADER_TYPE 0x0e
#define PCI_BAR0        0x10
#define PCI_CAP_PTR     0x34

#define PCI_CMD_MEMORY_SPACE 0x0002
#define PCI_CMD_BUS_MASTER   0x0004

#define PCI_CAP_ID_VENDOR   0x09

/* virtio-pci capability cfg_type */
#define VIRTIO_PCI_CAP_COMMON_CFG 1
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2
#define VIRTIO_PCI_CAP_ISR_CFG    3
#define VIRTIO_PCI_CAP_DEVICE_CFG 4

/* virtio_pci_common_cfg 偏移 */
#define VPCI_DEV_FEATURE_SEL   0x00
#define VPCI_DEV_FEATURE       0x04
#define VPCI_DRV_FEATURE_SEL   0x08
#define VPCI_DRV_FEATURE       0x0c
#define VPCI_DEVICE_STATUS     0x14
#define VPCI_QUEUE_SEL         0x16
#define VPCI_QUEUE_SIZE        0x18
#define VPCI_QUEUE_ENABLE      0x1c
#define VPCI_QUEUE_NOTIFY_OFF  0x1e
#define VPCI_QUEUE_DESC        0x20
#define VPCI_QUEUE_DRIVER      0x28
#define VPCI_QUEUE_DEVICE      0x30

struct vring_desc {
    uint64 addr;
    uint32 len;
    uint16 flags;
    uint16 next;
} __attribute__((packed));

struct vring_avail {
    uint16 flags;
    uint16 idx;
    uint16 ring[QUEUE_SIZE];
    uint16 used_event;
} __attribute__((packed));

struct vring_used_elem {
    uint32 id;
    uint32 len;
} __attribute__((packed));

struct vring_used {
    uint16 flags;
    uint16 idx;
    struct vring_used_elem ring[QUEUE_SIZE];
    uint16 avail_event;
} __attribute__((packed));

struct virtio_blk_req {
    uint32 type;
    uint32 reserved;
    uint64 sector;
} __attribute__((packed));

enum {
    TRANSPORT_NONE = 0,
    TRANSPORT_MMIO,
    TRANSPORT_PCI,
};

static int transport;

/* MMIO transport */
static volatile uint8 *mmio_base;
static uint32 device_version;

/* PCI transport */
static uint8 pci_bus, pci_dev, pci_func;
static volatile uint8 *pci_common;
static volatile uint8 *pci_notify;
static volatile uint8 *pci_device_cfg;
static uint32 pci_notify_mul;

/* 共用状态 */
static uint64 blk_capacity;
static uint16 queue_size;
static uint16 last_used;
static int blk_ready;

/*
 * 连续 vring 内存：
 *   desc 在偏移 0；
 *   avail 紧跟 desc；
 *   used 放在下一个 4K 页（legacy 的 QueueAlign 要求）。
 */
static uint8 vq_mem[VQ_MEM_SIZE] __attribute__((aligned(4096)));
static struct vring_desc *desc;
static struct vring_avail *avail;
static struct vring_used *used;

static struct virtio_blk_req blk_req;
static volatile uint8 blk_status;

/* ---------------- 通用 MMIO 读写 ---------------- */

static uint32 mmio_read32(uint32 off)
{
    return *(volatile uint32 *)(mmio_base + off);
}

static void mmio_write32(uint32 off, uint32 val)
{
    *(volatile uint32 *)(mmio_base + off) = val;
    __sync_synchronize();
}

static void mmio_write64(uint32 off, uint64 val)
{
    mmio_write32(off, (uint32)val);
    mmio_write32(off + 4, (uint32)(val >> 32));
}

/* ---------------- PCI 配置空间 ---------------- */

static volatile uint8 *pci_ecam_addr(int bus, int dev, int func, int off)
{
    return (volatile uint8 *)(PCI_ECAM_BASE +
                              ((uint64)bus << 20) +
                              ((uint64)dev << 15) +
                              ((uint64)func << 12) + (uint64)off);
}

static uint8 pci_cfg8(int bus, int dev, int func, int off)
{
    return *pci_ecam_addr(bus, dev, func, off);
}

static uint16 pci_cfg16(int bus, int dev, int func, int off)
{
    return (uint16)pci_cfg8(bus, dev, func, off) |
           ((uint16)pci_cfg8(bus, dev, func, off + 1) << 8);
}

static uint32 pci_cfg32(int bus, int dev, int func, int off)
{
    return (uint32)pci_cfg8(bus, dev, func, off) |
           ((uint32)pci_cfg8(bus, dev, func, off + 1) << 8) |
           ((uint32)pci_cfg8(bus, dev, func, off + 2) << 16) |
           ((uint32)pci_cfg8(bus, dev, func, off + 3) << 24);
}

static void pci_cfg_write16(int bus, int dev, int func, int off, uint16 v)
{
    *pci_ecam_addr(bus, dev, func, off) = (uint8)v;
    *pci_ecam_addr(bus, dev, func, off + 1) = (uint8)(v >> 8);
}

static void pci_cfg_write32(int bus, int dev, int func, int off, uint32 v)
{
    *pci_ecam_addr(bus, dev, func, off) = (uint8)v;
    *pci_ecam_addr(bus, dev, func, off + 1) = (uint8)(v >> 8);
    *pci_ecam_addr(bus, dev, func, off + 2) = (uint8)(v >> 16);
    *pci_ecam_addr(bus, dev, func, off + 3) = (uint8)(v >> 24);
}

static int pci_bar_size(int bus, int dev, int func, int bar_off, uint32 *out)
{
    uint32 orig = pci_cfg32(bus, dev, func, bar_off);
    uint32 mask;
    uint32 size;

    pci_cfg_write32(bus, dev, func, bar_off, 0xffffffff);
    mask = pci_cfg32(bus, dev, func, bar_off);
    pci_cfg_write32(bus, dev, func, bar_off, orig);

    if (mask == 0 || mask == 0xffffffff)
        return -1;
    size = ~(mask & ~0xfUL) + 1;
    if (size == 0 || size > PCI_MMIO_SIZE)
        return -1;
    *out = size;
    return 0;
}

static int pci_find_blk(void)
{
    /* QEMU virt 只有一个 PCIe root complex（bus 0） */
    for (int dev = 0; dev < 32; dev++) {
        uint16 vendor = pci_cfg16(0, dev, 0, PCI_VENDOR_ID);
        uint16 device;

        if (vendor != 0x1af4)
            continue;
        device = pci_cfg16(0, dev, 0, PCI_DEVICE_ID);
        if (device != 0x1001 && device != 0x1042)
            continue;

        pci_bus = 0;
        pci_dev = (uint8)dev;
        pci_func = 0;
        return 0;
    }
    return -1;
}

static int pci_setup_transport(void)
{
    uint32 bar_size = 0;
    uint32 bar_base;
    uint16 cap;
    int found_common = 0, found_notify = 0, found_device = 0;

    if (pci_find_blk() != 0)
        return -1;

    /*
     * Bar4 是 transitional 设备的现代配置区。固件（OpenSBI）不做
     * PCI 枚举，BAR 上电后通常未分配，需要这里自己 sizing + 分配。
     */
    if (pci_bar_size(pci_bus, pci_dev, pci_func, PCI_BAR0 + 4 * 4,
                     &bar_size) != 0)
        return -1;

    bar_base = PCI_MMIO_BASE;
    pci_cfg_write32(pci_bus, pci_dev, pci_func, PCI_BAR0 + 4 * 4, bar_base);

    pci_cfg_write16(pci_bus, pci_dev, pci_func, PCI_COMMAND,
                    pci_cfg16(pci_bus, pci_dev, pci_func, PCI_COMMAND) |
                        PCI_CMD_MEMORY_SPACE | PCI_CMD_BUS_MASTER);

    /* 遍历 capability list，找 modern 的 common/notify/device 区 */
    cap = (uint16)(pci_cfg8(pci_bus, pci_dev, pci_func, PCI_CAP_PTR) & 0xfc);
    for (int guard = 0; guard < 48 && cap >= 0x40; guard++) {
        uint8 id = pci_cfg8(pci_bus, pci_dev, pci_func, cap);
        uint8 next = pci_cfg8(pci_bus, pci_dev, pci_func, cap + 1);

        if (id == PCI_CAP_ID_VENDOR) {
            uint8 cfg_type = pci_cfg8(pci_bus, pci_dev, pci_func, cap + 3);
            uint8 bar = pci_cfg8(pci_bus, pci_dev, pci_func, cap + 4);
            uint32 off = pci_cfg32(pci_bus, pci_dev, pci_func, cap + 8);
            uint32 base = (bar == 4) ? bar_base : 0;

            if (bar != 4)
                goto next_cap;

            if (cfg_type == VIRTIO_PCI_CAP_COMMON_CFG) {
                pci_common = (volatile uint8 *)(uint64)(base + off);
                found_common = 1;
            } else if (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG) {
                pci_notify = (volatile uint8 *)(uint64)(base + off);
                pci_notify_mul = pci_cfg32(pci_bus, pci_dev, pci_func,
                                           cap + 16);
                found_notify = 1;
            } else if (cfg_type == VIRTIO_PCI_CAP_DEVICE_CFG) {
                pci_device_cfg = (volatile uint8 *)(uint64)(base + off);
                found_device = 1;
            }
        }
next_cap:
        if (next == 0 || next == cap)
            break;
        cap = (uint16)(next & 0xfc);
    }

    if (!found_common || !found_notify || !found_device)
        return -1;

    transport = TRANSPORT_PCI;
    printf("virtio-blk: PCI bus=%d dev=%d func=%d, bar4=%p size=0x%x\n",
           (int)pci_bus, (int)pci_dev, (int)pci_func,
           (uint64)bar_base, (unsigned)bar_size);
    return 0;
}

/* ---------------- 传输层抽象 ---------------- */

static uint32 common_read32(uint32 off)
{
    return *(volatile uint32 *)(pci_common + off);
}

static void common_write32(uint32 off, uint32 v)
{
    *(volatile uint32 *)(pci_common + off) = v;
    __sync_synchronize();
}

static void common_write64(uint32 off, uint64 v)
{
    common_write32(off, (uint32)v);
    common_write32(off + 4, (uint32)(v >> 32));
}

static void vt_set_status(uint32 status)
{
    if (transport == TRANSPORT_MMIO)
        mmio_write32(VIRTIO_MMIO_STATUS, status);
    else
        *(volatile uint8 *)(pci_common + VPCI_DEVICE_STATUS) = (uint8)status;
}

static uint32 vt_get_status(void)
{
    if (transport == TRANSPORT_MMIO)
        return mmio_read32(VIRTIO_MMIO_STATUS);
    return *(volatile uint8 *)(pci_common + VPCI_DEVICE_STATUS);
}

static uint32 vt_read_features(int sel)
{
    if (transport == TRANSPORT_MMIO) {
        mmio_write32(VIRTIO_MMIO_DEVICE_FEATURES_SEL, (uint32)sel);
        return mmio_read32(VIRTIO_MMIO_DEVICE_FEATURES);
    }
    common_write32(VPCI_DEV_FEATURE_SEL, (uint32)sel);
    return common_read32(VPCI_DEV_FEATURE);
}

static void vt_write_driver_features(int sel, uint32 v)
{
    if (transport == TRANSPORT_MMIO) {
        mmio_write32(VIRTIO_MMIO_DRIVER_FEATURES_SEL, (uint32)sel);
        mmio_write32(VIRTIO_MMIO_DRIVER_FEATURES, v);
    } else {
        common_write32(VPCI_DRV_FEATURE_SEL, (uint32)sel);
        common_write32(VPCI_DRV_FEATURE, v);
    }
}

static uint16 vt_queue_size_max(void)
{
    if (transport == TRANSPORT_MMIO) {
        mmio_write32(VIRTIO_MMIO_QUEUE_SEL, 0);
        return (uint16)mmio_read32(VIRTIO_MMIO_QUEUE_NUM_MAX);
    }
    *(volatile uint16 *)(pci_common + VPCI_QUEUE_SEL) = 0;
    return *(volatile uint16 *)(pci_common + VPCI_QUEUE_SIZE);
}

static void vt_setup_queue(uint16 qn)
{
    if (transport == TRANSPORT_MMIO) {
        mmio_write32(VIRTIO_MMIO_QUEUE_NUM, qn);
        if (device_version == VIRTIO_VERSION_MODERN) {
            mmio_write64(VIRTIO_MMIO_QUEUE_DESC_LOW, (uint64)(uintptr)desc);
            mmio_write64(VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint64)(uintptr)avail);
            mmio_write64(VIRTIO_MMIO_QUEUE_USED_LOW, (uint64)(uintptr)used);
            mmio_write32(VIRTIO_MMIO_QUEUE_READY, 1);
        } else {
            mmio_write32(VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
            mmio_write32(VIRTIO_MMIO_QUEUE_ALIGN, 4096);
            mmio_write32(VIRTIO_MMIO_QUEUE_PFN,
                         (uint32)((uint64)(uintptr)vq_mem >> 12));
        }
    } else {
        *(volatile uint16 *)(pci_common + VPCI_QUEUE_SIZE) = qn;
        common_write64(VPCI_QUEUE_DESC, (uint64)(uintptr)desc);
        common_write64(VPCI_QUEUE_DRIVER, (uint64)(uintptr)avail);
        common_write64(VPCI_QUEUE_DEVICE, (uint64)(uintptr)used);
        *(volatile uint16 *)(pci_common + VPCI_QUEUE_ENABLE) = 1;
    }
}

static void vt_queue_notify(void)
{
    if (transport == TRANSPORT_MMIO) {
        mmio_write32(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    } else {
        uint16 off = *(volatile uint16 *)(pci_common +
                                          VPCI_QUEUE_NOTIFY_OFF);
        volatile uint8 *addr = pci_notify + (uint64)off * pci_notify_mul;
        *(volatile uint16 *)addr = 0;
        __sync_synchronize();
    }
}

static uint32 vt_read_device_config32(uint32 off)
{
    if (transport == TRANSPORT_MMIO)
        return mmio_read32(VIRTIO_MMIO_CONFIG + off);
    return *(volatile uint32 *)(pci_device_cfg + off);
}

/* ---------------- 初始化 ---------------- */

static int probe_mmio(void)
{
    for (int i = 0; i < VIRTIO_MMIO_COUNT; i++) {
        volatile uint8 *base = (volatile uint8 *)(VIRTIO_MMIO_BASE +
                                                  (uint64)i * VIRTIO_MMIO_STRIDE);
        uint32 magic, version, devid;

        mmio_base = base;
        magic = mmio_read32(VIRTIO_MMIO_MAGIC);
        version = mmio_read32(VIRTIO_MMIO_VERSION_REG);
        devid = mmio_read32(VIRTIO_MMIO_DEVICE_ID);

#ifdef VIRTIO_BLK_SELFTEST
        printf("virtio[%d] @%p magic=0x%x version=%d id=%d\n",
               i, (uint64)base, (int)magic, (int)version, (int)devid);
#endif

        if (magic != VIRTIO_MMIO_MAGIC_VALUE)
            continue;
        if (version != VIRTIO_VERSION_LEGACY &&
            version != VIRTIO_VERSION_MODERN)
            continue;
        if (devid != VIRTIO_ID_BLOCK)
            continue;

        device_version = version;
        transport = TRANSPORT_MMIO;
        printf("virtio-blk: found at %p (mmio v%d)\n",
               (uint64)base, (int)version);
        return 0;
    }
    mmio_base = 0;
    return -1;
}

static int negotiate_features(void)
{
    uint32 hi = vt_read_features(1);

    if (transport == TRANSPORT_PCI || device_version == VIRTIO_VERSION_MODERN) {
        if (!(hi & 1u)) {
            printf("virtio-blk: missing VIRTIO_F_VERSION_1\n");
            return -1;
        }
        /* 只协商 VIRTIO_F_VERSION_1（bit 32） */
        vt_write_driver_features(0, 0);
        vt_write_driver_features(1, 1);
    } else {
        /* legacy：不需要额外特性 */
        vt_write_driver_features(0, 0);
        vt_write_driver_features(1, 0);
    }
    return 0;
}

int virtio_blk_init(void)
{
    uint32 status = 0;
    uint16 max, qn;

    if (probe_mmio() != 0) {
        if (pci_setup_transport() != 0) {
            printf("virtio-blk: no block device (mmio/pci)\n");
            return -1;
        }
    }

    /* reset */
    vt_set_status(0);
    while (vt_get_status() != 0)
        ;

    status |= VIRTIO_STATUS_ACKNOWLEDGE;
    vt_set_status(status);
    status |= VIRTIO_STATUS_DRIVER;
    vt_set_status(status);

    if (negotiate_features() != 0) {
        status |= VIRTIO_STATUS_FAILED;
        vt_set_status(status);
        return -1;
    }

    if (transport == TRANSPORT_PCI || device_version == VIRTIO_VERSION_MODERN) {
        status |= VIRTIO_STATUS_FEATURES_OK;
        vt_set_status(status);
        if (!(vt_get_status() & VIRTIO_STATUS_FEATURES_OK)) {
            printf("virtio-blk: FEATURES_OK rejected\n");
            status |= VIRTIO_STATUS_FAILED;
            vt_set_status(status);
            return -1;
        }
    }

    max = vt_queue_size_max();
    if (max == 0) {
        printf("virtio-blk: queue unavailable\n");
        status |= VIRTIO_STATUS_FAILED;
        vt_set_status(status);
        return -1;
    }
    qn = QUEUE_SIZE;
    while (qn > max)
        qn >>= 1;
    if (qn < 2) {
        printf("virtio-blk: queue too small\n");
        status |= VIRTIO_STATUS_FAILED;
        vt_set_status(status);
        return -1;
    }
    queue_size = qn;

    for (uint32 i = 0; i < VQ_MEM_SIZE; i++)
        vq_mem[i] = 0;
    desc = (struct vring_desc *)vq_mem;
    avail = (struct vring_avail *)(vq_mem + 16 * qn);
    used = (struct vring_used *)(vq_mem + 4096);
    last_used = 0;

    vt_setup_queue(qn);

    status |= VIRTIO_STATUS_DRIVER_OK;
    vt_set_status(status);

    /* config space 前 8 字节：capacity，单位 512 字节扇区 */
    blk_capacity = (uint64)vt_read_device_config32(0) |
                   ((uint64)vt_read_device_config32(4) << 32);

    blk_ready = 1;
    printf("virtio-blk: ready, capacity=%d sectors\n", (int)blk_capacity);
    return 0;
}

int virtio_blk_present(void)
{
    return blk_ready;
}

uint64 virtio_blk_capacity(void)
{
    return blk_capacity;
}

/*
 * 设备/队列异常后的恢复：virtio 规范建议请求超时后复位设备。
 * 重新探测 + reset + 重新挂队列，避免带着错位的 used 环继续读。
 */
static int blk_recover(void)
{
    blk_ready = 0;
    if (virtio_blk_init() != 0) {
        printf("virtio-blk: recover failed\n");
        return -1;
    }
    printf("virtio-blk: recovered after queue error\n");
    return 0;
}

static int blk_request_once(uint32 type, uint64 sector, void *buf,
                            uint32 bytes)
{
    uint16 slot, ui;
    uint32 timeout = 50000000;

    if (!blk_ready || bytes == 0)
        return -1;

    /*
     * 单请求轮询依赖 used->idx 每次只前进一项。上一请求如果超时，
     * 设备可能过一会才补上 used 项，last_used 就与设备错位；下一次
     * 请求会直接命中旧的 used 项，blk_status 保持初始 0xff
     * （平台日志里的 status=255）。发现错位就不要硬读。
     */
    if (*(volatile uint16 *)&used->idx != last_used)
        return -1;

    blk_req.type = type;
    blk_req.reserved = 0;
    blk_req.sector = sector;
    blk_status = 0xff;

    desc[0].addr = (uint64)(uintptr)&blk_req;
    desc[0].len = sizeof(blk_req);
    desc[0].flags = VRING_DESC_F_NEXT;
    desc[0].next = 1;

    desc[1].addr = (uint64)(uintptr)buf;
    desc[1].len = bytes;
    desc[1].flags = VRING_DESC_F_NEXT;
    if (type == VIRTIO_BLK_T_IN)
        desc[1].flags |= VRING_DESC_F_WRITE;
    desc[1].next = 2;

    desc[2].addr = (uint64)(uintptr)&blk_status;
    desc[2].len = 1;
    desc[2].flags = VRING_DESC_F_WRITE;
    desc[2].next = 0;

    slot = (uint16)(avail->idx % queue_size);
    avail->ring[slot] = 0;
    __sync_synchronize();
    avail->idx++;
    __sync_synchronize();

    vt_queue_notify();

    while (*(volatile uint16 *)&used->idx == last_used) {
        if (--timeout == 0) {
            printf("virtio-blk: request timeout\n");
            return -1;
        }
        __sync_synchronize();
    }
    __sync_synchronize();

    /*
     * 只接受属于本次 desc[0] 的完成项。注意 used.len 是设备写入的
     * 字节数：读请求 = 数据长度 + 1（状态字节），写请求 = 1，所以
     * 不能要求 len==1，只校验 descriptor id。
     */
    ui = *(volatile uint16 *)&used->idx;
    {
        /*
         * used->idx 是 16 位计数器，会从 0xffff 回绕到 0。
         * 必须用无符号回绕求“上一个完成项”：
         *   (ui + queue_size - 1) % queue_size
         * 写成 (ui - 1) % queue_size 时 ui=0 会得到 -1，强转
         * uint16 变成 0xffff，越界读到 used 环后面的缓冲区。
         */
        unsigned slot_idx =
            (unsigned)(ui + queue_size - 1) % (unsigned)queue_size;
        struct vring_used_elem *e = &used->ring[slot_idx];

        if (e->id != 0) {
            printf("virtio-blk: bad used entry id=%x len=%x ui=%x last=%x\n",
                   (unsigned)e->id, (unsigned)e->len, (unsigned)ui,
                   (unsigned)last_used);
            return -1;
        }
    }
    last_used = ui;

    if (blk_status != 0) {
        printf("virtio-blk: request status=%d\n", (int)blk_status);
        return -1;
    }
    return 0;
}

static int blk_request(uint32 type, uint64 sector, void *buf, uint32 bytes)
{
    int r = blk_request_once(type, sector, buf, bytes);

    if (r != 0 && blk_ready) {
        if (blk_recover() != 0)
            return -1;
        r = blk_request_once(type, sector, buf, bytes);
    }
    return r;
}

int virtio_blk_read(uint64 sector, void *buf, uint32 nsectors)
{
    uint32 bytes = nsectors * VIRTIO_SECTOR_SIZE;

    if (nsectors != 0 && bytes / VIRTIO_SECTOR_SIZE != nsectors)
        return -1;
    if (sector + nsectors > blk_capacity)
        return -1;
    return blk_request(VIRTIO_BLK_T_IN, sector, buf, bytes);
}

int virtio_blk_write(uint64 sector, const void *buf, uint32 nsectors)
{
    uint32 bytes = nsectors * VIRTIO_SECTOR_SIZE;

    if (nsectors != 0 && bytes / VIRTIO_SECTOR_SIZE != nsectors)
        return -1;
    if (sector + nsectors > blk_capacity)
        return -1;
    return blk_request(VIRTIO_BLK_T_OUT, sector, (void *)buf, bytes);
}
