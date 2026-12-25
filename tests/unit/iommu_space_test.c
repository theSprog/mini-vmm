/* tests/unit/iommu_space_test.c — IOMMU 的端点、域和映射
 *
 * 判据是 VirtIO spec 的 “IOMMU Device / Device operations”。UNMAP 的七个例子直接取自那一节，编号
 * 相同；例子里的地址以页为单位。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "virtio/iommu_space.h"
#include "harness.h"

enum { OK, IOERR, UNSUPP, DEVERR, INVAL, RANGE, NOENT, FAULT, NOMEM };
#define R   1u
#define W   2u
#define RW  3u
#define BYPASS 1u
#define PG(n)  ((uint64_t)(n) * 0x1000)

static struct iommu_space g_s;

static void setup(bool bypass)
{
    iommu_space_reset(&g_s);
    memset(&g_s, 0, sizeof(g_s));
    g_s.granule    = 0x1000;
    g_s.resv_start = 0xFEE00000;
    g_s.resv_last  = 0xFEEFFFFF;
    g_s.bypass     = bypass;
}

/* 把 [first, last] 这些页映射到从 phys 页开始的 GPA */
static uint8_t map(uint32_t dom, uint64_t first, uint64_t last, uint64_t phys, uint32_t flags)
{
    return iommu_map(&g_s, dom, PG(first), PG(last + 1) - 1, PG(phys), flags);
}

static uint8_t unmap(uint32_t dom, uint64_t first, uint64_t last)
{
    return iommu_unmap(&g_s, dom, PG(first), PG(last + 1) - 1);
}

/* 端点 ep 访问 addr 处的 len 字节："GPA+连续长度"，或者拒绝的原因 */
static const char *xlate(uint32_t ep, uint64_t addr, uint64_t len, bool write)
{
    static char text[64];
    uint64_t gpa, run;

    switch (iommu_translate(&g_s, ep, addr, len, write, &gpa, &run)) {
    case IOMMU_XLATE_OK:
        snprintf(text, sizeof(text), "%llx+%llx", (unsigned long long)gpa,
                 (unsigned long long)run);
        return text;
    case IOMMU_XLATE_NO_DOMAIN:
        return "no domain";
    default:
        return "no mapping";
    }
}

#define XLATE(ep, addr, len, write, want) do {                                        \
        const char *got_ = xlate(ep, addr, len, write);                               \
        CHECK(!strcmp(got_, want), "endpoint %u, 0x%llx+0x%llx %s: got %s, want %s",  \
              (unsigned)(ep), (unsigned long long)(addr), (unsigned long long)(len),  \
              (write) ? "write" : "read", got_, want);                                \
    } while (0)

static void case_attach(void)
{
    T_CASE("端点：没有域时看 bypass，挂上之后只看域");
    setup(true);
    XLATE(8, 0x5123, 0x9000, true, "5123+9000");
    g_s.bypass = false;
    XLATE(8, 0x5123, 4, true, "no domain");
    CHECK_U64(iommu_attach(&g_s, 1, 8, 0), OK, "attach");
    g_s.bypass = true;
    XLATE(8, 0x5123, 4, true, "no mapping");
    XLATE(9, 0x5123, 4, true, "5123+4");
    CHECK_U64(map(1, 5, 5, 0x100, RW), OK, "map");
    XLATE(8, 0x5123, 4, true, "100123+4");
    CHECK_U64(iommu_attach(&g_s, 1, 8, 0), OK, "attaching again changes nothing");
    XLATE(8, 0x5123, 4, true, "100123+4");
    CHECK_U64(iommu_detach(&g_s, 2, 8), INVAL, "detach from a domain it is not in");
    CHECK_U64(iommu_detach(&g_s, 1, 9), INVAL, "detach an endpoint without a domain");
    CHECK_U64(iommu_detach(&g_s, 1, 8), OK, "detach");
    XLATE(8, 0x5123, 4, true, "5123+4");
    CHECK_U64(iommu_attach(&g_s, 1, 8, 2), INVAL, "unknown flag");
    CHECK_U64(iommu_attach(&g_s, 1, 8, BYPASS | 0x80000000u), INVAL, "unknown flag with bypass");
}

