#include "virtio.h"
#include "print.h"

/*
 * QEMU virt: 8 个 virtio-mmio 槽位，从 0x10001000 开始，步长 0x1000。
 *
 * 同时支持：
 *   - version 2：现代 virtio 1.0，desc/avail/used 地址分别写入；
 *   - version 1：legacy virtio-mmio，整块 vring 连续放置，写 QueuePFN。
 *
 * QEMU 的 virtio-mmio 默认可能暴露 legacy（本机 6.2 就是），
 * 评测机 9.2 的命令没有 force-legacy=false，所以两种都要能跑。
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

static volatile uint8 *mmio_base;
static uint64 blk_capacity;
static uint16 queue_size;
static uint16 last_used;
static uint32 device_version;
static int blk_ready;

/*
 * 连续 vring 内存：
 *   desc 在偏移 0；
 *   avail 紧跟 desc；
 *   used 放在下一个 4K 页（legacy 的 QueueAlign 要求）。
 * 8192 字节对 QUEUE_SIZE=8 足够。
 */
static uint8 vq_mem[VQ_MEM_SIZE] __attribute__((aligned(4096)));
static struct vring_desc *desc;
static struct vring_avail *avail;
static struct vring_used *used;

static struct virtio_blk_req blk_req;
static volatile uint8 blk_status;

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

static void set_status(uint32 status)
{
    mmio_write32(VIRTIO_MMIO_STATUS, status);
}

static int probe_device(void)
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
        printf("virtio-blk: found at %p (mmio v%d)\n",
               (uint64)base, (int)version);
        return 0;
    }
    mmio_base = 0;
    return -1;
}

static int negotiate_features(void)
{
    uint32 lo, hi;

    mmio_write32(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    lo = mmio_read32(VIRTIO_MMIO_DEVICE_FEATURES);
    mmio_write32(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    hi = mmio_read32(VIRTIO_MMIO_DEVICE_FEATURES);

    (void)lo;

    if (device_version == VIRTIO_VERSION_MODERN) {
        if (!(hi & 1u)) {
            printf("virtio-blk: missing VIRTIO_F_VERSION_1\n");
            return -1;
        }
        /* 只协商 VIRTIO_F_VERSION_1（bit 32） */
        mmio_write32(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
        mmio_write32(VIRTIO_MMIO_DRIVER_FEATURES, 0);
        mmio_write32(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        mmio_write32(VIRTIO_MMIO_DRIVER_FEATURES, 1);
    } else {
        /* legacy：不需要额外特性 */
        mmio_write32(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
        mmio_write32(VIRTIO_MMIO_DRIVER_FEATURES, 0);
        mmio_write32(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        mmio_write32(VIRTIO_MMIO_DRIVER_FEATURES, 0);
    }
    return 0;
}

static int setup_queue(void)
{
    uint32 max, qn;
    uint64 used_addr;

    mmio_write32(VIRTIO_MMIO_QUEUE_SEL, 0);
    max = mmio_read32(VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (max == 0)
        return -1;

    qn = QUEUE_SIZE;
    while (qn > max)
        qn >>= 1;
    if (qn < 2)
        return -1;
    queue_size = (uint16)qn;

    for (uint32 i = 0; i < VQ_MEM_SIZE; i++)
        vq_mem[i] = 0;

    desc = (struct vring_desc *)vq_mem;
    avail = (struct vring_avail *)(vq_mem + 16 * qn);
    used_addr = (uint64)(uintptr)vq_mem + 4096;
    used = (struct vring_used *)used_addr;
    last_used = 0;

    mmio_write32(VIRTIO_MMIO_QUEUE_NUM, qn);

    if (device_version == VIRTIO_VERSION_MODERN) {
        mmio_write64(VIRTIO_MMIO_QUEUE_DESC_LOW, (uint64)(uintptr)desc);
        mmio_write64(VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint64)(uintptr)avail);
        mmio_write64(VIRTIO_MMIO_QUEUE_USED_LOW, (uint64)(uintptr)used);
        mmio_write32(VIRTIO_MMIO_QUEUE_READY, 1);
    } else {
        /* legacy：整块 vring 连续，QueuePFN = 物理地址 >> 12 */
        mmio_write32(VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
        mmio_write32(VIRTIO_MMIO_QUEUE_ALIGN, 4096);
        mmio_write32(VIRTIO_MMIO_QUEUE_PFN,
                     (uint32)((uint64)(uintptr)vq_mem >> 12));
    }

    return 0;
}

int virtio_blk_init(void)
{
    uint32 status = 0;

    if (probe_device() != 0)
        return -1;

    /* reset */
    set_status(0);
    while (mmio_read32(VIRTIO_MMIO_STATUS) != 0)
        ;

    status |= VIRTIO_STATUS_ACKNOWLEDGE;
    set_status(status);
    status |= VIRTIO_STATUS_DRIVER;
    set_status(status);

    if (negotiate_features() != 0) {
        status |= VIRTIO_STATUS_FAILED;
        set_status(status);
        return -1;
    }

    if (device_version == VIRTIO_VERSION_MODERN) {
        status |= VIRTIO_STATUS_FEATURES_OK;
        set_status(status);
        if (!(mmio_read32(VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK)) {
            printf("virtio-blk: FEATURES_OK rejected\n");
            status |= VIRTIO_STATUS_FAILED;
            set_status(status);
            return -1;
        }
    }

    if (setup_queue() != 0) {
        printf("virtio-blk: queue setup failed\n");
        status |= VIRTIO_STATUS_FAILED;
        set_status(status);
        return -1;
    }

    status |= VIRTIO_STATUS_DRIVER_OK;
    set_status(status);

    /* config space 前 8 字节：capacity，单位 512 字节扇区 */
    blk_capacity = (uint64)mmio_read32(VIRTIO_MMIO_CONFIG) |
                   ((uint64)mmio_read32(VIRTIO_MMIO_CONFIG + 4) << 32);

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

static int blk_request(uint32 type, uint64 sector, void *buf, uint32 bytes)
{
    uint16 slot;
    uint32 timeout = 200000000;

    if (!blk_ready || bytes == 0)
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

    mmio_write32(VIRTIO_MMIO_QUEUE_NOTIFY, 0);

    while (*(volatile uint16 *)&used->idx == last_used) {
        if (--timeout == 0) {
            printf("virtio-blk: request timeout\n");
            return -1;
        }
        __sync_synchronize();
    }
    __sync_synchronize();
    last_used++;

    if (blk_status != 0) {
        printf("virtio-blk: request status=%d\n", (int)blk_status);
        return -1;
    }
    return 0;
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
