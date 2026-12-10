/* tests/unit/mem_backend_test.c — guest RAM 的承载内存（--mem-backend）  [mem-backend]
 *
 * 判据来源：
 *   - 属性和组合规则：include/mem_backend.h 写明的契约
 *   - 共享、封口、大页预留、预分配、锁定：memfd_create(2)、fcntl(2) 的
 *     File Sealing、mmap(2) 的 MAP_NORESERVE、madvise(2) 的
 *     MADV_POPULATE_WRITE、mlock(2)，以及 Documentation/admin-guide/mm/
 *     hugetlbpage.rst 对 HugePages_Rsvd 的定义
 *
 * 观察都从被测代码之外取：页是否驻留看 mincore，锁了多少看
 * /proc/self/status 的 VmLck，大页预留看 /proc/meminfo，失败后有没有
 * 留下东西数 /proc/self/fd 和 /proc/self/maps，共享与否用另一个独立的
 * mmap 去读写同一个文件。
 *
 * 需要大页的用例在内核不支持 MFD_HUGETLB 时跳过（打印 skip 行）；大页池
 * 是空的也能跑，只是预留那一项要求池里至少有两页空闲。
 *
 * lock=on 在这里验不了：单元测试带 ASan 构建，ASan 把 mlock 换成了什么都
 * 不做的拦截函数（它不想锁住自己的 shadow 内存），VmLck 不会变化，超限也
 * 不会失败。lock 由 e2e 在真实的 VMM 进程上验。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "vmm.h"
#include "mem_backend.h"
#include "harness.h"

#define MiB (1ULL << 20)

int vmm_log_level = -1;
static char g_last_err[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    char buf[512];
    va_list ap;

    (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    /* 失败路径可能接着打印补充说明（RLIMIT_MEMLOCK），留第一条错误 */
    if (level == 0 && !g_last_err[0])
        snprintf(g_last_err, sizeof(g_last_err), "%s", buf);
    if (vmm_log_level >= 0)
        fprintf(stderr, "       [log] %s\n", buf);
}

/* ------------------------------------------------------------------ */
/* 从被测代码之外观察                                                  */
/* ------------------------------------------------------------------ */

static uint64_t resident_pages(void *p, uint64_t size)
{
    size_t n = size / 4096, i;
    unsigned char *vec = calloc(n, 1);
    uint64_t r = 0;

    if (!vec || mincore(p, size, vec) < 0) {
        free(vec);
        return UINT64_MAX;
    }
    for (i = 0; i < n; i++)
        r += vec[i] & 1;
    free(vec);
    return r;
}

static int count_dir(const char *path)
{
    DIR *d = opendir(path);
    int n = 0;

    if (!d)
        return -1;
    while (readdir(d))
        n++;
    closedir(d);
    return n;
}

static int count_maps(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    int n = 0, c;

    if (!f)
        return -1;
    while ((c = fgetc(f)) != EOF)
        n += c == '\n';
    fclose(f);
    return n;
}

/* "Key:   123 kB" 这种行的数值；找不到返回 -1 */
static long long proc_field(const char *path, const char *key)
{
    char line[256];
    size_t kl = strlen(key);
    long long v = -1;
    FILE *f = fopen(path, "r");

    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f))
        if (!strncmp(line, key, kl) && line[kl] == ':') {
            v = atoll(line + kl + 1);
            break;
        }
    fclose(f);
    return v;
}

/* 失败的分配必须什么都不留下：fd 和映射的个数都回到调用前 */
struct leak_probe {
    int fds, maps;
};

static struct leak_probe leak_probe(void)
{
    struct leak_probe p = { count_dir("/proc/self/fd"), count_maps() };
    return p;
}

static void check_no_leak(struct leak_probe before, const char *what)
{
    struct leak_probe now = leak_probe();

    CHECK_U64(now.fds, before.fds, "%s: no fd left behind", what);
    CHECK_U64(now.maps, before.maps, "%s: no mapping left behind", what);
}

static int alloc(const char *arg, uint64_t size, void **p, int *fd)
{
    struct mem_backend b;

    g_last_err[0] = '\0';
    if (mem_backend_parse(arg, &b) != VMM_OK) {
        CHECK(0, "%s must parse", arg);
        return VMM_ERR_INVAL;
    }
    *p = NULL;
    *fd = -2;
    return mem_backend_alloc(&b, size, p, fd);
}

