#include "la.h"
#include "ext4.h"
#include "string.h"

#define USER_STACK_TOP 0x30000000UL

struct elf_ehdr {
    uint8 ident[16];
    uint16 type, machine;
    uint32 version;
    uint64 entry, phoff, shoff;
    uint32 flags;
    uint16 ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct elf_phdr {
    uint32 type, flags;
    uint64 offset, vaddr, paddr, filesz, memsz, align;
};

#define EXEC_MAX_PH 16

static struct elf_ehdr exec_ehdr;
static struct elf_phdr exec_phdrs[EXEC_MAX_PH];

/*
 * 官方 sdcard-la.img 的库放在 <variant>/lib 下：glibc 的
 * PT_INTERP 写的是绝对路径 /lib/ld-linux-loongarch-lp64d.so.1，
 * musl 写的是 /lib/ld-musl-loongarch-lp64d.so.1 但盘上只提供
 * libc.so。RV 侧早就有这套回退，LA 之前只有 ext4_lookup(interp)，
 * 于是所有动态链接的测例（basic 整组）都 exec failed。
 */
static int la_path_prefix(const char *s, const char *p)
{
    while (*p) {
        if (*s++ != *p++)
            return 0;
    }
    return 1;
}

static void la_path_copy(char *d, const char *s, int max)
{
    int n = 0;

    while (s[n] && n < max - 1) {
        d[n] = s[n];
        n++;
    }
    d[n] = 0;
}

/* dir 为空时直接返回 rel；否则拼 dir + "/" + rel */
static void la_path_build(char *out, int max, const char *dir,
                          const char *rel)
{
    int n = 0;

    if (dir && dir[0]) {
        while (dir[n] && n < max - 1) {
            out[n] = dir[n];
            n++;
        }
        if (n < max - 1)
            out[n++] = '/';
    }
    while (*rel && n < max - 1)
        out[n++] = *rel++;
    out[n] = 0;
}

/*
 * 把 /lib64/... 改写成 /lib/...（有的工具链 PT_INTERP 用 lib64，
 * 而测试盘只建了 lib）。
 */
static void la_path_lib64_to_lib(char *out, int max, const char *rel)
{
    if (la_path_prefix(rel, "lib64/")) {
        la_path_build(out, max, "lib", rel + 6);
        return;
    }
    la_path_copy(out, rel, max);
}

static int la_lookup_interp(const char *prog, const char *interp,
                            uint32 *ino, uint8 *type, uint64 *size)
{
    char root[16], other[16], rel[160], cand[220], alt[220];
    const char *v = interp;
    int n = 0;

    if (ext4_lookup(interp, ino, type, size) == 0)
        return 0;

    /* 程序的变体根目录（glibc / musl） */
    while (*prog == '/')
        prog++;
    while (*prog && *prog != '/' && n < (int)sizeof(root) - 1)
        root[n++] = *prog++;
    root[n] = 0;
    if (strcmp(root, "glibc") != 0 && strcmp(root, "musl") != 0)
        root[0] = 0;
    la_path_copy(other, strcmp(root, "musl") == 0 ? "glibc" : "musl",
                 sizeof(other));

    while (*v == '/')
        v++;
    la_path_copy(rel, v, sizeof(rel));

    if (root[0]) {
        la_path_build(cand, sizeof(cand), root, rel);
        if (ext4_lookup(cand, ino, type, size) == 0)
            return 0;
        la_path_lib64_to_lib(alt, sizeof(alt), rel);
        la_path_build(cand, sizeof(cand), root, alt);
        if (ext4_lookup(cand, ino, type, size) == 0)
            return 0;

        /* 官方盘的 /musl/basic 里可能放的是 glibc 编的二进制 */
        la_path_build(cand, sizeof(cand), other, rel);
        if (ext4_lookup(cand, ino, type, size) == 0)
            return 0;
        la_path_build(cand, sizeof(cand), other, alt);
        if (ext4_lookup(cand, ino, type, size) == 0)
            return 0;
    }

    /* 磁盘根 */
    if (ext4_lookup(rel, ino, type, size) == 0)
        return 0;
    if (ext4_lookup(alt, ino, type, size) == 0)
        return 0;

    /* musl 的动态链接器就是 libc.so */
    {
        const char *b = rel;
        int slash = -1, i;

        for (i = 0; rel[i]; i++)
            if (rel[i] == '/')
                slash = i;
        b = (slash >= 0) ? rel + slash + 1 : rel;
        if (la_path_prefix(b, "ld-musl")) {
            if (root[0]) {
                la_path_build(cand, sizeof(cand), root, "lib/libc.so");
                if (ext4_lookup(cand, ino, type, size) == 0)
                    return 0;
                la_path_build(cand, sizeof(cand), other, "lib/libc.so");
                if (ext4_lookup(cand, ino, type, size) == 0)
                    return 0;
            }
            if (ext4_lookup("lib/libc.so", ino, type, size) == 0)
                return 0;
        }
    }
    return -1;
}

static void page_zero(uint64 pa)
{
    memset((void *)pa, 0, PAGE_SIZE);
}

static uint64 new_table(void)
{
    uint64 pa = pmm_alloc_page();

    page_zero(pa);
    return pa;
}

uint64 la_map_page(uint64 root, uint64 va, uint64 pa, uint64 plv, int exec)
{
    uint64 i2 = (va >> 30) & 0x1ff;
    uint64 i1 = (va >> 21) & 0x1ff;
    uint64 i0 = (va >> 12) & 0x1ff;
    uint64 *t2 = (uint64 *)root;
    uint64 *t1, *t0;

    if (!(t2[i2] & PTE_V)) {
        uint64 nt = new_table();

        t2[i2] = nt | PTE_V;
    }
    t1 = (uint64 *)(t2[i2] & ~(PAGE_SIZE - 1));
    if (!(t1[i1] & PTE_V)) {
        uint64 nt = new_table();

        t1[i1] = nt | PTE_V;
    }
    t0 = (uint64 *)(t1[i1] & ~(PAGE_SIZE - 1));
    t0[i0] = (pa & ~(PAGE_SIZE - 1)) | PTE_V | PTE_D |
             PTE_PLV(plv) | PTE_MAT | (exec ? 0 : PTE_NX);
    return 0;
}

uint64 la_pte_lookup(uint64 root, uint64 va)
{
    uint64 i2 = (va >> 30) & 0x1ff;
    uint64 i1 = (va >> 21) & 0x1ff;
    uint64 i0 = (va >> 12) & 0x1ff;
    uint64 *t2 = (uint64 *)root;
    uint64 *t1, *t0;

    if (!(t2[i2] & PTE_V))
        return 0;
    t1 = (uint64 *)(t2[i2] & ~(PAGE_SIZE - 1));
    if (!(t1[i1] & PTE_V))
        return 0;
    t0 = (uint64 *)(t1[i1] & ~(PAGE_SIZE - 1));
    return (t0[i0] & PTE_V) ? t0[i0] : 0;
}

/* 更新已存在映射的 PTE（COW 写时复制用） */
void la_set_pte(uint64 root, uint64 va, uint64 pte)
{
    uint64 i2 = (va >> 30) & 0x1ff;
    uint64 i1 = (va >> 21) & 0x1ff;
    uint64 i0 = (va >> 12) & 0x1ff;
    uint64 *t2 = (uint64 *)root;
    uint64 *t1, *t0;

    if (!(t2[i2] & PTE_V))
        return;
    t1 = (uint64 *)(t2[i2] & ~(PAGE_SIZE - 1));
    if (!(t1[i1] & PTE_V))
        return;
    t0 = (uint64 *)(t1[i1] & ~(PAGE_SIZE - 1));
    t0[i0] = pte;
}

/*
 * 释放一个用户地址空间根：逐级遍历三级页表，归还 PLV=3 的数据页
 * 和页表页本身。内核映射（UART，PLV=0）跳过。
 * 调用时 CPU 处于 DA=1/PG=0，所有页表都是物理地址，直接访问安全。
 */
/*
 * 每个进程自己的“共享映射 VA 区间”。之前用一张全局表记录，任何进程
 * 曾经 MAP_SHARED 过的 VA 之后对所有进程永久生效：后面所有进程同
 * VA 的 fork 都会错误地共享页，而且 la_free_user_root 永远跳过该
 * VA 的页导致泄漏。改为 per-proc，fork 继承、exec 清空。
 */
#define LA_PROC_SHM_RANGES 32
static uint64 shm_va_start[LA_MAX_PROCS][LA_PROC_SHM_RANGES];
static uint64 shm_va_end[LA_MAX_PROCS][LA_PROC_SHM_RANGES];
static int shm_range_count[LA_MAX_PROCS];

static int la_va_is_shared_proc(int pi, uint64 va)
{
    if (pi < 0 || pi >= LA_MAX_PROCS)
        return 0;
    for (int i = 0; i < shm_range_count[pi]; i++)
        if (va >= shm_va_start[pi][i] && va < shm_va_end[pi][i])
            return 1;
    return 0;
}

void la_free_user_root(uint64 root, int owner)
{
    uint64 *t2;
    int i, j, k;

    if (!root)
        return;
    t2 = (uint64 *)root;
    for (i = 0; i < 512; i++) {
        uint64 e2 = t2[i];
        uint64 t1pa;
        uint64 *t1;

        if (!(e2 & PTE_V))
            continue;
        t1pa = e2 & 0x0000fffffffff000ULL;
        t1 = (uint64 *)t1pa;
        for (j = 0; j < 512; j++) {
            uint64 e1 = t1[j];
            uint64 t0pa;
            uint64 *t0;

            if (!(e1 & PTE_V))
                continue;
            t0pa = e1 & 0x0000fffffffff000ULL;
            t0 = (uint64 *)t0pa;
            for (k = 0; k < 512; k++) {
                uint64 pte = t0[k];

                /*
                 * SysV shm 页是父子共享的，不能随某个进程退出而释放；
                 * 否则另一个进程还在用的共享页会被 PMM 重新分配。
                 */
                if ((pte & PTE_V) && (((pte >> 2) & 3) == 3) &&
                    !la_va_is_shared_proc(owner,
                                          ((uint64)i << 30) |
                                          ((uint64)j << 21) |
                                          ((uint64)k << 12)))
                    pmm_free_page(pte & 0x0000fffffffff000ULL);
            }
            pmm_free_page(t0pa);
        }
        pmm_free_page(t1pa);
    }
    pmm_free_page(root);
}

uint64 la_va_to_pa(uint64 va)
{
    uint64 pte = la_pte_lookup(la_pgd_root, va);

    if (!pte)
        return 0;
    /* PTE 高位是 NX/NR/MAT 等标志，物理地址只有低 48 位 */
    return ((pte & 0x0000fffffffff000ULL) | (va & (PAGE_SIZE - 1)));
}

void la_copy_user(void *dst, uint64 uva, uint64 len)
{
    uint8 *d = (uint8 *)dst;

    while (len) {
        uint64 pa = la_va_to_pa(uva);
        uint64 off = uva & (PAGE_SIZE - 1);
        uint64 n = PAGE_SIZE - off;

        if (n > len)
            n = len;
        if (!pa) {          /* 未映射：用 0 填充，避免内核异常 */
            memset(d, 0, n);
        } else {
            memcpy(d, (const void *)pa, n);
        }
        d += n;
        uva += n;
        len -= n;
    }
}

static uint64 load_elf(uint64 root, const uint8 *img, uint64 size)
{
    const struct elf_ehdr *eh = (const struct elf_ehdr *)img;
    const struct elf_phdr *ph;
    uint64 i;

    if (size < sizeof(*eh) || eh->machine != 258) {   /* EM_LOONGARCH */
        uart_puts("[elf] bad image\n");
        return 0;
    }

    for (i = 0; i < eh->phnum; i++) {
        uint64 off = eh->phoff + i * eh->phentsize;
        uint64 v, end;

        if (off + sizeof(*ph) > size)
            break;
        ph = (const struct elf_phdr *)(img + off);
        if (ph->type != 1 || ph->memsz == 0)       /* PT_LOAD */
            continue;

        v = ph->vaddr & ~(PAGE_SIZE - 1);
        end = ph->vaddr + ph->memsz;
        for (; v < end; v += PAGE_SIZE) {
            uint64 pa = pmm_alloc_page();

            page_zero(pa);
            {
                uint64 fstart = ph->vaddr;
                uint64 fend = ph->vaddr + ph->filesz;
                uint64 iend = ph->vaddr + ph->memsz;
                uint64 s, e;

                if (fend > iend)
                    fend = iend;
                if (ph->filesz == 0 || ph->offset >= size) {
                    fend = ph->vaddr;
                } else if (size - ph->offset < fend - ph->vaddr) {
                    fend = ph->vaddr + (size - ph->offset);
                }
                s = (v > fstart) ? v : fstart;
                e = (v + PAGE_SIZE < fend) ? v + PAGE_SIZE : fend;
                if (s < e)
                    memcpy((uint8 *)pa + (s - v),
                           img + ph->offset + (s - ph->vaddr), e - s);
            }
            la_map_page(root, v, pa, 3, 1);
        }
    }
    return eh->entry;
}

void la_map_user_stack(uint64 root)
{
    uint64 v;

    /*
     * sigreturn 跳板：asm-generic 的 rt_sigaction 没有 sa_restorer，
     * 内核投递信号时把 handler 的 ra 指向这一页（两条指令：
     * a7=139; syscall）。放在用户栈顶之上，不会被栈增长踩到。
     */
    {
        uint64 pa = pmm_alloc_page();
        uint32 *q = (uint32 *)pa;

        if (pa) {
            for (int i = 0; i < (int)(PAGE_SIZE / 4); i++)
                q[i] = 0;
            q[0] = 0x03822c0b;         /* ori $r11,$r0,0x8b (a7=139) */
            q[1] = 0x002b0000;         /* syscall 0 */
            la_map_page(root, LA_SIGTRAMP_ADDR, pa, 3, 1);
        }
    }

    for (v = USER_STACK_TOP - 4 * PAGE_SIZE; v < USER_STACK_TOP;
         v += PAGE_SIZE) {
        uint64 pa = pmm_alloc_page();

        page_zero(pa);
        la_map_page(root, v, pa, 3, 0);
    }
}

void la_map_kernel_bits(uint64 root)
{
    /* UART 页：trap 在 PG 模式下要打印串口 */
    la_map_page(root, 0x1fe00000, 0x1fe00000, 0, 0);
}

/* SysV 共享内存 / MAP_SHARED 区间：fork 时这些页保持共享物理页 */
void la_vm_mark_shared(uint64 va, uint64 len)
{
    int pi = proc_owner_index();

    if (pi < 0 || pi >= LA_MAX_PROCS)
        return;
    for (int i = 0; i < shm_range_count[pi]; i++)
        if (shm_va_start[pi][i] == va && shm_va_end[pi][i] == va + len)
            return;
    if (shm_range_count[pi] < LA_PROC_SHM_RANGES) {
        int n = shm_range_count[pi]++;

        shm_va_start[pi][n] = va;
        shm_va_end[pi][n] = va + len;
    }
}

void la_vm_clear_shared(void)
{
    int pi = proc_owner_index();

    if (pi >= 0 && pi < LA_MAX_PROCS)
        shm_range_count[pi] = 0;
}

void la_vm_inherit_shared(int parent, int child)
{
    if (parent < 0 || parent >= LA_MAX_PROCS ||
        child < 0 || child >= LA_MAX_PROCS)
        return;
    shm_range_count[child] = shm_range_count[parent];
    for (int i = 0; i < shm_range_count[parent]; i++) {
        shm_va_start[child][i] = shm_va_start[parent][i];
        shm_va_end[child][i] = shm_va_end[parent][i];
    }
}

/* MAP_STACK：glibc 线程栈一次 mmap 8MB+guard，若 eager 映射，
 * 百来个并发线程就能吃光 1GB 页池（libcbench 的 pthread 测试）。
 * 只登记区间，缺页时再分配清零页。 */
#define LA_LAZY_MAX 1024
struct la_lazy_range {
    uint64 start;
    uint64 end;
    int owner;
};
static struct la_lazy_range lz[LA_LAZY_MAX] = {
    [0 ... LA_LAZY_MAX - 1] = { .owner = -1, .start = 0, .end = 0 }
};

int la_vm_mark_lazy(uint64 va, uint64 len)
{
    int owner = proc_owner_index();
    uint64 end = va + len;

    if (end <= va)
        return 0;
    for (int i = 0; i < LA_LAZY_MAX; i++) {
        if (lz[i].owner == owner && lz[i].end == va) {
            lz[i].end = end;
            return 1;
        }
        if (lz[i].owner == owner && lz[i].start == end) {
            lz[i].start = va;
            return 1;
        }
    }
    for (int i = 0; i < LA_LAZY_MAX; i++) {
        if (lz[i].owner < 0) {
            lz[i].owner = owner;
            lz[i].start = va;
            lz[i].end = end;
            return 1;
        }
    }
    return 0;
}

int la_vm_is_lazy(uint64 va)
{
    int owner = proc_owner_index();

    for (int i = 0; i < LA_LAZY_MAX; i++)
        if (lz[i].owner == owner && va >= lz[i].start && va < lz[i].end)
            return 1;
    return 0;
}

void la_vm_unmark_lazy(uint64 va, uint64 len)
{
    int owner = proc_owner_index();
    uint64 end = va + len;
    int i = 0;

    if (end <= va)
        return;
    while (i < LA_LAZY_MAX) {
        uint64 s = lz[i].start, e = lz[i].end;

        if (lz[i].owner != owner || e <= va || s >= end) {
            i++;
            continue;
        }
        if (s >= va && e <= end) {
            lz[i].owner = -1;
            i++;
            continue;
        }
        if (s < va && e <= end) {
            lz[i].end = va;
            i++;
            continue;
        }
        if (s >= va && e > end) {
            lz[i].start = end;
            i++;
            continue;
        }
        lz[i].end = va;
        for (int j = 0; j < LA_LAZY_MAX; j++) {
            if (lz[j].owner < 0) {
                lz[j].owner = owner;
                lz[j].start = end;
                lz[j].end = e;
                break;
            }
        }
        i++;
    }
}

void la_vm_clear_lazy_owner(int owner)
{
    for (int i = 0; i < LA_LAZY_MAX; i++)
        if (lz[i].owner == owner)
            lz[i].owner = -1;
}

void la_vm_inherit_lazy(int parent, int child)
{
    if (parent < 0 || parent >= LA_MAX_PROCS ||
        child < 0 || child >= LA_MAX_PROCS)
        return;
    for (int i = 0; i < LA_LAZY_MAX; i++) {
        if (lz[i].owner != parent)
            continue;
        for (int j = 0; j < LA_LAZY_MAX; j++) {
            if (lz[j].owner < 0) {
                lz[j].owner = child;
                lz[j].start = lz[i].start;
                lz[j].end = lz[i].end;
                break;
            }
        }
    }
}

uint64 la_vm_copy_root(uint64 src_root)
{
    /*
     * COW fork：只复制页表结构，用户数据页父子共享并加引用计数；
     * 可写页清掉 PTE.D（QEMU LA 用 D 位表示可写，store 到 D=0 的
     * 页会触发 PME 页修改异常，ecode=4），并打 PTE_COW 标记，
     * 写时由 la_trap_c 复制成私有页。父进程的 PTE 同步清 D，
     * 否则父进程 TLB 里旧的 D=1 项会直接写穿到共享页。
     * 只处理用户页（PLV=3），内核区由 refill 的恒等映射负责。
     */
    uint64 dst = new_table();
    uint64 i, j, k;
    uint64 *s2 = (uint64 *)src_root;
    uint64 *d2 = (uint64 *)dst;
    int changed = 0;

    for (i = 0; i < 512; i++) {
        uint64 e2;

        if (!(s2[i] & PTE_V))
            continue;
        e2 = s2[i];
        {
            uint64 t1 = new_table();
            uint64 *s1 = (uint64 *)(e2 & ~(PAGE_SIZE - 1));
            uint64 *d1 = (uint64 *)t1;

            d2[i] = t1 | PTE_V;
            for (j = 0; j < 512; j++) {
                uint64 e1;

                if (!(s1[j] & PTE_V))
                    continue;
                e1 = s1[j];
                {
                    uint64 t0 = new_table();
                    uint64 *s0 = (uint64 *)(e1 & ~(PAGE_SIZE - 1));
                    uint64 *d0 = (uint64 *)t0;

                    d1[j] = t0 | PTE_V;
                    for (k = 0; k < 512; k++) {
                        uint64 pte;

                        if (!(s0[k] & PTE_V))
                            continue;
                        pte = s0[k];
                        if (((pte >> 2) & 3) != 3)
                            continue;   /* 内核映射不复制 */
                        /* 父进程标记的共享映射区间：父子共享同一物理页，
                         * 保持可写，不做 COW（沿用原有共享区间模型）。 */
                        if (la_va_is_shared_proc(proc_owner_index(),
                                                 ((uint64)i << 30) |
                                                 ((uint64)j << 21) |
                                                 ((uint64)k << 12))) {
                            d0[k] = pte;
                            continue;
                        }
                        {
                            uint64 pa = pte & PTE_PA_MASK;
                            uint64 cow;

                            pmm_ref_inc(pa);
                            cow = (pte & ~(PTE_D | PTE_COW)) | PTE_COW;
                            s0[k] = cow;     /* 父进程也变只读共享 */
                            d0[k] = cow;
                            changed = 1;
                        }
                    }
                }
            }
        }
    }
    la_map_kernel_bits(dst);
    if (changed) {
        /* 父进程当前地址空间 TLB 里还缓存着 D=1 的旧项，必须清掉 */
        __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory");
        la_tlb_prefill_kernel();
    }
    return dst;
}

uint64 la_unmap_page(uint64 root, uint64 va)
{
    uint64 i2 = (va >> 30) & 0x1ff;
    uint64 i1 = (va >> 21) & 0x1ff;
    uint64 i0 = (va >> 12) & 0x1ff;
    uint64 *t2 = (uint64 *)root;
    uint64 *t1, *t0;
    uint64 pte;

    if (!(t2[i2] & PTE_V))
        return 0;
    t1 = (uint64 *)(t2[i2] & ~(PAGE_SIZE - 1));
    if (!(t1[i1] & PTE_V))
        return 0;
    t0 = (uint64 *)(t1[i1] & ~(PAGE_SIZE - 1));
    pte = t0[i0];
    if (!(pte & PTE_V))
        return 0;
    t0[i0] = 0;
    return pte & 0x0000fffffffff000ULL;
}

/* MAP_FIXED / munmap：解除 [va,va+len) 映射并归还物理页（shm 页除外） */
void la_vm_unmark_prot_none(uint64 va, uint64 len);

void la_vm_unmap_range(uint64 va, uint64 len)
{
    uint64 v;

    la_vm_unmark_lazy(va, len);
    la_vm_unmark_prot_none(va, len);
    for (v = va & ~(PAGE_SIZE - 1); v < va + len; v += PAGE_SIZE) {
        uint64 pa = la_unmap_page(la_pgd_root, v);

        if (pa && !la_va_is_shared_proc(proc_owner_index(), v))
            pmm_free_page(pa);
    }
}

static int la_va_in_prot_none(uint64 va);

/*
 * 内核写用户页（syscall 结果、信号帧等）同样要遵守 COW：fork 后
 * 父子共享的页清过 PTE.D 并打了 PTE_COW，硬件 PME 只覆盖用户态
 * store。如果内核直接按物理地址写，会改穿到另一进程的页（例如
 * 子进程 read() 到栈/全局缓冲时污染父进程数据）。写前先复制一份
 * 私有页并递减旧页引用。
 */
static void la_cow_make_writable(uint64 va)
{
    uint64 page = va & ~(PAGE_SIZE - 1);
    uint64 pte = la_pte_lookup(la_pgd_root, page);

    if (!(pte & PTE_V) || !(pte & PTE_COW))
        return;
    {
        uint64 old = pte & PTE_PA_MASK;
        uint64 npa = pmm_alloc_page();
        uint64 npte;

        memcpy((void *)npa, (const void *)old, PAGE_SIZE);
        npte = (pte & ~(PTE_PA_MASK | PTE_COW | PTE_D)) |
               (npa & PTE_PA_MASK) | PTE_D;
        la_set_pte(la_pgd_root, page, npte);
        pmm_free_page(old);
        __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory");
        la_tlb_prefill_kernel();
    }
}

/* 写入 lazy（MAP_STACK/MAP_NORESERVE）或栈增长区但尚未映射的页：
 * 内核 copy-in 前先按需建立零页，避免数据被静默丢弃。 */
static void la_prepare_user_write(uint64 va)
{
    uint64 page = va & ~(PAGE_SIZE - 1);

    if (la_pte_lookup(la_pgd_root, page)) {
        la_cow_make_writable(va);
        return;
    }
    if (la_va_in_prot_none(va))
        return;
    if (!la_vm_is_lazy(va) &&
        !(va < USER_STACK_TOP && va + 8 * 1024 * 1024ULL >= USER_STACK_TOP))
        return;
    {
        uint64 pa = pmm_alloc_page();

        memset((void *)pa, 0, PAGE_SIZE);
        la_map_page(la_pgd_root, page, pa, 3, 0);
        __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory");
        la_tlb_prefill_kernel();
    }
}

void la_put_user(uint64 uva, uint64 val, int len)
{
    int done = 0;

    while (done < len) {
        uint64 va = uva + (uint64)done;
        uint64 off = va & (PAGE_SIZE - 1);
        uint64 n = PAGE_SIZE - off;
        uint64 pa;
        uint64 k;

        if (n > (uint64)(len - done))
            n = (uint64)(len - done);
        la_prepare_user_write(va);
        pa = la_va_to_pa(va);
        if (pa) {
            uint8 *d = (uint8 *)pa;

            for (k = 0; k < n; k++) {
                int sh = 8 * (done + (int)k);

                d[k] = (sh < 64) ? (uint8)(val >> sh) : 0;
            }
        }
        done += (int)n;
    }
}

void la_put_user_buf(uint64 uva, const void *src, uint64 len)
{
    const uint8 *s = (const uint8 *)src;

    while (len) {
        uint64 pa;
        uint64 off = uva & (PAGE_SIZE - 1);
        uint64 n = PAGE_SIZE - off;

        la_prepare_user_write(uva);
        pa = la_va_to_pa(uva);
        if (n > len)
            n = len;
        if (pa)
            memcpy((void *)pa, s, n);
        s += n;
        uva += n;
        len -= n;
    }
}

/* PROT_NONE 区间（LTP tst_get_bad_addr 用它拿 EFAULT 地址） */
#define LA_PROTNONE_RANGES 256
static uint64 pn_start[LA_PROTNONE_RANGES];
static uint64 pn_end[LA_PROTNONE_RANGES];
static int pn_count;

static int la_va_in_prot_none(uint64 va)
{
    for (int i = 0; i < pn_count; i++)
        if (va >= pn_start[i] && va < pn_end[i])
            return 1;
    return 0;
}

/* exec 后旧程序的 PROT_NONE 区间失效（VA 会被新程序重新使用） */
void la_vm_clear_prot_none(void)
{
    pn_count = 0;
}

void la_vm_mark_prot_none(uint64 va, uint64 len)
{
    for (int i = 0; i < pn_count; i++)
        if (pn_start[i] == va && pn_end[i] == va + len)
            return;
    if (pn_count < LA_PROTNONE_RANGES) {
        pn_start[pn_count] = va;
        pn_end[pn_count] = va + len;
        pn_count++;
    }
}

/* mprotect：从 PROT_NONE 区间列表中移除 [va,va+len)，必要时拆分。 */
void la_vm_unmark_prot_none(uint64 va, uint64 len)
{
    uint64 end = va + len;
    int i = 0;

    if (end < va)
        return;
    while (i < pn_count) {
        uint64 s = pn_start[i], e = pn_end[i];

        if (e <= va || s >= end) {
            i++;
            continue;
        }
        if (s >= va && e <= end) {
            pn_count--;
            pn_start[i] = pn_start[pn_count];
            pn_end[i] = pn_end[pn_count];
            continue;
        }
        if (s < va && e <= end) {
            pn_end[i] = va;
            i++;
            continue;
        }
        if (s >= va && e > end) {
            pn_start[i] = end;
            i++;
            continue;
        }
        /* s < va && e > end：中间一段解除保护，拆成左右两段 */
        pn_end[i] = va;
        if (pn_count < LA_PROTNONE_RANGES) {
            pn_start[pn_count] = end;
            pn_end[pn_count] = e;
            pn_count++;
        }
        i++;
    }
}

void la_vm_protect(uint64 va, uint64 len, int prot)
{
    if (!len)
        return;
    if (prot == 0)
        la_vm_mark_prot_none(va, len);
    else
        la_vm_unmark_prot_none(va, len);
}

/* 用户地址是否可读（已映射且不在 PROT_NONE 区间），否则 EFAULT */
int la_user_ok(uint64 uva)
{
    if (la_va_in_prot_none(uva))
        return 0;
    if (la_va_to_pa(uva))
        return 1;
    /* 已登记但尚未缺页的 lazy 区间/栈增长区仍是合法用户地址 */
    if (la_vm_is_lazy(uva))
        return 1;
    if (uva < USER_STACK_TOP &&
        uva + 8 * 1024 * 1024ULL >= USER_STACK_TOP)
        return 1;
    return 0;
}

uint64 la_get_user(uint64 uva, int len)
{
    uint64 v = 0;
    int done = 0;

    while (done < len) {
        uint64 va = uva + (uint64)done;
        uint64 off = va & (PAGE_SIZE - 1);
        uint64 pa = la_va_to_pa(va);
        uint64 n = PAGE_SIZE - off;
        uint64 k;

        if (n > (uint64)(len - done))
            n = (uint64)(len - done);
        if (pa) {
            const uint8 *p = (const uint8 *)pa;

            for (k = 0; k < n; k++) {
                int sh = 8 * (done + (int)k);

                if (sh < 64)
                    v |= (uint64)p[k] << sh;
            }
        }
        done += (int)n;
    }
    return v;
}

/*
 * invltlb 之后 TLB 是空的。第一次用户态取指会触发 TLBR，而 TLBR
 * 入口自身要先保存寄存器到 0x21c000 的 trap 栈、再调用 C；这些访问
 * 仍处于 PG=1，若内核代码/栈没有 TLB 项就会再次 TLBR，嵌套后落到
 * 通用异常入口（日志里的 estat=0x70000 就是这个）。
 * 在每次 invltlb 之后把内核恒等映射的 TLB 项预先填好。
 */
static void tlb_fill_pair(uint64 va, uint64 pa)
{
    uint64 flags = PTE_V | PTE_D | PTE_MAT;

    csr_write(CSR_TLBREHI, (va & ~0x1fffULL) | 12);
    csr_write(CSR_TLBRELO0, (pa & ~0x1fffULL) | flags);
    /* LO1 是 8KB 对里的奇数页：保留 bit12，不能再用 ~0x1fff 清掉 */
    csr_write(CSR_TLBRELO1, ((pa & ~0x1fffULL) + PAGE_SIZE) | flags);
    __asm__ volatile("tlbfill" ::: "memory");
}

void la_tlb_prefill_kernel(void)
{
    /*
     * 只预填 TLBR 入口页（0x202000）：
     * 入口的第一条取指发生在 DA 切换之前，必须有 TLB 项；
     * 之后的保存/调用 C/恢复全部在 DA 模式（物理地址）下完成，
     * 不再需要任何内核 TLB 项。填多了反而可能把这一项挤出
     * QEMU 的小容量 TLB（之前填 256 项就出现了这个问题）。
     */
    tlb_fill_pair(0x202000, 0x202000);
}

static void la_launch(uint64 root, uint64 entry, uint64 sp)
{
    /*
     * 用户态异常（syscall/时钟）进入内核时 QEMU 只清 PLV/IE，
     * CRMD.PG 保持 1：trap 入口是在开分页的 PLV0 下跑的。
     * 所以把内核代码/固定数据区/UART 也恒等映射进用户页表（PLV0）。
     */
    la_map_kernel_bits(root);

    /* QEMU 把 CSR_PGD 标记为只读（写会触发 INE），
     * 页表基址写 PGDL/PGDH 即可；我们的软件遍历用 la_pgd_root。 */
    csr_write(CSR_PGDL, root);
    csr_write(CSR_PGDH, 0);
    csr_write(CSR_ASID, 0);
    csr_write(CSR_EUEN, 1);              /* FPE */
    la_tlb_prefill_kernel();

    /* ertn 后：PLV3、开中断、开分页 */
    csr_write(CSR_PRMD, PRMD_PLV3 | CRMD_IE | PRMD_PG);
    csr_write(CSR_ERA, entry);

    uart_puts("[user] entering at ");
    uart_puthex(entry);
    uart_puts("\n");

    /*
     * 普通 ertn 只恢复 PLV/IE，不会把 CRMD 从 DA=1/PG=0 切到分页模式。
     * 借用 TLBR refill 的 ertn 路径（ISTLBR=1）完成"首次进入用户态"：
     * 它会自动 CRMD.DA=0、PG=1，并从 TLBRPRMD 恢复 PLV/IE。
     */
    csr_write(CSR_TLBRERA, (entry & ~3ULL) | 1);       /* ISTLBR=1 */
    csr_write(CSR_TLBRPRMD, PRMD_PLV3 | CRMD_IE);      /* PPLV=3, PIE=1 */

    __asm__ volatile("move $sp, %0" :: "r"(sp) : "memory");
    __asm__ volatile("ertn");
    for (;;)
        ;
}

/*
 * QEMU LoongArch virt 的 syscon（DT 里 /poweroff，regmap ged@100e001c）：
 * 向 0x100e001c 写 0x34 关机。不关机的话评测机 LA 那轮只能等满
 * qemu.timeout，日志虽然能收，但整个评测会多耗两小时。
 */
void la_poweroff(void)
{
    pmm_print_stats();
    *(volatile unsigned char *)(0x100e001cUL) = 0x34;
    for (;;)
        __asm__ volatile("idle 0");
}

void la_run_user(const void *img, uint64 size)
{
    uint64 root, entry, brk;

    if (la_load_elf_image(img, size, &root, &entry, &brk) != 0) {
        uart_puts("[elf] load failed\n");
        return;
    }
    la_pgd_root = root;
    /* 没有磁盘/init 时的嵌入式入口也必须初始化进程表，
     * 否则 clone/fork 里 procs[0].root 是 0，复制页表会踩空。 */
    proc_init(root, entry);
    la_launch(root, entry, USER_STACK_TOP - 16);
}

/* 从 ext4 直接加载 ELF，返回 root 和 entry（不进入用户态） */
#define INTERP_BASE 0x400000000UL

static int load_ext4_segments(uint64 root, uint32 ino, uint64 base,
                              uint64 *out_brk, uint64 *out_phdr,
                              uint64 *out_entry, int *out_phnum,
                              int *out_phent)
{
    int n, i;
    uint64 v, brk_end = 0, phdr_va = 0;

    if (ext4_read(ino, 0, &exec_ehdr, sizeof(exec_ehdr)) !=
        (int)sizeof(exec_ehdr))
        return -1;
    if (exec_ehdr.machine != 258 || exec_ehdr.phnum == 0 ||
        exec_ehdr.phnum > EXEC_MAX_PH)
        return -1;
    n = exec_ehdr.phnum * exec_ehdr.phentsize;
    if (n > (int)sizeof(exec_phdrs))
        return -1;
    if (ext4_read(ino, exec_ehdr.phoff, exec_phdrs, n) != n)
        return -1;

    for (i = 0; i < exec_ehdr.phnum; i++) {
        struct elf_phdr *ph = &exec_phdrs[i];

        if (ph->type == 1 && phdr_va == 0)
            phdr_va = ph->vaddr + base - ph->offset + exec_ehdr.phoff;
        if (ph->type != 1 || ph->memsz == 0)
            continue;
        if (ph->vaddr + ph->memsz + base > brk_end)
            brk_end = ph->vaddr + ph->memsz + base;
        for (v = (ph->vaddr + base) & ~(PAGE_SIZE - 1);
             v < ph->vaddr + base + ph->memsz; v += PAGE_SIZE) {
            uint64 pa = pmm_alloc_page();
            uint64 va0 = v < ph->vaddr + base ? ph->vaddr + base : v;
            uint64 va1 = v + PAGE_SIZE;
            uint64 fend = ph->vaddr + base + ph->filesz;

            page_zero(pa);
            if (va1 > fend)
                va1 = fend;
            if (va0 < va1) {
                uint64 off = ph->offset + (va0 - (ph->vaddr + base));

                if (ext4_read(ino, off, (void *)(pa + (va0 - v)),
                              (uint32)(va1 - va0)) < 0)
                    return -1;
            }
            la_map_page(root, v, pa, 3, 1);
        }
    }

    *out_brk = (brk_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    *out_phdr = phdr_va;
    *out_entry = base + exec_ehdr.entry;
    *out_phnum = exec_ehdr.phnum;
    *out_phent = exec_ehdr.phentsize;
    return 0;
}

int la_load_elf_ext4(const char *path, uint64 *out_root, uint64 *out_entry,
                     uint64 *out_phdr, int *out_phnum, int *out_phent,
                     uint64 *out_brk, uint64 *out_at_base,
                     uint64 *out_at_entry)
{
    uint32 ino, iino;
    uint8 type, itype;
    uint64 size, isize, entry, root, brk_end = 0, phdr_va = 0;
    uint64 at_base = 0, main_entry = 0, interp_entry = 0;
    uint64 main_base = 0;
    int phnum = 0, phent = 0;
    char interp[160];

    interp[0] = 0;
    if (!ext4_present() || ext4_lookup(path, &ino, &type, &size) != 0)
        return -2;                     /* ENOENT */
    if (ext4_read(ino, 0, &exec_ehdr, sizeof(exec_ehdr)) !=
        (int)sizeof(exec_ehdr))
        return -8;                     /* ENOEXEC */
    if (exec_ehdr.machine != 258 || exec_ehdr.phnum == 0 ||
        exec_ehdr.phnum > EXEC_MAX_PH)
        return -8;
    {
        int n = exec_ehdr.phnum * exec_ehdr.phentsize;

        if (n > (int)sizeof(exec_phdrs))
            return -8;
        if (ext4_read(ino, exec_ehdr.phoff, exec_phdrs, n) != n)
            return -8;
    }
    /* ET_DYN(3)：PIE 主程序给一个固定高基址。不能放在 0x10000：
     * 内核把 trapframe/页表/栈固定在 0x218000~0x240000，而用户程序
     * 的 .bss 可能有好几 MB（iozone 的 BSS 就有 3.6MB），会覆盖到
     * 0x200000+。TLB refill 发现用户页表里有 0x200000 的映射时会把
     * 内核 EENTRY 页(0x201000)也填成用户物理页，下一次时钟中断取指
     * 就变成执行用户数据，整机死循环。 */
    if (exec_ehdr.type == 3)
        main_base = 0x120000000UL;
    main_entry = main_base + exec_ehdr.entry;

    /* 找 PT_INTERP 并读出解释器路径（在覆盖 exec_* 之前做） */
    for (int k = 0; k < exec_ehdr.phnum; k++) {
        if (exec_phdrs[k].type == 3 && exec_phdrs[k].filesz > 0 &&
            exec_phdrs[k].filesz < sizeof(interp)) {
            uint32 len = exec_phdrs[k].filesz;

            if (ext4_read(ino, exec_phdrs[k].offset, interp, len) !=
                (int)len)
                return -8;
            interp[len] = 0;
            break;
        }
    }

    root = new_table();
    if (load_ext4_segments(root, ino, main_base, &brk_end, &phdr_va,
                           &entry, &phnum, &phent) != 0)
        return -8;

    if (interp[0]) {
        uint64 ibase = INTERP_BASE;
        uint64 main_brk = brk_end;
        uint64 dummy;

        /*
         * PT_INTERP 是 /lib/...，但官方测试盘把库放在
         * <variant>/lib 下，且 musl 只提供 libc.so。
         */
        if (la_lookup_interp(path, interp, &iino, &itype, &isize) != 0)
            return -2;
        /* 解释器若是 ET_DYN，加一个固定基址；ET_EXEC 则按链接地址 */
        {
            struct elf_ehdr tmp;

            if (ext4_read(iino, 0, &tmp, sizeof(tmp)) != (int)sizeof(tmp))
                return -8;
            /* ET_EXEC(2) 按链接地址加载；ET_DYN(3) 才加基址 */
            if (tmp.type == 2)
                ibase = 0;
        }
        if (load_ext4_segments(root, iino, ibase, &dummy, &phdr_va,
                               &interp_entry, &phnum, &phent) != 0)
            return -8;
        at_base = ibase;
        entry = interp_entry;
        brk_end = main_brk;            /* 程序 break 仍以主程序为界 */

        /* 重新读主程序的 phdr 信息给 auxv（load_ext4_segments 覆盖了） */
        if (ext4_read(ino, 0, &exec_ehdr, sizeof(exec_ehdr)) ==
            (int)sizeof(exec_ehdr)) {
            int n = exec_ehdr.phnum * exec_ehdr.phentsize;

            if (n <= (int)sizeof(exec_phdrs) &&
                ext4_read(ino, exec_ehdr.phoff, exec_phdrs, n) == n) {
                phdr_va = 0;
                for (int k = 0; k < exec_ehdr.phnum; k++) {
                    if (exec_phdrs[k].type == 1) {
                        phdr_va = exec_phdrs[k].vaddr + main_base -
                                  exec_phdrs[k].offset + exec_ehdr.phoff;
                        break;
                    }
                }
                phnum = exec_ehdr.phnum;
                phent = exec_ehdr.phentsize;
            }
        }
    }

    la_map_user_stack(root);
    la_map_kernel_bits(root);
    *out_root = root;
    *out_entry = entry;
    if (out_phdr)
        *out_phdr = phdr_va;
    if (out_phnum)
        *out_phnum = phnum;
    if (out_phent)
        *out_phent = phent;
    if (out_brk)
        *out_brk = brk_end;
    if (out_at_base)
        *out_at_base = at_base;
    if (out_at_entry)
        *out_at_entry = main_entry;
    return 0;
}

int la_load_elf_image(const void *img, uint64 size, uint64 *out_root,
                      uint64 *out_entry, uint64 *out_brk)
{
    uint64 root = new_table();
    uint64 entry = load_elf(root, (const uint8 *)img, size);

    if (!entry)
        return -1;
    la_map_user_stack(root);
    la_map_kernel_bits(root);
    *out_root = root;
    *out_entry = entry;
    if (out_brk)
        *out_brk = 0;
    return 0;
}

/* 首次进入用户态（boot 还在 DA 模式，需要 TLBR 的 ertn 路径） */
void la_enter_user(uint64 root, uint64 entry, uint64 sp)
{
    la_launch(root, entry, sp);
}

int la_exec_ext4(const char *path)
{
    uint64 root, entry;

    if (la_load_elf_ext4(path, &root, &entry, 0, 0, 0, 0, 0, 0) != 0)
        return -1;
    la_pgd_root = root;
    uart_puts("[exec] ");
    uart_puts(path);
    uart_puts(" entry=");
    uart_puthex(entry);
    uart_puts("\n");
    la_launch(root, entry, USER_STACK_TOP - 16);
    return 0;
}