static void case_domain_lifetime(void)
{
    T_CASE("域：两个端点共用一份映射，最后一个离开时映射消失");
    setup(false);
    CHECK_U64(iommu_attach(&g_s, 7, 1, 0), OK, "first");
    CHECK_U64(iommu_attach(&g_s, 7, 2, 0), OK, "second");
    CHECK_U64(map(7, 1, 2, 0x10, RW), OK, "map");
    XLATE(1, 0x1000, 8, false, "10000+8");
    XLATE(2, 0x1000, 8, false, "10000+8");
    CHECK_U64(iommu_detach(&g_s, 7, 1), OK, "first leaves");
    XLATE(1, 0x1000, 8, false, "no domain");
    XLATE(2, 0x1000, 8, false, "10000+8");
    CHECK_U64(iommu_detach(&g_s, 7, 2), OK, "second leaves");
    CHECK_U64(g_s.nr_maps, 0, "mappings are gone");
    CHECK(!g_s.domains, "domain is gone");
    CHECK_U64(map(7, 1, 2, 0x10, RW), NOENT, "map in a domain that is gone");
    CHECK_U64(iommu_attach(&g_s, 7, 1, 0), OK, "attach to the same number");
    XLATE(1, 0x1000, 8, false, "no mapping");

    T_CASE("换域等于先离开原来的域");
    CHECK_U64(map(7, 1, 1, 0x10, RW), OK, "map in 7");
    CHECK_U64(iommu_attach(&g_s, 8, 1, 0), OK, "move to 8");
    CHECK_U64(g_s.nr_maps, 0, "7 disappeared with its mapping");
    CHECK_U64(iommu_unmap(&g_s, 7, 0, 0xFFF), NOENT, "7 does not exist");
    XLATE(1, 0x1000, 8, false, "no mapping");

    T_CASE("复位：端点全部离开，映射全部消失");
    CHECK_U64(iommu_attach(&g_s, 9, 2, 0), OK, "attach");
    CHECK_U64(map(8, 1, 1, 0x10, RW), OK, "map in 8");
    CHECK_U64(map(9, 1, 1, 0x10, RW), OK, "map in 9");
    iommu_space_reset(&g_s);
    CHECK_U64(g_s.nr_maps, 0, "no mappings");
    CHECK(!g_s.domains && !g_s.endpoint[1] && !g_s.endpoint[2], "no domains");
    CHECK_U64(g_s.granule, 0x1000, "granule is kept");
}

static void case_bypass_domain(void)
{
    T_CASE("恒等映射的域：不能建映射，标志和已有的域要一致");
    setup(false);
    CHECK_U64(iommu_attach(&g_s, 1, 4, BYPASS), OK, "attach");
    XLATE(4, 0xFFFFFFFFFFFFF000, 0x1000, true, "fffffffffffff000+1000");
    CHECK_U64(map(1, 1, 1, 1, RW), INVAL, "map");
    CHECK_U64(unmap(1, 1, 1), INVAL, "unmap");
    CHECK_U64(iommu_attach(&g_s, 1, 5, 0), INVAL, "a normal attach to a bypass domain");
    CHECK_U64(iommu_attach(&g_s, 1, 5, BYPASS), OK, "a second bypass endpoint");
    CHECK_U64(iommu_attach(&g_s, 2, 6, 0), OK, "a normal domain");
    CHECK_U64(iommu_attach(&g_s, 2, 5, BYPASS), INVAL, "a bypass attach to a normal domain");
    XLATE(5, 0x1000, 1, true, "1000+1");
}

