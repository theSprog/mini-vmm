/* src/chardev/chardev.c — --chardev 的登记、前后端连接、输入暂存与流控
 *
 * 接口约定见 include/chardev/chardev.h，各后端见 socket.c、stdio.c。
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
#include "io/event_loop.h"
#include "devices/device.h"
#include "chardev/chardev_impl.h"

static const struct chardev_ops *const chardev_types[] = {
    &chardev_socket_ops,
    &chardev_stdio_ops,
};

#define NR_TYPES  (sizeof(chardev_types) / sizeof(chardev_types[0]))

/* 进程内的表，按登记顺序。只在单线程阶段或 I/O 线程上修改 */
static struct chardev *g_head;
/* stdio 后端：没有 --chardev stdio 时它不在表里 */
static struct chardev *g_stdio;

void chardev_list_types(FILE *f)
{
    size_t i;

    fprintf(f, "Available --chardev backends:\n");
    for (i = 0; i < NR_TYPES; i++)
        fprintf(f, "  %-8s %s\n", chardev_types[i]->type, chardev_types[i]->help);
}

struct chardev *chardev_find(const char *id)
{
    struct chardev *c;

    for (c = g_head; c; c = c->next)
        if (!strcmp(c->id, id))
            return c;
    return NULL;
}

struct chardev *chardev_next(struct chardev *c)
{
    return c ? c->next : g_head;
}

static void registry_add(struct chardev *c)
{
    struct chardev **p = &g_head;

    while (*p)
        p = &(*p)->next;
    c->next = NULL;
    *p = c;
}

static void registry_del(struct chardev *c)
{
    struct chardev **p;

    for (p = &g_head; *p; p = &(*p)->next)
        if (*p == c) {
            *p = c->next;
            return;
        }
}

static const struct chardev_ops *find_type(const char *opt, const char *arg, const char *type)
{
    size_t i;

    if (!type) {
        vmm_err("%s %s: missing backend type (see --chardev help)", opt, arg);
        return NULL;
    }
    for (i = 0; i < NR_TYPES; i++)
        if (!strcmp(chardev_types[i]->type, type))
            return chardev_types[i];
    vmm_err("%s %s: unknown backend '%s' (see --chardev help)", opt, arg, type);
    return NULL;
}

static struct chardev *chardev_alloc(const struct chardev_ops *ops, const char *id,
                                     const char *arg)
{
    struct chardev *c = calloc(1, sizeof(*c));

    if (!c)
        return NULL;
    c->ops = ops;
    memcpy(c->id, id, strlen(id) + 1);
    c->arg = arg;
    c->wake_fd = -1;
    return c;
}

/* id 的检查：写法、唯一；stdio 只能有一个 */
static int check_new(const char *opt, const char *arg, const struct chardev_ops *ops,
                     const char *id)
{
    struct chardev *old;

    if (backend_check_id(opt, arg, id) != VMM_OK)
        return VMM_ERR_INVAL;
    old = chardev_find(id);
    if (old) {
        vmm_err("%s %s: duplicate id '%s' (also used by %s)", opt, arg, id, old->arg);
        return VMM_ERR_INVAL;
    }
    /* 终端只有一个，两个名字指向它的话就有两个前端在抢同一份输入 */
    if (ops == &chardev_stdio_ops && g_stdio) {
        vmm_err("%s %s: there is only one stdio chardev (already defined by %s)",
                opt, arg, g_stdio->arg);
        return VMM_ERR_INVAL;
    }
    return VMM_OK;
}

int chardev_parse(const char *opt, const char *arg, bool owns_arg, struct chardev **out)
{
    const struct chardev_ops *ops;
    struct chardev *c = NULL;
    const char *id;
    struct opts o;
    int r;

    r = opts_parse(&o, opt, arg, "backend");
    if (r != VMM_OK)
        return r;
    r = VMM_ERR_INVAL;
    ops = find_type(opt, arg, opts_get(&o, "backend"));
    if (!ops || opts_check_keys(&o, ops->props) != VMM_OK)
        goto out;
    id = opts_require(&o, "id");
    if (!id || check_new(opt, arg, ops, id) != VMM_OK)
        goto out;
    c = chardev_alloc(ops, id, arg);
    if (!c) {
        r = VMM_ERR_NOMEM;
        goto out;
    }
    r = ops->parse(c, &o);
    if (r != VMM_OK) {
        free(c);
        goto out;
    }
    c->owns_arg = owns_arg;
    if (ops == &chardev_stdio_ops)
        g_stdio = c;
    registry_add(c);
    *out = c;
out:
    opts_free(&o);
    return r;
}

