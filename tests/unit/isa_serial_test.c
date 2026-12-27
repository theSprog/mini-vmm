/* tests/unit/isa_serial_test.c — 第二个串口和 chardev 之间：两个方向的字节一个不丢、次序不变
 *
 * 链接真实的 isa_serial.c 和 serial8250.c，chardev 换成替身：每次最多收下 g_take 个字节。guest 一侧按
 * Linux 8250 驱动的规矩写：看到 THRE 就写 16 个字节，看不到就等中断。
 *
 * 判据取自 chardev.h 的约定：chardev_write 收不全时要等 writable 再接着写；receive 收不全时，腾出空间
 * 之后要调 chardev_resume。
 */
#include <poll.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "boot/boot_devices.h"
#include "chardev/chardev.h"
#include "devices/device.h"
#include "devices/platform/serial8250.h"
#include "io/event_loop.h"
#include "opts.h"
#include "harness.h"

#define THR       0
#define IER       1
#define MCR       4
#define LSR       5
#define IER_RDI   0x01
#define IER_THRI  0x02
#define MCR_OUT2  0x08
#define LSR_DR    0x01
#define LSR_THRE  0x20

int vmm_log_level = -1;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    (void)level; (void)file; (void)line; (void)fmt;
}

/* ---- 总线、中断和事件循环 ---- */
static struct vmm_io_dev g_dev;
static int g_irq = -1, g_level;
static evl_handler_fn g_fn;
static void *g_opaque;
static int g_fd = -1;

int vmm_register_pio(struct vmm_vm *vm, const struct vmm_io_dev *dev)
{
    (void)vm;
    g_dev = *dev;
    return VMM_OK;
}

void irqchip_irq_cb(void *opaque, int gsi, int level)
{
    (void)opaque;
    g_irq = gsi;
    g_level = level;
}

int evl_add(struct event_loop *l, int fd, uint32_t events, evl_handler_fn fn, void *opaque)
{
    (void)l; (void)events;
    g_fd = fd;
    g_fn = fn;
    g_opaque = opaque;
    return VMM_OK;
}

/* I/O 线程的一轮 */
static void io_run(void)
{
    struct pollfd p = { .fd = g_fd, .events = POLLIN };

    while (poll(&p, 1, 0) == 1)
        g_fn(g_opaque, g_fd, POLLIN);
}

/* ---- chardev 的替身 ---- */
static const struct chardev_frontend *g_fe;
static void *g_fe_opaque;
static uint8_t g_sent[1 << 16];
static size_t g_nr_sent, g_take;
static int g_resumed;

void chardev_set_frontend(struct chardev *c, const struct chardev_frontend *fe, void *opaque)
{
    (void)c;
    g_fe = fe;
    g_fe_opaque = opaque;
}

size_t chardev_write(struct chardev *c, const void *buf, size_t len)
{
    size_t n = len < g_take ? len : g_take;

    (void)c;
    memcpy(g_sent + g_nr_sent, buf, n);
    g_nr_sent += n;
    g_take -= n;
    return n;
}

void chardev_resume(struct chardev *c)
{
    (void)c;
    g_resumed++;
}

/* ---- guest ---- */
static unsigned in(int off)
{
    uint8_t v = 0;

    g_dev.read(g_dev.opaque, (uint64_t)off, 1, &v);
    return v;
}

static void out(int off, uint8_t v)
{
    g_dev.write(g_dev.opaque, (uint64_t)off, 1, &v);
}

/* chardev 又能收了。回调可以不登记 */
static void chardev_ready(size_t room)
{
    g_take = room;
    if (g_fe->writable)
        g_fe->writable(g_fe_opaque);
}

static uint8_t pattern(size_t i)
{
    return (uint8_t)(i * 31 + i / 256);
}

/* 从第 at 个字节起写到 end 为止，THRE 撤下就停。返回写到哪里 */
static size_t guest_send(size_t at, size_t end)
{
    while (at < end && in(LSR) & LSR_THRE)
        for (int i = 0; i < 16 && at < end; i++)
            out(THR, pattern(at++));
    return at;
}

