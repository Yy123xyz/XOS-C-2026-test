#include "ext4.h"
#include "virtio.h"
#include "print.h"
#include "string.h"

/* superblock 偏移 */
#define SB_MAGIC             0x38
#define SB_INODES_COUNT      0x00
#define SB_BLOCKS_COUNT_LO   0x04
#define SB_FIRST_DATA_BLOCK  0x14
#define SB_LOG_BLOCK_SIZE    0x18
#define SB_BLOCKS_PER_GROUP  0x20
#define SB_INODES_PER_GROUP  0x28
#define SB_INODE_SIZE        0x58
#define SB_FEATURE_INCOMPAT  0x60
#define SB_DESC_SIZE         0xfe
#define SB_VOLUME_NAME       0x78

/* group descriptor 偏移 */
#define GD_INODE_TABLE_LO    0x08
#define GD_INODE_TABLE_HI    0x28

/* inode 偏移 */
#define IN_MODE              0x00
#define IN_SIZE_LO           0x04
#define IN_FLAGS             0x20
#define IN_BLOCK             0x28
#define IN_SIZE_HIGH         0x6c

/* extent tree */
#define EXT4_EXTENT_MAGIC    0xf30a
#define EXT4_EXTENTS_FL      0x00080000
#define EXT4_EXTENT_HEADER   12
#define EXT4_EXTENT_ENTRY    12

/* feature bits */
#define INCOMPAT_64BIT       0x80

#define EXT4_SB_SIZE         1024

static int ext4_ready;
static uint32 block_size;
static uint32 inodes_count;
static uint32 inodes_per_group;
static uint32 first_data_block;
static uint32 desc_size;
static uint32 inode_size;

static uint8 disk_tmp[2048];
static uint8 blk_cache[EXT4_MAX_BLOCK_SIZE] __attribute__((aligned(16)));
static uint64 blk_cache_pblock = ~0ULL;
static uint8 extent_node[EXT4_MAX_BLOCK_SIZE] __attribute__((aligned(16)));
static uint8 indirect_buf[EXT4_MAX_BLOCK_SIZE] __attribute__((aligned(16)));
static uint8 data_block[EXT4_MAX_BLOCK_SIZE] __attribute__((aligned(16)));
static uint8 dir_block[EXT4_MAX_BLOCK_SIZE] __attribute__((aligned(16)));

static uint16 le16(const uint8 *p)
{
    return (uint16)p[0] | ((uint16)p[1] << 8);
}

static uint32 le32(const uint8 *p)
{
    return (uint32)p[0] | ((uint32)p[1] << 8) |
           ((uint32)p[2] << 16) | ((uint32)p[3] << 24);
}

static int disk_read_bytes(uint64 off, void *buf, uint32 len)
{
    uint64 sector = off / VIRTIO_SECTOR_SIZE;
    uint32 in_off = (uint32)(off % VIRTIO_SECTOR_SIZE);
    uint32 need = in_off + len;
    uint32 nsectors = (need + VIRTIO_SECTOR_SIZE - 1) / VIRTIO_SECTOR_SIZE;

    if (nsectors * VIRTIO_SECTOR_SIZE > sizeof(disk_tmp))
        return -1;
    if (virtio_blk_read(sector, disk_tmp, nsectors) != 0)
        return -1;

    memcpy(buf, disk_tmp + in_off, len);
    return 0;
}

static int read_block(uint64 pblock, void *buf)
{
    uint64 off = pblock * (uint64)block_size;

    if (pblock != blk_cache_pblock) {
        if (virtio_blk_read(off / VIRTIO_SECTOR_SIZE, blk_cache,
                            block_size / VIRTIO_SECTOR_SIZE) != 0)
            return -1;
        blk_cache_pblock = pblock;
    }
    memcpy(buf, blk_cache, block_size);
    return 0;
}

static uint64 inode_size_value(const uint8 *inode)
{
    return (uint64)le32(inode + IN_SIZE_LO) |
           ((uint64)le32(inode + IN_SIZE_HIGH) << 32);
}

