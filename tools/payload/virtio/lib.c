/* tools/payload/virtio/lib.c — 见 lib.h */
#include <stdarg.h>

#include "lib.h"

struct vdev V;

void outb(uint16_t port, uint8_t v)
{
    __asm__ __volatile__("outb %0, %1" :: "a"(v), "Nd"(port));
}

uint8_t inb(uint16_t port)
{
    uint8_t v;

    __asm__ __volatile__("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static void outl(uint16_t port, uint32_t v)
{
    __asm__ __volatile__("outl %0, %1" :: "a"(v), "Nd"(port));
}

uint32_t mmio_read(uintptr_t a, unsigned size)
{
    switch (size) {
    case 1:  return *(volatile uint8_t *)a;
    case 2:  return *(volatile uint16_t *)a;
    default: return *(volatile uint32_t *)a;
    }
}

void mmio_write(uintptr_t a, unsigned size, uint32_t v)
{
    switch (size) {
    case 1:  *(volatile uint8_t *)a = (uint8_t)v; return;
    case 2:  *(volatile uint16_t *)a = (uint16_t)v; return;
    default: *(volatile uint32_t *)a = v; return;
    }
}

void *memset(void *d, int c, size_t n)
{
    void *p = d;

    __asm__ __volatile__("rep stosb" : "+D"(p), "+c"(n) : "a"(c) : "memory");
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    void *p = d;

    __asm__ __volatile__("rep movsb" : "+D"(p), "+S"(s), "+c"(n) :: "memory");
    return d;
}

/* ------------------------------------------------------------------ */
/* 串口输出                                                            */
/* ------------------------------------------------------------------ */

static void putch(char c)
{
    while (!(inb(0x3FD) & 0x20))
        ;
    outb(0x3F8, (uint8_t)c);
}

static void putnum(uint64_t v, unsigned base)
{
    char b[24];
    unsigned n = 0;

    do {
        b[n++] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v);
    while (n)
        putch(b[--n]);
}

void say(const char *f, ...)
{
    va_list ap;

    va_start(ap, f);
    for (; *f; f++) {
        if (*f != '%') {
            if (*f == '\n')
                putch('\r');
            putch(*f);
            continue;
        }
        f++;
        if (*f == 's') {
            const char *s = va_arg(ap, const char *);

            while (*s)
                putch(*s++);
        } else {
            putnum(va_arg(ap, uint64_t), *f == 'x' ? 16 : 10);
        }
    }
    va_end(ap);
}

/* VMM 的退出端口，见 include/devices/platform/debug_port.h */
void payload_exit(uint8_t code)
{
    outb(0xF4, code);
    for (;;)
        __asm__ __volatile__("hlt");
}

/* ------------------------------------------------------------------ */
/* 启动                                                                */
/* ------------------------------------------------------------------ */

static uint64_t pml4[512] __attribute__((aligned(4096)));
static uint64_t pdpt[512] __attribute__((aligned(4096)));
static uint64_t pd[4][512] __attribute__((aligned(4096)));

/* 装载器的页表只覆盖低 1 GiB 而且在低端内存里，BAR 在 3 GiB 以上，所以换成
 * 自己的：恒等映射 4 GiB，2 MiB 页。3 GiB 以上的页设 PCD，那里是 MMIO */
static void map_4g(void)
{
    uint64_t gpa = 0;
    unsigned i, j;

    pml4[0] = (uintptr_t)pdpt | 3;
    for (i = 0; i < 4; i++) {
        pdpt[i] = (uintptr_t)pd[i] | 3;
        for (j = 0; j < 512; j++, gpa += 0x200000)
            pd[i][j] = gpa | 0x83 | (i == 3 ? 0x10 : 0);
    }
    __asm__ __volatile__("mov %0, %%cr3" :: "r"((uintptr_t)pml4) : "memory");
}

/* boot_params 的 hdr.cmd_line_ptr（Documentation/arch/x86/boot.rst） */
#define BP_CMDLINE_PTR  0x228
/* E820 表：项数一个字节，每项 20 字节，没有填充 */
#define BP_E820_COUNT   0x1E8
#define BP_E820_TABLE   0x2D0
#define E820_RAM        1

struct e820_entry { uint64_t addr, size; uint32_t type; } __attribute__((packed));

uint64_t ram_end;

static void find_ram_end(const uint8_t *boot_params)
{
    const struct e820_entry *e = (const void *)(boot_params + BP_E820_TABLE);
    unsigned i;

    for (i = 0; i < boot_params[BP_E820_COUNT]; i++)
        if (e[i].type == E820_RAM && e[i].addr <= PAYLOAD_BASE &&
            e[i].addr + e[i].size >= PAYLOAD_END)
            ram_end = e[i].addr + e[i].size;
    if (!ram_end) {
        say("no E820 RAM entry covers the payload\n");
        payload_exit(1);
    }
}

void payload_start(const uint8_t *boot_params);
void payload_start(const uint8_t *boot_params)
{
    const char *cmdline =
        (const char *)(uintptr_t)*(const uint32_t *)(boot_params + BP_CMDLINE_PTR);

    map_4g();
    find_ram_end(boot_params);
    if (!vdev_probe()) {
        say("no virtio-rng-pci device with all capabilities\n");
        payload_exit(2);
    }
    payload_main(cmdline);
    payload_exit(0);
}

/* ------------------------------------------------------------------ */
/* PCI                                                                 */
/* ------------------------------------------------------------------ */

static void cfg_select(unsigned reg)
{
    outl(0xCF8, 0x80000000u | (uint32_t)V.slot << 11 | (reg & 0xFC));
}

uint32_t cfg_read(unsigned reg, unsigned size)
{
    uint16_t port = (uint16_t)(0xCFC + (reg & 3));
    uint32_t v = 0;

    cfg_select(reg);
    switch (size) {
    case 1:  v = inb(port); break;
    case 2:  { uint16_t w; __asm__ __volatile__("inw %1, %0" : "=a"(w) : "Nd"(port)); v = w; break; }
    default: __asm__ __volatile__("inl %1, %0" : "=a"(v) : "Nd"(port)); break;
    }
    return v;
}

void cfg_write(unsigned reg, unsigned size, uint32_t v)
{
    uint16_t port = (uint16_t)(0xCFC + (reg & 3));

    cfg_select(reg);
    switch (size) {
    case 1:  outb(port, (uint8_t)v); break;
    case 2:  __asm__ __volatile__("outw %0, %1" :: "a"((uint16_t)v), "Nd"(port)); break;
    default: outl(port, v); break;
    }
}

static void parse_cap(unsigned at)
{
    uint8_t type = (uint8_t)cfg_read(at + VIRTIO_PCI_CAP_CFG_TYPE, 1);
    uintptr_t a = V.bar0 + cfg_read(at + VIRTIO_PCI_CAP_OFFSET, 4);

    switch (type) {
    case VIRTIO_PCI_CAP_COMMON_CFG: V.common = a; break;
    case VIRTIO_PCI_CAP_ISR_CFG:    V.isr = a; break;
    case VIRTIO_PCI_CAP_DEVICE_CFG: V.device = a; break;
    case VIRTIO_PCI_CAP_PCI_CFG:    V.window = (uint8_t)at; break;
    case VIRTIO_PCI_CAP_NOTIFY_CFG:
        V.notify = a;
        V.notify_mult = cfg_read(at + VIRTIO_PCI_NOTIFY_CAP_MULT, 4);
        V.notify_len = cfg_read(at + VIRTIO_PCI_CAP_LENGTH, 4);
        break;
    }
}

bool vdev_probe(void)
{
    unsigned at;

    for (V.slot = 0; V.slot < 32; V.slot++)
        if (cfg_read(PCI_VENDOR_ID, 4) == 0x10441AF4u)
            break;
    if (V.slot == 32)
        return false;
    V.bar0 = cfg_read(PCI_BASE_ADDRESS_0, 4) & ~0xFu;
    V.bar1 = cfg_read(PCI_BASE_ADDRESS_1, 4) & ~0xFu;
    for (at = cfg_read(PCI_CAPABILITY_LIST, 1); at; at = cfg_read(at + 1, 1)) {
        uint8_t id = (uint8_t)cfg_read(at, 1);

        if (id == PCI_CAP_ID_VNDR)
            parse_cap(at);
        else if (id == PCI_CAP_ID_MSIX)
            V.msix = (uint8_t)at;
    }
    cfg_write(PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    return V.common && V.isr && V.device && V.notify && V.window && V.msix;
}

/* ------------------------------------------------------------------ */
/* virtio                                                              */
/* ------------------------------------------------------------------ */

uint8_t status(void)          { return CR1(VIRTIO_PCI_COMMON_STATUS); }
void    set_status(uint8_t s) { CW1(VIRTIO_PCI_COMMON_STATUS, s); }

void dev_reset(void)
{
    set_status(0);
    while (status() != 0)
        ;
}

void dev_reset_all(void)
{
    cfg_write(PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    cfg_write(V.msix + PCI_MSIX_FLAGS, 2, 0);
    dev_reset();
}

void write_features(uint64_t f)
{
    CW4(VIRTIO_PCI_COMMON_GFSELECT, 0);
    CW4(VIRTIO_PCI_COMMON_GF, (uint32_t)f);
    CW4(VIRTIO_PCI_COMMON_GFSELECT, 1);
    CW4(VIRTIO_PCI_COMMON_GF, (uint32_t)(f >> 32));
}

void queue_addrs(uint64_t d, uint64_t a, uint64_t u)
{
    CW4(VIRTIO_PCI_COMMON_Q_DESCLO, (uint32_t)d);
    CW4(VIRTIO_PCI_COMMON_Q_DESCHI, (uint32_t)(d >> 32));
    CW4(VIRTIO_PCI_COMMON_Q_AVAILLO, (uint32_t)a);
    CW4(VIRTIO_PCI_COMMON_Q_AVAILHI, (uint32_t)(a >> 32));
    CW4(VIRTIO_PCI_COMMON_Q_USEDLO, (uint32_t)u);
    CW4(VIRTIO_PCI_COMMON_Q_USEDHI, (uint32_t)(u >> 32));
}

void kick(void)
{
    /* 环的写入先于通知；x86 的 store 之间本来有序，只需挡住编译器 */
    __asm__ __volatile__("" ::: "memory");
    mmio_write(V.notify, 2, 0);
}

void dev_setup(uint64_t features)
{
    dev_reset();
    memset((void *)(uintptr_t)DESC_GPA, 0, 0x4000);
    set_status(VIRTIO_CONFIG_S_ACKNOWLEDGE);
    set_status(S_INIT);
    write_features(features | FEAT_VERSION_1);
    set_status(S_INIT | VIRTIO_CONFIG_S_FEATURES_OK);
    CW2(VIRTIO_PCI_COMMON_Q_SELECT, 0);
    queue_addrs(DESC_GPA, AVAIL_GPA, USED_GPA);
    CW2(VIRTIO_PCI_COMMON_Q_ENABLE, 1);
}

void dev_start(uint64_t features)
{
    dev_setup(features);
    set_status(S_INIT | VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
}

void put_desc(unsigned i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next)
{
    DESC[i].addr  = addr;
    DESC[i].len   = len;
    DESC[i].flags = flags;
    DESC[i].next  = next;
}

void make_avail(uint16_t head)
{
    uint16_t idx = AVAIL->idx;

    AVAIL->ring[idx % QSIZE] = head;
    __asm__ __volatile__("" ::: "memory");
    AVAIL->idx = (uint16_t)(idx + 1);
}

bool roundtrip(void)
{
    volatile uint8_t *buf = (volatile uint8_t *)(uintptr_t)BUF_GPA;
    unsigned i, nonzero = 0;

    memset((void *)(uintptr_t)BUF_GPA, 0, 128);
    dev_start(0);
    put_desc(0, BUF_GPA, 64, F_WRITE, 0);
    make_avail(0);
    kick();
    if (!POLL_UNTIL(USED->idx == 1)) {
        say("  roundtrip: no used entry, status 0x%x used.idx %u\n",
            (uint64_t)status(), (uint64_t)USED->idx);
        return false;
    }
    for (i = 0; i < 64; i++)
        nonzero += buf[i] != 0;
    /* 64 个随机字节里超过一半是 0 的概率可以忽略 */
    if (USED->ring[0].id != 0 || USED->ring[0].len != 64 || nonzero < 32 || buf[64]) {
        say("  roundtrip: used id %u len %u, %u nonzero bytes, byte 64 is 0x%x\n",
            (uint64_t)USED->ring[0].id, (uint64_t)USED->ring[0].len,
            (uint64_t)nonzero, (uint64_t)buf[64]);
        return false;
    }
    return true;
}
