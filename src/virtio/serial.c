/* src/virtio/serial.c — virtio console 设备，语义见 include/virtio/serial.h
 *
 * 锁：设备和端口的状态都在 io_lock 下。chardev 的回调（端口收到 host 的
 * 字节、对端连上断开、可写）由 I/O 线程在不持锁时调用，这里自己拿 io_lock；
 * 持 io_lock 时只调 chardev_write 和 chardev_resume，它们不回调前端。
 */
#include <endian.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/uio.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "opts.h"
#include "chardev/chardev.h"
#include "virtio/bind.h"
#include "virtio/serial.h"

_Static_assert(offsetof(struct virtio_serial, vd) == 0, "vd is cast back to struct virtio_serial");
_Static_assert((VSER_MAX_PORTS + 1) * 2 <= VIRTIO_MAX_QUEUES, "every port needs two queues");

static struct virtio_serial *g_buses;

static unsigned rxq(unsigned nr) { return nr ? 2 * nr + 2 : 0; }
static unsigned txq(unsigned nr) { return rxq(nr) + 1; }

static struct vq *queue(struct virtio_serial *s, unsigned qi)
{
    return &s->vd.queues[qi].vq;
}

/* 队列 qi 属于哪个端口号（控制队列返回 -1） */
static int queue_port(unsigned qi)
{
    if (qi < 2)
        return 0;
    if (qi < 4)
        return -1;
    return (int)(qi / 2 - 1);
}

static void lock(struct virtio_serial *s)   { lock_take(&s->vd.vm->io_lock); }
static void unlock(struct virtio_serial *s) { lock_release(&s->vd.vm->io_lock); }

/* ------------------------------------------------------------------ */
/* 设备发给驱动的控制消息                                               */
/* ------------------------------------------------------------------ */

static struct vser_msg *fifo_at(struct virtio_serial *s, unsigned i)
{
    return &s->fifo[(s->fifo_head + i) % VSER_FIFO];
}

/* 排一条消息。同一端口、同一种消息只留一条：OPEN 取最新的值，RESIZE 和
 * NAME 的内容发送时才取，其余的重复是驱动重发 DEVICE_READY 之类造成的 */
static void ctrl_queue(struct virtio_serial *s, uint32_t id, uint16_t event, uint16_t value)
{
    unsigned i;

    for (i = 0; i < s->fifo_len; i++) {
        struct vser_msg *m = fifo_at(s, i);

        if (m->id == id && m->event == event) {
            m->value = value;
            return;
        }
    }
    /* 不会满，见 VSER_FIFO；满了说明合并规则被改坏了 */
    if (s->fifo_len == VSER_FIFO) {
        vmm_err("%s: control message queue full, event %u for port %u lost",
                s->vd.name, event, id);
        return;
    }
    *fifo_at(s, s->fifo_len++) = (struct vser_msg){ id, event, value };
}

/* 端口被撤掉：它排着的消息不再有意义（发 NAME 时已经没有名字可取），
 * 驱动见过它的 ADD 时才需要一条 REMOVE */
static void ctrl_purge(struct virtio_serial *s, uint32_t id, bool add_sent)
{
    unsigned i, n = 0;

    for (i = 0; i < s->fifo_len; i++) {
        struct vser_msg m = *fifo_at(s, i);

        if (m.id != id || m.event == VIRTIO_CONSOLE_PORT_REMOVE)
            *fifo_at(s, n++) = m;
    }
    s->fifo_len = n;
    if (add_sent)
        ctrl_queue(s, id, VIRTIO_CONSOLE_PORT_REMOVE, 1);
}

/* 把消息排成线上的字节，返回长度 */
static size_t ctrl_encode(struct virtio_serial *s, const struct vser_msg *m, uint8_t *out)
{
    struct virtio_console_control c = {
        .id = htole32(m->id), .event = htole16(m->event), .value = htole16(m->value),
    };
    struct vser_port *p = m->id < s->max_ports ? s->ports[m->id] : NULL;
    size_t n = sizeof(c);

    memcpy(out, &c, sizeof(c));
    if (m->event == VIRTIO_CONSOLE_RESIZE && p) {
        /* spec 5.3.6.2：紧跟 struct { le16 cols; le16 rows; } */
        uint16_t size[2] = { htole16(p->cols), htole16(p->rows) };

        memcpy(out + n, size, sizeof(size));
        n += sizeof(size);
    } else if (m->event == VIRTIO_CONSOLE_PORT_NAME && p && p->name) {
        /* 名字不带结尾的 NUL，驱动按 buffer 长度算 */
        memcpy(out + n, p->name, strlen(p->name));
        n += strlen(p->name);
    }
    return n;
}

