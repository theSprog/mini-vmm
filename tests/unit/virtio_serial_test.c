/* tests/unit/virtio_serial_test.c — virtio console 设备的控制协议、数据和端口增删
 *
 * 链接真实的 serial.c、virtio.c、virtqueue，transport 和事件循环换成桩（同
 * virtio_net_test），chardev 换成替身：记下写出去的字节，可以只收下一部分、
 * 断开、报一个终端大小。host 到 guest 的数据由用例调用端口登记的 receive
 * 回调送进来，扮演 chardev 的 I/O 线程。
 *
 * 判据取自 OASIS VirtIO 1.4 第 5.3 节（Console Device）：队列编号（5.3.2）、
 * feature 和 config 布局（5.3.3、5.3.4）、控制消息的格式和事件（5.3.6.2）、
 * 设备不能对已有端口重复 ADD、不能 REMOVE 没加过的端口；以及 Linux
 * drivers/char/virtio_console.c 的行为：控制消息不检查 buffer 长度就读消息头、
 * PORT_NAME 的长度按 buffer 长度算（不带 NUL）、RESIZE 消息后面是
 * {cols, rows}、guest 侧没打开的端口收到的数据被扔掉。
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/virtio_config.h>

#include "vmm.h"
#include "opts.h"
#include "monitor.h"
#include "io/event_loop.h"
#include "chardev/chardev.h"
#include "virtio/bind.h"
#include "virtio/serial.h"
#include "harness.h"

int vmm_log_level = -1;
static char g_last_log[512];

#include "log_echo.h"

/* ------------------------------------------------------------------ */
/* 桩和替身                                                            */
/* ------------------------------------------------------------------ */

#define RAM_SIZE   0x400000u
#define QSZ        VSER_QUEUE_SIZE
static uint8_t g_ram[RAM_SIZE] __attribute__((aligned(4096)));

static int map(void *opaque, uint64_t gpa, uint64_t len, void **hva)
{
    (void)opaque;
    if (gpa > RAM_SIZE || len > RAM_SIZE - gpa)
        return -1;
    *hva = g_ram + gpa;
    return 0;
}

enum { EVL_CAP = 64 };
#include "fake_evl.h"

static void io_drain(void)
{
    while (io_run())
        ;
}

int  virtio_bind_attach(struct virtio_bind *b, struct virtio_dev *vd,
                        const struct vmm_attach_ctx *ctx)
{
    (void)b; (void)vd; (void)ctx;
    abort();
}
void virtio_bind_reset(struct virtio_bind *b) { (void)b; abort(); }
int  virtio_bind_get_opts(struct virtio_bind *b, enum virtio_bind_kind kind, const char *name,
                          const struct opts *o)
{
    (void)o;
    b->kind = kind;
    b->name = name;
    return VMM_OK;
}

int monitor_register(struct monitor *m, enum mon_table t, const struct mon_cmd *c)
{
    (void)m; (void)t; (void)c;
    abort();
}
FILE *mon_out(struct mon_req *r) { (void)r; abort(); }

static unsigned g_notify[VIRTIO_MAX_QUEUES];
static unsigned g_notify_config;
static void t_notify_queue(struct virtio_dev *vd, unsigned qi) { (void)vd; g_notify[qi]++; }
static void t_notify_config(struct virtio_dev *vd) { (void)vd; g_notify_config++; }
static void t_reset(struct virtio_dev *vd) { (void)vd; }
static const struct virtio_transport_ops t_ops = {
    .notify_queue = t_notify_queue, .notify_config = t_notify_config,
    .reset = t_reset,
};

/* chardev 替身。room 是还能写下的字节数，写满之后 chardev_write 返回较少的
 * 字节数，和 socket 发送缓冲满了一样 */
struct fake {
    struct chardev c;           /* 第一个成员：struct chardev * 可以转回来 */
    bool     connected;
    size_t   room;
    uint8_t  out[8192];
    size_t   out_len;
    unsigned resumes;
    uint16_t cols, rows;        /* 0 表示不是终端 */
};

static struct fake *fk(const struct chardev *c) { return (struct fake *)c; }

size_t chardev_write(struct chardev *c, const void *buf, size_t len)
{
    struct fake *f = fk(c);
    size_t n;

    if (!f->connected)
        return len;
    n = len < f->room ? len : f->room;
    memcpy(f->out + f->out_len, buf, n);
    f->out_len += n;
    f->room -= n;
    return n;
}

void chardev_resume(struct chardev *c) { fk(c)->resumes++; }
bool chardev_connected(const struct chardev *c) { return fk(c)->connected; }

bool chardev_get_size(const struct chardev *c, uint16_t *cols, uint16_t *rows)
{
    if (!fk(c)->cols)
        return false;
    *cols = fk(c)->cols;
    *rows = fk(c)->rows;
    return true;
}

void chardev_set_frontend(struct chardev *c, const struct chardev_frontend *fe, void *opaque)
{
    c->fe = fe;
    c->fe_opaque = opaque;
}

static struct fake *fake_new(bool connected, uint16_t cols, uint16_t rows)
{
    struct fake *f = calloc(1, sizeof(*f));

    f->connected = connected;
    f->room = sizeof(f->out);
    f->cols = cols;
    f->rows = rows;
    strcpy(f->c.id, "fake");
    return f;
}

/* host 送来的字节，返回端口收下的数量 */
static size_t host_send(struct fake *f, const char *s)
{
    return f->c.fe->receive(f->c.fe_opaque, (const uint8_t *)s, strlen(s));
}