static int read_inode(uint32 ino, uint8 *out)
{
    uint32 group, index;
    uint64 gdt_off, table, off;
    uint8 gd[64];
    uint32 read_len;

    if (!ext4_ready || ino == 0 || ino > inodes_count)
        return -1;

    group = (ino - 1) / inodes_per_group;
    index = (ino - 1) % inodes_per_group;

    gdt_off = (uint64)(first_data_block + 1) * block_size +
              (uint64)group * desc_size;
    if (disk_read_bytes(gdt_off, gd, desc_size > sizeof(gd) ? sizeof(gd) : desc_size) != 0)
        return -1;

    table = le32(gd + GD_INODE_TABLE_LO);
    if (desc_size >= 64)
        table |= (uint64)le32(gd + GD_INODE_TABLE_HI) << 32;

    off = table * block_size + (uint64)index * inode_size;
    read_len = inode_size > EXT4_MAX_INODE_SIZE ? EXT4_MAX_INODE_SIZE : inode_size;

    if (disk_read_bytes(off, out, read_len) != 0)
        return -1;
    if (read_len < EXT4_MAX_INODE_SIZE)
        memset(out + read_len, 0, EXT4_MAX_INODE_SIZE - read_len);
    return 0;
}

/*
 * 在 extent tree 里查逻辑块。返回 0 找到，-1 没找到（hole）。
 * unwritten 非 0 表示该 extent 是未初始化区间，调用方应清零。
 */
static int extent_lookup(const uint8 *inode, uint32 logical,
                         uint64 *pblock, int *unwritten)
{
    const uint8 *node = inode + IN_BLOCK;
    int node_in_inode = 1;

    for (int depth = 0; depth < 8; depth++) {
        uint16 entries, eh_depth;
        uint32 magic;

        magic = le16(node);
        if (magic != EXT4_EXTENT_MAGIC)
            return -1;
        entries = le16(node + 2);
        eh_depth = le16(node + 6);

        if (eh_depth == 0) {
            for (uint16 i = 0; i < entries; i++) {
                const uint8 *e = node + EXT4_EXTENT_HEADER +
                                 (uint32)i * EXT4_EXTENT_ENTRY;
                uint32 eb = le32(e + 0);
                uint16 elen_raw = le16(e + 4);
                uint32 elen = elen_raw & 0x7fff;
                uint64 start = le32(e + 8) |
                               ((uint64)le16(e + 6) << 32);

                if (logical >= eb && logical < eb + elen) {
                    *pblock = start + (logical - eb);
                    if (unwritten)
                        *unwritten = (elen_raw > 0x8000);
                    return 0;
                }
            }
            return -1;
        }

        {
            const uint8 *idx = node + EXT4_EXTENT_HEADER;
            int chosen = -1;

            for (uint16 i = 0; i < entries; i++) {
                uint32 eb = le32(idx + (uint32)i * EXT4_EXTENT_ENTRY);
                if (eb <= logical)
                    chosen = i;
                else
                    break;
            }
            if (chosen < 0)
                return -1;

            {
                const uint8 *e = idx + (uint32)chosen * EXT4_EXTENT_ENTRY;
                uint64 child = le32(e + 4) |
                               ((uint64)le16(e + 8) << 32);

                if (read_block(child, extent_node) != 0)
                    return -1;
                node = extent_node;
                node_in_inode = 0;
            }
        }
        (void)node_in_inode;
    }
    return -1;
}

static int read_logical_block(const uint8 *inode, uint32 logical, void *buf)
{
    uint32 flags = le32(inode + IN_FLAGS);

    if (flags & EXT4_EXTENTS_FL) {
        uint64 pblock = 0;
        int unwritten = 0;

        if (extent_lookup(inode, logical, &pblock, &unwritten) != 0) {
            memset(buf, 0, block_size);
            return 0;
        }
        if (unwritten) {
            memset(buf, 0, block_size);
            return 0;
        }
        return read_block(pblock, buf);
    }

    /* 非 extent（ext2/ext3 风格）的兜底：直接块 + 一级间接 */
    {
        uint64 pblock = 0;
        const uint8 *blk = inode + IN_BLOCK;

        if (logical < 12) {
            pblock = le32(blk + logical * 4);
        } else if (logical < 12 + block_size / 4) {
            uint64 ind = le32(blk + 12 * 4);
            if (ind != 0) {
                if (read_block(ind, indirect_buf) != 0)
                    return -1;
                pblock = le32(indirect_buf + (logical - 12) * 4);
            }
        }

        if (pblock == 0) {
            memset(buf, 0, block_size);
            return 0;
        }
        return read_block(pblock, buf);
    }
}