static void copy_to_in(const struct vq_elem *e, const uint8_t *src, size_t len)
{
    unsigned i;

    for (i = e->n_out; i < (unsigned)e->n_out + e->n_in && len; i++) {
        size_t n = e->seg[i].len < len ? e->seg[i].len : len;

        memcpy(e->seg[i].hva, src, n);
        src += n;
        len -= n;
    }
}

/* 一条消息放进 e，放不下时返回 false（e 未用） */
static bool ctrl_put(struct virtio_serial *s, struct vq_elem *e, const struct vser_msg *m)
{
    uint8_t buf[sizeof(struct virtio_console_control) + VSER_NAME_MAX];
    size_t n = ctrl_encode(s, m, buf);
    uint64_t room = vq_seg_len(e->seg + e->n_out, e->n_in);

    if (room < n) {
        /* Linux 不检查控制 buffer 的长度就读消息头，短 buffer 绝不能交回去 */
        virtio_guest_warn(&s->vd, "control buffer of %llu bytes cannot hold a %zu-byte "
                          "message (event %u, port %u), message dropped",
                          (unsigned long long)room, n, m->event, m->id);
        s->ctrl_dropped++;
        return false;
    }
    copy_to_in(e, buf, n);
    vq_push(queue(s, VSER_CTRL_RXQ), e, (uint32_t)n);
    if (m->event == VIRTIO_CONSOLE_PORT_ADD && s->ports[m->id])
        s->ports[m->id]->add_sent = true;
    return true;
}

/* 用驱动给的控制 buffer 发出排着的消息 */
static void ctrl_flush(struct virtio_serial *s)
{
    struct vq *q = queue(s, VSER_CTRL_RXQ);
    struct vq_elem e = { .seg = s->seg, .cap = VSER_QUEUE_SIZE };
    bool pushed = false;

    if (!s->multiport || !virtio_queue_live(&s->vd, VSER_CTRL_RXQ))
        return;
    while (s->fifo_len) {
        enum vq_pop_result r = vq_pop(q, &e);

        if (r == VQ_EMPTY && vq_kick_enable(q))
            continue;
        if (r != VQ_GOT)
            break;
        if (e.n_out || !e.n_in) {
            vq_fail_elem(q, &e, "control receive buffer must be device-writable only");
            break;
        }
        if (ctrl_put(s, &e, fifo_at(s, 0)))
            pushed = true;
        else
            vq_rewind(q, &e.ref);
        s->fifo_head = (s->fifo_head + 1) % VSER_FIFO;
        s->fifo_len--;
    }
    if (pushed) {
        vq_flush(q);
        virtio_queue_notify(&s->vd, VSER_CTRL_RXQ);
    }
}

/* ------------------------------------------------------------------ */
/* 驱动发给设备的控制消息                                               */
/* ------------------------------------------------------------------ */

static void announce_port(struct virtio_serial *s, struct vser_port *p)
{
    if (p->console) {
        ctrl_queue(s, p->nr, VIRTIO_CONSOLE_CONSOLE_PORT, 1);
        if (s->f_size && p->cols && p->rows)
            ctrl_queue(s, p->nr, VIRTIO_CONSOLE_RESIZE, 0);
    }
    if (p->name)
        ctrl_queue(s, p->nr, VIRTIO_CONSOLE_PORT_NAME, 1);
    if (p->host_open)
        ctrl_queue(s, p->nr, VIRTIO_CONSOLE_PORT_OPEN, 1);
}

static struct vser_port *msg_port(struct virtio_serial *s, uint32_t id, uint16_t event)
{
    struct vser_port *p = id < s->max_ports ? s->ports[id] : NULL;

    if (!p)
        virtio_guest_warn(&s->vd, "control event %u for port %u, which does not exist",
                          event, id);
    return p;
}