struct chardev *chardev_stdio(void)
{
    if (!g_stdio)
        g_stdio = chardev_alloc(&chardev_stdio_ops, "stdio", "stdio");
    return g_stdio;
}

/* ------------------------------------------------------------------ */
/* 前端引用                                                            */
/* ------------------------------------------------------------------ */

static const char *dev_chardev_ref(const struct vmm_device *d)
{
    return d->chardev_id;
}

static void dev_chardev_bind(struct vmm_device *d, struct backend_hdr *be)
{
    d->chr = (struct chardev *)be;
}

static const struct backend_kind chardev_kind = {
    .opt      = "--chardev",
    .prop     = "chardev",
    .frontend = "a serial port",
    /* QEMU 同样允许：chardev 可以留给运行时 device_add 的端口 */
    .optional = true,
    .ref      = dev_chardev_ref,
    .bind     = dev_chardev_bind,
};

int chardev_link(struct vmm_device *devs, int nr_devs)
{
    struct backend_hdr **bes;
    struct chardev *c;
    int n = 0, r;

    for (c = g_head; c; c = c->next)
        n++;
    bes = calloc(n ? n : 1, sizeof(*bes));
    if (!bes)
        return VMM_ERR_NOMEM;
    n = 0;
    for (c = g_head; c; c = c->next)
        bes[n++] = &c->hdr;
    r = backend_link(&chardev_kind, devs, nr_devs, bes, n);
    free(bes);
    return r;
}

struct chardev *chardev_claim(const char *who, const char *id, const char *user)
{
    struct chardev *c = chardev_find(id);

    if (!c) {
        vmm_err("%s: no chardev with id '%s'", who, id);
        return NULL;
    }
    if (c->user) {
        vmm_err("%s: chardev '%s' is already used by %s", who, id, c->user);
        return NULL;
    }
    c->user = user;
    return c;
}

void chardev_release(struct chardev *c)
{
    chardev_set_frontend(c, NULL, NULL);
    c->user = NULL;
}

void chardev_set_frontend(struct chardev *c, const struct chardev_frontend *fe, void *opaque)
{
    c->fe = fe;
    c->fe_opaque = opaque;
    /* 没有前端时攒下的输入交给新前端 */
    if (fe && c->len)
        chardev_resume(c);
}

/* ------------------------------------------------------------------ */
/* 输入                                                                */
/* ------------------------------------------------------------------ */

void chardev_event(struct chardev *c, enum chardev_event ev)
{
    if (c->fe && c->fe->event)
        c->fe->event(c->fe_opaque, ev);
}

void chardev_writable(struct chardev *c)
{
    if (c->fe && c->fe->writable)
        c->fe->writable(c->fe_opaque);
}

/* 把暂存交给前端，交完返回 true。前端随时可能少收（guest 的 buffer 用完），
 * 剩下的留在暂存里 */
static bool deliver(struct chardev *c)
{
    while (c->len) {
        size_t n;

        if (!c->fe)
            return false;
        n = c->fe->receive(c->fe_opaque, c->buf + c->off, c->len);
        if (n > c->len)
            n = c->len;
        c->off += n;
        c->stats.rx_bytes += n;
        /* 少收就是放不下了（chardev.h），不再追问 */
        if (n < c->len) {
            c->len -= n;
            return false;
        }
        c->len = 0;
    }
    c->off = 0;
    return true;
}

/* 暂存交完了：对端已经断开的话现在报 CLOSED，否则接着读 */
static void drained(struct chardev *c)
{
    if (c->eof) {
        c->eof = false;
        chardev_event(c, CHARDEV_CLOSED);
        if (c->ops->closed)
            c->ops->closed(c);
        return;
    }
    c->ops->set_input(c, true);
}

/* 前端放不下了：停止读，等 chardev_resume 唤醒。
 *
 * 必须停：epoll 是水平触发，fd 里还有数据时会一直报可读，I/O 线程会空转。
 *
 * 先置 blocked 再重试一次，是为了不丢唤醒：前端第一次少收之后、这里置位
 * 之前，guest 可能已经补了 buffer，那次 chardev_resume 看到 blocked 还是
 * false，不会唤醒；这次重试负责接住它。置位之后补的，resume 一定看到 true。 */
