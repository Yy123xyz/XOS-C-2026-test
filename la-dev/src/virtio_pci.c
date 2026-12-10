#include "virtio_pci.h"

#define PCI_VENDOR_VIRTIO 0x1af4
#define PCI_DEV_BLK_MODERN 0x1042
#define PCI_DEV_BLK_LEGACY 0x1001

#define VIRTIO_STATUS_ACK      1
#define VIRTIO_STATUS_DRIVER   2
#define VIRTIO_STATUS_DRIVER_OK 4
#define VIRTIO_STATUS_FEAT_OK  8

#define VIRTIO_F_VERSION_1     32

#define VIRTIO_BLK_T_IN  0

struct virtq_desc {
    uint64 addr;
    uint32 len;
    uint16 flags;
    uint16 next;
} __attribute__((packed));

struct virtq_avail {
    uint16 flags;
    uint16 idx;
    uint16 ring[256];
    uint16 used_event;
} __attribute__((packed));

struct virtq_used_elem {
    uint32 id;
    uint32 len;
};

struct virtq_used {
    uint16 flags;
    uint16 idx;
    struct virtq_used_elem ring[256];
    uint16 avail_event;
} __attribute__((packed));

struct virtio_blk_req {
    uint32 type;
    uint32 reserved;
    uint64 sector;
} __attribute__((packed));

struct virtio_common_cfg {
    uint32 device_feature_select;
    uint32 device_feature;
    uint32 guest_feature_select;
    uint32 guest_feature;
    uint16 msix_config;
    uint16 num_queues;
    uint8 device_status;
    uint8 config_generation;
    uint16 queue_select;
    uint16 queue_size;
    uint16 queue_msix_vector;
    uint16 queue_enable;
    uint16 queue_notify_off;
    uint64 queue_desc;
    uint64 queue_driver;
    uint64 queue_device;
} __attribute__((packed));

static volatile uint8 *g_common;
static volatile uint8 *g_notify;
static uint32 g_notify_mul;

static uint64 g_desc_pa, g_avail_pa, g_used_pa;
static uint64 g_req_pa, g_data_pa, g_status_pa;
static uint16 g_qsize;
static uint16 g_last_used;
static int g_blk_ok;

static inline void dbar(void)
{
    __asm__ volatile("dbar 0" ::: "memory");
}

uint32 pci_read32(int bus, int dev, int fn, int off)
{
    volatile uint32 *p = (volatile uint32 *)(PCI_ECAM_BASE +
        ((uint64)bus << 20) + ((uint64)dev << 15) + ((uint64)fn << 12) +
        (off & ~3));
    return *p;
}

void pci_write32(int bus, int dev, int fn, int off, uint32 val)
{
    volatile uint32 *p = (volatile uint32 *)(PCI_ECAM_BASE +
        ((uint64)bus << 20) + ((uint64)dev << 15) + ((uint64)fn << 12) +
        (off & ~3));
    *p = val;
}

static uint32 bar_size(int bus, int dev, int fn, int bar)
{
    int off = 0x10 + bar * 4;
    uint32 old = pci_read32(bus, dev, fn, off);
    uint32 mask;
    uint64 size;

    pci_write32(bus, dev, fn, off, 0xffffffff);
    mask = pci_read32(bus, dev, fn, off) & ~0xfU;
    pci_write32(bus, dev, fn, off, old);
    if (mask == 0)          /* 64 位 BAR 的低半部分全 1 是正常的 */
        return 0;
    size = (uint64)(~mask) + 1;
    return (uint32)size;
}

static int pci_assign_bars(int bus, int dev, int fn, uint64 *bar_base)
{
    uint64 next = PCI_MMIO_BASE;
    int i;

    for (i = 0; i < 6; i++) {
        uint32 v = pci_read32(bus, dev, fn, 0x10 + i * 4);
        int is64 = ((v >> 1) & 3) == 2;

        if (v & 1) {        /* IO BAR：跳过 */
            bar_base[i] = 0;
            continue;
        }
        uint32 size = bar_size(bus, dev, fn, i);
        if (!size) {
            bar_base[i] = 0;
            continue;
        }
        next = (next + size - 1) & ~((uint64)size - 1);
        pci_write32(bus, dev, fn, 0x10 + i * 4, (uint32)next);
        bar_base[i] = next;
        if (is64 && i < 5) {
            pci_write32(bus, dev, fn, 0x10 + (i + 1) * 4, 0);
            bar_base[i + 1] = 0;
            i++;            /* 高 32 位已处理 */
        }
        next += size;
    }
    return 0;
}