static void host_event(struct fake *f, enum chardev_event ev)
{
    f->c.fe->event(f->c.fe_opaque, ev);
}

/* ------------------------------------------------------------------ */
/* 驱动视角                                                            */
/* ------------------------------------------------------------------ */

#define F(b)        (1ULL << (b))
#define F_SIZE      F(VIRTIO_CONSOLE_F_SIZE)
#define F_MULTI     F(VIRTIO_CONSOLE_F_MULTIPORT)
#define CRX         VSER_CTRL_RXQ
#define CTX         VSER_CTRL_TXQ
/* 每个队列的三块环各占 4 KiB：描述符表、avail、used */
#define RING(qi, p) (0x3000u * (qi) + 0x1000u * (p))
#define BUF         0x100000u

static struct virtio_serial g_s;
static struct vmm_vm g_vm;
static uint32_t g_buf;
static unsigned g_desc[VIRTIO_MAX_QUEUES];
static uint16_t g_seen[VIRTIO_MAX_QUEUES];      /* 驱动读到的 used 条目数 */

struct chain {
    unsigned head, n;
    uint8_t *p[8];
    uint32_t len[8];
    bool     in[8];
};
/* 每个队列按 head 记下 chain，读 used 条目时找回 buffer */
static struct chain g_chains[VIRTIO_MAX_QUEUES][QSZ];

static unsigned rxq(unsigned nr) { return nr ? 2 * nr + 2 : 0; }
static unsigned txq(unsigned nr) { return rxq(nr) + 1; }

static uint16_t *avail(unsigned qi) { return (uint16_t *)(g_ram + RING(qi, 1)); }
static uint16_t used_idx(unsigned qi) { return ((uint16_t *)(g_ram + RING(qi, 2)))[1]; }
static uint32_t used_id(unsigned qi, unsigned i)
{
    return ((uint32_t *)(g_ram + RING(qi, 2) + 4))[2 * (i % QSZ)];
}
static uint32_t used_len(unsigned qi, unsigned i)
{
    return ((uint32_t *)(g_ram + RING(qi, 2) + 4))[2 * (i % QSZ) + 1];
}

static void device(unsigned max_ports, bool multiport)
{
    unsigned i;

    for (i = 0; i < g_nr_evl; i++)
        close(g_evl[i].fd);
    g_nr_evl = 0;
    memset(&g_s, 0, sizeof(g_s));
    virtio_serial_init(&g_s, "ser", max_ports, multiport);
    g_s.vd.transport = &t_ops;
    g_s.vd.mem.map = map;
    if (virtio_init(&g_s.vd, &g_vm, NULL) != VMM_OK)
        exit(1);
}

/* 复位、协商、启用全部队列、DRIVER_OK */
static void start(uint64_t features)
{
    struct virtio_dev *vd = &g_s.vd;
    unsigned i, p;

    virtio_set_status(vd, 0);
    io_drain();
    memset(g_ram, 0, BUF);
    memset(g_notify, 0, sizeof(g_notify));
    memset(g_desc, 0, sizeof(g_desc));
    memset(g_seen, 0, sizeof(g_seen));
    g_notify_config = 0;
    g_buf = BUF;
    virtio_set_status(vd, 3);
    features |= F(VIRTIO_F_VERSION_1);
    virtio_set_driver_features(vd, 0, (uint32_t)features);
    virtio_set_driver_features(vd, 1, (uint32_t)(features >> 32));
    virtio_set_status(vd, 0xB);
    for (i = 0; i < vd->nr_queues; i++) {
        for (p = 0; p < 3; p++)
            virtio_queue_set_addr(vd, i, (enum virtio_ring_part)p, false, RING(i, p));
        virtio_queue_enable(vd, i);
    }
    virtio_set_status(vd, 0xF);
    CHECK_U64(vd->status, 0xF, "DRIVER_OK");
}

/* 一条 chain，写法同 virtio_net_test："o8" 设备可读 8 字节，"i64" 设备可写 */
static struct chain *chain(unsigned qi, const char *spec)
{
    unsigned head = g_desc[qi] % QSZ;
    struct chain *c = &g_chains[qi][head];
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } d;

    memset(c, 0, sizeof(*c));
    c->head = head;
    while (*spec) {
        c->in[c->n] = *spec == 'i';
        c->len[c->n] = (uint32_t)strtoul(spec + 1, (char **)&spec, 10);
        c->p[c->n] = g_ram + g_buf;
        memset(c->p[c->n], 0xCC, c->len[c->n]);
        spec += strspn(spec, " ");
        d.addr = g_buf;
        d.len = c->len[c->n];
        d.flags = (uint16_t)((c->in[c->n] ? 2 : 0) | (*spec ? 1 : 0));
        d.next = (uint16_t)((g_desc[qi] + 1) % QSZ);
        memcpy(g_ram + RING(qi, 0) + 16 * (g_desc[qi]++ % QSZ), &d, 16);
        g_buf += c->len[c->n++];
    }
    return c;
}

static void post(unsigned qi, const struct chain *c)
{
    uint16_t *a = avail(qi);

    a[2 + a[1] % QSZ] = (uint16_t)c->head;
    a[1]++;
}

static void kick(unsigned qi)
{
    virtio_kick(&g_s.vd, qi);
    io_drain();
}

/* 设备可读的各段依次放进 src */
static void put(struct chain *c, const void *src, uint32_t len)
{
    const uint8_t *s = src;
    unsigned i;

    for (i = 0; i < c->n && len; i++) {
        uint32_t k = c->len[i] < len ? c->len[i] : len;

        if (c->in[i])
            continue;
        memcpy(c->p[i], s, k);
        s += k;
        len -= k;
    }
}