static void ctrl_handle(struct virtio_serial *s, uint32_t id, uint16_t event, uint16_t value)
{
    struct vser_port *p;
    unsigned i;

    switch (event) {
    case VIRTIO_CONSOLE_DEVICE_READY:
        if (value != 1) {
            virtio_guest_warn(&s->vd, "driver reports it failed to initialise (DEVICE_READY %u)",
                              value);
            return;
        }
        s->driver_ready = true;
        for (i = 0; i < s->max_ports; i++)
            if (s->ports[i])
                ctrl_queue(s, i, VIRTIO_CONSOLE_PORT_ADD, 1);
        return;
    case VIRTIO_CONSOLE_PORT_READY:
        p = msg_port(s, id, event);
        if (!p)
            return;
        if (value != 1) {
            virtio_guest_warn(&s->vd, "driver failed to add port %u", id);
            return;
        }
        p->ready = true;
        /* 从挂起恢复的 Linux 直接以此开头：它还留着以前的端口，不再发 DEVICE_READY */
        s->driver_ready = p->add_sent = true;
        announce_port(s, p);
        return;
    case VIRTIO_CONSOLE_PORT_OPEN:
        p = msg_port(s, id, event);
        if (!p)
            return;
        p->guest_open = value != 0;
        if (p->guest_open && p->chr)
            chardev_resume(p->chr);
        return;
    default:
        virtio_guest_warn(&s->vd, "unknown control event %u from the driver", event);
    }
}

static bool ctrl_tx(struct virtio_serial *s)
{
    struct vq *q = queue(s, VSER_CTRL_TXQ);
    struct vq_elem e = { .seg = s->seg, .cap = VSER_QUEUE_SIZE };
    struct virtio_console_control c;
    struct iovec iov[VSER_QUEUE_SIZE];
    unsigned left = VSER_TX_BATCH;
    int n;

    do {
        vq_kick_disable(q);
        while (left && vq_pop(q, &e) == VQ_GOT) {
            if (e.n_in || vq_seg_len(e.seg, e.n_out) < sizeof(c)) {
                vq_fail_elem(q, &e, "control message must be a device-readable "
                             "struct virtio_console_control");
                return false;
            }
            n = vq_seg_slice(iov, e.seg, e.n_out, 0, sizeof(c));
            vq_iov_copy_out(&c, iov, n);
            ctrl_handle(s, le32toh(c.id), le16toh(c.event), le16toh(c.value));
            vq_push(q, &e, 0);
            left--;
        }
        vq_flush(q);
        virtio_queue_notify(&s->vd, VSER_CTRL_TXQ);
        ctrl_flush(s);
        if (!left)
            return true;
    } while (vq_kick_enable(q));
    return false;
}

/* ------------------------------------------------------------------ */
/* 数据：guest -> host                                                 */
/* ------------------------------------------------------------------ */

/* 把 e 从 p->tx_off 开始写给 chardev，返回 false 表示要等 chardev 可写再续，
 * tx_off 记下进度。
 *
 * console 端口从不等，写不下的丢掉并计数：Linux 的 hvc 驱动送出输出时拿着
 * 自旋锁忙等 buffer 被用掉，让它等一个不读的对端，整个 guest 就停在那里。
 * 也不能先收下再慢慢送，guest 可以一直写，VMM 的内存会跟着一直涨 */
static bool tx_write(struct vser_port *p, const struct vq_elem *e)
{
    uint64_t total = vq_seg_len(e->seg, e->n_out);
    struct iovec iov[VSER_QUEUE_SIZE];
    /* 没有对端时 chardev_write 丢掉数据，也返回全部长度，不能算成送到了 */
    uint64_t *count = chardev_connected(p->chr) ? &p->tx_bytes : &p->tx_dropped;
    int i, n;

    n = vq_seg_slice(iov, e->seg, e->n_out, p->tx_off, total - p->tx_off);
    for (i = 0; i < n; i++) {
        size_t w = chardev_write(p->chr, iov[i].iov_base, iov[i].iov_len);

        p->tx_off += (uint32_t)w;
        *count += w;
        if (w < iov[i].iov_len) {
            if (!p->console)
                return false;
            p->tx_dropped += total - p->tx_off;
            break;
        }
    }
    p->tx_off = 0;
    return true;
}

