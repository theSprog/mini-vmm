/* tests/unit/virtio_iommu_test.c — virtio-iommu 设备：请求、属性、fault 报告、bypass 和 monitor
 *
 * 链接真实的 virtio/iommu*.c 和 virtio 层，用例扮演驱动，见 virtio_driver.h。桩是 transport 的挂
 * 载、monitor 和 PCI 总线。
 *
 * 判据是 VirtIO spec 的 “IOMMU Device”。请求的布局在这里手工写成数字，不引用头文件里的结构体：
 * 头 4 字节，u8 type 加保留；ATTACH 是 le32 domain、le32 endpoint、le32 flags、4 字节保留；
 * DETACH 是 le32 domain、le32 endpoint、8 字节保留；MAP 是 le32 domain、le64 virt_start、le64
 * virt_end、le64 phys_start、le32 flags；UNMAP 是 le32 domain、le64 virt_start、le64 virt_end、4
 * 字节保留；PROBE 是 le32 endpoint、64 字节保留。状态 4 字节，第一个字节有意义。
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "monitor.h"
#include "opts.h"
#include "boot/boot_devices.h"
#include "pci/pci.h"
#include "virtio/bind.h"
#include "virtio/iommu.h"
#include "virtio_driver.h"

enum { ATTACH = 1, DETACH, MAP, UNMAP, PROBE };
enum { OK, IOERR, UNSUPP, DEVERR, INVAL, RANGE, NOENT, FAULT, NOMEM };
enum { REQ, EVENT };
#define F_MAP_UNMAP     (1u << 2)
#define F_PROBE         (1u << 4)
#define F_BYPASS_CONFIG (1u << 6)
#define ALL             (F_MAP_UNMAP | F_PROBE | F_BYPASS_CONFIG)
#define R               1u
#define W               2u
#define RW              3u
#define BYPASS_OFF      36          /* 配置空间里 bypass 的偏移 */
#define NO_STATUS       0xFFu
#define EP              0x10u       /* slot 2 */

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

/* ------------------------------------------------------------------ */
/* transport、总线和 monitor 的替身                                    */
/* ------------------------------------------------------------------ */

extern const struct vmm_device_type virtio_iommu_pci_device_type;
static struct virtio_dev  *g_bound;
static struct pci_bus      g_bus;
static struct pci_device   g_edu, g_disk;
static struct boot_devices g_boot;
static struct vmm_device   g_dev;
static struct virtio_iommu *g_io;

int virtio_bind_get_opts(struct virtio_bind *b, enum virtio_bind_kind kind, const char *name,
                         const struct opts *o)
{
    (void)o;
    b->kind = kind;
    b->name = name;
    return VMM_OK;
}

int virtio_bind_attach(struct virtio_bind *b, struct virtio_dev *vd,
                       const struct vmm_attach_ctx *ctx)
{
    b->pci.pci.slot = 1;
    b->pci.pci.name = b->name;
    ctx->pci->devs[1] = &b->pci.pci;
    g_bound = vd;
    return VMM_OK;
}

void virtio_bind_reset(struct virtio_bind *b) { (void)b; virtio_set_status(g_bound, 0); }

int pci_set_iommu(struct pci_bus *bus, struct pci_iommu *m)
{
    if (bus->iommu)
        return VMM_ERR_INVAL;
    bus->iommu = m;
    return VMM_OK;
}

struct pci_device *pci_find_device(struct pci_bus *bus, uint16_t bdf)
{
    return bdf < 0x100 && !(bdf & 7) ? bus->devs[bdf >> 3] : NULL;
}

struct mon_req { FILE *f; };

static struct mon_cmd g_info;

FILE *mon_out(struct mon_req *r) { return r->f; }

int monitor_register(struct monitor *m, enum mon_table t, const struct mon_cmd *c)
{
    (void)m;
    CHECK_U64(t, MON_INFO, "an info command");
    g_info = *c;
    return VMM_OK;
}

