/* src/net/link_relay.c — 见 include/net/link_relay.h */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <linux/virtio_net.h>

#include "vmm.h"
#include "opts.h"
#include "io/event_loop.h"
#include "net/link_relay.h"
#include "net/netdev.h"

/* 中继的一侧：从 fd 读到的帧经过 line，从另一侧的 fd 写出去 */
struct relay_side {
    struct link_relay *relay;
    const char *name;
    int  fd;
    bool full;                      /* 往这个 fd 写时满了，在等 EPOLLOUT */
    struct link_sim line;
};

struct link_relay {
    const char *id;
    struct event_loop *loop;
    size_t   hdr_len;
    int      timer_fd;
    uint64_t armed_us;              /* timer_fd 会在这时报告，UINT64_MAX 表示没有设 */
    struct relay_side side[2];      /* 0 是网卡，1 是后端 */
    uint8_t  buf[NETDEV_RX_BUF];
};

int link_parse(const struct opts *o, struct link_params *p, bool *on)
{
    static const char *const props[] = { LINK_PROPS };
    unsigned delay_ms, rate_mbit, seed;
    size_t i;

    *on = false;
    for (i = 0; i < sizeof(props) / sizeof(props[0]); i++)
        *on |= opts_get(o, props[i]) != NULL;
    memset(p, 0, sizeof(*p));
    if (opts_get_ppm(o, "loss", &p->loss) != VMM_OK ||
        opts_get_ppm(o, "duplicate", &p->duplicate) != VMM_OK ||
        opts_get_ppm(o, "corrupt", &p->corrupt) != VMM_OK ||
        opts_get_ppm(o, "reorder", &p->reorder) != VMM_OK ||
        opts_get_uint(o, "delay", 0, 10000, 0, &delay_ms) != VMM_OK ||
        opts_get_uint(o, "rate", 1, 100000, 0, &rate_mbit) != VMM_OK ||
        opts_get_uint(o, "queue", 1, 4096, 100, &p->queue) != VMM_OK ||
        opts_get_uint(o, "seed", 0, UINT32_MAX, 1, &seed) != VMM_OK)
        return VMM_ERR_INVAL;
    p->delay_us = delay_ms * 1000ull;
    p->rate = rate_mbit * 1000000ull;
    p->seed = seed;
    if (p->reorder && !delay_ms) {
        vmm_err("%s %s: reorder= lets a frame skip the delay, it needs delay=", o->what, o->arg);
        return VMM_ERR_INVAL;
    }
    if (opts_get(o, "queue") && !rate_mbit) {
        vmm_err("%s %s: queue= is the queue in front of the bottleneck, it needs rate=",
                o->what, o->arg);
        return VMM_ERR_INVAL;
    }
    return VMM_OK;
}

static uint64_t now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

static struct relay_side *other(struct relay_side *s)
{
    return &s->relay->side[s == &s->relay->side[0]];
}

/* 从 from 读来的帧里，已经到达的写给另一侧。对方暂时收不下时帧留在线上等它 */
static void deliver(struct relay_side *from, uint64_t now)
{
    struct relay_side *to = other(from);
    const struct link_frame *f;

    while (!to->full && (f = link_sim_peek(&from->line, now)) != NULL) {
        if (write(to->fd, f->data, f->len) < 0) {
            if (errno == EAGAIN && evl_mod(to->relay->loop, to->fd, EPOLLIN | EPOLLOUT) == VMM_OK) {
                to->full = true;
                return;
            }
            vmm_dbg("netdev %s: link: write to the %s: %s", to->relay->id, to->name,
                    strerror(errno));
        }
        link_sim_pop(&from->line);
    }
}

/* 对方收不下的帧不靠定时器，等它的 EPOLLOUT */
static uint64_t next_delivery(struct relay_side *from)
{
    return other(from)->full ? UINT64_MAX : link_sim_deadline(&from->line);
}

static void deliver_all(struct link_relay *r)
{
    uint64_t now = now_us(), a, b;
    struct itimerspec ts = { 0 };

    deliver(&r->side[0], now);
    deliver(&r->side[1], now);
    a = next_delivery(&r->side[0]);
    b = next_delivery(&r->side[1]);
    if (b < a)
        a = b;
    if (a == r->armed_us)
        return;
    r->armed_us = a;
    if (a != UINT64_MAX) {
        ts.it_value.tv_sec = (time_t)(a / 1000000);
        ts.it_value.tv_nsec = (long)(a % 1000000) * 1000;
    }
    if (timerfd_settime(r->timer_fd, TFD_TIMER_ABSTIME, &ts, NULL) < 0)
        vmm_err("netdev %s: link: timerfd_settime: %s", r->id, strerror(errno));
}

static void on_timer(void *opaque, int fd, uint32_t events)
{
    struct link_relay *r = opaque;
    uint64_t expirations;

    (void)events;
    if (read(fd, &expirations, sizeof(expirations)) < 0)
        return;                     /* 刚刚被重新设过，还没有到 */
    r->armed_us = UINT64_MAX;
    deliver_all(r);
}