static int dir_find(uint32 dir_ino, const char *name,
                    uint32 *out_ino, uint8 *out_type)
{
    uint8 inode[EXT4_MAX_INODE_SIZE];
    uint64 size;
    uint32 name_len = (uint32)strlen(name);

    if (read_inode(dir_ino, inode) != 0)
        return -1;
    if ((le16(inode + IN_MODE) & 0xf000) != 0x4000)
        return -1;

    size = inode_size_value(inode);
    for (uint64 off = 0; off < size; off += block_size) {
        uint32 logical = (uint32)(off / block_size);
        uint32 pos = 0;

        if (read_logical_block(inode, logical, dir_block) != 0)
            return -1;

        while (pos + 8 <= block_size) {
            uint32 ino = le32(dir_block + pos);
            uint16 rec_len = le16(dir_block + pos + 4);
            uint8 nlen = dir_block[pos + 6];
            uint8 ftype = dir_block[pos + 7];

            if (rec_len < 8 || pos + rec_len > block_size)
                break;

            if (ino != 0 && nlen == name_len &&
                memcmp(dir_block + pos + 8, name, name_len) == 0) {
                if (out_ino)
                    *out_ino = ino;
                if (out_type)
                    *out_type = ftype;
                return 0;
            }
            pos += rec_len;
        }
    }
    return -1;
}

int ext4_init(void)
{
    uint8 sb[EXT4_SB_SIZE];
    uint32 log_block_size;
    uint16 magic, raw_inode_size, raw_desc_size;
    uint32 incompat;

    ext4_ready = 0;
    blk_cache_pblock = ~0ULL;

    if (!virtio_blk_present())
        return -1;

    /* superblock 固定在字节偏移 1024 */
    if (disk_read_bytes(1024, sb, EXT4_SB_SIZE) != 0)
        return -1;

    magic = le16(sb + SB_MAGIC);
    if (magic != 0xef53)
        return -1;

    log_block_size = le32(sb + SB_LOG_BLOCK_SIZE);
    if (log_block_size > 6)
        return -1;
    block_size = 1024u << log_block_size;
    if (block_size < 1024 || block_size > EXT4_MAX_BLOCK_SIZE)
        return -1;

    first_data_block = le32(sb + SB_FIRST_DATA_BLOCK);
    inodes_count = le32(sb + SB_INODES_COUNT);
    inodes_per_group = le32(sb + SB_INODES_PER_GROUP);
    incompat = le32(sb + SB_FEATURE_INCOMPAT);

    raw_inode_size = le16(sb + SB_INODE_SIZE);
    inode_size = raw_inode_size < 128 ? 128 : raw_inode_size;
    if (inode_size > EXT4_MAX_INODE_SIZE)
        return -1;

    raw_desc_size = le16(sb + SB_DESC_SIZE);
    desc_size = (incompat & INCOMPAT_64BIT) && raw_desc_size >= 32
                    ? raw_desc_size
                    : 32;
    if (desc_size > 64)
        return -1;

    if (inodes_per_group == 0)
        return -1;

    ext4_ready = 1;
    return 0;
}

int ext4_present(void)
{
    return ext4_ready;
}

uint32 ext4_block_size(void)
{
    return block_size;
}