static int pci_find_virtio_blk(int *out_bus, int *out_dev, int *out_fn)
{
    int bus, dev, fn;

    for (bus = 0; bus < 1; bus++) {
        for (dev = 0; dev < 32; dev++) {
            for (fn = 0; fn < 8; fn++) {
                uint32 id = pci_read32(bus, dev, fn, 0);
                uint16 vendor = (uint16)id;
                uint16 device = (uint16)(id >> 16);

                if (vendor == 0xffff)
                    continue;
                if (vendor == PCI_VENDOR_VIRTIO &&
                    (device == PCI_DEV_BLK_MODERN ||
                     device == PCI_DEV_BLK_LEGACY ||
                     device == 0x1004 || device == 0x1040)) {
                    *out_bus = bus;
                    *out_dev = dev;
                    *out_fn = fn;
                    return 0;
                }
            }
        }
    }
    return -1;
}

static void parse_caps(int bus, int dev, int fn, uint64 *bar_base,
                       uint64 *common, uint64 *notify, uint64 *device,
                       uint32 *mul)
{
    uint32 status = pci_read32(bus, dev, fn, 0x04) >> 16;
    int cap;

    *common = *notify = *device = 0;
    *mul = 0;
    if (!(status & 0x10))
        return;

    cap = pci_read32(bus, dev, fn, 0x34) & 0xff;
    while (cap) {
        uint32 hdr = pci_read32(bus, dev, fn, cap & ~3);
        uint8 id = (uint8)(hdr >> ((cap & 3) * 8));
        uint8 next = (uint8)(hdr >> (((cap & 3) + 1) * 8));
        uint8 cfg_type, bar;
        uint32 off, len;

        if (id != 0x09) {
            cap = next;
            if (cap == 0)
                break;
            continue;
        }
        /* vendor specific: cap_len at cap+2, cfg_type at cap+3 */
        {
            uint32 w = pci_read32(bus, dev, fn, (cap + 2) & ~3);
            int sh = ((cap + 2) & 3) * 8;
            uint16 cl = (uint16)(w >> sh);
            cfg_type = (uint8)((cl >> 8) & 0xff);
        }
        {
            uint32 w = pci_read32(bus, dev, fn, (cap + 4) & ~3);
            int sh = ((cap + 4) & 3) * 8;
            bar = (uint8)(w >> sh);
        }
        {
            uint32 lo = pci_read32(bus, dev, fn, (cap + 5) & ~3);
            int sh = ((cap + 5) & 3) * 8;
            off = lo >> sh;
            if (((cap + 5) & 3) > 0) {
                uint32 hi = pci_read32(bus, dev, fn, ((cap + 5) & ~3) + 4);
                off |= hi << (32 - 8 * sh);
            }
        }
        {
            uint32 lo = pci_read32(bus, dev, fn, (cap + 9) & ~3);
            int sh = ((cap + 9) & 3) * 8;
            len = lo >> sh;
            if (((cap + 9) & 3) > 0) {
                uint32 hi = pci_read32(bus, dev, fn, ((cap + 9) & ~3) + 4);
                len |= hi << (32 - 8 * sh);
            }
        }
        (void)len;

        if (cfg_type == 1)
            *common = bar_base[bar] + off;
        else if (cfg_type == 2) {
            *notify = bar_base[bar] + off;
            {
                uint32 lo = pci_read32(bus, dev, fn, (cap + 13) & ~3);
                int sh = ((cap + 13) & 3) * 8;

                *mul = lo >> sh;
                if (((cap + 13) & 3) > 0) {
                    uint32 hi = pci_read32(bus, dev, fn,
                                           ((cap + 13) & ~3) + 4);
                    *mul |= hi << (32 - 8 * sh);
                }
            }
        } else if (cfg_type == 4)
            *device = bar_base[bar] + off;

        cap = next;
    }
}

static void zero_page(uint64 pa)
{
    uint8 *p = (uint8 *)pa;
    uint64 i;

    for (i = 0; i < PAGE_SIZE; i++)
        p[i] = 0;
}

