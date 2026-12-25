/* tests/unit/mem_plug_test.c — 按块插拔的 guest 内存
 *
 * 链接真实的 mem.c、mem_plug.c 和 mem_backend.c，只有 KVM 的 ioctl 是桩。判据取自
 * include/mem_plug.h：
 *   - 只有插上的块能用 gpa_to_hva 访问。对照是一个 bool 数组，随机插拔之后逐个范围比较
 *   - 拔出的块在 host 上没有内存了。问的是内核的账目（mincore、文件的块数），不是 VMM
 *   - 监听者看到变化的次序，以及有监听者拒绝时恢复原状
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "vmm.h"
#include "kvm_wrappers.h"
#include "mem_plug.h"
#include "memory.h"
#include "harness.h"

#define MIB(n)  ((uint64_t)(n) << 20)
#define RAM     MIB(4)
#define BASE    (8ULL << 30)
#define BLK     MIB(2)
#define NBLK    8u
#define PAGE    4096u

int vmm_log_level = -1;
static char g_last_log[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
}

static uint64_t g_memslot_size;
int kvm_set_user_memory_region(int vm_fd, uint32_t slot, uint32_t flags, uint64_t gpa,
                               uint64_t size, uint64_t hva)
{
    (void)vm_fd; (void)slot; (void)flags; (void)hva;
    if (gpa >= BASE)
        g_memslot_size = size;
    return VMM_OK;
}

/* ------------------------------------------------------------------ */
/* 内核的替身：注入失败，记下 mlock                                    */
/* ------------------------------------------------------------------ */

static bool     g_populate_fails;       /* 只分配得到前一半 */
static uint64_t g_locked;               /* mlock 减去 munlock 的字节数 */

int madvise(void *p, size_t len, int advice)
{
    if (advice == MADV_POPULATE_WRITE && g_populate_fails) {
        syscall(SYS_madvise, p, len / 2, advice);
        errno = ENOMEM;
        return -1;
    }
    return (int)syscall(SYS_madvise, p, len, advice);
}

int mlock(const void *p, size_t len)   { (void)p; g_locked += len; return 0; }
int munlock(const void *p, size_t len) { (void)p; g_locked -= len; return 0; }

/* ------------------------------------------------------------------ */
/* 被测对象                                                            */
/* ------------------------------------------------------------------ */

static struct vmm_vm g_vm;
static const struct vmm_mem_slot *g_slot;

static void vm_new(enum mem_backend_type type, bool prealloc, bool lock)
{
    memset(&g_vm, 0, sizeof(g_vm));
    g_vm.vm_fd = -1;
    g_vm.cfg.mem_backend.type = type;
    g_vm.cfg.mem_backend.prealloc = prealloc;
    g_vm.cfg.mem_backend.lock = lock;
    g_memslot_size = 0;
    if (mem_init(&g_vm, RAM) != VMM_OK || mem_plug_add(&g_vm, BASE, NBLK * BLK, BLK) != VMM_OK) {
        printf("no memory: %s\n", g_last_log);
        exit(2);
    }
    g_locked = 0;
    g_slot = mem_find_slot(&g_vm, BASE);
}

static uint8_t *hva(uint64_t gpa) { return (uint8_t *)g_slot->hva + (gpa - BASE); }
static uint64_t blk(unsigned i)   { return BASE + i * BLK; }

/* [gpa, gpa+len) 有多少页此刻有物理内存。只问页表，不会引起缺页 */
static unsigned resident(uint64_t gpa, uint64_t len)
{
    static unsigned char vec[NBLK * BLK / PAGE];
    unsigned i, sum = 0;

    if (mincore(hva(gpa), len, vec) != 0)
        exit(2);
    for (i = 0; i < len / PAGE; i++)
        sum += vec[i] & 1;
    return sum;
}