/* 端口不存在或没接 chardev 时输出丢掉（QEMU 也是这样）：驱动的 console
 * 输出会忙等 buffer 被用掉，不能让它等一个永远不来的读者 */
static bool port_tx(struct virtio_serial *s, unsigned nr)
{
    struct vser_port *p = nr < s->max_ports ? s->ports[nr] : NULL;
    struct vq *q = queue(s, txq(nr));
    struct vq_elem e = { .seg = s->seg, .cap = VSER_QUEUE_SIZE };
    unsigned left = VSER_TX_BATCH;

    if (p && p->tx_wait)
        return false;
    do {
        vq_kick_disable(q);
        while (left && vq_pop(q, &e) == VQ_GOT) {
            if (e.n_in) {
                vq_fail_elem(q, &e, "transmit buffer must be device-readable only");
                return false;
            }
            if (p && p->chr && !tx_write(p, &e)) {
                /* 剩下的等 chardev 可写（port_writable）再写，chain 退回环里 */
                vq_rewind(q, &e.ref);
                p->tx_wait = true;
                left = 0;
                break;
            }
            if (p && !p->chr)
                p->tx_dropped += vq_seg_len(e.seg, e.n_out);
            vq_push(q, &e, 0);
            left--;
        }
        vq_flush(q);
        virtio_queue_notify(&s->vd, txq(nr));
        if (!left)
            return p && p->tx_wait ? false : true;
    } while (vq_kick_enable(q));
    return false;
}

/* ------------------------------------------------------------------ */
/* 数据：host -> guest                                                 */
/* ------------------------------------------------------------------ */

/* Linux 把发给 guest 侧没打开的端口的数据直接扔掉（in_intr），所以在它
 * 打开之前留在 chardev 里 */
static bool port_accepts(struct virtio_serial *s, struct vser_port *p)
{
    return p->ready && p->guest_open && virtio_queue_live(&s->vd, rxq(p->nr));
}

static size_t rx_put(struct virtio_serial *s, struct vser_port *p, const uint8_t *buf,
                     size_t len)
{
    struct vq *q = queue(s, rxq(p->nr));
    struct vq_elem e = { .seg = s->seg, .cap = VSER_QUEUE_SIZE };
    size_t done = 0;

    while (done < len) {
        enum vq_pop_result r = vq_pop(q, &e);
        uint64_t room;

        /* 没有 buffer 时请驱动补充后 kick（port_rx_kick 恢复输入），
         * 复查接住请求生效之前刚补的 */
        if (r == VQ_EMPTY && vq_kick_enable(q))
            continue;
        if (r != VQ_GOT)
            break;
        if (e.n_out || !e.n_in) {
            vq_fail_elem(q, &e, "receive buffer must be device-writable only");
            break;
        }
        room = vq_seg_len(e.seg + e.n_out, e.n_in);
        if (room > len - done)
            room = len - done;
        copy_to_in(&e, buf + done, (size_t)room);
        vq_push(q, &e, (uint32_t)room);
        done += (size_t)room;
    }
    if (done) {
        vq_flush(q);
        virtio_queue_notify(&s->vd, rxq(p->nr));
    }
    return done;
}

static size_t port_receive(void *opaque, const uint8_t *buf, size_t len)
{
    struct vser_port *p = opaque;
    struct virtio_serial *s = p->bus;
    size_t n = 0;

    lock(s);
    if (port_accepts(s, p))
        n = rx_put(s, p, buf, len);
    p->rx_bytes += n;
    unlock(s);
    return n;
}

static void port_rx_kick(struct virtio_serial *s, unsigned nr)
{
    struct vser_port *p = nr < s->max_ports ? s->ports[nr] : NULL;

    /* 只有缺 buffer 时才要 kick，见 rx_put */
    vq_kick_disable(queue(s, rxq(nr)));
    if (p && p->chr)
        chardev_resume(p->chr);
}

/* ------------------------------------------------------------------ */
/* host 侧事件                                                         */
/* ------------------------------------------------------------------ */

static void set_config_size(struct virtio_serial *s, uint16_t cols, uint16_t rows)
{
    s->config.cols = htole16(cols);
    s->config.rows = htole16(rows);
    /* 没协商 MULTIPORT 时 config 是告诉驱动终端大小的唯一途径；协商了
     * 的话驱动不看 config，大小走 RESIZE 消息 */
    if (s->f_size && !s->multiport)
        virtio_config_changed(&s->vd);
}

