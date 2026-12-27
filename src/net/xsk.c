/* src/net/xsk.c — AF_XDP socket 的环和 UMEM，说明见 include/net/xsk.h */
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>

#include "vmm.h"
#include "net/xsk.h"

#define MASK  (XSK_RING - 1)

#define BIND_RETRY_US  10000
#define BIND_RETRIES   200

uint32_t xsk_chunk_size(unsigned mtu)
{
    const uint32_t need = mtu + 14 + 4;     /* 以太网头和一个 VLAN tag */
    uint32_t chunk;

    /* 内核只接受 2 KiB 到一页之间的 2 的幂（xdp_umem_reg） */
    for (chunk = 2048; chunk <= 4096; chunk *= 2)
        if (need <= xsk_frame_max(chunk))
            return chunk;
    return 0;
}

/* ------------------------------------------------------------------ */
/* 环                                                                  */
/* ------------------------------------------------------------------ */

/* 索引只增不减，取低位得到格子。对方写的那个索引用 acquire 读，保证随后看到它在那之前写进格子（或者
 * 在那之前读完格子）的结果；自己的用 release 写，理由相同（net/xdp/xsk_queue.h 开头的说明） */
static uint32_t load(const uint32_t *p)
{
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static void advance(uint32_t *p)
{
    __atomic_store_n(p, *p + 1, __ATOMIC_RELEASE);
}

static bool is_empty(const struct xsk_ring *r)
{
    return load(r->producer) == load(r->consumer);
}

/* 内核说它停在这个环上，要一次系统调用才会继续看。前面刚写过 producer；内核那边是先置标志再看
 * producer。两边都是先写后读，中间没有全屏障的话可能都读到旧值，于是谁也不动 */
static bool needs_wakeup(const struct xsk_ring *r)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return __atomic_load_n(r->flags, __ATOMIC_RELAXED) & XDP_RING_NEED_WAKEUP;
}

/* ------------------------------------------------------------------ */
/* 块的归属                                                            */
/* ------------------------------------------------------------------ */

/* 内核还回来 addr 所在的块。只能是借给它的、[first, first + XSK_RING) 里的一块，返回块号，不是时返回
 * XSK_CHUNKS，这一块不再使用：同一块有两个主人的话，帧的内容会在读到一半时变掉 */
static uint32_t take_back(struct xsk *x, uint64_t addr, uint32_t first, const char *ring)
{
    const uint64_t c = addr / x->chunk;

    if (c >= first && c < first + XSK_RING && x->lent[c]) {
        x->lent[c] = false;
        return (uint32_t)c;
    }
    if (!x->complained)
        vmm_err("%s: the kernel returned UMEM address 0x%llx on the %s ring, which it does not own",
                x->who, (unsigned long long)addr, ring);
    x->complained = true;
    return XSK_CHUNKS;
}

static void give_to_fill(struct xsk *x, uint32_t c)
{
    x->lent[c] = true;
    ((uint64_t *)x->fill.desc)[*x->fill.producer & MASK] = (uint64_t)c * x->chunk;
    advance(x->fill.producer);
}

static void reclaim_sent(struct xsk *x)
{
    const uint32_t end = load(x->completion.producer);
    uint32_t c;

    while (*x->completion.consumer != end) {
        c = take_back(x, ((uint64_t *)x->completion.desc)[*x->completion.consumer & MASK], XSK_RING,
                      "completion");
        advance(x->completion.consumer);
        if (c != XSK_CHUNKS)
            x->tx_free[x->nr_tx_free++] = c;
    }
}

void xsk_start(struct xsk *x)
{
    uint32_t c;

    x->rx_held = XSK_CHUNKS;
    for (c = 0; c < XSK_RING; c++)
        give_to_fill(x, c);
    for (c = XSK_CHUNKS; c > XSK_RING; c--)
        x->tx_free[x->nr_tx_free++] = c - 1;
}

/* ------------------------------------------------------------------ */
/* 收发                                                                */
/* ------------------------------------------------------------------ */

ssize_t xsk_recv(struct xsk *x, uint8_t **frame)
{
    struct xdp_desc d;
    uint32_t c;

    if (x->rx_held != XSK_CHUNKS)
        give_to_fill(x, x->rx_held);
    x->rx_held = XSK_CHUNKS;
    while (!is_empty(&x->rx)) {
        d = ((struct xdp_desc *)x->rx.desc)[*x->rx.consumer & MASK];
        advance(x->rx.consumer);
        c = take_back(x, d.addr, 0, "rx");
        if (c == XSK_CHUNKS)
            continue;
        x->rx_held = c;
        *frame = x->umem + d.addr;
        return d.len;
    }
    /* 网卡因为没有空块停下来了。返回值没有用：接口的状态变了有别的途径知道 */
    if (needs_wakeup(&x->fill))
        (void)!recv(x->fd, NULL, 0, MSG_DONTWAIT);
    errno = EAGAIN;
    return -1;
}