static const char *info(void)
{
    static char text[4096];
    struct mon_req r;
    char *buf = NULL;
    size_t len = 0;

    r.f = open_memstream(&buf, &len);
    CHECK_U64(g_info.fn(&r, 1, NULL), MON_OK, "info iommu");
    fclose(r.f);
    snprintf(text, sizeof(text), "%s", buf);
    free(buf);
    return text;
}

/* ------------------------------------------------------------------ */
/* 驱动                                                                */
/* ------------------------------------------------------------------ */

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* 送出放好的一个请求，返回状态。设备一个字节都没写时是 NO_STATUS */
static unsigned submit(const struct chain *c, uint32_t at)
{
    uint16_t before = drv_used(REQ);

    drv_run(&g_io->vd, REQ);
    CHECK_U64((uint16_t)(drv_used(REQ) - before), 1, "the request came back");
    if (!drv_used_len(REQ, before)) {
        CHECK_U64(drv_written_after(c, 0), 0, "nothing was written");
        return NO_STATUS;
    }
    CHECK_U64(drv_used_len(REQ, before), at + 4, "used length");
    CHECK(!c->in[at + 1] && !c->in[at + 2] && !c->in[at + 3], "reserved bytes are 0");
    CHECK_U64(drv_written_after(c, at + 4), 0, "nothing behind the status");
    return c->in[at];
}

static unsigned attach(uint32_t dom, uint32_t ep, uint32_t flags)
{
    struct chain c = drv_post(REQ, "o3 o17 i1 i3");

    memset(c.out, 0, 20);
    c.out[0] = ATTACH;
    put32(c.out + 4, dom);
    put32(c.out + 8, ep);
    put32(c.out + 12, flags);
    return submit(&c, 0);
}

static unsigned detach(uint32_t dom, uint32_t ep)
{
    struct chain c = drv_post(REQ, "o20 i4");

    memset(c.out, 0, 20);
    c.out[0] = DETACH;
    put32(c.out + 4, dom);
    put32(c.out + 8, ep);
    return submit(&c, 0);
}

static unsigned map(uint32_t dom, uint64_t first, uint64_t last, uint64_t phys, uint32_t flags)
{
    struct chain c = drv_post(REQ, "o10 o26 i4");

    memset(c.out, 0, 36);
    c.out[0] = MAP;
    put32(c.out + 4, dom);
    put64(c.out + 8, first);
    put64(c.out + 16, last);
    put64(c.out + 24, phys);
    put32(c.out + 32, flags);
    return submit(&c, 0);
}

static unsigned unmap(uint32_t dom, uint64_t first, uint64_t last)
{
    struct chain c = drv_post(REQ, "o28 i4");

    memset(c.out, 0, 28);
    c.out[0] = UNMAP;
    put32(c.out + 4, dom);
    put64(c.out + 8, first);
    put64(c.out + 16, last);
    return submit(&c, 0);
}

/* 设备 bdf 经总线访问一个地址："GPA+连续长度"，或者 "refused" */
static const char *dma(uint16_t bdf, uint64_t addr, uint64_t len, bool write)
{
    static char text[64];
    uint64_t gpa, run;

    if (!g_bus.iommu->translate(g_bus.iommu, bdf, addr, len, write, &gpa, &run))
        return "refused";
    snprintf(text, sizeof(text), "%llx+%llx", (unsigned long long)gpa, (unsigned long long)run);
    return text;
}