static void release(void *p, uint64_t size, int fd)
{
    if (p)
        munmap(p, size);
    if (fd >= 0)
        close(fd);
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_parse(void)
{
    static const struct {
        const char *arg;
        int type, hugetlb, prealloc, lock;   /* type < 0：应当报错 */
        const char *err;                     /* 报错里必须出现的片段 */
    } t[] = {
        { "anon",                         MEM_BACKEND_ANON,  0, 0, 0, NULL },
        { "memfd",                        MEM_BACKEND_MEMFD, 0, 0, 0, NULL },
        { "type=memfd,hugetlb=on,prealloc=on", MEM_BACKEND_MEMFD, 1, 1, 0, NULL },
        { "anon,prealloc=yes,lock=on",    MEM_BACKEND_ANON,  0, 1, 1, NULL },
        { "memfd,hugetlb=off,lock=on",    MEM_BACKEND_MEMFD, 0, 0, 1, NULL },
        { "foo",                -1, 0, 0, 0, "unknown type 'foo'" },
        { "anon,hugetlb=on",    -1, 0, 0, 0, "unknown property 'hugetlb'" },
        { "memfd,size=1G",      -1, 0, 0, 0, "unknown property 'size'" },
        { "memfd,hugetlb=on,lock=on", -1, 0, 0, 0, "never swapped" },
        { "prealloc=on",        -1, 0, 0, 0, "missing property 'type'" },
        { "memfd,prealloc=maybe", -1, 0, 0, 0, "prealloc" },
        { "memfd,lock",         -1, 0, 0, 0, "lock" },
    };
    struct mem_backend b;
    size_t i;
    int r;

    T_CASE("--mem-backend 的类型、属性和组合");
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        memset(&b, 0xff, sizeof(b));
        g_last_err[0] = '\0';
        r = mem_backend_parse(t[i].arg, &b);
        if (t[i].type < 0) {
            CHECK(r != VMM_OK, "%s must be rejected", t[i].arg);
            CHECK(strstr(g_last_err, t[i].err) && strstr(g_last_err, t[i].arg),
                  "%s: error names the cause: '%s'", t[i].arg, g_last_err);
            continue;
        }
        CHECK_U64(r, VMM_OK, "%s parses", t[i].arg);
        CHECK_U64(b.type, t[i].type, "%s: type", t[i].arg);
        CHECK_U64(b.hugetlb, t[i].hugetlb, "%s: hugetlb", t[i].arg);
        CHECK_U64(b.prealloc, t[i].prealloc, "%s: prealloc", t[i].arg);
        CHECK_U64(b.lock, t[i].lock, "%s: lock", t[i].arg);
    }
}

/* anon 按需分配：不碰就不占内存，这是默认后端让大内存 VM 秒起的前提；
 * prealloc=on 则一页不落地全部分配好 */
static void case_anon(void)
{
    const uint64_t size = 8 * MiB;
    void *p;
    int fd;

    T_CASE("anon：按需分配，没有承载文件；prealloc 后全部驻留");
    CHECK_U64(alloc("anon", size, &p, &fd), VMM_OK, "anon alloc");
    CHECK_U64(fd, (uint64_t)-1, "anon has no backing fd");
    CHECK_U64(resident_pages(p, size), 0, "untouched anon RAM is not resident");
    release(p, size, fd);

    CHECK_U64(alloc("anon,prealloc=on", size, &p, &fd), VMM_OK, "anon prealloc");
    CHECK_U64(resident_pages(p, size), size / 4096, "every page resident");
    release(p, size, fd);
}

/* 共享是 memfd 存在的理由：另一个进程 mmap 同一个文件，两边看到同一份
 * 内存。另一个映射在这里用本进程的第二次 mmap 扮演，效果相同 */