int virtio_blk_init(void)
{
    int bus = 0, dev = 0, fn = 0;
    uint64 bar_base[6];
    uint64 common = 0, notify = 0, device = 0;
    uint32 mul = 0;
    volatile struct virtio_common_cfg *cc;
    uint64 feat;

    if (pci_find_virtio_blk(&bus, &dev, &fn) != 0) {
        uart_puts("[virtio] no virtio-blk-pci\n");
        return -1;
    }
    uart_puts("[virtio] found blk at ");
    uart_puthex(((uint64)bus << 8) | (dev << 3) | fn);
    uart_puts(" id=");
    uart_puthex(pci_read32(bus, dev, fn, 0) >> 16);
    uart_puts("\n");

    pci_assign_bars(bus, dev, fn, bar_base);
    /* 打开 memory space + bus master */
    {
        uint32 cmd = pci_read32(bus, dev, fn, 0x04) & 0xffff;

        cmd |= 0x6;
        pci_write32(bus, dev, fn, 0x04, cmd);
    }

    parse_caps(bus, dev, fn, bar_base, &common, &notify, &device, &mul);
    if (!common || !notify || !device) {
        uart_puts("[virtio] modern caps missing\n");
        return -1;
    }
    g_common = (volatile uint8 *)common;
    g_notify = (volatile uint8 *)notify;
    g_notify_mul = mul;
    cc = (volatile struct virtio_common_cfg *)common;

    /* reset → ACK → DRIVER */
    cc->device_status = 0;
    dbar();
    cc->device_status = VIRTIO_STATUS_ACK;
    cc->device_status = VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER;

    /* 协商 VIRTIO_F_VERSION_1 */
    cc->device_feature_select = 1;
    feat = cc->device_feature;
    cc->guest_feature_select = 1;
    cc->guest_feature = (uint32)(feat & (1U << (VIRTIO_F_VERSION_1 - 32)));
    cc->guest_feature_select = 0;
    cc->guest_feature = 0;
    cc->device_status = VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER |
                        VIRTIO_STATUS_FEAT_OK;
    dbar();
    if (!(cc->device_status & VIRTIO_STATUS_FEAT_OK)) {
        uart_puts("[virtio] FEATURES_OK failed\n");
        return -1;
    }

    /* queue 0：三个环 + 请求/数据/状态缓冲 */
    cc->queue_select = 0;
    g_qsize = cc->queue_size;
    if (g_qsize > 256)
        g_qsize = 256;
    if (g_qsize == 0) {
        uart_puts("[virtio] queue size 0\n");
        return -1;
    }
    g_desc_pa = pmm_alloc_page();
    g_avail_pa = pmm_alloc_page();
    g_used_pa = pmm_alloc_page();
    g_req_pa = pmm_alloc_page();
    g_status_pa = pmm_alloc_page();
    g_data_pa = pmm_alloc_page();
    zero_page(g_desc_pa);
    zero_page(g_avail_pa);
    zero_page(g_used_pa);
    zero_page(g_req_pa);
    zero_page(g_status_pa);
    zero_page(g_data_pa);
    g_last_used = 0;

    cc->queue_size = g_qsize;
    cc->queue_desc = g_desc_pa;
    cc->queue_driver = g_avail_pa;
    cc->queue_device = g_used_pa;
    cc->queue_enable = 1;
    dbar();

    cc->device_status = VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER |
                        VIRTIO_STATUS_FEAT_OK | VIRTIO_STATUS_DRIVER_OK;
    dbar();

    g_blk_ok = 1;
    uart_puts("[virtio] blk ready, queue size ");
    uart_puthex(g_qsize);
    uart_puts("\n");
    return 0;
}

int virtio_blk_present(void)
{
    return g_blk_ok;
}

int virtio_blk_read(uint64 sector, void *buf, uint32 count)
{
    volatile struct virtq_desc *desc = (volatile struct virtq_desc *)g_desc_pa;
    volatile struct virtq_avail *avail =
        (volatile struct virtq_avail *)g_avail_pa;
    volatile struct virtq_used *used = (volatile struct virtq_used *)g_used_pa;
    volatile struct virtio_blk_req *req =
        (volatile struct virtio_blk_req *)g_req_pa;
    uint32 bytes = count * 512;
    uint16 idx;
    int spins = 0;

    if (!g_blk_ok || bytes > PAGE_SIZE)
        return -1;

    req->type = VIRTIO_BLK_T_IN;
    req->reserved = 0;
    req->sector = sector;
    *(volatile uint8 *)g_status_pa = 0xff;

    desc[0].addr = g_req_pa;
    desc[0].len = sizeof(*req);
    desc[0].flags = 1;                 /* NEXT */
    desc[0].next = 1;
    desc[1].addr = g_data_pa;
    desc[1].len = bytes;
    desc[1].flags = 1 | 2;             /* NEXT | WRITE（设备写数据） */
    desc[1].next = 2;
    desc[2].addr = g_status_pa;
    desc[2].len = 1;
    desc[2].flags = 2;                 /* WRITE */
    desc[2].next = 0;

    idx = avail->idx;
    avail->ring[idx % g_qsize] = 0;
    dbar();
    avail->idx = idx + 1;
    dbar();

    /* notify */
    {
        uint16 off = ((volatile struct virtio_common_cfg *)g_common)
                         ->queue_notify_off;

        *(volatile uint16 *)(g_notify + (uint64)off * g_notify_mul) = 0;
    }

    while (used->idx == g_last_used) {
        if (++spins > 20000000)
            return -1;
        dbar();
    }
    g_last_used = used->idx;

    if (*(volatile uint8 *)g_status_pa != 0)
        return -1;

    {
        uint8 *d = (uint8 *)buf;
        uint8 *s = (uint8 *)g_data_pa;
        uint32 i;

        for (i = 0; i < bytes; i++)
            d[i] = s[i];
    }
    return 0;
}