#define DMA(bdf, addr, len, write, want) do {                                         \
        const char *got_ = dma(bdf, addr, len, write);                                \
        CHECK(!strcmp(got_, want), "0x%x, 0x%llx: got %s, want %s", (unsigned)(bdf),  \
              (unsigned long long)(addr), got_, want);                                \
    } while (0)

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void create(void)
{
    const struct vmm_device_type *t = &virtio_iommu_pci_device_type;
    struct vmm_attach_ctx ctx = { .pci = &g_bus, .boot = &g_boot };
    struct opts o = { 0 };

    T_CASE("登记：总线上有了 IOMMU，VIOT 里有它的位置");
    g_edu.name  = "edu";
    g_edu.slot  = EP >> 3;
    g_disk.name = "disk";
    g_disk.slot = 3;
    g_bus.vm = &g_vm;
    g_bus.devs[g_edu.slot]  = &g_edu;
    g_bus.devs[g_disk.slot] = &g_disk;
    CHECK_U64(t->monitor(NULL), VMM_OK, "monitor");
    CHECK(!strcmp(info(), "  no IOMMU, devices use guest physical addresses\n"), "%s", info());
    CHECK_U64(t->create(&o, &g_dev.dev), VMM_OK, "create");
    CHECK_U64(t->attach(&g_dev, &ctx), VMM_OK, "attach");
    CHECK(g_boot.viot.present, "the VIOT is wanted");
    CHECK_U64(g_boot.viot.iommu_bdf, 8, "slot 1, function 0");
    g_io = (struct virtio_iommu *)g_bound;
    drv_attach(&g_io->vd);
    CHECK_U64(g_io->vd.device_id, 23, "device ID");
    CHECK_U64(g_io->vd.nr_queues, 2, "queues");
    CHECK_U64(g_io->vd.dev_features, ALL, "features");

    T_CASE("一条总线只有一个 IOMMU");
    {
        struct vmm_device second = { 0 };

        CHECK_U64(t->create(&o, &second.dev), VMM_OK, "create");
        CHECK(t->attach(&second, &ctx) != VMM_OK, "a second one is accepted");
        free(second.dev);
    }
}

static void case_config(void)
{
    uint8_t cfg[40], one = 1, zero = 0, two = 2;

    T_CASE("配置空间：页大小、PROBE 的长度、bypass 的读写");
    drv_start(&g_io->vd, ALL);
    virtio_config_read(&g_io->vd, 0, sizeof(cfg), cfg);
    CHECK_U64(get64(cfg), ~0xFFFull, "page_size_mask");
    CHECK_U64(get32(cfg + 32), 24, "probe_size");
    CHECK_U64(cfg[BYPASS_OFF], 1, "bypass is on at power up");
    virtio_config_write(&g_io->vd, BYPASS_OFF, 1, &zero);
    virtio_config_read(&g_io->vd, 0, sizeof(cfg), cfg);
    CHECK_U64(cfg[BYPASS_OFF], 0, "the driver turned it off");
    DMA(EP, 0x1000, 4, false, "refused");
    virtio_config_write(&g_io->vd, BYPASS_OFF, 1, &two);
    virtio_config_write(&g_io->vd, 32, 1, &one);
    virtio_config_read(&g_io->vd, 0, sizeof(cfg), cfg);
    CHECK_U64(cfg[BYPASS_OFF], 0, "2 is not a value");
    CHECK_U64(get32(cfg + 32), 24, "probe_size is read only");
    virtio_config_write(&g_io->vd, BYPASS_OFF, 1, &one);
    DMA(EP, 0x1000, 4, false, "1000+4");

    T_CASE("bypass 在设备复位时保持，整机复位时回到上电的值");
    virtio_config_write(&g_io->vd, BYPASS_OFF, 1, &zero);
    drv_start(&g_io->vd, ALL);
    DMA(EP, 0x1000, 4, false, "refused");
    virtio_iommu_pci_device_type.reset(g_dev.dev);
    DMA(EP, 0x1000, 4, false, "1000+4");
    drv_start(&g_io->vd, F_MAP_UNMAP);
    virtio_config_write(&g_io->vd, BYPASS_OFF, 1, &zero);
    DMA(EP, 0x1000, 4, false, "1000+4");
}