/* iov 从第 skip 个字节开始的内容 */
static void gather(uint8_t *to, size_t skip, const struct iovec *iov, int iovcnt)
{
    size_t from;
    int i;

    for (i = 0; i < iovcnt; i++) {
        from = skip < iov[i].iov_len ? skip : iov[i].iov_len;
        skip -= from;
        memcpy(to, (const uint8_t *)iov[i].iov_base + from, iov[i].iov_len - from);
        to += iov[i].iov_len - from;
    }
}

ssize_t xsk_send(struct xsk *x, size_t skip, const struct iovec *iov, int iovcnt)
{
    struct xdp_desc *d;
    size_t len = 0;
    uint32_t c;
    int i;

    for (i = 0; i < iovcnt; i++)
        len += iov[i].iov_len;
    if (len <= skip || len - skip > xsk_frame_max(x->chunk)) {
        errno = EMSGSIZE;
        return -1;
    }
    len -= skip;
    reclaim_sent(x);
    if (!x->nr_tx_free) {
        errno = EAGAIN;
        return -1;
    }
    c = x->tx_free[--x->nr_tx_free];
    gather(x->umem + (size_t)c * x->chunk, skip, iov, iovcnt);
    x->lent[c] = true;
    d = &((struct xdp_desc *)x->tx.desc)[*x->tx.producer & MASK];
    *d = (struct xdp_desc){ .addr = (uint64_t)c * x->chunk, .len = (uint32_t)len };
    advance(x->tx.producer);
    return (ssize_t)len;
}