/* 设备可写部分的字节流拷出来 */
static uint32_t get_in(const struct chain *c, uint8_t *dst, uint32_t max)
{
    uint32_t t = 0;
    unsigned i;

    for (i = 0; i < c->n; i++) {
        uint32_t k = c->in[i] ? c->len[i] : 0;

        if (k > max - t)
            k = max - t;
        memcpy(dst + t, c->p[i], k);
        t += k;
    }
    return t;
}

/* 给控制接收队列放 n 个 size 字节的 buffer，然后 kick */
static void ctrl_buffers(unsigned n, unsigned size)
{
    char spec[16];

    snprintf(spec, sizeof(spec), "i%u", size);
    while (n--)
        post(CRX, chain(CRX, spec));
    kick(CRX);
}

/* 驱动发一条控制消息 */
static void ctrl_send(uint32_t id, uint16_t event, uint16_t value)
{
    struct virtio_console_control m = { htole32(id), htole16(event), htole16(value) };
    struct chain *c = chain(CTX, "o8");

    put(c, &m, sizeof(m));
    post(CTX, c);
    kick(CTX);
}

struct msg {
    uint32_t id;
    uint16_t event, value;
    uint32_t len;               /* 整条消息的字节数（used len） */
    uint8_t  extra[300];        /* 消息头之后的字节 */
};

/* 读出驱动还没看过的控制消息，返回条数 */
static unsigned ctrl_recv(struct msg *out, unsigned max)
{
    unsigned n = 0;
    uint8_t buf[512];

    while (g_seen[CRX] != used_idx(CRX) && n < max) {
        unsigned i = g_seen[CRX]++;
        struct chain *c = &g_chains[CRX][used_id(CRX, i) % QSZ];
        struct virtio_console_control h;

        out[n].len = used_len(CRX, i);
        get_in(c, buf, sizeof(buf));
        memcpy(&h, buf, sizeof(h));
        out[n].id = le32toh(h.id);
        out[n].event = le16toh(h.event);
        out[n].value = le16toh(h.value);
        memcpy(out[n].extra, buf + sizeof(h), sizeof(out[n].extra));
        n++;
    }
    return n;
}

static void check_msg(const struct msg *m, uint32_t id, uint16_t event, uint16_t value,
                      const char *what)
{
    CHECK(m->id == id && m->event == event && m->value == value,
          "%s: got (port %u, event %u, value %u), want (%u, %u, %u)", what,
          m->id, m->event, m->value, id, event, value);
}

static struct vser_port *port(bool console, int nr, const char *name, struct fake *f)
{
    struct vser_port *p = calloc(1, sizeof(*p));

    p->console = console;
    p->want_nr = nr;
    p->name = name ? strdup(name) : NULL;
    p->chr = f ? &f->c : NULL;
    return p;
}

