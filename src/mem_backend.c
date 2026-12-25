/* src/mem_backend.c — guest RAM 的 host 内存分配 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>

#include "vmm.h"
#include "opts.h"
#include "mem_backend.h"

/* Linux 5.14 加入；取值来自 include/uapi/asm-generic/mman-common.h，
 * 头文件比运行的内核旧时补上 */
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif

int mem_backend_parse(const char *arg, struct mem_backend *b)
{
    static const char *const anon_props[] = {
        "type", "prealloc", "lock", NULL };
    static const char *const memfd_props[] = {
        "type", "hugetlb", "prealloc", "lock", NULL };
    const char *const *props;
    const char *type;
    struct opts o;
    int r = VMM_ERR_INVAL;

    memset(b, 0, sizeof(*b));
    if (opts_parse(&o, "--mem-backend", arg, "type") != VMM_OK)
        return VMM_ERR_INVAL;
    type = opts_require(&o, "type");
    if (!type)
        goto out;
    if (!strcmp(type, "anon")) {
        b->type = MEM_BACKEND_ANON;
        props = anon_props;
    } else if (!strcmp(type, "memfd")) {
        b->type = MEM_BACKEND_MEMFD;
        props = memfd_props;
    } else {
        vmm_err("--mem-backend %s: unknown type '%s' (valid: anon, memfd)",
                arg, type);
        goto out;
    }
    if (opts_check_keys(&o, props) != VMM_OK ||
        opts_get_bool(&o, "hugetlb", false, &b->hugetlb) != VMM_OK ||
        opts_get_bool(&o, "prealloc", false, &b->prealloc) != VMM_OK ||
        opts_get_bool(&o, "lock", false, &b->lock) != VMM_OK)
        goto out;
    /* hugetlb 页不在 LRU 上，本来就不会被换出。mlock 对它不设 VM_LOCKED，
     * 却照样按 RLIMIT_MEMLOCK 计数，只会让大内存的 guest 无故启动失败 */
    if (b->hugetlb && b->lock) {
        vmm_err("--mem-backend %s: lock=on is meaningless with hugetlb=on "
                "(huge pages are never swapped out)", arg);
        goto out;
    }
    r = VMM_OK;
out:
    opts_free(&o);
    return r;
}

/* 建好承载文件：长度固定为 size，并封住长度。
 * 文件会交给别的进程，对方 ftruncate 缩短它之后，VMM 访问被截掉的那部分
 * 映射会收到 SIGBUS，所以封上 SHRINK 和 GROW；再封上 SEAL 本身，防止对方
 * 加 F_SEAL_FUTURE_WRITE 让后来的进程只能只读映射。 */
static int open_memfd(const struct mem_backend *b, uint64_t size)
{
    unsigned int flags = MFD_CLOEXEC | MFD_ALLOW_SEALING;
    struct stat st;
    int fd;

    if (b->hugetlb)
        flags |= MFD_HUGETLB;
    fd = memfd_create("guest-ram", flags);
    if (fd < 0) {
        vmm_err("memfd_create(%s): %s", b->hugetlb ? "MFD_HUGETLB" : "",
                strerror(errno));
        return -1;
    }
    /* hugetlbfs 文件的 st_blksize 就是它的大页大小。长度不是大页的整数倍时
     * ftruncate 只会报 EINVAL，看不出该怎么改 */
    if (b->hugetlb) {
        if (fstat(fd, &st) < 0) {
            vmm_err("fstat guest RAM memfd: %s", strerror(errno));
            goto fail;
        }
        if (size % (uint64_t)st.st_blksize) {
            vmm_err("--mem must be a multiple of the huge page size (%lld KiB) "
                    "with hugetlb=on", (long long)st.st_blksize >> 10);
            goto fail;
        }
    }
    if (ftruncate(fd, (off_t)size) < 0) {
        vmm_err("ftruncate guest RAM memfd to %llu MiB: %s",
                (unsigned long long)(size >> 20), strerror(errno));
        goto fail;
    }
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) < 0) {
        vmm_err("sealing guest RAM memfd: %s", strerror(errno));
        goto fail;
    }
    return fd;
fail:
    close(fd);
    return -1;
}