/* console 端口的 chardev 大小变了（或刚接上） */
static void port_resize(struct virtio_serial *s, struct vser_port *p)
{
    uint16_t cols, rows;

    if (!p->console || !p->chr || !chardev_get_size(p->chr, &cols, &rows))
        return;
    if (cols == p->cols && rows == p->rows)
        return;
    p->cols = cols;
    p->rows = rows;
    if (p->nr == 0)
        set_config_size(s, cols, rows);
    if (s->multiport && s->f_size && p->ready) {
        ctrl_queue(s, p->nr, VIRTIO_CONSOLE_RESIZE, 0);
        ctrl_flush(s);
    }
}

static void port_event(void *opaque, enum chardev_event ev)
{
    struct vser_port *p = opaque;
    struct virtio_serial *s = p->bus;

    lock(s);
    switch (ev) {
    case CHARDEV_OPENED:
    case CHARDEV_CLOSED:
        p->host_open = ev == CHARDEV_OPENED;
        if (ev == CHARDEV_OPENED)
            port_resize(s, p);
        /* CLOSED 之前对端发来的字节都已经进了接收队列，见 chardev.h */
        if (s->multiport && p->ready) {
            ctrl_queue(s, p->nr, VIRTIO_CONSOLE_PORT_OPEN, p->host_open);
            ctrl_flush(s);
        }
        break;
    case CHARDEV_RESIZED:
        port_resize(s, p);
        break;
    }
    unlock(s);
}

static void port_writable(void *opaque)
{
    struct vser_port *p = opaque;
    struct virtio_serial *s = p->bus;

    lock(s);
    if (p->tx_wait) {
        p->tx_wait = false;
        /* 交给 I/O 线程的下一轮，和驱动 kick 走同一条路 */
        if (virtio_queue_live(&s->vd, txq(p->nr)))
            virtio_kick(&s->vd, txq(p->nr));
    }
    unlock(s);
}

static const struct chardev_frontend port_fe = {
    .receive  = port_receive,
    .event    = port_event,
    .writable = port_writable,
};

/* ------------------------------------------------------------------ */
/* virtio 回调                                                         */
/* ------------------------------------------------------------------ */

static bool ser_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_serial *s = (struct virtio_serial *)vd;
    int nr = queue_port(qi);

    if (qi == VSER_CTRL_RXQ) {
        ctrl_flush(s);
        return false;
    }
    if (qi == VSER_CTRL_TXQ)
        return ctrl_tx(s);
    if (qi == rxq((unsigned)nr)) {
        port_rx_kick(s, (unsigned)nr);
        return false;
    }
    return port_tx(s, (unsigned)nr);
}

static bool ser_accept_features(struct virtio_dev *vd, uint64_t features)
{
    struct virtio_serial *s = (struct virtio_serial *)vd;

    s->multiport = features & (1ULL << VIRTIO_CONSOLE_F_MULTIPORT);
    s->f_size = features & (1ULL << VIRTIO_CONSOLE_F_SIZE);
    return true;
}

/* 没协商 MULTIPORT 时没有控制队列，端口 0 一开始就两侧都打开 */
static void ser_driver_ok(struct virtio_dev *vd)
{
    struct virtio_serial *s = (struct virtio_serial *)vd;
    struct vser_port *p = s->ports[0];

    if (s->multiport || !p)
        return;
    p->ready = true;
    p->guest_open = true;
    if (p->chr)
        chardev_resume(p->chr);
}

static void ser_reset(struct virtio_dev *vd)
{
    struct virtio_serial *s = (struct virtio_serial *)vd;
    unsigned i;

    s->multiport = s->f_size = s->driver_ready = false;
    s->fifo_head = s->fifo_len = 0;
    for (i = 0; i < s->max_ports; i++) {
        struct vser_port *p = s->ports[i];

        if (!p)
            continue;
        p->add_sent = p->ready = p->guest_open = false;
        p->tx_off = 0;
        p->tx_wait = false;
    }
}

static const struct virtio_dev_ops ser_ops = {
    .handle_queue    = ser_handle_queue,
    .accept_features = ser_accept_features,
    .driver_ok       = ser_driver_ok,
    .reset           = ser_reset,
};