int ext4_lookup(const char *path, uint32 *ino, uint8 *type, uint64 *size)
{
    uint32 cur = EXT4_ROOT_INO;
    const char *p = path;
    uint8 inode[EXT4_MAX_INODE_SIZE];

    if (!ext4_ready || !path)
        return -1;

    while (*p == '/')
        p++;

    while (*p) {
        char name[EXT4_NAME_MAX + 1];
        uint32 n = 0;
        uint32 next_ino;
        uint8 next_type;

        while (*p && *p != '/') {
            if (n < EXT4_NAME_MAX)
                name[n++] = *p;
            p++;
        }
        name[n] = 0;
        while (*p == '/')
            p++;

        if (dir_find(cur, name, &next_ino, &next_type) != 0)
            return -1;
        cur = next_ino;

        /* 后面还有路径分量时，下一轮 dir_find 会自己校验是否为目录 */
    }

    if (read_inode(cur, inode) != 0)
        return -1;

    if (ino)
        *ino = cur;
    if (type)
        *type = (uint8)((le16(inode + IN_MODE) & 0xf000) == 0x4000
                            ? EXT4_FT_DIR
                            : EXT4_FT_REG_FILE);
    if (size)
        *size = inode_size_value(inode);
    return 0;
}

int ext4_read(uint32 ino, uint64 offset, void *buf, uint32 len)
{
    uint8 inode[EXT4_MAX_INODE_SIZE];
    uint64 size;
    uint32 done = 0;

    if (!ext4_ready || read_inode(ino, inode) != 0)
        return -1;

    size = inode_size_value(inode);
    if (offset >= size || len == 0)
        return 0;
    if (offset + len > size)
        len = (uint32)(size - offset);

    while (done < len) {
        uint32 logical = (uint32)(offset / block_size);
        uint32 boff = (uint32)(offset % block_size);
        uint32 chunk = block_size - boff;

        if (chunk > len - done)
            chunk = len - done;

        if (read_logical_block(inode, logical, data_block) != 0)
            return -1;
        memcpy((uint8 *)buf + done, data_block + boff, chunk);

        done += chunk;
        offset += chunk;
    }
    return (int)done;
}

int ext4_iterate_dir(uint32 ino, ext4_dir_cb cb, void *arg)
{
    uint8 inode[EXT4_MAX_INODE_SIZE];
    uint64 size;

    if (!ext4_ready || read_inode(ino, inode) != 0)
        return -1;
    if ((le16(inode + IN_MODE) & 0xf000) != 0x4000)
        return -1;

    size = inode_size_value(inode);
    for (uint64 off = 0; off < size; off += block_size) {
        uint32 logical = (uint32)(off / block_size);
        uint32 pos = 0;

        if (read_logical_block(inode, logical, dir_block) != 0)
            return -1;

        while (pos + 8 <= block_size) {
            uint32 entry_ino = le32(dir_block + pos);
            uint16 rec_len = le16(dir_block + pos + 4);
            uint8 nlen = dir_block[pos + 6];
            uint8 ftype = dir_block[pos + 7];
            char name[EXT4_NAME_MAX + 1];

            if (rec_len < 8 || pos + rec_len > block_size)
                break;

            if (entry_ino != 0 && nlen <= EXT4_NAME_MAX) {
                memcpy(name, dir_block + pos + 8, nlen);
                name[nlen] = 0;

                if (cb) {
                    int r = cb(name, entry_ino, ftype, arg);
                    if (r)
                        return r;
                    /*
                     * 回调里可能读文件/查目录，覆盖 dir_block；
                     * 继续解析前把当前目录块读回来（有缓存，成本很低）。
                     */
                    if (read_logical_block(inode, logical, dir_block) != 0)
                        return -1;
                }
            }
            pos += rec_len;
        }
    }
    return 0;
}

int ext4_read_file(const char *path, void *buf, uint32 maxlen, uint32 *outlen)
{
    uint32 ino;
    uint8 type;
    uint64 size;
    uint32 n;

    if (ext4_lookup(path, &ino, &type, &size) != 0)
        return -1;
    if (type != EXT4_FT_REG_FILE)
        return -1;

    if (size > maxlen)
        n = maxlen;
    else
        n = (uint32)size;

    if (ext4_read(ino, 0, buf, n) != (int)n)
        return -1;
    if (outlen)
        *outlen = n;
    return 0;
}
