/* src/devices/platform/isa_serial.c — 第二个串口（COM2，guest 里的 ttyS1），接在一个 chardev 上
 *
 * guest 的 vCPU 线程写 THR 时字节留在串口的 tx_buf 里，经 kick_fd 叫醒 I/O 线程，由它取出来交给
 * chardev：chardev_write 只能在 I/O 线程上调用。对端收得慢时字节依次停在 pending、tx_buf，再满就
 * 撤下 THRE，guest 的写操作自己等，一个字节也不丢。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>

#include "vmm.h"
#include "opts.h"
#include "reset.h"
#include "boot/boot_devices.h"
#include "chardev/chardev.h"
#include "devices/device.h"
#include "devices/platform/irqchip.h"
#include "devices/platform/serial8250.h"
#include "io/event_loop.h"

struct isa_serial {
    struct serial8250 uart;
    struct chardev *chr;
    int     kick_fd;                /* tx_buf 里有新的输出 */
    /* 已经从 tx_buf 取出、chardev 还没有收下的。只有 I/O 线程用 */
    uint8_t pending[512];
    size_t  off, len;
};

static void flush_output(struct isa_serial *s)
{
    for (;;) {
        if (s->off == s->len) {
            s->off = 0;
            s->len = serial8250_take_output(&s->uart, s->pending, sizeof(s->pending));
            if (!s->len)
                return;
        }
        s->off += chardev_write(s->chr, s->pending + s->off, s->len - s->off);
        if (s->off < s->len)
            return;                 /* 等 chardev 的 writable */
    }
}

static void on_kick(void *opaque, int fd, uint32_t events)
{
    uint64_t v;

    (void)events;
    if (read(fd, &v, sizeof(v)) == sizeof(v))
        flush_output(opaque);
}

static void tx_pending(void *opaque)
{
    struct isa_serial *s = opaque;
    uint64_t one = 1;

    if (write(s->kick_fd, &one, sizeof(one)) != sizeof(one))
        vmm_warn("isa-serial: cannot wake the I/O thread: %s", strerror(errno));
}

static void rx_space(void *opaque)
{
    struct isa_serial *s = opaque;

    chardev_resume(s->chr);
}

static size_t chr_receive(void *opaque, const uint8_t *buf, size_t len)
{
    struct isa_serial *s = opaque;

    return serial8250_receive(&s->uart, buf, len);
}

static void chr_writable(void *opaque)
{
    flush_output(opaque);
}

static const struct chardev_frontend serial_fe = {
    .receive = chr_receive, .writable = chr_writable,
};

static int isa_serial_create(const struct opts *o, void **dev)
{
    struct isa_serial *s;

    if (!opts_require(o, "chardev"))
        return VMM_ERR_INVAL;
    s = calloc(1, sizeof(*s));
    if (!s)
        return VMM_ERR_NOMEM;
    s->kick_fd = -1;
    serial8250_init(&s->uart, -1);
    *dev = s;
    return VMM_OK;
}

static int isa_serial_attach(const struct vmm_device *d, const struct vmm_attach_ctx *ctx)
{
    struct isa_serial *s = d->dev;
    int r;

    if (ctx->boot->com2) {
        vmm_err("--device isa-serial: only one is supported, it is COM2 (port 0x%x, IRQ %d)",
                SERIAL_COM2_BASE, SERIAL_COM2_IRQ);
        return VMM_ERR_INVAL;
    }
    s->chr = d->chr;
    s->kick_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (s->kick_fd < 0) {
        vmm_err("isa-serial: eventfd: %s", strerror(errno));
        return VMM_ERR_SYS;
    }
    r = evl_add(ctx->loop, s->kick_fd, EPOLLIN, on_kick, s);
    if (r != VMM_OK)
        return r;
    s->uart.irq_set    = irqchip_irq_cb;
    s->uart.irq_opaque = ctx->vm;
    s->uart.tx_pending = tx_pending;
    s->uart.tx_opaque  = s;
    s->uart.rx_space   = rx_space;
    s->uart.rx_opaque  = s;
    r = serial8250_attach(ctx->vm, &s->uart, SERIAL_COM2_BASE, SERIAL_COM2_IRQ);
    if (r != VMM_OK)
        return r;
    chardev_set_frontend(s->chr, &serial_fe, s);
    ctx->boot->com2 = true;
    return VMM_OK;
}

static void isa_serial_reset(void *dev)
{
    struct isa_serial *s = dev;

    serial8250_reset(&s->uart);
}

static const char *const isa_serial_props[] = { "driver", "chardev", NULL };

VMM_DEVICE_TYPE(isa_serial_device_type) = {
    .name   = "isa-serial",
    .desc   = "second 16550A serial port, COM2 at 0x2f8 IRQ 3 (ttyS1); chardev=ID",
    .props  = isa_serial_props,
    .create = isa_serial_create,
    .attach = isa_serial_attach,
    .reset  = isa_serial_reset,
};