void virtio_serial_init(struct virtio_serial *s, const char *name, unsigned max_ports,
                        bool multiport)
{
    s->vd.name         = name;
    s->vd.device_id    = VIRTIO_ID_CONSOLE;
    s->vd.ops          = &ser_ops;
    s->vd.nr_queues    = multiport ? (max_ports + 1) * 2 : 2;
    s->vd.queue_size   = VSER_QUEUE_SIZE;
    /* EMERG_WRITE 不提供：Linux 驱动不用它 */
    s->vd.dev_features = 1ULL << VIRTIO_CONSOLE_F_SIZE;
    if (multiport)
        s->vd.dev_features |= 1ULL << VIRTIO_CONSOLE_F_MULTIPORT;
    s->vd.config       = &s->config;
    s->vd.config_len   = sizeof(s->config);
    s->max_ports       = multiport ? max_ports : 1;
    s->multiport_prop  = multiport;
    s->config.max_nr_ports = htole32(s->max_ports);
}

/* ------------------------------------------------------------------ */
/* 端口的接入和撤出                                                     */
/* ------------------------------------------------------------------ */

/* 端口号：显式给的要空闲；console 默认 0（被占用时退到 1 起第一个空闲的），
 * 普通端口从 1 起。0 留给 console 是 QEMU 的规矩：不支持 MULTIPORT 的驱动
 * 只看得到端口 0，它应当是 console */
static int pick_nr(struct virtio_serial *s, const struct vser_port *p)
{
    unsigned i;

    if (p->want_nr >= 0) {
        if ((unsigned)p->want_nr >= s->max_ports) {
            vmm_err("%s: port nr=%d is out of range (max_ports=%u)", s->vd.name,
                    p->want_nr, s->max_ports);
            return -1;
        }
        if (s->ports[p->want_nr]) {
            vmm_err("%s: port nr=%d is already in use", s->vd.name, p->want_nr);
            return -1;
        }
        return p->want_nr;
    }
    if (p->console && !s->ports[0])
        return 0;
    for (i = 1; i < s->max_ports; i++)
        if (!s->ports[i])
            return (int)i;
    vmm_err("%s: all %u ports are in use%s", s->vd.name, s->max_ports,
            s->multiport_prop ? "" : " (multiport=off allows only port 0)");
    return -1;
}

static bool name_taken(struct virtio_serial *s, const char *name)
{
    unsigned i;

    for (i = 0; i < s->max_ports; i++)
        if (s->ports[i] && s->ports[i]->name && !strcmp(s->ports[i]->name, name))
            return true;
    return false;
}

int vser_port_plug(struct virtio_serial *s, struct vser_port *p)
{
    int nr;

    lock(s);
    nr = pick_nr(s, p);
    if (nr >= 0 && p->name && name_taken(s, p->name)) {
        vmm_err("%s: port name '%s' is already in use", s->vd.name, p->name);
        nr = -1;
    }
    if (nr < 0) {
        unlock(s);
        return VMM_ERR_INVAL;
    }
    p->nr = (unsigned)nr;
    p->bus = s;
    s->ports[nr] = p;
    if (p->chr) {
        p->host_open = chardev_connected(p->chr);
        chardev_set_frontend(p->chr, &port_fe, p);
        port_resize(s, p);
    }
    if (s->driver_ready) {
        ctrl_queue(s, p->nr, VIRTIO_CONSOLE_PORT_ADD, 1);
        ctrl_flush(s);
    }
    unlock(s);
    return VMM_OK;
}

void vser_port_unplug(struct vser_port *p)
{
    struct virtio_serial *s = p->bus;

    if (!s)
        return;
    lock(s);
    if (p->chr)
        chardev_set_frontend(p->chr, NULL, NULL);
    s->ports[p->nr] = NULL;
    ctrl_purge(s, p->nr, p->add_sent);
    ctrl_flush(s);
    unlock(s);
    p->bus = NULL;
}

/* ------------------------------------------------------------------ */
/* --device virtio-serial-pci / virtio-serial-mmio                     */
/* ------------------------------------------------------------------ */

struct ser_glue {
    struct virtio_bind   bind;
    struct virtio_serial ser;
};