static void case_map(void)
{
    T_CASE("MAP：对齐、范围、重叠、标志和保留区");
    setup(false);
    CHECK_U64(map(1, 1, 1, 1, RW), NOENT, "no such domain");
    CHECK_U64(iommu_attach(&g_s, 1, 0, 0), OK, "attach");
    CHECK_U64(iommu_map(&g_s, 1, 0x1800, 0x2FFF, 0x1000, RW), RANGE, "start not aligned");
    CHECK_U64(iommu_map(&g_s, 1, 0x1000, 0x27FF, 0x1000, RW), RANGE, "end not aligned");
    CHECK_U64(iommu_map(&g_s, 1, 0x1000, 0x1FFF, 0x1800, RW), RANGE, "phys not aligned");
    CHECK_U64(iommu_map(&g_s, 1, 0x3000, 0x1FFF, 0x1000, RW), RANGE, "end before start");
    CHECK_U64(iommu_map(&g_s, 1, 0x1000, 0x2FFF, ~0xFFFull, RW), RANGE, "phys wraps");
    CHECK_U64(map(1, 1, 1, 1, 8), INVAL, "unknown flag");
    CHECK_U64(map(1, 1, 1, 1, 4), INVAL, "MMIO flag without the feature");
    CHECK_U64(map(1, 4, 7, 0x40, RW), OK, "pages 4 to 7");
    CHECK_U64(map(1, 4, 7, 0x40, RW), INVAL, "the same again");
    CHECK_U64(map(1, 7, 8, 0x80, RW), INVAL, "overlap at the end");
    CHECK_U64(map(1, 1, 4, 0x80, RW), INVAL, "overlap at the start");
    CHECK_U64(map(1, 5, 5, 0x80, RW), INVAL, "inside");
    CHECK_U64(map(1, 0, 9, 0x80, RW), INVAL, "around");
    CHECK_U64(map(1, 8, 8, 0x80, RW), OK, "right behind");
    CHECK_U64(map(1, 3, 3, 0x30, RW), OK, "right before");
    CHECK_U64(map(1, 0xFEE00, 0xFEE00, 1, RW), INVAL, "first reserved page");
    CHECK_U64(map(1, 0xFEEFF, 0xFEF00, 1, RW), INVAL, "last reserved page");
    CHECK_U64(map(1, 0xFE000, 0xFF000, 1, RW), INVAL, "around the reserved range");
    CHECK_U64(map(1, 0xFEF00, 0xFEF00, 1, RW), OK, "behind the reserved range");
    CHECK_U64(map(1, 0xFEDFF, 0xFEDFF, 1, RW), OK, "before the reserved range");
    CHECK_U64(g_s.nr_maps, 5, "refused requests left nothing behind");
}

static void case_translate(void)
{
    T_CASE("翻译：偏移、权限、一项映射的边界和地址空间的最后一页");
    setup(false);
    CHECK_U64(iommu_attach(&g_s, 1, 0, 0), OK, "attach");
    CHECK_U64(map(1, 4, 5, 0x40, RW), OK, "4 to 5");
    CHECK_U64(map(1, 6, 6, 0x10, R), OK, "6 read only");
    CHECK_U64(map(1, 8, 8, 0x20, W), OK, "8 write only");
    XLATE(0, 0x3FFF, 1, false, "no mapping");
    XLATE(0, 0x4000, 1, false, "40000+1");
    XLATE(0, 0x4FFF, 0x1001, false, "40fff+1001");
    XLATE(0, 0x4FFF, 0x1002, false, "40fff+1001");
    XLATE(0, 0x6000, 0x1000, false, "10000+1000");
    XLATE(0, 0x6000, 1, true, "no mapping");
    XLATE(0, 0x7000, 1, false, "no mapping");
    XLATE(0, 0x8010, 1, true, "20010+1");
    XLATE(0, 0x8010, 1, false, "no mapping");
    XLATE(0, 0x9000, 1, true, "no mapping");
    CHECK_U64(map(1, 9, 9, 0x90, 0), OK, "no permission at all");
    XLATE(0, 0x9000, 1, false, "no mapping");
    CHECK_U64(iommu_map(&g_s, 1, ~0xFFFull, ~0ull, 0x7000, RW), OK, "last page of the space");
    XLATE(0, ~0ull, 1, true, "7fff+1");
    XLATE(0, ~0ull - 1, 100, true, "7ffe+2");
}

/* 建好 maps 里的映射再撤销 [first, last]：返回状态，*left 是还剩几项 */
static uint8_t unmap_example(const char *maps, uint64_t first, uint64_t last, size_t *left)
{
    unsigned a, b;
    uint8_t r;
    int n;

    setup(false);
    CHECK_U64(iommu_attach(&g_s, 1, 0, 0), OK, "attach");
    for (; sscanf(maps, " %u-%u%n", &a, &b, &n) == 2; maps += n)
        CHECK_U64(map(1, a, b, 0x100 + a, RW), OK, "map %u-%u", a, b);
    r = unmap(1, first, last);
    *left = g_s.nr_maps;
    return r;
}