static void check_output(void)
{
    const size_t total = 20000;
    size_t i, at, rounds = 0, bad = 0;

    T_CASE("the output of the guest reaches the chardev");
    g_take = sizeof(g_sent);
    out(THR, 'h');
    out(THR, 'i');
    CHECK(g_nr_sent == 0, "chardev_write was called on the vCPU thread");
    io_run();
    CHECK(g_nr_sent == 2 && !memcmp(g_sent, "hi", 2), "%zu bytes arrived, want 2", g_nr_sent);

    T_CASE("a slow receiver stops the guest and loses nothing");
    g_nr_sent = g_take = 0;
    at = guest_send(0, total);
    io_run();
    at = guest_send(at, total);
    CHECK(at < total && !(in(LSR) & LSR_THRE), "the guest wrote %zu bytes that nobody took", at);
    while ((at < total || g_nr_sent < total) && ++rounds < 1000) {
        chardev_ready(700);
        io_run();
        at = guest_send(at, total);
    }
    for (i = 0; i < g_nr_sent; i++)
        bad += g_sent[i] != pattern(i);
    CHECK(g_nr_sent == total && !bad, "%zu bytes arrived, %zu of them wrong, want %zu", g_nr_sent,
          bad, total);

    T_CASE("room after a full buffer raises IRQ 3");
    g_take = 0;
    guest_send(0, total);
    io_run();
    guest_send(0, total);
    out(IER, IER_THRI);
    CHECK(!g_level, "interrupt with a full buffer");
    chardev_ready(sizeof(g_sent) - total);
    CHECK(g_level && g_irq == SERIAL_COM2_IRQ, "IRQ %d level %d, want IRQ 3 raised", g_irq, g_level);
    out(IER, 0);
}

static void check_input(void)
{
    uint8_t data[1000];
    size_t i, sent = 0, bad = 0;

    T_CASE("input that does not fit is taken after the guest has read");
    for (i = 0; i < sizeof(data); i++)
        data[i] = pattern(i);
    out(IER, IER_RDI);
    for (i = 0; i < sizeof(data); i++) {
        if (g_resumed || !i) {
            g_resumed = 0;
            sent += g_fe->receive(g_fe_opaque, data + sent, sizeof(data) - sent);
        }
        bad += !(in(LSR) & LSR_DR) || in(THR) != data[i];
    }
    CHECK(sent == sizeof(data) && !bad, "%zu bytes taken, %zu wrong, want %zu", sent, bad,
          sizeof(data));
}

extern const struct vmm_device_type isa_serial_device_type;

static int create(const char *arg, struct vmm_device *d)
{
    struct opts o;
    int r = opts_parse(&o, "--device", arg, "driver");

    CHECK(r == VMM_OK, "cannot parse %s", arg);
    r = isa_serial_device_type.create(&o, &d->dev);
    opts_free(&o);
    return r;
}

int main(int argc, char **argv)
{
    static int someone;         /* 替身不看 loop 和 chardev 的内容 */
    struct boot_devices boot = { 0 };
    struct vmm_attach_ctx ctx = { .loop = (void *)&someone, .boot = &boot };
    struct vmm_device d = { .chr = (void *)&someone }, second = d;

    T_MAIN_BEGIN();

    T_CASE("chardev= is required");
    CHECK(create("isa-serial", &d) != VMM_OK, "accepted without chardev=");

    T_CASE("COM2 is where Linux looks for it, there is only one");
    CHECK(create("isa-serial,chardev=c0", &d) == VMM_OK, "refused");
    CHECK(isa_serial_device_type.attach(&d, &ctx) == VMM_OK, "attach failed");
    CHECK(g_dev.base == 0x2f8 && g_dev.len == 8, "at 0x%lx", (unsigned long)g_dev.base);
    CHECK(boot.com2, "the firmware tables do not learn of it");
    CHECK(create("isa-serial,chardev=c1", &second) == VMM_OK, "refused");
    CHECK(isa_serial_device_type.attach(&second, &ctx) != VMM_OK, "a second one was attached");
    out(MCR, MCR_OUT2);

    check_output();
    check_input();
    free(d.dev);
    free(second.dev);
    return T_SUMMARY();
}