static void case_requests(void)
{
    struct chain c;

    T_CASE("ATTACH、MAP、UNMAP、DETACH 改变设备的 DMA 去哪里");
    drv_start(&g_io->vd, ALL);
    CHECK_U64(attach(5, EP, 0), OK, "attach");
    DMA(EP, 0x1000, 4, false, "refused");
    DMA(0x18, 0x1000, 4, false, "1000+4");
    CHECK_U64(map(5, 0x1000, 0x2FFF, 0x80000, R), OK, "map");
    DMA(EP, 0x1010, 0x4000, false, "80010+1ff0");
    DMA(EP, 0x1010, 4, true, "refused");
    CHECK_U64(unmap(5, 0x1000, 0x2FFF), OK, "unmap");
    DMA(EP, 0x1010, 4, false, "refused");
    CHECK_U64(detach(5, EP), OK, "detach");
    DMA(EP, 0x1010, 4, false, "1010+4");
    CHECK_U64(attach(6, EP, 1), OK, "attach to a bypass domain");
    DMA(EP, 0x1010, 4, true, "1010+4");

    T_CASE("请求的错误状态");
    CHECK_U64(attach(5, 0x20, 0), NOENT, "attach a device that is not there");
    CHECK_U64(attach(5, 0x11, 0), NOENT, "attach a function that is not there");
    CHECK_U64(attach(5, 0x110, 0), NOENT, "an endpoint number out of range");
    CHECK_U64(attach(5, 8, 0), NOENT, "the IOMMU itself is not behind it");
    CHECK_U64(detach(5, 0x110), NOENT, "detach out of range");
    CHECK_U64(attach(5, 0x18, 2), INVAL, "unknown flag");
    CHECK_U64(map(77, 0x1000, 0x1FFF, 0, R), NOENT, "map without a domain");
    CHECK_U64(map(6, 0x1000, 0x1FFF, 0, R), INVAL, "map in a bypass domain");
    CHECK_U64(attach(7, 0x18, 0), OK, "attach");
    CHECK_U64(map(7, 0x1000, 0x17FF, 0, R), RANGE, "map half a page");
    CHECK_U64(map(7, 0xFEE00000, 0xFEE00FFF, 0, RW), INVAL, "map the interrupt window");
    c = drv_post(REQ, "o20 i4");
    memset(c.out, 0, 20);
    c.out[0] = ATTACH;
    put32(c.out + 8, 0x18);
    c.out[19] = 1;
    CHECK_U64(submit(&c, 0), INVAL, "a reserved field that is not 0");

    T_CASE("设备复位：端点离开，映射消失");
    CHECK_U64(map(7, 0x1000, 0x1FFF, 0x9000, RW), OK, "map");
    DMA(0x18, 0x1000, 1, true, "9000+1");
    drv_start(&g_io->vd, ALL);
    DMA(0x18, 0x1000, 1, true, "1000+1");
    DMA(EP, 0x1000, 1, true, "1000+1");
    CHECK_U64(map(7, 0x1000, 0x1FFF, 0x9000, RW), NOENT, "the domain is gone");
}

static void case_not_answerable(void)
{
    static const struct { const char *spec; unsigned type; uint32_t features; const char *what; } t[] = {
        { "o20 i4", 9,      ALL, "an unknown type" },
        { "o20 i4", 0,      ALL, "type 0" },
        { "o3 i4",  ATTACH, ALL, "less than a header" },
        { "o19 i4", ATTACH, ALL, "an ATTACH without its last byte" },
        { "o19 i4", DETACH, ALL, "a DETACH without its last byte" },
        { "o35 i4", MAP,    ALL, "a MAP without its last byte" },
        { "o27 i4", UNMAP,  ALL, "an UNMAP without its last byte" },
        { "o71 i28", PROBE, ALL, "a PROBE without its last byte" },
        { "o20 i3", ATTACH, ALL, "no room for the status" },
        { "o20",    ATTACH, ALL, "nothing to write to" },
        { "o36 i4", MAP,    F_PROBE, "MAP without the feature" },
        { "o28 i4", UNMAP,  F_PROBE, "UNMAP without the feature" },
        { "o72 i28", PROBE, F_MAP_UNMAP, "PROBE without the feature" },
    };
    struct chain c;
    size_t i;

    T_CASE("不能回答的请求原样还回去，之后的照常处理");
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        drv_start(&g_io->vd, t[i].features);
        c = drv_post(REQ, t[i].spec);
        memset(c.out, 0, c.out_len);
        c.out[0] = (uint8_t)t[i].type;
        if (!c.in)
            c.in = g_ram + g_buf;
        CHECK_U64(submit(&c, 0), NO_STATUS, "%s", t[i].what);
        CHECK_U64(attach(1, EP, 0), OK, "%s: the next request", t[i].what);
        CHECK_U64(g_io->vd.status & DRV_NEEDS_RESET, 0, "%s: the device goes on", t[i].what);
    }
    T_CASE("没有协商 BYPASS_CONFIG 时不能挂到恒等映射的域");
    drv_start(&g_io->vd, F_MAP_UNMAP);
    CHECK_U64(attach(1, EP, 1), INVAL, "attach with the bypass flag");
}