static int ser_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                      const char *name)
{
    struct ser_glue *d;
    unsigned max_ports;
    bool multiport;

    /* QEMU 的 max_ports 默认 31，这里队列只够 15 个 */
    if (opts_get_uint(o, "max_ports", 1, VSER_MAX_PORTS, VSER_MAX_PORTS, &max_ports) != VMM_OK)
        return VMM_ERR_INVAL;
    if (opts_get_bool(o, "multiport", true, &multiport) != VMM_OK)
        return VMM_ERR_INVAL;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    if (virtio_bind_get_opts(&d->bind, kind, name, o) != VMM_OK) {
        free(d);
        return VMM_ERR_INVAL;
    }
    virtio_serial_init(&d->ser, name, max_ports, multiport);
    *dev = d;
    return VMM_OK;
}

static int ser_pci_create(const struct opts *o, void **dev)
{
    return ser_create(o, dev, VIRTIO_BIND_PCI, "virtio-serial-pci");
}

static int ser_mmio_create(const struct opts *o, void **dev)
{
    return ser_create(o, dev, VIRTIO_BIND_MMIO, "virtio-serial-mmio");
}

static int ser_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct ser_glue *d = dev->dev;
    struct virtio_serial **p = &g_buses;
    int r = virtio_bind_attach(&d->bind, &d->ser.vd, ctx);

    if (r != VMM_OK)
        return r;
    d->ser.dev_id = dev->id;
    while (*p)
        p = &(*p)->next;
    *p = &d->ser;
    return VMM_OK;
}

static void ser_dev_reset(void *dev)
{
    struct ser_glue *d = dev;

    virtio_bind_reset(&d->bind);
}

#define SER_PROPS "max_ports", "multiport"
static const char *const ser_pci_props[] = {
    "driver", VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, SER_PROPS, NULL };
static const char *const ser_mmio_props[] = {
    "driver", VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, SER_PROPS, NULL };

VMM_DEVICE_TYPE(virtio_serial_pci_device_type) = {
    .name   = "virtio-serial-pci",
    .desc   = "virtio console device (modern virtio-pci) for virtconsole/virtserialport, "
              "max_ports=1..15 (default 15), multiport=on|off (default on)",
    .props  = ser_pci_props,
    .create = ser_pci_create,
    .attach = ser_attach,
    .reset  = ser_dev_reset,
    .monitor = virtio_serial_monitor_register,
};

VMM_DEVICE_TYPE(virtio_serial_mmio_device_type) = {
    .name   = "virtio-serial-mmio",
    .desc   = "virtio console device (virtio-mmio) for virtconsole/virtserialport, "
              "max_ports=1..15 (default 15), multiport=on|off (default on)",
    .props  = ser_mmio_props,
    .create = ser_mmio_create,
    .attach = ser_attach,
    .reset  = ser_dev_reset,
    .monitor = virtio_serial_monitor_register,
};

/* ------------------------------------------------------------------ */
/* --device virtconsole / virtserialport                               */
/* ------------------------------------------------------------------ */

static void port_free(struct vser_port *p)
{
    free(p->name);
    free(p->bus_name);
    free(p);
}

static int parse_name(const struct opts *o, struct vser_port *p)
{
    const char *name = opts_get(o, "name");

    if (!name)
        return VMM_OK;
    /* guest 拿名字做 /dev/virtio-ports/ 下的文件名 */
    if (!name[0] || strlen(name) > VSER_NAME_MAX || strchr(name, '/')) {
        vmm_err("--device %s: name must be 1 to %d bytes without '/'", o->arg, VSER_NAME_MAX);
        return VMM_ERR_INVAL;
    }
    p->name = strdup(name);
    return p->name ? VMM_OK : VMM_ERR_NOMEM;
}

static int port_create(const struct opts *o, void **dev, bool console)
{
    struct vser_port *p = calloc(1, sizeof(*p));
    unsigned nr;
    int r;

    if (!p)
        return VMM_ERR_NOMEM;
    p->console = console;
    p->want_nr = -1;
    r = opts_get_uint(o, "nr", 0, VSER_MAX_PORTS - 1, 0, &nr);
    if (r == VMM_OK && opts_get(o, "nr"))
        p->want_nr = (int)nr;
    if (r == VMM_OK && !console && p->want_nr == 0) {
        vmm_err("--device %s: port 0 is reserved for virtconsole", o->arg);
        r = VMM_ERR_INVAL;
    }
    if (r == VMM_OK)
        r = opts_get_bus(o, &p->bus_name);
    if (r == VMM_OK)
        r = parse_name(o, p);
    if (r != VMM_OK) {
        port_free(p);
        return r;
    }
    *dev = p;
    return VMM_OK;
}