static bool usable(uint64_t gpa, uint64_t len)
{
    void *p = NULL;
    enum gpa_status st = gpa_to_hva(&g_vm, gpa, len, &p);

    if (st == GPA_OK)
        CHECK_PTR(p, hva(gpa), "HVA of 0x%llx", (unsigned long long)gpa);
    else
        CHECK_U64(st, GPA_ERR_UNPLUGGED, "reason for 0x%llx", (unsigned long long)gpa);
    return st == GPA_OK;
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_empty(void)
{
    struct mem_range r;

    T_CASE("a new region: addresses, but no memory");
    vm_new(MEM_BACKEND_MEMFD, false, false);
    CHECK_U64(g_memslot_size, NBLK * BLK, "one KVM memory slot for all of it");
    CHECK(!g_slot->ram, "not boot RAM, so not in the E820 map");
    CHECK(!usable(BASE, 1), "nothing is plugged");
    CHECK_U64(resident(BASE, NBLK * BLK), 0, "no pages");
    CHECK(mem_next_range(&g_vm, 0, &r), "RAM is there");
    CHECK(r.gpa == 0 && r.len == RAM && r.block == 0, "0x%llx+0x%llx", (unsigned long long)r.gpa,
          (unsigned long long)r.len);
    CHECK(!mem_next_range(&g_vm, r.gpa + r.len, &r), "and nothing else");
    CHECK(g_slot->fd >= 0 && g_slot->fd != g_vm.mem.ram_fd, "its own file");
    mem_destroy(&g_vm);
}

static void case_plug(enum mem_backend_type type, const char *name)
{
    uint8_t *p;

    T_CASE(name);
    vm_new(type, false, false);
    CHECK_U64(mem_plug(&g_vm, blk(2), 3 * BLK), VMM_OK, "plug");
    CHECK_U64(g_slot->blocks->plugged_size, 3 * BLK, "bytes");
    CHECK(usable(blk(2), 3 * BLK), "all three in one range");
    CHECK(!usable(blk(2) - 1, 2) && !usable(blk(5) - 1, 2), "nothing beyond them");
    CHECK_U64(resident(BASE, NBLK * BLK), 0, "memory comes with the first access");
    memset(hva(blk(2)), 0xA5, 3 * BLK);
    CHECK_U64(resident(BASE, NBLK * BLK), 3 * BLK / PAGE, "now it is there");

    mem_unplug(&g_vm, blk(3), BLK);
    CHECK(usable(blk(2), BLK) && !usable(blk(3), 1) && usable(blk(4), BLK), "the middle is gone");
    CHECK_U64(resident(blk(3), BLK), 0, "its memory is gone");
    CHECK_U64(resident(BASE, NBLK * BLK), 2 * BLK / PAGE, "the rest is not");
    if (g_slot->fd >= 0) {
        struct stat st;

        CHECK(fstat(g_slot->fd, &st) == 0 && (uint64_t)st.st_blocks * 512 == 2 * BLK,
              "the file has %lld blocks", (long long)st.st_blocks);
    }
    p = hva(blk(2));
    CHECK(p[0] == 0xA5 && p[BLK - 1] == 0xA5 && p[2 * BLK] == 0xA5, "neighbours keep their data");
    CHECK_U64(mem_plug(&g_vm, blk(3), BLK), VMM_OK, "plug it again");
    CHECK_U64(p[BLK], 0, "with new memory");

    mem_unplug(&g_vm, BASE, NBLK * BLK);
    CHECK_U64(g_slot->blocks->plugged_size, 0, "everything at once, whatever is plugged");
    CHECK_U64(resident(BASE, NBLK * BLK), 0, "no memory left");
    mem_destroy(&g_vm);
}

/* 从模型算出从 gpa 开始的第一段插着的范围 */
static bool model_next(const bool *on, uint64_t gpa, uint64_t *start, uint64_t *end)
{
    unsigned i = gpa > BASE ? (unsigned)((gpa - BASE) / BLK) : 0;

    while (i < NBLK && !on[i])
        i++;
    if (i == NBLK)
        return false;
    *start = blk(i) > gpa ? blk(i) : gpa;
    while (i < NBLK && on[i])
        i++;
    *end = blk(i);
    return true;
}

static void check_against(const bool *on)
{
    uint64_t gpa = BASE + (uint64_t)rand() % (NBLK * BLK), len = 1 + (uint64_t)rand() % (3 * BLK);
    uint64_t start, end, sum = 0;
    struct mem_range r;
    bool want = true, plugged;
    unsigned i;

    for (i = 0; i < NBLK; i++)
        sum += on[i] * BLK;
    CHECK_U64(g_slot->blocks->plugged_size, sum, "plugged bytes");
    if (gpa + len > blk(NBLK))
        len = blk(NBLK) - gpa;
    for (i = (unsigned)((gpa - BASE) / BLK); blk(i) < gpa + len; i++)
        want = want && on[i];
    CHECK(usable(gpa, len) == want, "0x%llx+0x%llx", (unsigned long long)gpa,
          (unsigned long long)len);
    i = (unsigned)((gpa - BASE) / BLK);
    want = on[i];
    while (blk(i) < gpa + len && on[i] == want)
        i++;
    sum = mem_plug_run(g_slot, gpa, len, &plugged);
    CHECK(plugged == want && sum == (blk(i) < gpa + len ? blk(i) - gpa : len),
          "run at 0x%llx: %d, 0x%llx", (unsigned long long)gpa, plugged, (unsigned long long)sum);
    /* 从中间某处开始，把后面的范围都走一遍 */
    while (model_next(on, gpa, &start, &end)) {
        CHECK(mem_next_range(&g_vm, gpa, &r) && r.gpa == start && r.len == end - start &&
              r.hva == hva(start) && r.block == BLK, "range at 0x%llx", (unsigned long long)start);
        gpa = end;
    }
    CHECK(!mem_next_range(&g_vm, gpa, &r), "no more ranges");
}

static void case_random(void)
{
    bool on[NBLK] = { false };
    unsigned round, i, first, n;
    bool plug;

    T_CASE("random plugging against a model");
    vm_new(MEM_BACKEND_MEMFD, false, false);
    srand(1);
    for (round = 0; round < 3000; round++) {
        first = (unsigned)rand() % NBLK;
        n = 1 + (unsigned)rand() % (NBLK - first);
        for (i = first; i < first + n && !on[i]; i++)
            ;
        plug = i == first + n;
        if (plug)
            CHECK_U64(mem_plug(&g_vm, blk(first), n * BLK), VMM_OK, "plug");
        else
            mem_unplug(&g_vm, blk(first), n * BLK);
        for (i = first; i < first + n; i++)
            on[i] = plug;
        check_against(on);
    }
    mem_destroy(&g_vm);
}

/* ------------------------------------------------------------------ */
/* 监听者                                                              */
/* ------------------------------------------------------------------ */

static char g_seen[512];

struct listener {
    struct mem_listener l;
    char                name;
    bool                refuse;
};

/* 记下 "名字 +/- 起始块:块数"。还没还掉的页在拔出的通知里应当还在 */
static int changed(void *opaque, uint64_t gpa, uint64_t len, uint64_t block, bool plugged)
{
    struct listener *l = opaque;
    size_t n = strlen(g_seen);
    void *p;

    snprintf(g_seen + n, sizeof(g_seen) - n, "%c%c%llu:%llu ", l->name, plugged ? '+' : '-',
             (unsigned long long)((gpa - BASE) / BLK), (unsigned long long)(len / BLK));
    CHECK_U64(block, BLK, "block size");
    CHECK((gpa_to_hva(&g_vm, gpa, len, &p) == GPA_OK) == plugged, "the state changes first");
    if (!plugged && hva(gpa)[0] != 0xA5)
        CHECK(false, "memory was given back before everyone let go");
    return l->refuse ? VMM_ERR_SYS : VMM_OK;
}

#define CHECK_SEEN(want) do { CHECK(!strcmp(g_seen, want), "saw '%s'", g_seen); g_seen[0] = 0; } while (0)

static void case_listeners(void)
{
    struct listener a = { .name = 'a' }, b = { .name = 'b' }, c = { .name = 'c' };
    struct listener *all[] = { &a, &b, &c };
    unsigned i;

    T_CASE("listeners hear about every change, before the memory goes");
    vm_new(MEM_BACKEND_ANON, false, false);
    for (i = 0; i < 3; i++) {
        all[i]->l = (struct mem_listener){ .changed = changed, .opaque = all[i] };
        mem_add_listener(&g_vm, &all[i]->l);
    }
    CHECK_U64(mem_plug(&g_vm, blk(1), 2 * BLK), VMM_OK, "plug");
    CHECK_SEEN("c+1:2 b+1:2 a+1:2 ");
    CHECK_U64(mem_plug(&g_vm, blk(4), BLK), VMM_OK, "plug");
    g_seen[0] = 0;
    memset(hva(BASE), 0xA5, NBLK * BLK);
    mem_unplug(&g_vm, BASE, NBLK * BLK);
    CHECK_SEEN("c-1:2 b-1:2 a-1:2 c-4:1 b-4:1 a-4:1 ");
    mem_unplug(&g_vm, BASE, NBLK * BLK);
    CHECK_SEEN("");

    T_CASE("one listener refuses: the others take it back, nothing is plugged");
    b.refuse = true;
    memset(hva(BASE), 0xA5, NBLK * BLK);
    CHECK_U64(mem_plug(&g_vm, blk(3), 2 * BLK), VMM_ERR_NOMEM, "refused");
    CHECK_SEEN("c+3:2 b+3:2 c-3:2 ");
    CHECK(!usable(blk(3), 1) && g_slot->blocks->plugged_size == 0, "not plugged");
    CHECK_U64(resident(blk(3), 2 * BLK), 0, "no memory left behind");

    T_CASE("nobody can refuse an unplug");
    b.refuse = false;
    CHECK_U64(mem_plug(&g_vm, blk(3), BLK), VMM_OK, "plug");
    b.refuse = true;
    g_seen[0] = 0;
    memset(hva(blk(3)), 0xA5, BLK);
    mem_unplug(&g_vm, blk(3), BLK);
    CHECK_SEEN("c-3:1 b-3:1 a-3:1 ");
    CHECK_U64(resident(blk(3), BLK), 0, "the memory is gone");
    mem_destroy(&g_vm);
}

/* ------------------------------------------------------------------ */
/* 内存后端的要求                                                      */
/* ------------------------------------------------------------------ */

static void case_backends(void)
{
    int fd;

    T_CASE("prealloc=on: the memory is there when the block is, or the block is not");
    vm_new(MEM_BACKEND_MEMFD, true, false);
    CHECK_U64(resident(BASE, NBLK * BLK), 0, "nothing for blocks that are not plugged");
    CHECK_U64(mem_plug(&g_vm, blk(1), BLK), VMM_OK, "plug");
    CHECK_U64(resident(BASE, NBLK * BLK), BLK / PAGE, "allocated");
    g_populate_fails = true;
    CHECK_U64(mem_plug(&g_vm, blk(4), 2 * BLK), VMM_ERR_NOMEM, "the host has no memory");
    g_populate_fails = false;
    CHECK(!usable(blk(4), 1), "not plugged");
    CHECK_U64(resident(BASE, NBLK * BLK), BLK / PAGE, "what was allocated is returned");
    fd = g_slot->fd;
    mem_destroy(&g_vm);
    CHECK(fcntl(fd, F_GETFD) < 0 && errno == EBADF, "the file is closed with the VM");

    T_CASE("hugetlb: allocated when plugged, an access could not fail gracefully");
    vm_new(MEM_BACKEND_MEMFD, false, false);
    g_vm.cfg.mem_backend.hugetlb = true;
    CHECK_U64(mem_plug(&g_vm, blk(1), BLK), VMM_OK, "plug");
    CHECK_U64(resident(BASE, NBLK * BLK), BLK / PAGE, "allocated");
    mem_destroy(&g_vm);

    T_CASE("lock=on: plugged blocks are locked, others are not");
    vm_new(MEM_BACKEND_ANON, false, true);
    CHECK_U64(mem_plug(&g_vm, blk(1), 3 * BLK), VMM_OK, "plug");
    CHECK_U64(g_locked, 3 * BLK, "locked");
    mem_unplug(&g_vm, blk(2), BLK);
    CHECK_U64(g_locked, 2 * BLK, "unlocked");
    mem_destroy(&g_vm);
}

static void case_discard(void)
{
    T_CASE("a balloon may give back pages of plugged blocks only");
    vm_new(MEM_BACKEND_ANON, false, false);
    CHECK_U64(mem_allow_discard(&g_vm, "balloon"), VMM_OK, "allowed");
    CHECK_U64(mem_plug(&g_vm, blk(1), BLK), VMM_OK, "plug");
    memset(hva(blk(1)), 0xA5, BLK);
    CHECK_U64(mem_discard(&g_vm, blk(1) + PAGE, PAGE), VMM_OK, "plugged");
    CHECK_U64(hva(blk(1))[PAGE], 0, "given back");
    CHECK_U64(hva(blk(1))[2 * PAGE], 0xA5, "and only that");
    CHECK_U64(mem_discard(&g_vm, blk(2), PAGE), VMM_ERR_GUEST, "not plugged");
    mem_destroy(&g_vm);
}

static void case_layout(void)
{
    T_CASE("the region is part of the layout: none can be added once it is shared");
    vm_new(MEM_BACKEND_MEMFD, false, false);
    mem_share_layout(&g_vm, "vhost");
    CHECK(mem_plug_add(&g_vm, 2 * BASE, BLK, BLK) != VMM_OK, "too late");
    CHECK_U64(mem_plug(&g_vm, BASE, BLK), VMM_OK, "plugging still works");
    CHECK(mem_free_gpa(&g_vm) == BASE + (1ULL << 30), "free addresses start behind the region");
    mem_destroy(&g_vm);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    case_empty();
    case_plug(MEM_BACKEND_ANON, "plug and unplug, anonymous memory");
    case_plug(MEM_BACKEND_MEMFD, "plug and unplug, memfd");
    case_random();
    case_listeners();
    case_backends();
    case_discard();
    case_layout();
    return T_SUMMARY();
}