static void case_unmap(void)
{
    static const struct {
        const char *what, *maps;
        uint64_t first, last;
        uint8_t status;
        size_t left;
    } t[] = {
        { "(1) nothing mapped",                    "",          0, 4, OK,    0 },
        { "(2) exactly one mapping",               "0-9",       0, 9, OK,    0 },
        { "(3) two mappings",                      "0-4 5-9",   0, 9, OK,    0 },
        { "(4) part of a mapping",                 "0-9",       0, 4, RANGE, 1 },
        { "(5) one of two mappings",               "0-4 5-9",   0, 4, OK,    1 },
        { "(6) more than the mapping",             "0-4",       0, 9, OK,    0 },
        { "(7) a gap between two mappings",        "0-4 10-14", 0, 14, OK,   0 },
        { "the tail of a mapping",                 "0-9",       5, 9, RANGE, 1 },
        { "one whole mapping and a part",          "0-4 5-9",   0, 7, RANGE, 2 },
        { "a part and one whole mapping",          "0-4 5-9",   3, 9, RANGE, 2 },
        { "the gap only",                          "0-4 10-14", 5, 9, OK,    2 },
        { "the middle one of three",               "0-1 2-3 4-5", 2, 3, OK,  2 },
    };
    size_t i, left;

    T_CASE("UNMAP：spec 的七个例子，以及被切开的映射原样留下");
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        CHECK_U64(unmap_example(t[i].maps, t[i].first, t[i].last, &left), t[i].status, "%s",
                  t[i].what);
        CHECK_U64(left, t[i].left, "%s: mappings left", t[i].what);
    }
    XLATE(0, PG(1), 1, true, "101000+1");
    XLATE(0, PG(2), 1, true, "no mapping");
    XLATE(0, PG(4), 1, true, "104000+1");
    CHECK_U64(iommu_unmap(&g_s, 1, PG(4), PG(4) - 1), RANGE, "end before start");
    CHECK_U64(unmap(5, 0, 1), NOENT, "no such domain");
}

/* 与一个最笨的模型对照：模型按页记住映射到哪、属于哪一次 MAP */
static void case_random(void)
{
    enum { PAGES = 64, STEPS = 200000 };
    static struct { uint64_t phys; unsigned map; bool w; } m[PAGES];
    unsigned step, next = 0, a, b, i, bad = 0;
    uint8_t want, got;
    char text[64];

    T_CASE("随机的 MAP 和 UNMAP 与逐页的模型一致");
    setup(false);
    memset(m, 0, sizeof(m));
    CHECK_U64(iommu_attach(&g_s, 1, 0, 0), OK, "attach");
    srand(1);
    for (step = 0; step < STEPS && !bad; step++) {
        a = (unsigned)rand() % PAGES;
        b = a + (unsigned)rand() % (PAGES - a);
        if (rand() % 3) {
            b = a + (b - a) % 4;
            for (want = OK, i = a; i <= b; i++)
                if (m[i].map)
                    want = INVAL;
            got = map(1, a, b, 0x1000 + a * 7, step & 1 ? RW : R);
            for (next++, i = a; i <= b && want == OK; i++) {
                m[i].phys = PG(0x1000 + a * 7 + (i - a));
                m[i].map = next;
                m[i].w = step & 1;
            }
        } else {
            want = (a && m[a].map && m[a - 1].map == m[a].map) ||
                   (b + 1 < PAGES && m[b].map && m[b + 1].map == m[b].map) ? RANGE : OK;
            got = unmap(1, a, b);
            for (i = a; i <= b && want == OK; i++)
                m[i].map = 0;
        }
        bad += got != want;
        a = (unsigned)rand() % PAGES;
        snprintf(text, sizeof(text), "%llx+1", (unsigned long long)m[a].phys + 5);
        if (!m[a].map || !m[a].w)
            strcpy(text, "no mapping");
        bad += strcmp(xlate(0, PG(a) + 5, 1, true), text) != 0;
    }
    CHECK_U64(bad, 0, "step %u differs from the model", step);
}

static void case_limit(void)
{
    uint64_t i;
    uint8_t r = OK;

    T_CASE("映射的数量有上限，跨域合计");
    setup(false);
    CHECK_U64(iommu_attach(&g_s, 1, 0, 0), OK, "attach");
    CHECK_U64(iommu_attach(&g_s, 2, 1, 0), OK, "attach");
    for (i = 0; r == OK && i <= IOMMU_MAX_MAPPINGS; i++)
        r = map(1 + (uint32_t)(i & 1), 0x100000 + i, 0x100000 + i, i, RW);
    CHECK_U64(r, NOMEM, "one too many");
    CHECK_U64(i - 1, IOMMU_MAX_MAPPINGS, "all of the others");
    CHECK_U64(unmap(1, 0x100000, 0x100000), OK, "give one back");
    CHECK_U64(map(2, 1, 1, 1, RW), OK, "room again");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    case_attach();
    case_domain_lifetime();
    case_bypass_domain();
    case_map();
    case_translate();
    case_unmap();
    case_random();
    case_limit();
    iommu_space_reset(&g_s);
    return t_finish();
}