static int virtconsole_create(const struct opts *o, void **dev)
{
    return port_create(o, dev, true);
}

static int virtserialport_create(const struct opts *o, void **dev)
{
    return port_create(o, dev, false);
}

static struct virtio_serial *find_bus(const struct vmm_device *d, const struct vser_port *p)
{
    struct virtio_serial *s, *only = NULL;
    unsigned n = 0;

    for (s = g_buses; s; s = s->next) {
        if (p->bus_name && s->dev_id && !strcmp(s->dev_id, p->bus_name))
            return s;
        only = s;
        n++;
    }
    if (p->bus_name)
        vmm_err("--device %s: no virtio-serial device with id '%s' (it must come "
                "before its ports)", d->arg, p->bus_name);
    else if (n != 1)
        vmm_err("--device %s: %s, bus= must name one", d->arg,
                n ? "there are several virtio-serial devices"
                  : "no virtio-serial device before this port");
    return p->bus_name || n != 1 ? NULL : only;
}

static int port_attach(const struct vmm_device *d, const struct vmm_attach_ctx *ctx)
{
    struct vser_port *p = d->dev;
    struct virtio_serial *s = find_bus(d, p);

    (void)ctx;
    if (!s)
        return VMM_ERR_INVAL;
    p->chr = d->chr;
    p->dev_id = d->id;
    return vser_port_plug(s, p);
}

static void port_unplug(const struct vmm_device *d)
{
    struct vser_port *p = d->dev;

    vser_port_unplug(p);
    port_free(p);
}

#define PORT_PROPS "driver", "bus", "nr", "name", "chardev"
static const char *const port_props[] = { PORT_PROPS, NULL };

VMM_DEVICE_TYPE(virtconsole_device_type) = {
    .name   = "virtconsole",
    .desc   = "console port (guest /dev/hvcN) on a virtio-serial device; "
              "bus=ID.0, nr=, name=, chardev=; hot-pluggable",
    .props  = port_props,
    .create = virtconsole_create,
    .attach = port_attach,
    .unplug = port_unplug,
};

VMM_DEVICE_TYPE(virtserialport_device_type) = {
    .name   = "virtserialport",
    .desc   = "named port (guest /dev/vportNpM) on a virtio-serial device; "
              "bus=ID.0, nr=1.., name=, chardev=; hot-pluggable",
    .props  = port_props,
    .create = virtserialport_create,
    .attach = port_attach,
    .unplug = port_unplug,
};

/* ------------------------------------------------------------------ */
/* info virtio-serial                                                  */
/* ------------------------------------------------------------------ */

void virtio_serial_report(FILE *f)
{
    struct virtio_serial *s;
    unsigned i;

    for (s = g_buses; s; s = s->next) {
        lock(s);
        fprintf(f, "%s%s%s: multiport %s, max_ports %u, control messages dropped %llu\n",
                s->vd.name, s->dev_id ? " id=" : "", s->dev_id ? s->dev_id : "",
                s->multiport ? "negotiated" : "off", s->max_ports,
                (unsigned long long)s->ctrl_dropped);
        for (i = 0; i < s->max_ports; i++) {
            struct vser_port *p = s->ports[i];

            if (!p)
                continue;
            fprintf(f, "  port %u%s%s %s name=%s chardev=%s ready=%d guest-open=%d "
                    "host-open=%d rx %llu tx %llu tx-dropped %llu\n",
                    p->nr, p->dev_id ? " id=" : "", p->dev_id ? p->dev_id : "",
                    p->console ? "console" : "serial", p->name ? p->name : "-",
                    p->chr ? p->chr->id : "-", p->ready, p->guest_open, p->host_open,
                    (unsigned long long)p->rx_bytes, (unsigned long long)p->tx_bytes,
                    (unsigned long long)p->tx_dropped);
        }
        unlock(s);
    }
}