static void *map_ram(const struct mem_backend *b, uint64_t size, int fd, int flags)
{
    void *p;

    if (b->type == MEM_BACKEND_ANON)
        /* MAP_NORESERVE：guest 大部分页在启动后很久都不会被碰到，
         * 不预留 swap 让几 GiB 的 VM 启动瞬间完成。真正的物理页在 guest
         * 第一次访问触发 EPT/NPT violation 时，由 host 的缺页路径按需分配。 */
        p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    else
        /* 不带 MAP_NORESERVE：对 hugetlb 文件，mmap 这一步就从大页池里
         * 预留全部页，池子不够时这里返回 ENOMEM；带上它则推迟到 guest
         * 碰到某一页才分配，分配不到时 VMM 收到 SIGBUS。shmem 文件建立时
         * 已经不计入 overcommit，这个标志对它没有作用。 */
        p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | flags, fd, 0);
    if (p == MAP_FAILED) {
        vmm_err("mmap guest RAM (%llu MiB): %s%s",
                (unsigned long long)(size >> 20), strerror(errno),
                b->hugetlb && errno == ENOMEM ?
                    " (not enough free huge pages, see HugePages_Free in /proc/meminfo)" : "");
        return NULL;
    }
    /* 尽量让 host 用 2MiB 透明大页承载 guest RAM，减少 NPT 的层级和
     * TLB miss。失败不致命：THP 可能被关掉，shmem 的 THP 另有开关 */
    if (!b->hugetlb && madvise(p, size, MADV_HUGEPAGE) < 0)
        vmm_dbg("madvise(MADV_HUGEPAGE) failed: %s (harmless)",
                strerror(errno));
    return p;
}

static void log_memlock_limit(void)
{
    struct rlimit rl;

    if (getrlimit(RLIMIT_MEMLOCK, &rl) < 0)
        return;
    if (rl.rlim_cur == RLIM_INFINITY)
        vmm_err("RLIMIT_MEMLOCK soft limit: unlimited");
    else
        vmm_err("RLIMIT_MEMLOCK soft limit: %llu KiB (raise it with "
                "ulimit -l, or run with CAP_IPC_LOCK)",
                (unsigned long long)rl.rlim_cur >> 10);
}

/* MADV_POPULATE_WRITE 按写访问把每一页缺页进来，分配不到时返回错误码；
 * 换成自己逐页去写，分配失败就是一个 SIGBUS 或 OOM kill。 */
static int populate(const struct mem_backend *b, bool prealloc, void *p, uint64_t size)
{
    if (prealloc && madvise(p, size, MADV_POPULATE_WRITE) < 0) {
        vmm_err("preallocating guest RAM (%llu MiB): %s",
                (unsigned long long)(size >> 20), strerror(errno));
        return VMM_ERR_NOMEM;
    }
    if (b->lock && mlock(p, size) < 0) {
        vmm_err("mlock guest RAM (%llu MiB): %s",
                (unsigned long long)(size >> 20), strerror(errno));
        log_memlock_limit();
        return VMM_ERR_NOMEM;
    }
    return VMM_OK;
}

static int open_and_map(const struct mem_backend *b, uint64_t size, int flags, void **hva, int *fd)
{
    int f = -1;
    void *p;

    if (b->type == MEM_BACKEND_MEMFD) {
        f = open_memfd(b, size);
        if (f < 0)
            return VMM_ERR_SYS;
    }
    p = map_ram(b, size, f, flags);
    if (!p) {
        if (f >= 0)
            close(f);
        return VMM_ERR_NOMEM;
    }
    *hva = p;
    *fd = f;
    return VMM_OK;
}

int mem_backend_reserve(const struct mem_backend *b, uint64_t size, void **hva, int *fd)
{
    return open_and_map(b, size, MAP_NORESERVE, hva, fd);
}

int mem_backend_commit(const struct mem_backend *b, void *hva, uint64_t len)
{
    return populate(b, b->prealloc || b->hugetlb, hva, len);
}

void mem_backend_uncommit(const struct mem_backend *b, void *hva, uint64_t len)
{
    if (b->lock && munlock(hva, len) < 0)
        vmm_warn("munlock guest RAM (%llu MiB): %s", (unsigned long long)(len >> 20),
                 strerror(errno));
}

int mem_backend_alloc(const struct mem_backend *b, uint64_t size,
                      void **hva, int *fd)
{
    int r = open_and_map(b, size, 0, hva, fd);

    if (r != VMM_OK)
        return r;
    if (populate(b, b->prealloc, *hva, size) != VMM_OK) {
        munmap(*hva, size);
        if (*fd >= 0)
            close(*fd);
        return VMM_ERR_NOMEM;
    }
    vmm_info("guest RAM: %llu MiB, %s%s%s%s", (unsigned long long)(size >> 20),
             b->type == MEM_BACKEND_ANON ? "anon" : "memfd",
             b->hugetlb ? ", hugetlb" : "", b->prealloc ? ", prealloc" : "",
             b->lock ? ", locked" : "");
    return VMM_OK;
}