static struct chain probe(uint32_t ep, const char *spec)
{
    struct chain c = drv_post(REQ, spec);

    memset(c.out, 0, 72);
    c.out[0] = PROBE;
    put32(c.out + 4, ep);
    return c;
}

static void case_probe(void)
{
    struct chain c;

    T_CASE("PROBE：中断消息的地址是保留区");
    drv_start(&g_io->vd, ALL);
    c = probe(EP, "o72 i5 i23");
    CHECK_U64(submit(&c, 24), OK, "status");
    CHECK_U64(c.in[0] | c.in[1] << 8, 1, "property type RESV_MEM");
    CHECK_U64(c.in[2] | c.in[3] << 8, 20, "property length");
    CHECK_U64(c.in[4], 1, "subtype MSI");
    CHECK_U64(get64(c.in + 8), 0xFEE00000, "start");
    CHECK_U64(get64(c.in + 16), 0xFEEFFFFF, "end");
    c = probe(0x20, "o72 i28");
    CHECK_U64(submit(&c, 24), NOENT, "a device that is not there");
    c = probe(EP, "o72 i27");
    CHECK_U64(submit(&c, 23), INVAL, "one byte short");
    c = probe(EP, "o72 i4");
    CHECK_U64(submit(&c, 0), INVAL, "room for the status only");
}

static void check_fault(const struct chain *c, unsigned reason, uint32_t flags, uint32_t ep,
                        uint64_t addr)
{
    CHECK_U64(c->in[0], reason, "reason");
    CHECK_U64(get32(c->in + 4), flags, "flags");
    CHECK_U64(get32(c->in + 8), ep, "endpoint");
    CHECK_U64(get64(c->in + 16), addr, "address");
    CHECK_U64(drv_written_after(c, 24), 0, "nothing behind the report");
}