static void case_memfd_shared(void)
{
    const uint64_t size = 8 * MiB, off = 4 * MiB;
    uint8_t *p, *peer;
    struct stat st;
    int fd, seals;

    T_CASE("memfd：另一个映射与 guest RAM 双向可见，文件长度封死");
    CHECK_U64(alloc("memfd", size, (void **)&p, &fd), VMM_OK, "memfd alloc");
    if (fd < 0)
        return;
    CHECK(fstat(fd, &st) == 0 && (uint64_t)st.st_size == size,
          "file is exactly the RAM size");
    CHECK(fcntl(fd, F_GETFD) & FD_CLOEXEC, "fd is close-on-exec");
    CHECK_U64(resident_pages(p, size), 0, "untouched memfd RAM is not resident");

    peer = mmap(NULL, size - off, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off);
    CHECK(peer != MAP_FAILED, "peer can map the file");
    if (peer != MAP_FAILED) {
        memcpy(p + off, "guest", 6);
        CHECK(!memcmp(peer, "guest", 6), "peer sees what the guest wrote");
        memcpy(peer + 100, "peer", 5);
        CHECK(!memcmp(p + off + 100, "peer", 5), "guest sees what the peer wrote");
        munmap(peer, size - off);
    }

    seals = fcntl(fd, F_GET_SEALS);
    CHECK_U64(seals, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL,
              "length sealed, seals sealed");
    CHECK(ftruncate(fd, size / 2) < 0 && errno == EPERM,
          "a peer cannot shrink the file under the guest");
    CHECK(ftruncate(fd, size * 2) < 0 && errno == EPERM, "nor grow it");
    CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE) < 0 && errno == EPERM,
          "nor make later mappings read-only");
    release(p, size, fd);

    CHECK_U64(alloc("memfd,prealloc=on", size, (void **)&p, &fd), VMM_OK,
              "memfd prealloc");
    CHECK_U64(resident_pages(p, size), size / 4096, "every page resident");
    release(p, size, fd);
}

/* 大页池不够时必须在分配这一步失败，而不是等 guest 碰到某一页时 VMM 被
 * SIGBUS 杀掉：要求的页数比池里可用的多一页，分配必须返回错误。
 * 可用的大页数是 HugePages_Free - HugePages_Rsvd（hugetlbpage.rst）。 */
static void case_hugetlb(void)
{
    struct leak_probe before;
    long long free0, rsvd0, avail;
    uint64_t pg;
    struct stat st;
    void *p;
    int fd;

    T_CASE("hugetlb：长度按大页对齐、映射时就预留、池不够时分配失败");
    fd = memfd_create("probe", MFD_HUGETLB);
    if (fd < 0) {
        printf("  skip hugetlb: memfd_create(MFD_HUGETLB): %s\n", strerror(errno));
        return;
    }
    CHECK(fstat(fd, &st) == 0, "fstat hugetlb probe");
    close(fd);
    pg = (uint64_t)st.st_blksize;

    before = leak_probe();
    CHECK(alloc("memfd,hugetlb=on", pg + 4096, &p, &fd) != VMM_OK,
          "size not a multiple of the huge page size must fail");
    CHECK(strstr(g_last_err, "multiple of the huge page size"),
          "error says why: '%s'", g_last_err);
    check_no_leak(before, "unaligned size");

    free0 = proc_field("/proc/meminfo", "HugePages_Free");
    rsvd0 = proc_field("/proc/meminfo", "HugePages_Rsvd");
    avail = free0 - rsvd0;
    before = leak_probe();
    CHECK(alloc("memfd,hugetlb=on", (uint64_t)(avail + 1) * pg, &p, &fd) != VMM_OK,
          "one page more than the pool holds must fail at startup");
    check_no_leak(before, "pool too small");

    if (avail < 2) {
        printf("  skip hugetlb reservation: fewer than 2 free huge pages\n");
        return;
    }
    CHECK_U64(alloc("memfd,hugetlb=on", 2 * pg, &p, &fd), VMM_OK, "2 huge pages");
    CHECK_U64(proc_field("/proc/meminfo", "HugePages_Rsvd") - rsvd0, 2,
              "both pages reserved at mmap time, before any access");
    release(p, 2 * pg, fd);

    CHECK_U64(alloc("memfd,hugetlb=on,prealloc=on", 2 * pg, &p, &fd), VMM_OK,
              "2 huge pages, prealloc");
    CHECK_U64(free0 - proc_field("/proc/meminfo", "HugePages_Free"), 2,
              "prealloc takes both pages out of the pool");
    release(p, 2 * pg, fd);
}

int main(int argc, char **argv)
{
    int i;

    T_MAIN_BEGIN();
    for (i = 1; i < argc; i++)
        if (!strcmp(argv[i], "-v"))
            vmm_log_level = 3;

    case_parse();
    case_anon();
    case_memfd_shared();
    case_hugetlb();
    return T_SUMMARY();
}