/* 网络头说“校验和已经验证过”时，guest 会跳过检查，损坏的帧就混进去了 */
static void forget_validation(struct link_relay *r)
{
    if (r->hdr_len)
        r->buf[offsetof(struct virtio_net_hdr_v1, flags)] = 0;
}

static void on_frames(void *opaque, int fd, uint32_t events)
{
    struct relay_side *s = opaque;
    struct link_relay *r = s->relay;
    uint64_t now = now_us();
    ssize_t n;
    int i;

    if ((events & EPOLLOUT) && s->full) {
        s->full = false;
        evl_mod(r->loop, fd, EPOLLIN);
    }
    for (i = 0; i < NETDEV_RX_BATCH; i++) {
        n = read(fd, r->buf, sizeof(r->buf));
        /* 水平触发会反复报告同一个错误，只能不再看它 */
        if (n < 0 && errno != EAGAIN && errno != EINTR) {
            vmm_err("netdev %s: link: reading a frame from the %s failed: %s, this direction "
                    "stopped", r->id, s->name, strerror(errno));
            evl_del(r->loop, fd);
        }
        if (n <= 0)
            break;
        if ((size_t)n < r->hdr_len)
            continue;
        forget_validation(r);
        link_sim_push(&s->line, now, r->buf, (size_t)n);
    }
    deliver_all(r);
}

static void relay_free(struct link_relay *r)
{
    int i;

    for (i = 0; i < 2; i++) {
        link_sim_destroy(&r->side[i].line);
        if (r->side[i].fd >= 0)
            close(r->side[i].fd);
    }
    if (r->timer_fd >= 0)
        close(r->timer_fd);
    free(r);
}

static int relay_start(struct link_relay *r, int *nic_fd)
{
    int sv[2], i, ret;

    r->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (r->timer_fd < 0) {
        vmm_err("netdev %s: timerfd_create: %s", r->id, strerror(errno));
        return VMM_ERR_SYS;
    }
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) < 0) {
        vmm_err("netdev %s: socketpair: %s", r->id, strerror(errno));
        return VMM_ERR_SYS;
    }
    r->side[0].fd = sv[1];
    ret = evl_add(r->loop, r->timer_fd, EPOLLIN, on_timer, r);
    for (i = 0; i < 2 && ret == VMM_OK; i++)
        ret = evl_add(r->loop, r->side[i].fd, EPOLLIN, on_frames, &r->side[i]);
    if (ret != VMM_OK) {
        close(sv[0]);
        return ret;
    }
    *nic_fd = sv[0];
    return VMM_OK;
}

int link_relay_open(struct link_relay **out, const struct link_params *p, const char *id,
                    struct event_loop *loop, size_t hdr_len, int *fd)
{
    static const char *const names[2] = { "NIC", "back end" };
    struct link_relay *r = calloc(1, sizeof(*r));
    unsigned i;
    int ret;

    if (!r) {
        close(*fd);
        return VMM_ERR_NOMEM;
    }
    r->id = id;
    r->loop = loop;
    r->hdr_len = hdr_len;
    r->timer_fd = -1;
    r->armed_us = UINT64_MAX;
    for (i = 0; i < 2; i++) {
        r->side[i] = (struct relay_side){ .relay = r, .name = names[i], .fd = -1 };
        link_sim_init(&r->side[i].line, p, i, hdr_len);
    }
    r->side[1].fd = *fd;
    ret = relay_start(r, fd);
    if (ret != VMM_OK) {
        relay_free(r);
        return ret;
    }
    vmm_info("netdev %s: link: loss %.4g%%, duplicate %.4g%%, corrupt %.4g%%, reorder %.4g%%, "
             "delay %llu ms, rate %llu Mbit/s, queue %u, seed %llu", id, p->loss / 1e4,
             p->duplicate / 1e4, p->corrupt / 1e4, p->reorder / 1e4,
             (unsigned long long)p->delay_us / 1000, (unsigned long long)p->rate / 1000000,
             p->rate ? p->queue : 0, (unsigned long long)p->seed);
    *out = r;
    return VMM_OK;
}

void link_relay_close(struct link_relay *r)
{
    int i;

    if (!r)
        return;
    for (i = 0; i < 2; i++) {
        const struct link_stats *s = &r->side[i].line.stats;

        vmm_info("netdev %s: link: %s the guest: %llu frames, %llu lost, %llu duplicated, "
                 "%llu corrupted, %llu reordered, %llu dropped by the full queue", r->id,
                 i ? "to" : "from", (unsigned long long)s->frames, (unsigned long long)s->lost,
                 (unsigned long long)s->duplicated, (unsigned long long)s->corrupted,
                 (unsigned long long)s->reordered, (unsigned long long)s->overflowed);
    }
    relay_free(r);
}