static void unplug(struct vser_port *p)
{
    vser_port_unplug(p);
    free(p->name);
    free(p);
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_config(void)
{
    struct virtio_console_config cfg;

    T_CASE("features, queue count and config space (5.3.2-5.3.4)");
    device(VSER_MAX_PORTS, true);
    CHECK_U64(virtio_get_device_features(&g_s.vd, 0) & 7, F_SIZE | F_MULTI,
              "SIZE and MULTIPORT offered, EMERG_WRITE not");
    CHECK_U64(g_s.vd.nr_queues, 32, "(max_ports + 1) * 2 queues");
    virtio_config_read(&g_s.vd, 0, sizeof(cfg), &cfg);
    CHECK_U64(le32toh(cfg.max_nr_ports), VSER_MAX_PORTS, "max_nr_ports");

    device(4, true);
    CHECK_U64(g_s.vd.nr_queues, 10, "4 ports: 10 queues");
    virtio_config_read(&g_s.vd, 0, sizeof(cfg), &cfg);
    CHECK_U64(le32toh(cfg.max_nr_ports), 4, "max_nr_ports follows max_ports");

    device(VSER_MAX_PORTS, false);
    CHECK_U64(virtio_get_device_features(&g_s.vd, 0) & 7, F_SIZE, "multiport=off: SIZE only");
    CHECK_U64(g_s.vd.nr_queues, 2, "multiport=off: port 0's two queues");
}

/* 端口 0 console（已连上，100x30），端口 1 名为 org.a（没连上），端口 3 无名 */
static struct fake *g_f0, *g_f1, *g_f3;
static struct vser_port *g_p0, *g_p1, *g_p3;

static void three_ports(void)
{
    device(VSER_MAX_PORTS, true);
    g_f0 = fake_new(true, 100, 30);
    g_f1 = fake_new(false, 0, 0);
    g_f3 = fake_new(true, 0, 0);
    g_p0 = port(true, -1, NULL, g_f0);
    g_p1 = port(false, -1, "org.a", g_f1);
    g_p3 = port(false, 3, NULL, g_f3);
    CHECK(vser_port_plug(&g_s, g_p0) == VMM_OK && vser_port_plug(&g_s, g_p1) == VMM_OK &&
          vser_port_plug(&g_s, g_p3) == VMM_OK, "ports plugged");
    CHECK(g_p0->nr == 0 && g_p1->nr == 1 && g_p3->nr == 3,
          "console defaults to port 0, serial to the first free from 1: %u %u %u",
          g_p0->nr, g_p1->nr, g_p3->nr);
}

static void free_three(void)
{
    unplug(g_p0);
    unplug(g_p1);
    unplug(g_p3);
    free(g_f0);
    free(g_f1);
    free(g_f3);
}

static void case_handshake(void)
{
    struct msg m[16];
    unsigned n;

    T_CASE("DEVICE_READY -> ADD per port, PORT_READY -> CONSOLE/RESIZE/NAME/OPEN (5.3.6.2)");
    three_ports();
    start(F_SIZE | F_MULTI);
    ctrl_buffers(16, 64);
    CHECK_U64(ctrl_recv(m, 16), 0, "nothing before DEVICE_READY");
    ctrl_send(0xffffffff, VIRTIO_CONSOLE_DEVICE_READY, 1);
    CHECK_U64(used_idx(CTX), 1, "control message consumed");
    n = ctrl_recv(m, 16);
    CHECK_U64(n, 3, "one ADD per port");
    if (n == 3) {
        check_msg(&m[0], 0, VIRTIO_CONSOLE_PORT_ADD, 1, "ADD 0");
        check_msg(&m[1], 1, VIRTIO_CONSOLE_PORT_ADD, 1, "ADD 1");
        check_msg(&m[2], 3, VIRTIO_CONSOLE_PORT_ADD, 1, "ADD 3");
        CHECK_U64(m[0].len, 8, "ADD is a bare header");
    }

    ctrl_send(0, VIRTIO_CONSOLE_PORT_READY, 1);
    n = ctrl_recv(m, 16);
    CHECK_U64(n, 3, "console port: CONSOLE_PORT, RESIZE, OPEN");
    if (n == 3) {
        uint16_t size[2];

        check_msg(&m[0], 0, VIRTIO_CONSOLE_CONSOLE_PORT, 1, "CONSOLE_PORT");
        CHECK(m[1].id == 0 && m[1].event == VIRTIO_CONSOLE_RESIZE, "RESIZE");
        memcpy(size, m[1].extra, sizeof(size));
        CHECK(le16toh(size[0]) == 100 && le16toh(size[1]) == 30 && m[1].len == 12,
              "RESIZE carries {cols, rows} = {100, 30}: {%u, %u}, len %u",
              le16toh(size[0]), le16toh(size[1]), m[1].len);
        check_msg(&m[2], 0, VIRTIO_CONSOLE_PORT_OPEN, 1, "host side already open");
    }

    ctrl_send(1, VIRTIO_CONSOLE_PORT_READY, 1);
    n = ctrl_recv(m, 16);
    CHECK_U64(n, 1, "named port: NAME only (host side not connected)");
    if (n == 1) {
        check_msg(&m[0], 1, VIRTIO_CONSOLE_PORT_NAME, 1, "NAME");
        CHECK(m[0].len == 8 + 5 && !memcmp(m[0].extra, "org.a", 5),
              "name without NUL, length from the buffer: len %u", m[0].len);
    }
    ctrl_send(3, VIRTIO_CONSOLE_PORT_READY, 1);
    n = ctrl_recv(m, 16);
    CHECK(n == 1 && m[0].id == 3 && m[0].event == VIRTIO_CONSOLE_PORT_OPEN,
          "unnamed connected port: OPEN only (%u messages)", n);
    free_three();
}

static void case_ctrl_waits(void)
{
    struct msg m[16];
    unsigned n;

    T_CASE("control messages wait for buffers; same event for a port is merged");
    three_ports();
    start(F_SIZE | F_MULTI);
    ctrl_send(0, VIRTIO_CONSOLE_DEVICE_READY, 1);
    ctrl_send(0, VIRTIO_CONSOLE_DEVICE_READY, 1);   /* 重发的 DEVICE_READY */
    CHECK_U64(used_idx(CRX), 0, "no buffers, nothing delivered");
    ctrl_buffers(16, 64);
    n = ctrl_recv(m, 16);
    CHECK_U64(n, 3, "each ADD once (the device must not add an existing port)");

    ctrl_send(1, VIRTIO_CONSOLE_PORT_READY, 1);
    ctrl_recv(m, 16);
    /* 没有 buffer 时 host 侧连上、断开、再连上：只留最后的状态 */
    host_event(g_f1, CHARDEV_OPENED);
    host_event(g_f1, CHARDEV_CLOSED);
    host_event(g_f1, CHARDEV_OPENED);
    CHECK(ctrl_recv(m, 16) >= 1, "OPEN delivered with spare buffers");
    host_event(g_f1, CHARDEV_CLOSED);
    n = ctrl_recv(m, 16);
    CHECK(n == 1 && m[0].event == VIRTIO_CONSOLE_PORT_OPEN && m[0].value == 0,
          "host disconnect: OPEN 0");

    /* 用完 buffer 再切几次 */
    while (used_idx(CRX) != g_desc[CRX])
        ctrl_send(1, VIRTIO_CONSOLE_PORT_READY, 1), ctrl_recv(m, 16);
    host_event(g_f1, CHARDEV_OPENED);
    host_event(g_f1, CHARDEV_CLOSED);
    host_event(g_f1, CHARDEV_OPENED);
    ctrl_buffers(4, 64);
    n = ctrl_recv(m, 16);
    CHECK(n == 1 && m[0].event == VIRTIO_CONSOLE_PORT_OPEN && m[0].value == 1,
          "merged into one OPEN with the last value (%u messages)", n);
    free_three();
}

static void case_short_ctrl_buffer(void)
{
    struct msg m[4];
    struct fake *f = fake_new(true, 0, 0);
    struct vser_port *p = port(false, 1, "a-long-port-name", f);

    T_CASE("a control buffer too short for a message is never returned to the driver");
    device(4, true);
    vser_port_plug(&g_s, p);
    start(F_MULTI);
    post(CRX, chain(CRX, "i4"));
    kick(CRX);
    ctrl_send(0, VIRTIO_CONSOLE_DEVICE_READY, 1);
    CHECK_U64(used_idx(CRX), 0, "4-byte buffer not used (Linux reads 8 bytes regardless)");
    CHECK_U64(g_s.ctrl_dropped, 1, "message dropped and counted");
    CHECK(strstr(g_last_log, "cannot hold") != NULL, "diagnostic: %s", g_last_log);

    /* 名字放不下的 buffer 也一样；消息头放得下的照常 */
    device(4, true);
    vser_port_plug(&g_s, p);
    start(F_MULTI);
    ctrl_buffers(1, 8);
    ctrl_send(0, VIRTIO_CONSOLE_DEVICE_READY, 1);
    CHECK(ctrl_recv(m, 4) == 1 && m[0].event == VIRTIO_CONSOLE_PORT_ADD, "ADD fits 8 bytes");
    ctrl_send(1, VIRTIO_CONSOLE_PORT_READY, 1);
    ctrl_buffers(1, 12);
    CHECK(ctrl_recv(m, 4) == 1 && m[0].event == VIRTIO_CONSOLE_PORT_OPEN && m[0].len == 8,
          "NAME (8 + 16 bytes) dropped, the OPEN behind it takes the 12-byte buffer");
    CHECK_U64(g_s.ctrl_dropped, 1, "NAME counted as dropped");
    unplug(p);
    free(f);
}

static void case_input_gate(void)
{
    uint8_t buf[16];
    struct chain *c[3];
    unsigned i, used0;

    T_CASE("host data reaches the guest only on a ready, guest-opened port");
    three_ports();
    start(F_SIZE | F_MULTI);
    ctrl_buffers(16, 64);
    CHECK_U64(host_send(g_f1, "early"), 0, "port not ready: data stays in the chardev");
    ctrl_send(0, VIRTIO_CONSOLE_DEVICE_READY, 1);
    for (i = 0; i < 3; i++)
        post(rxq(1), c[i] = chain(rxq(1), "i4"));
    ctrl_send(1, VIRTIO_CONSOLE_PORT_READY, 1);
    CHECK_U64(host_send(g_f1, "early"), 0,
              "guest side not open: Linux would discard the data");
    used0 = g_f1->resumes;
    ctrl_send(1, VIRTIO_CONSOLE_PORT_OPEN, 1);
    CHECK_U64(g_f1->resumes, used0 + 1, "PORT_OPEN 1 resumes the chardev");
    CHECK_U64(host_send(g_f1, "hello world!!"), 12, "3 buffers of 4 bytes take 12");
    CHECK_U64(used_idx(rxq(1)), 3, "3 buffers used");
    for (i = 0; i < 3; i++)
        CHECK_U64(used_len(rxq(1), i), 4, "buffer %u full", i);
    get_in(c[0], buf, 4);
    get_in(c[1], buf + 4, 4);
    get_in(c[2], buf + 8, 4);
    CHECK(!memcmp(buf, "hello world!", 12), "bytes in order");
    CHECK(g_notify[rxq(1)] >= 1, "used buffer notification");

    /* 没有 buffer 了：返回 0，驱动补 buffer 并 kick 时恢复 chardev */
    used0 = g_f1->resumes;
    CHECK_U64(host_send(g_f1, "!"), 0, "no buffer left");
    post(rxq(1), chain(rxq(1), "i4"));
    kick(rxq(1));
    CHECK_U64(g_f1->resumes, used0 + 1, "refill + kick resumes the chardev");
    CHECK_U64(host_send(g_f1, "!"), 1, "accepted after refill");

    ctrl_send(1, VIRTIO_CONSOLE_PORT_OPEN, 0);
    post(rxq(1), chain(rxq(1), "i4"));
    CHECK_U64(host_send(g_f1, "x"), 0, "guest closed the port: no more data");
    free_three();
}

/* 发送一条 chain 到端口 nr 的发送队列，返回它 */
static struct chain *tx(unsigned nr, const char *spec, const char *data)
{
    struct chain *c = chain(txq(nr), spec);

    put(c, data, (uint32_t)strlen(data));
    post(txq(nr), c);
    kick(txq(nr));
    return c;
}

static void case_tx(void)
{
    T_CASE("guest data to the chardev, short writes resume where they stopped");
    three_ports();
    start(F_SIZE | F_MULTI);
    tx(3, "o5 o6", "hello world");
    CHECK(g_f3->out_len == 11 && !memcmp(g_f3->out, "hello world", 11),
          "two segments written in order");
    CHECK(used_idx(txq(3)) == 1 && used_len(txq(3), 0) == 0, "chain used, len 0");

    g_f3->room = 3;
    tx(3, "o4 o6", "abcdefghij");
    CHECK_U64(g_f3->out_len, 14, "3 bytes fit");
    CHECK_U64(used_idx(txq(3)), 1, "chain held back while the chardev is full");
    tx(3, "o2", "XY");
    CHECK_U64(g_f3->out_len, 14, "later chains wait behind it");
    g_f3->room = 100;
    g_f3->c.fe->writable(g_f3->c.fe_opaque);
    io_drain();
    CHECK(g_f3->out_len == 23 && !memcmp(g_f3->out + 11, "abcdefghijXY", 12),
          "rest written once, in order: %.*s", (int)g_f3->out_len - 11, g_f3->out + 11);
    CHECK_U64(used_idx(txq(3)), 3, "both chains used");

    tx(1, "o3", "abc");
    CHECK(g_f1->out_len == 0 && used_idx(txq(1)) == 1,
          "chardev without a peer: data discarded, chain used");
    CHECK(g_p1->tx_bytes == 0 && g_p1->tx_dropped == 3,
          "discarded data counts as dropped, not as sent: %llu %llu",
          (unsigned long long)g_p1->tx_bytes, (unsigned long long)g_p1->tx_dropped);
    tx(2, "o3", "abc");
    CHECK_U64(used_idx(txq(2)), 1, "port that does not exist: chain used");
    tx(3, "i3", "");
    CHECK(g_s.vd.status & VIRTIO_CONFIG_S_NEEDS_RESET, "device-writable tx buffer breaks the queue");
    free_three();
}

static void case_console_tx_full(void)
{
    T_CASE("console output never waits: what a full chardev does not take is dropped");
    three_ports();
    start(F_SIZE | F_MULTI);
    g_f0->room = 3;
    tx(0, "o2 o4 o3", "abcdefghi");
    CHECK(g_f0->out_len == 3 && !memcmp(g_f0->out, "abc", 3), "3 bytes fit");
    CHECK(used_idx(txq(0)) == 1 && used_len(txq(0), 0) == 0,
          "chain used while the chardev is still full");
    CHECK_U64(g_p0->tx_bytes, 3, "bytes written counted");
    CHECK_U64(g_p0->tx_dropped, 6, "rest counted as dropped");
    tx(0, "o4", "jklm");
    CHECK_U64(used_idx(txq(0)), 2, "the next chain does not wait either");
    CHECK_U64(g_p0->tx_dropped, 10, "all of it dropped");
    g_f0->room = 100;
    tx(0, "o4", "nopq");
    CHECK(g_f0->out_len == 7 && !memcmp(g_f0->out + 3, "nopq", 4),
          "output continues with new data once there is room");
    free_three();
}

static void case_resize(void)
{
    struct virtio_console_config cfg;
    struct msg m[8];

    T_CASE("terminal size: RESIZE message with MULTIPORT, config space without");
    three_ports();
    start(F_SIZE | F_MULTI);
    ctrl_buffers(16, 64);
    ctrl_send(0, VIRTIO_CONSOLE_DEVICE_READY, 1);
    ctrl_send(0, VIRTIO_CONSOLE_PORT_READY, 1);
    ctrl_recv(m, 8);
    g_f0->cols = 132;
    g_f0->rows = 43;
    host_event(g_f0, CHARDEV_RESIZED);
    CHECK(ctrl_recv(m, 8) == 1 && m[0].event == VIRTIO_CONSOLE_RESIZE &&
          !memcmp(m[0].extra, "\x84\x00\x2b\x00", 4), "RESIZE {132, 43}");
    CHECK_U64(g_notify_config, 0, "multiport: no config change notification");
    host_event(g_f0, CHARDEV_RESIZED);
    CHECK_U64(ctrl_recv(m, 8), 0, "same size: no message");
    virtio_config_read(&g_s.vd, 0, sizeof(cfg), &cfg);
    CHECK(le16toh(cfg.cols) == 132 && le16toh(cfg.rows) == 43, "config follows port 0");

    /* 驱动不要 MULTIPORT：config 空间加配置变更通知 */
    start(F_SIZE);
    g_f0->cols = 90;
    g_f0->rows = 20;
    host_event(g_f0, CHARDEV_RESIZED);
    virtio_config_read(&g_s.vd, 0, sizeof(cfg), &cfg);
    CHECK(le16toh(cfg.cols) == 90 && le16toh(cfg.rows) == 20, "config {90, 20}");
    CHECK_U64(g_notify_config, 1, "config change notification");
    CHECK_U64(used_idx(CRX), 0, "no control queue in use");

    start(0);
    g_f0->cols = 91;
    host_event(g_f0, CHARDEV_RESIZED);
    CHECK_U64(g_notify_config, 0, "SIZE not negotiated: no notification");
    free_three();
}

static void case_non_multiport(void)
{
    struct chain *c;
    uint8_t buf[8];
    struct fake *f = fake_new(true, 0, 0);
    struct vser_port *p = port(true, -1, NULL, f);

    T_CASE("without MULTIPORT port 0 is open on both sides at DRIVER_OK");
    device(VSER_MAX_PORTS, false);
    CHECK(vser_port_plug(&g_s, p) == VMM_OK && p->nr == 0, "console on port 0");
    struct vser_port *q = port(false, -1, NULL, NULL);
    CHECK(vser_port_plug(&g_s, q) != VMM_OK, "multiport=off: only port 0");
    CHECK(strstr(g_last_log, "multiport=off") != NULL, "says why: %s", g_last_log);
    free(q);
    CHECK_U64(host_send(f, "x"), 0, "before DRIVER_OK nothing");
    start(F_SIZE);
    CHECK(f->resumes >= 1, "DRIVER_OK resumes the chardev");
    post(0, c = chain(0, "i8"));
    kick(0);
    CHECK_U64(host_send(f, "abc"), 3, "data on queue 0");
    get_in(c, buf, 3);
    CHECK(!memcmp(buf, "abc", 3), "bytes");
    tx(0, "o2", "ok");
    CHECK(f->out_len == 2 && !memcmp(f->out, "ok", 2), "queue 1 to the chardev");
    unplug(p);
    free(f);
}

static void case_hotplug(void)
{
    struct msg m[16];
    struct fake *f = fake_new(true, 0, 0);
    struct vser_port *a, *b;
    unsigned n;

    T_CASE("ports added and removed while the driver runs");
    three_ports();
    start(F_SIZE | F_MULTI);
    ctrl_buffers(32, 64);
    ctrl_send(0, VIRTIO_CONSOLE_DEVICE_READY, 1);
    ctrl_recv(m, 16);

    a = port(false, -1, "hot", f);
    CHECK(vser_port_plug(&g_s, a) == VMM_OK && a->nr == 2, "first free port: %u", a->nr);
    n = ctrl_recv(m, 16);
    CHECK(n == 1 && m[0].id == 2 && m[0].event == VIRTIO_CONSOLE_PORT_ADD, "ADD 2 at once");
    b = port(false, -1, "hot", NULL);
    CHECK(vser_port_plug(&g_s, b) != VMM_OK, "duplicate name refused");
    b->want_nr = 3;
    free(b->name);
    b->name = NULL;
    CHECK(vser_port_plug(&g_s, b) != VMM_OK, "port number in use refused");
    b->want_nr = VSER_MAX_PORTS;
    CHECK(vser_port_plug(&g_s, b) != VMM_OK, "port number out of range refused");
    free(b);

    unplug(a);
    n = ctrl_recv(m, 16);
    CHECK(n == 1 && m[0].id == 2 && m[0].event == VIRTIO_CONSOLE_PORT_REMOVE, "REMOVE 2");
    CHECK(f->c.fe == NULL, "chardev frontend cleared");
    tx(2, "o3", "abc");
    CHECK_U64(used_idx(txq(2)), 1, "data for the removed port discarded");

    /* 驱动还没收到 ADD 就撤掉：ADD 撤回，也不发 REMOVE */
    while (used_idx(CRX) != g_desc[CRX])
        ctrl_send(3, VIRTIO_CONSOLE_PORT_READY, 1), ctrl_recv(m, 16);
    a = port(false, -1, "hot", f);
    vser_port_plug(&g_s, a);
    unplug(a);
    ctrl_buffers(4, 64);
    CHECK_U64(ctrl_recv(m, 16), 0, "ADD never delivered, so no REMOVE either");
    free_three();
    free(f);
}

static void case_reset(void)
{
    struct msg m[16];

    T_CASE("device reset forgets the driver's port state, ports stay");
    three_ports();
    start(F_SIZE | F_MULTI);
    ctrl_buffers(16, 64);
    ctrl_send(0, VIRTIO_CONSOLE_DEVICE_READY, 1);
    ctrl_send(1, VIRTIO_CONSOLE_PORT_READY, 1);
    ctrl_send(1, VIRTIO_CONSOLE_PORT_OPEN, 1);
    CHECK(g_p1->ready && g_p1->guest_open && g_p1->add_sent, "port 1 up");
    start(F_SIZE | F_MULTI);
    CHECK(!g_p1->ready && !g_p1->guest_open && !g_p1->add_sent, "port 1 state cleared");
    post(rxq(1), chain(rxq(1), "i4"));
    CHECK_U64(host_send(g_f1, "x"), 0, "input gated again");
    ctrl_buffers(16, 64);
    ctrl_send(0, VIRTIO_CONSOLE_DEVICE_READY, 1);
    CHECK_U64(ctrl_recv(m, 16), 3, "ADD for every port again");
    free_three();
}

/* Linux 从挂起恢复时复位设备，之后只对它还留着的端口发 PORT_READY，不再发 DEVICE_READY */
static void case_ports_kept_over_reset(void)
{
    struct msg m[16];
    unsigned n;

    T_CASE("a driver that keeps its ports over a reset hears of changes to them");
    three_ports();
    start(F_SIZE | F_MULTI);
    ctrl_buffers(16, 64);
    ctrl_send(0, VIRTIO_CONSOLE_PORT_READY, 1);
    ctrl_send(1, VIRTIO_CONSOLE_PORT_READY, 1);
    n = ctrl_recv(m, 16);
    CHECK(n && m[0].event != VIRTIO_CONSOLE_PORT_ADD, "the driver knows these ports");
    unplug(g_p1);
    n = ctrl_recv(m, 16);
    CHECK(n == 1 && m[0].id == 1 && m[0].event == VIRTIO_CONSOLE_PORT_REMOVE, "REMOVE 1");
    g_p1 = port(false, 1, "hot", NULL);
    vser_port_plug(&g_s, g_p1);
    n = ctrl_recv(m, 16);
    CHECK(n == 1 && m[0].id == 1 && m[0].event == VIRTIO_CONSOLE_PORT_ADD, "ADD 1");
    free_three();
}

static void case_bad_ctrl(void)
{
    struct msg m[16];

    T_CASE("bad control messages from the driver");
    three_ports();
    start(F_SIZE | F_MULTI);
    ctrl_buffers(16, 64);
    ctrl_send(0, VIRTIO_CONSOLE_DEVICE_READY, 0);
    CHECK(ctrl_recv(m, 16) == 0 && !g_s.driver_ready, "DEVICE_READY 0: no ADD");
    ctrl_send(7, VIRTIO_CONSOLE_PORT_READY, 1);
    CHECK(strstr(g_last_log, "does not exist") != NULL, "unknown port: %s", g_last_log);
    ctrl_send(1000, VIRTIO_CONSOLE_PORT_OPEN, 1);
    CHECK(strstr(g_last_log, "does not exist") != NULL, "port id out of range");
    ctrl_send(1, 99, 1);
    CHECK(strstr(g_last_log, "unknown control event") != NULL, "unknown event: %s", g_last_log);
    ctrl_send(1, VIRTIO_CONSOLE_PORT_READY, 0);
    CHECK(!g_p1->ready && strstr(g_last_log, "failed to add port"), "PORT_READY 0");
    CHECK_U64(ctrl_recv(m, 16), 0, "no replies");
    CHECK(!(g_s.vd.status & VIRTIO_CONFIG_S_NEEDS_RESET), "device still fine");

    post(CTX, chain(CTX, "o4"));
    kick(CTX);
    CHECK(g_s.vd.status & VIRTIO_CONFIG_S_NEEDS_RESET, "4-byte control message breaks the queue");
    free_three();
}

static void case_fifo_bound(void)
{
    struct fake *f[VSER_MAX_PORTS];
    struct vser_port *p[VSER_MAX_PORTS];
    struct msg m[128];
    unsigned i, n;
    char name[8];

    T_CASE("the control message queue never overflows");
    device(VSER_MAX_PORTS, true);
    for (i = 0; i < VSER_MAX_PORTS; i++) {
        snprintf(name, sizeof(name), "p%u", i);
        f[i] = fake_new(true, 80, 24);
        p[i] = port(i == 0, -1, name, f[i]);
        vser_port_plug(&g_s, p[i]);
    }
    start(F_SIZE | F_MULTI);
    ctrl_buffers(VSER_MAX_PORTS, 64);
    ctrl_send(0, VIRTIO_CONSOLE_DEVICE_READY, 1);
    CHECK_U64(ctrl_recv(m, 128), VSER_MAX_PORTS, "ADD for all");
    /* 没有 buffer 时把每个端口能排的消息都排上，再撤掉、加回来 */
    for (i = 0; i < VSER_MAX_PORTS; i++) {
        ctrl_send(i, VIRTIO_CONSOLE_PORT_READY, 1);
        p[i]->console = true;
        f[i]->cols++;
        host_event(f[i], CHARDEV_RESIZED);
        host_event(f[i], CHARDEV_CLOSED);
        vser_port_unplug(p[i]);
        vser_port_plug(&g_s, p[i]);
        ctrl_send(i, VIRTIO_CONSOLE_PORT_READY, 1);
    }
    CHECK(g_s.fifo_len <= VSER_FIFO && !strstr(g_last_log, "queue full"),
          "%u messages queued, bound %u", g_s.fifo_len, VSER_FIFO);
    ctrl_buffers(100, 64);
    n = ctrl_recv(m, 128);
    CHECK(n > 0 && m[0].id == 0 && m[0].event == VIRTIO_CONSOLE_PORT_REMOVE,
          "REMOVE of the old port 0 comes first (%u messages)", n);
    for (i = 0; i < VSER_MAX_PORTS; i++) {
        unplug(p[i]);
        free(f[i]);
    }
}

/* --device 属性 */
static int create(const struct vmm_device_type *t, const char *arg)
{
    struct opts o;
    void *dev = NULL;
    int r;

    if (opts_parse(&o, "--device", arg, "driver") != VMM_OK)
        return VMM_ERR_INVAL;
    r = t->create(&o, &dev);
    opts_free(&o);
    if (r == VMM_OK && t == &virtserialport_device_type) {
        struct vser_port *p = dev;

        free(p->name);
        free(p->bus_name);
    }
    free(dev);
    return r;
}

static void case_device_opts(void)
{
    char name[300];

    T_CASE("--device properties");
    CHECK(create(&virtserialport_device_type, "virtserialport,nr=0") != VMM_OK,
          "port 0 is for virtconsole");
    CHECK(create(&virtserialport_device_type, "virtserialport,name=a/b") != VMM_OK,
          "name with '/'");
    memset(name, 'n', sizeof(name));
    strcpy(name, "virtserialport,name=");
    memset(name + strlen(name), 'n', 256);
    name[20 + 256] = 0;
    CHECK(create(&virtserialport_device_type, name) != VMM_OK, "256-byte name");
    name[20 + 255] = 0;
    CHECK(create(&virtserialport_device_type, name) == VMM_OK, "255-byte name");
    CHECK(create(&virtserialport_device_type, "virtserialport,bus=vs0") != VMM_OK,
          "bus= without .0");
    CHECK(create(&virtserialport_device_type, "virtserialport,bus=vs0.0,nr=14") == VMM_OK,
          "bus=vs0.0,nr=14");
    CHECK(create(&virtserialport_device_type, "virtserialport,nr=15") != VMM_OK, "nr=15");
    CHECK(create(&virtio_serial_pci_device_type, "virtio-serial-pci,max_ports=16") != VMM_OK,
          "max_ports=16 needs more than 32 queues");
    CHECK(create(&virtio_serial_pci_device_type, "virtio-serial-pci,max_ports=0") != VMM_OK,
          "max_ports=0");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    case_config();
    case_handshake();
    case_ctrl_waits();
    case_short_ctrl_buffer();
    case_input_gate();
    case_tx();
    case_console_tx_full();
    case_resize();
    case_non_multiport();
    case_hotplug();
    case_reset();
    case_ports_kept_over_reset();
    case_bad_ctrl();
    case_fifo_bound();
    case_device_opts();
    return T_SUMMARY();
}