static void case_fault(void)
{
    uint8_t zero = 0, one = 1;
    struct chain a, b;
    uint64_t faults, lost;
    char want[80];

    T_CASE("被拒绝的访问报告给驱动：原因、方向、端点和地址");
    drv_start(&g_io->vd, ALL);
    faults = g_io->faults;
    a = drv_post(EVENT, "i7 i17");
    b = drv_post(EVENT, "i24");
    drv_run(&g_io->vd, EVENT);
    CHECK_U64(drv_used(EVENT), 0, "nothing to report yet");
    CHECK_U64(attach(5, EP, 0), OK, "attach");
    CHECK_U64(map(5, 0x1000, 0x1FFF, 0x80000, R), OK, "map");
    DMA(EP, 0x1234, 4, true, "refused");
    CHECK_U64(drv_used(EVENT), 1, "one report");
    CHECK_U64(drv_used_len(EVENT, 0), 24, "its length");
    CHECK_U64(g_notify[EVENT], 1, "an interrupt");
    check_fault(&a, 2, 0x102, EP, 0x1234);
    virtio_config_write(&g_io->vd, BYPASS_OFF, 1, &zero);
    DMA(0x18, 0xABCDEF012345ull, 4, false, "refused");
    CHECK_U64(drv_used(EVENT), 2, "two reports");
    check_fault(&b, 1, 0x101, 0x18, 0xABCDEF012345ull);

    T_CASE("没有 buffer 时丢掉报告，访问照样被拒绝");
    lost = g_io->faults_lost;
    DMA(EP, 0x5000, 4, false, "refused");
    CHECK_U64(drv_used(EVENT), 2, "no report");
    CHECK_U64(g_io->faults - faults, 3, "counted");
    CHECK_U64(g_io->faults_lost - lost, 1, "counted as lost");
    a = drv_post(EVENT, "i24");
    DMA(EP, 0x6000, 4, false, "refused");
    CHECK_U64(drv_used(EVENT), 3, "a new buffer is used");
    check_fault(&a, 2, 0x101, EP, 0x6000);
    snprintf(want, sizeof(want), "faults %llu, not reported to the guest %llu\n",
             (unsigned long long)g_io->faults, (unsigned long long)g_io->faults_lost);
    CHECK(strstr(info(), want) != NULL, "%s", info());

    T_CASE("事件 buffer 放不下一份报告：设备要求复位");
    drv_post(EVENT, "i23");
    DMA(EP, 0x7000, 4, false, "refused");
    CHECK(g_io->vd.status & DRV_NEEDS_RESET, "NEEDS_RESET");
    DMA(EP, 0x7000, 4, false, "refused");
    DMA(EP, 0x1000, 4, false, "80000+4");
    virtio_config_write(&g_io->vd, BYPASS_OFF, 1, &one);
}

static void case_info(void)
{
    T_CASE("info iommu：每个设备在哪个域");
    drv_start(&g_io->vd, ALL);
    CHECK_U64(attach(5, EP, 0), OK, "attach");
    CHECK_U64(map(5, 0x1000, 0x1FFF, 0x80000, R), OK, "map");
    CHECK(strstr(info(), "  mappings 1, faults ") != NULL, "%s", info());
    CHECK(strstr(info(), "  endpoint 0x10 edu: domain 5, 1 mappings\n") != NULL, "%s", info());
    CHECK(strstr(info(), "  endpoint 0x18 disk: no domain, bypass\n") != NULL, "%s", info());
    CHECK(!strstr(info(), "virtio-iommu"), "the IOMMU lists itself: %s", info());
    CHECK_U64(attach(6, 0x18, 1), OK, "attach");
    CHECK(strstr(info(), "disk: domain 6, bypass\n") != NULL, "%s", info());
    CHECK_U64(detach(6, 0x18), OK, "detach");
    g_io->space.bypass = false;
    CHECK(strstr(info(), "disk: no domain, blocked\n") != NULL, "%s", info());
    g_io->space.bypass = true;
}

/* 一次放很多请求：全部回来，次序不变 */
static void case_many(void)
{
    struct chain c[200];
    unsigned i, bad = 0;

    T_CASE("一次通知处理全部请求");
    drv_start(&g_io->vd, ALL);
    CHECK_U64(attach(5, EP, 0), OK, "attach");
    for (i = 0; i < 100; i++) {
        c[i] = drv_post(REQ, "o36 i4");
        memset(c[i].out, 0, 36);
        c[i].out[0] = MAP;
        put32(c[i].out + 4, 5);
        put64(c[i].out + 8, 0x1000ull * i);
        put64(c[i].out + 16, 0x1000ull * i + 0xFFF);
        put32(c[i].out + 32, RW);
    }
    drv_run(&g_io->vd, REQ);
    CHECK_U64(drv_used(REQ), 101, "all of them");
    for (i = 0; i < 100; i++)
        bad += c[i].in[0] != OK;
    CHECK_U64(bad, 0, "requests that failed");
    CHECK_U64(g_io->space.nr_maps, 100, "mappings");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    create();
    case_config();
    case_requests();
    case_not_answerable();
    case_probe();
    case_fault();
    case_info();
    case_many();
    virtio_set_status(&g_io->vd, 0);
    CHECK_U64(g_io->space.nr_maps, 0, "mappings after the last reset");
    free(g_dev.dev);
    return t_finish();
}