int xsk_kick(struct xsk *x)
{
    uint32_t before;

    while (!is_empty(&x->tx) && needs_wakeup(&x->tx)) {
        before = load(x->tx.consumer);
        /* 复制模式在这次调用里把帧全部发出，零拷贝时只是叫醒网卡，剩下的由它自己来取 */
        if (sendto(x->fd, NULL, 0, MSG_DONTWAIT, NULL, 0) >= 0)
            return 0;
        if (errno == ENETDOWN || errno == ENXIO)
            return errno;
        /* 有进展的失败是一次调用发够了帧数，或者有一帧被丢掉了，接着发后面的。没有进展时通常是 socket
         * 的发送缓冲满了，再试也没有用 */
        if (load(x->tx.consumer) == before)
            return EAGAIN;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 打开与关闭                                                          */
/* ------------------------------------------------------------------ */

static int set_ring_size(struct xsk *x, int opt)
{
    const int entries = XSK_RING;

    return setsockopt(x->fd, SOL_XDP, opt, &entries, sizeof(entries));
}

static int map_ring(struct xsk *x, struct xsk_ring *r, const struct xdp_ring_offset *off,
                    size_t desc_size, uint64_t pgoff)
{
    uint8_t *p;

    r->map_len = off->desc + XSK_RING * desc_size;
    p = mmap(NULL, r->map_len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, x->fd,
             (off_t)pgoff);
    if (p == MAP_FAILED)
        return -1;
    r->map = p;
    r->producer = (uint32_t *)(p + off->producer);
    r->consumer = (uint32_t *)(p + off->consumer);
    r->flags = (uint32_t *)(p + off->flags);
    r->desc = p + off->desc;
    return 0;
}

/* 失败时返回做不成的那一步，errno 是原因 */
static const char *set_up(struct xsk *x)
{
    struct xdp_umem_reg reg = {
        .len = (uint64_t)XSK_CHUNKS * x->chunk, .chunk_size = x->chunk, .headroom = XSK_HEADROOM,
    };
    struct xdp_mmap_offsets off;
    socklen_t len = sizeof(off);
    void *p = mmap(NULL, reg.len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (p == MAP_FAILED)
        return "allocating the UMEM";
    x->umem = p;
    reg.addr = (uintptr_t)p;
    if (setsockopt(x->fd, SOL_XDP, XDP_UMEM_REG, &reg, sizeof(reg)) < 0)
        return errno == ENOBUFS ? "registering the UMEM (it is locked memory, see ulimit -l)"
                                : "registering the UMEM";
    if (set_ring_size(x, XDP_UMEM_FILL_RING) < 0 || set_ring_size(x, XDP_UMEM_COMPLETION_RING) < 0 ||
        set_ring_size(x, XDP_RX_RING) < 0 || set_ring_size(x, XDP_TX_RING) < 0)
        return "creating the rings";
    if (getsockopt(x->fd, SOL_XDP, XDP_MMAP_OFFSETS, &off, &len) < 0 || len != sizeof(off))
        return "asking for the layout of the rings";
    if (map_ring(x, &x->fill, &off.fr, sizeof(uint64_t), XDP_UMEM_PGOFF_FILL_RING) < 0 ||
        map_ring(x, &x->completion, &off.cr, sizeof(uint64_t), XDP_UMEM_PGOFF_COMPLETION_RING) < 0 ||
        map_ring(x, &x->rx, &off.rx, sizeof(struct xdp_desc), XDP_PGOFF_RX_RING) < 0 ||
        map_ring(x, &x->tx, &off.tx, sizeof(struct xdp_desc), XDP_PGOFF_TX_RING) < 0)
        return "mapping the rings";
    return NULL;
}

static const char *bind_error(int err)
{
    switch (err) {
    case EBUSY:  return " (another AF_XDP socket uses this queue)";
    case EINVAL: return " (does the interface have this queue, and was the socket made for it?)";
    default:     return "";
    }
}

/* 队列的上一个使用者关掉 socket 之后，内核在工作队列里才放开网卡队列（net/xdp/xsk_buff_pool.c 的
 * xp_release_deferred），刚退出的 VMM 马上重新启动就会碰上。放开的时候不通知任何人，只能隔一会儿再
 * 试；到了上限就当作真的有人在用。失败的 bind 不改变 socket 的状态 */
static int bind_queue(int fd, const struct sockaddr_xdp *sa)
{
    int i, r;

    for (i = 0; (r = bind(fd, (const struct sockaddr *)sa, sizeof(*sa))) < 0 && errno == EBUSY &&
                i < BIND_RETRIES; i++)
        usleep(BIND_RETRY_US);
    return r;
}

int xsk_open(struct xsk *x, const char *who, int fd, unsigned ifindex, unsigned queue,
             uint32_t chunk)
{
    /* 先试零拷贝，网卡不支持时内核改用复制 */
    const struct sockaddr_xdp sa = {
        .sxdp_family = AF_XDP, .sxdp_flags = XDP_USE_NEED_WAKEUP,
        .sxdp_ifindex = ifindex, .sxdp_queue_id = queue,
    };
    const char *step;

    memset(x, 0, sizeof(*x));
    x->who = who;
    x->fd = fd;
    x->chunk = chunk;
    step = set_up(x);
    if (step) {
        vmm_err("%s: %s: %s", who, step, strerror(errno));
        goto fail;
    }
    /* 内核一绑上就可能开始收，所以空块先放好 */
    xsk_start(x);
    if (bind_queue(fd, &sa) < 0) {
        vmm_err("%s: bind to queue %u: %s%s", who, queue, strerror(errno), bind_error(errno));
        goto fail;
    }
    return VMM_OK;
fail:
    xsk_close(x);
    return VMM_ERR_SYS;
}

void xsk_close(struct xsk *x)
{
    struct xsk_ring *const rings[] = { &x->fill, &x->completion, &x->rx, &x->tx };
    size_t i;

    /* 别处还可能有这个 socket 的副本，内核于是还在往 UMEM 里写。它自己持有这些页，本进程解除映射之后
     * 它也不会写到别的内存里 */
    if (x->fd >= 0)
        close(x->fd);
    x->fd = -1;
    for (i = 0; i < 4; i++)
        if (rings[i]->map)
            munmap(rings[i]->map, rings[i]->map_len);
    if (x->umem)
        munmap(x->umem, (size_t)XSK_CHUNKS * x->chunk);
    memset(&x->fill, 0, sizeof(x->fill));
    memset(&x->completion, 0, sizeof(x->completion));
    memset(&x->rx, 0, sizeof(x->rx));
    memset(&x->tx, 0, sizeof(x->tx));
    x->umem = NULL;
}

struct xdp_statistics xsk_statistics(const struct xsk *x)
{
    struct xdp_statistics s = { 0 };
    socklen_t len = sizeof(s);

    if (getsockopt(x->fd, SOL_XDP, XDP_STATISTICS, &s, &len) < 0)
        memset(&s, 0, sizeof(s));
    return s;
}

bool xsk_is_zerocopy(const struct xsk *x)
{
    struct xdp_options o = { 0 };
    socklen_t len = sizeof(o);

    return getsockopt(x->fd, SOL_XDP, XDP_OPTIONS, &o, &len) == 0 &&
           (o.flags & XDP_OPTIONS_ZEROCOPY);
}