static void pause_input(struct chardev *c)
{
    c->ops->set_input(c, false);
    __atomic_store_n(&c->blocked, true, __ATOMIC_SEQ_CST);
    if (deliver(c)) {
        __atomic_store_n(&c->blocked, false, __ATOMIC_SEQ_CST);
        drained(c);
    }
}

void chardev_input(struct chardev *c)
{
    if (deliver(c))
        drained(c);
    else
        pause_input(c);
}

void chardev_peer_closed(struct chardev *c)
{
    c->eof = true;
    chardev_input(c);
}

void chardev_resume(struct chardev *c)
{
    static const uint64_t one = 1;

    if (!__atomic_exchange_n(&c->blocked, false, __ATOMIC_SEQ_CST))
        return;
    /* 计数到了上限时 EAGAIN，那时 I/O 线程本来就会被唤醒 */
    if (c->wake_fd >= 0 && write(c->wake_fd, &one, sizeof(one)) < 0 && errno != EAGAIN)
        vmm_warn("chardev %s: write(wake eventfd): %s", c->id, strerror(errno));
}

static void on_wake(void *opaque, int fd, uint32_t events)
{
    struct chardev *c = opaque;
    uint64_t v;

    (void)events;
    if (read(fd, &v, sizeof(v)) < 0 && errno != EAGAIN)
        vmm_warn("chardev %s: read(wake eventfd): %s", c->id, strerror(errno));
    /* 多余的唤醒（blocked 又被置上之前 resume 抢先清了零）也走这里：
     * 再试一次，还放不下就重新暂停 */
    chardev_input(c);
}

/* ------------------------------------------------------------------ */
/* 打开、写、关闭                                                       */
/* ------------------------------------------------------------------ */

static int open_common(struct chardev *c, struct event_loop *loop)
{
    int r;

    c->loop = loop;
    c->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (c->wake_fd < 0) {
        vmm_err("chardev %s: eventfd: %s", c->id, strerror(errno));
        return VMM_ERR_SYS;
    }
    r = evl_add(loop, c->wake_fd, EPOLLIN, on_wake, c);
    if (r != VMM_OK) {
        close(c->wake_fd);
        c->wake_fd = -1;
    }
    return r;
}

static void close_common(struct chardev *c)
{
    if (c->wake_fd >= 0) {
        evl_del(c->loop, c->wake_fd);
        close(c->wake_fd);
        c->wake_fd = -1;
    }
}

int chardev_open(struct chardev *c, struct event_loop *loop)
{
    int r;

    if (c->opened || c->ops == &chardev_stdio_ops)
        return VMM_OK;
    r = open_common(c, loop);
    if (r == VMM_OK)
        r = c->ops->open(c);
    if (r != VMM_OK) {
        close_common(c);
        return r;
    }
    c->opened = true;
    return VMM_OK;
}

int chardev_open_all(struct event_loop *loop)
{
    struct chardev *c;
    int r;

    for (c = g_head; c; c = c->next) {
        r = chardev_open(c, loop);
        if (r != VMM_OK)
            return r;
    }
    return VMM_OK;
}

int chardev_stdio_open_common(struct chardev *c, struct event_loop *loop)
{
    int r = open_common(c, loop);

    if (r == VMM_OK)
        c->opened = true;
    return r;
}

size_t chardev_write(struct chardev *c, const void *buf, size_t len)
{
    ssize_t n;

    if (!c->opened || !c->ops->connected(c)) {
        c->stats.tx_dropped += len;
        return len;
    }
    n = c->ops->write(c, buf, len);
    if (n < 0) {
        c->stats.tx_dropped += len;
        return len;
    }
    c->stats.tx_bytes += (size_t)n;
    return (size_t)n;
}

bool chardev_connected(const struct chardev *c)
{
    return c->opened && c->ops->connected(c);
}

bool chardev_get_size(const struct chardev *c, uint16_t *cols, uint16_t *rows)
{
    return c->opened && c->ops->get_size && c->ops->get_size(c, cols, rows);
}

static void chardev_free(struct chardev *c)
{
    /* 没打开过的也要调：parse 分配的 priv 由它释放 */
    c->ops->close(c);
    close_common(c);
    c->opened = false;
    if (c->owns_arg)
        free((char *)c->arg);
    free(c);
}

void chardev_remove(struct chardev *c)
{
    registry_del(c);
    if (c == g_stdio)
        g_stdio = NULL;
    chardev_free(c);
}

void chardev_close_all(void)
{
    while (g_head)
        chardev_remove(g_head);
    if (g_stdio) {
        chardev_free(g_stdio);
        g_stdio = NULL;
    }
}
