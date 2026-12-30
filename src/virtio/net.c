/* src/virtio/net.c — virtio 网卡，语义见 include/virtio/net.h */
#include <endian.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <linux/if_ether.h>
#include <linux/if_tun.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "opts.h"
#include "net/checksum.h"
#include "net/netdev.h"
#include "net/rss.h"
#include "vhost/net.h"
#include "vhost/user_net.h"
#include "vhost/vdpa.h"
#include "virtio/net.h"
#include "virtio/bind.h"

#define FEATURE(bit)   (1ULL << (bit))
#define HDR_LEN        NETDEV_VNET_HDR_LEN

_Static_assert(offsetof(struct virtio_net, vd) == 0, "vd is cast back to struct virtio_net");
_Static_assert(sizeof(struct virtio_net_hdr_v1) == NETDEV_VNET_HDR_LEN, "header layout");
_Static_assert(VIRTIO_NET_CONFIG_LEN == 8, "config layout");
_Static_assert(VIRTIO_NET_CONFIG_LEN_MQ == 10, "config layout with max_virtqueue_pairs");
_Static_assert(VIRTIO_NET_CONFIG_LEN_RSS == 24, "config layout with supported_hash_types");
_Static_assert(sizeof(struct virtio_net_rx_hdr) == 20, "header layout with the hash");

#define OFFERED                                                               \
    (FEATURE(VIRTIO_NET_F_MAC) | FEATURE(VIRTIO_NET_F_MRG_RXBUF) |            \
     FEATURE(VIRTIO_NET_F_STATUS) | FEATURE(VIRTIO_NET_F_CTRL_VQ) |           \
     FEATURE(VIRTIO_NET_F_CTRL_RX) | FEATURE(VIRTIO_NET_F_CTRL_MAC_ADDR))

/* 校验和与分段由后端完成，后端做不了时（netdev_has_offload）不能提供：guest 发来只有部分校验和、
 * 大于 MTU 的帧，后端只会当成坏帧丢掉 */
#define OFFERED_OFFLOADS                                                      \
    (FEATURE(VIRTIO_NET_F_CSUM) | FEATURE(VIRTIO_NET_F_GUEST_CSUM) |          \
     FEATURE(VIRTIO_NET_F_CTRL_GUEST_OFFLOADS) |                              \
     FEATURE(VIRTIO_NET_F_GUEST_TSO4) | FEATURE(VIRTIO_NET_F_GUEST_TSO6) |    \
     FEATURE(VIRTIO_NET_F_HOST_TSO4) | FEATURE(VIRTIO_NET_F_HOST_TSO6))

static bool negotiated(const struct virtio_net *n, unsigned bit)
{
    return n->vd.driver_features & FEATURE(bit);
}

static struct vq *queue(struct virtio_net *n, unsigned qi)
{
    return &n->vd.queues[qi].vq;
}

/* ------------------------------------------------------------------ */
/* offload                                                             */
/* ------------------------------------------------------------------ */

static unsigned tun_offloads(uint64_t guest)
{
    unsigned t = 0;

    if (guest & FEATURE(VIRTIO_NET_F_GUEST_CSUM))
        t |= TUN_F_CSUM;
    if (guest & FEATURE(VIRTIO_NET_F_GUEST_TSO4))
        t |= TUN_F_TSO4;
    if (guest & FEATURE(VIRTIO_NET_F_GUEST_TSO6))
        t |= TUN_F_TSO6;
    return t;
}

/* 收发队列在本进程之外时让前 pairs 对在接收。本进程处理时接收只看 n->pairs，没有别的要做 */
static int outside_set_rx(struct virtio_net *n, unsigned pairs)
{
    return n->handler ? n->handler->ops->set_rx(n->handler, pairs) : VMM_OK;
}

/* 命令中途停过接收，按 n->pairs 恢复。恢复不了时只回错误的话，网卡从此收不到包而驱动不知道，
 * 所以要求复位 */
static int resume_rx(struct virtio_net *n)
{
    if (outside_set_rx(n, n->pairs) == VMM_OK)
        return VMM_OK;
    virtio_data_error(&n->vd, "receiving cannot be resumed");
    return VMM_ERR_SYS;
}

/* guest 改了自己接受的 offload，TAP 跟着改。TAP 改不了时保持原样并返回错误；
 * 收到的每一帧仍按 guest_offloads 检查，所以两边短暂不一致也不会把 guest 不接受
 * 的帧交给它 */
static int set_guest_offloads(struct virtio_net *n, uint64_t offloads)
{
    /* vhost-net 把 TAP 里的帧原样交给 guest，排着的帧可能用了要关掉的 offload，
     * 所以关掉之后、恢复接收之前把它们排空。没启动时没有谁在接收，启动时它自己会排空 */
    bool drain = n->net->vhost && (n->vd.status & VIRTIO_CONFIG_S_DRIVER_OK) &&
                 (n->guest_offloads & ~offloads);
    int r;

    if (drain && outside_set_rx(n, 0) != VMM_OK) {
        resume_rx(n);
        return VMM_ERR_SYS;
    }
    r = netdev_set_offload(n->net, tun_offloads(offloads));
    if (r == VMM_OK) {
        vmm_dbg("%s: guest offloads 0x%llx", n->vd.name, (unsigned long long)offloads);
        n->guest_offloads = offloads;
    }
    if (!drain)
        return r;
    if (r == VMM_OK && netdev_rx_drain(n->net) != VMM_OK) {
        /* 还排着的帧不能给 guest，所以不恢复接收 */
        virtio_data_error(&n->vd, "frames queued in the TAP cannot be dropped");
        return VMM_ERR_SYS;
    }
    return resume_rx(n) == VMM_OK ? r : VMM_ERR_SYS;
}

/* ------------------------------------------------------------------ */
/* 接收                                                                */
/* ------------------------------------------------------------------ */

static bool mac_in(const uint8_t (*t)[6], unsigned cnt, const uint8_t *a)
{
    unsigned i;

    for (i = 0; i < cnt; i++)
        if (!memcmp(t[i], a, ETH_ALEN))
            return true;
    return false;
}

static bool rx_accept(const struct virtio_net *n, const uint8_t *dst)
{
    const struct virtio_net_filter *f = &n->filter;

    if (f->promisc)
        return true;
    if (dst[0] & 1) {
        if (!memcmp(dst, "\xff\xff\xff\xff\xff\xff", ETH_ALEN))
            return true;
        return f->allmulti || f->multi_overflow || mac_in(f->multi, f->n_multi, dst);
    }
    return !memcmp(dst, n->cfg.mac, ETH_ALEN) || f->uni_overflow ||
           mac_in(f->uni, f->n_uni, dst);
}

/* 补算部分校验和：从 csum_start 求和到包尾，写到 csum_start + csum_offset。
 * 0 写成 0xFFFF，和 Linux skb_checksum_help 一样（UDP 的 0 表示没有校验和）。
 * 范围不合法返回 false */
static bool csum_complete(uint8_t *pkt, size_t len, uint16_t start, uint16_t off)
{
    uint16_t c;

    if ((size_t)start + off + 2 > len)
        return false;
    c = csum_fold(csum_add(0, pkt + start, (uint32_t)(len - start)));
    if (c == 0)
        c = 0xFFFF;
    pkt[start + off]     = (uint8_t)(c >> 8);
    pkt[start + off + 1] = (uint8_t)c;
    return true;
}

/* 按 guest 此刻接受的 offload 修正 TAP 给的网络头（spec 5.1.6.4.1）。需要补算
 * 校验和时把帧拷进 fixbuf、*data 改指向它，*fixed 置 true。返回 false 表示
 * 这一帧不能交给 guest */
static bool rx_fix_header(const struct virtio_net *n, uint8_t *fixbuf,
                          struct virtio_net_hdr_v1 *h, const uint8_t **data, size_t len,
                          bool *fixed)
{
    uint8_t gso = h->gso_type;
    unsigned need = gso == VIRTIO_NET_HDR_GSO_TCPV4 ? VIRTIO_NET_F_GUEST_TSO4 :
                    gso == VIRTIO_NET_HDR_GSO_TCPV6 ? VIRTIO_NET_F_GUEST_TSO6 : 0;

    *fixed = false;
    if (gso != VIRTIO_NET_HDR_GSO_NONE && (!need || !(n->guest_offloads & FEATURE(need)))) {
        vmm_dbg("%s: dropped a %zu-byte frame with gso_type %u the guest does not accept",
                n->vd.name, len, gso);
        return false;
    }
    if (n->guest_offloads & FEATURE(VIRTIO_NET_F_GUEST_CSUM)) {
        h->flags &= VIRTIO_NET_HDR_F_NEEDS_CSUM | VIRTIO_NET_HDR_F_DATA_VALID;
    } else {
        if (h->flags & VIRTIO_NET_HDR_F_NEEDS_CSUM) {
            memcpy(fixbuf, *data, len);
            if (!csum_complete(fixbuf, len, le16toh(h->csum_start),
                               le16toh(h->csum_offset))) {
                vmm_warn("%s: dropped a %zu-byte frame from the TAP with checksum "
                         "start %u offset %u outside it", n->vd.name, len,
                         le16toh(h->csum_start), le16toh(h->csum_offset));
                return false;
            }
            *data = fixbuf;
            *fixed = true;
        }
        h->flags = 0;
    }
    h->num_buffers = 0;
    return true;
}

/* 帧在接收 buffer 里的字节流：先是 hdr_len 字节网络头，然后是帧。把从 pos 开始的
 * 字节写进一个 buffer 的各段，返回写了多少 */
static size_t rx_fill(const struct vq_elem *e, const struct virtio_net_rx_hdr *h,
                      size_t hdr_len, const uint8_t *data, size_t total, size_t pos)
{
    size_t start = pos;
    unsigned i;

    for (i = 0; i < e->n_in && pos < total; i++) {
        const struct vq_seg *s = &e->seg[e->n_out + i];
        uint8_t *dst = s->hva;
        size_t room = s->len, k;

        if (pos < hdr_len) {
            k = hdr_len - pos < room ? hdr_len - pos : room;
            memcpy(dst, (const uint8_t *)h + pos, k);
            dst += k;
            room -= k;
            pos += k;
        }
        k = total - pos < room ? total - pos : room;
        if (k)
            memcpy(dst, data + (pos - hdr_len), k);
        pos += k;
    }
    return pos - start;
}

/* 一个 buffer 的设备可写部分里第 pos 个字节；超出时返回 NULL。网络头可能被
 * 切成几段，num_buffers 不一定和网络头的开头在同一段里 */
static uint8_t *in_byte(const struct vq_elem *e, size_t pos)
{
    unsigned i;

    for (i = 0; i < e->n_in; i++) {
        const struct vq_seg *s = &e->seg[e->n_out + i];

        if (pos < s->len)
            return (uint8_t *)s->hva + pos;
        pos -= s->len;
    }
    return NULL;
}

/* 接收队列坏了：buffer 不符合 spec，设备要求复位 */
static enum netdev_rx_result rx_broken(struct virtio_net *n, struct vq *q,
                                       const struct vq_elem *e, const char *why)
{
    if (e)
        vq_fail_elem(q, e, why);
    virtio_data_error(&n->vd, "a virtqueue is broken");
    return NETDEV_RX_DROPPED;
}

/* 把网络头和帧放进接收队列，协商了 MRG_RXBUF 时可以跨多个 buffer。buffer 先
 * 全部取够、写好，最后一起 push：中途发现不够时退回已经取出的 buffer，驱动
 * 看不出设备取过它们。返回 NETDEV_RX_FULL 表示环里的 buffer 不够，DROPPED
 * 表示这一帧永远放不下（或者队列坏了） */
static enum netdev_rx_result rx_put(struct virtio_net *n, unsigned k,
                                    const struct virtio_net_rx_hdr *h,
                                    const uint8_t *data, size_t len)
{
    struct virtio_net_pair *p = &n->pair[k];
    struct vq *q = queue(n, 2 * k);
    struct vq_elem e = { .seg = p->seg, .cap = VIRTIO_NET_QUEUE_SIZE };
    size_t total = n->hdr_len + len, pos = 0;
    unsigned nb = 0, limit = n->mrg_rxbuf ? q->cfg.num : 1, i;
    uint16_t nbuf;

    while (pos < total) {
        if (nb == limit) {
            vq_rewind(q, &p->rx_ref[0]);
            vmm_guest_warn("%s: dropped a %zu-byte frame, %u receive buffer%s cannot hold it",
                           n->vd.name, len, nb, nb > 1 ? "s" : "");
            return NETDEV_RX_DROPPED;
        }
        switch (vq_pop(q, &e)) {
        case VQ_BROKEN:
            return rx_broken(n, q, NULL, NULL);
        case VQ_EMPTY:
            if (nb)
                vq_rewind(q, &p->rx_ref[0]);
            return NETDEV_RX_FULL;
        case VQ_GOT:
            break;
        }
        if (e.n_out)
            return rx_broken(n, q, &e, "receive buffer has device-readable descriptors");
        if (n->mrg_rxbuf && vq_seg_len(e.seg, e.n_in) < n->hdr_len)
            return rx_broken(n, q, &e,
                             "mergeable receive buffer shorter than the virtio net header");
        if (nb == 0) {
            p->rx_nbuf[0] = in_byte(&e, offsetof(struct virtio_net_hdr_v1, num_buffers));
            p->rx_nbuf[1] = in_byte(&e, offsetof(struct virtio_net_hdr_v1, num_buffers) + 1);
        }
        p->rx_ref[nb] = e.ref;
        p->rx_len[nb]  = (uint32_t)rx_fill(&e, h, n->hdr_len, data, total, pos);
        pos += p->rx_len[nb++];
    }

    /* 整帧放下了，第一个 buffer 至少装下了网络头 */
    nbuf = htole16((uint16_t)nb);
    memcpy(p->rx_nbuf[0], &nbuf, 1);
    memcpy(p->rx_nbuf[1], (uint8_t *)&nbuf + 1, 1);
    for (i = 0; i < nb; i++) {
        struct vq_elem used = { .ref = p->rx_ref[i] };

        vq_push(q, &used, p->rx_len[i]);
    }
    p->rx_pushed = true;
    return NETDEV_RX_DONE;
}

/* 告诉 guest 这一帧的哈希（spec 的 Hash reporting for incoming packets） */
static void rx_report_hash(const struct virtio_net *n, struct virtio_net_rx_hdr *h,
                           const uint8_t *data, size_t len)
{
    uint32_t v = 0;

    if (!n->hash_report)
        return;
    h->hash_report = htole16(rss_hash_frame(&n->rss, data, len, &v));
    h->hash_value = htole32(v);
}

enum netdev_rx_result virtio_net_receive(void *opaque, unsigned qi,
                                         const uint8_t *frame, size_t len)
{
    struct virtio_net *n = opaque;
    struct virtio_net_rx_hdr h = { 0 };
    const uint8_t *data = frame + HDR_LEN;
    enum netdev_rx_result r = NETDEV_RX_DROPPED;
    bool fixed;

    virtio_queue_lock(&n->vd, 2 * qi);
    /* 不在用的那几对：TAP 队列摘下之前读出来的帧，见 virtio/net.h */
    if (qi >= n->pairs) {
        vmm_dbg("%s: dropped a frame from TAP queue %u, %u queue pairs in use",
                n->vd.name, qi, n->pairs);
        goto out;
    }
    if (len < HDR_LEN + ETH_HLEN || !virtio_queue_live(&n->vd, 2 * qi) ||
        !rx_accept(n, data))
        goto out;
    len -= HDR_LEN;
    memcpy(&h.h, frame, HDR_LEN);
    if (!rx_fix_header(n, n->pair[qi].fixbuf, &h.h, &data, len, &fixed))
        goto out;
    rx_report_hash(n, &h, data, len);
    r = rx_put(n, qi, &h, data, len);
    /* 环里不够时请驱动补充后 kick，再看一眼：请求生效之前驱动可能刚好补了，
     * 那次补充不会有 kick。之后补充的一定会 kick（net_handle_queue） */
    if (r == NETDEV_RX_FULL && vq_kick_enable(queue(n, 2 * qi)))
        r = rx_put(n, qi, &h, data, len);
    if (r == NETDEV_RX_DONE && fixed)
        n->pair[qi].rx_csum_fixed++;
out:
    virtio_queue_unlock(&n->vd, 2 * qi);
    return r;
}

void virtio_net_rx_batch_end(void *opaque, unsigned qi)
{
    struct virtio_net *n = opaque;

    virtio_queue_lock(&n->vd, 2 * qi);
    if (n->pair[qi].rx_pushed) {
        n->pair[qi].rx_pushed = false;
        vq_flush(queue(n, 2 * qi));
        virtio_queue_notify(&n->vd, 2 * qi);
    }
    virtio_queue_unlock(&n->vd, 2 * qi);
}

/* ------------------------------------------------------------------ */
/* 发送                                                                */
/* ------------------------------------------------------------------ */

/* 网络头要求了没有协商的 offload（spec 5.1.6.2.1 的驱动要求）。是宏而不是
 * 函数，这样每种错误各自计数 */
#define tx_refuse(n, fmt, ...)                                                \
    ({                                                                        \
        virtio_guest_warn(&(n)->vd, "dropped a transmitted frame: " fmt, ##__VA_ARGS__); \
        false;                                                                \
    })

static bool tx_header_ok(const struct virtio_net *n, const struct virtio_net_hdr_v1 *h)
{
    uint8_t gso = h->gso_type;

    if ((h->flags & VIRTIO_NET_HDR_F_NEEDS_CSUM) && !negotiated(n, VIRTIO_NET_F_CSUM))
        return tx_refuse(n, "NEEDS_CSUM without VIRTIO_NET_F_CSUM");
    if (gso == VIRTIO_NET_HDR_GSO_NONE)
        return true;
    if (!((gso == VIRTIO_NET_HDR_GSO_TCPV4 && negotiated(n, VIRTIO_NET_F_HOST_TSO4)) ||
          (gso == VIRTIO_NET_HDR_GSO_TCPV6 && negotiated(n, VIRTIO_NET_F_HOST_TSO6))))
        return tx_refuse(n, "gso_type 0x%x was not negotiated", gso);
    if (!(h->flags & VIRTIO_NET_HDR_F_NEEDS_CSUM))
        return tx_refuse(n, "gso_type 0x%x without NEEDS_CSUM", gso);
    return true;
}

enum tx_result {
    TX_DONE,
    TX_FULL,                    /* 后端收不下，chain 退回了环里 */
    TX_BROKEN,                  /* chain 不符合 spec，队列已 broken */
};

/* 从第 k 对发送一条 chain 并还回去 */
static enum tx_result tx_one(struct virtio_net *n, unsigned k, struct vq_elem *e)
{
    struct virtio_net_pair *p = &n->pair[k];
    struct vq *q = queue(n, 2 * k + 1);
    uint64_t out = vq_seg_len(e->seg, e->n_out);
    struct virtio_net_hdr_v1 h;
    int cnt;

    if (e->n_in) {
        vq_fail_elem(q, e, "transmit buffer has device-writable descriptors");
        return TX_BROKEN;
    }
    if (out < n->hdr_len) {
        vq_fail_elem(q, e, "transmit buffer shorter than the virtio net header");
        return TX_BROKEN;
    }
    vq_iov_copy_out(&h, p->iov, vq_seg_slice(p->iov, e->seg, e->n_out, 0, HDR_LEN));
    if (tx_header_ok(n, &h)) {
        /* 只传驱动可以置的标志（DATA_VALID 和 RSC_INFO 是设备到驱动方向的），
         * 网络头用检查过的这份拷贝 */
        h.flags &= VIRTIO_NET_HDR_F_NEEDS_CSUM;
        h.num_buffers = 0;
        p->iov[0] = (struct iovec){ .iov_base = &h, .iov_len = HDR_LEN };
        cnt = vq_seg_slice(p->iov + 1, e->seg, e->n_out, n->hdr_len, out - n->hdr_len);
        if (netdev_send(n->net, k, p->iov, cnt + 1) == NETDEV_TX_FULL) {
            vq_rewind(q, &e->ref);
            return TX_FULL;
        }
    } else {
        p->tx_dropped++;
    }
    vq_push(q, e, 0);
    return TX_DONE;
}

/* 处理一批（VIRTIO_NET_TX_BATCH 帧），每批发布一次、判断一次中断。返回 true
 * 表示额度用完、队列里可能还有。后端收不下时停在那一帧，等 virtio_net_tx_ready；guest 的
 * 环因此会满，它的协议栈就知道该慢下来 */
static bool tx_run(struct virtio_net *n, unsigned k)
{
    struct vq *q = queue(n, 2 * k + 1);
    struct vq_elem e = { .seg = n->pair[k].seg, .cap = VIRTIO_NET_QUEUE_SIZE };
    unsigned left = VIRTIO_NET_TX_BATCH;
    enum tx_result r = TX_DONE;

    do {
        vq_kick_disable(q);
        while (left && vq_pop(q, &e) == VQ_GOT && (r = tx_one(n, k, &e)) == TX_DONE)
            left--;
        netdev_send_end(n->net, k);
        vq_flush(q);
        virtio_queue_notify(&n->vd, 2 * k + 1);
        /* 通知还关着就返回：下一轮由 virtio 层或者 virtio_net_tx_ready 触发 */
        if (vq_broken(q) || r == TX_FULL)
            return false;
        if (!left)
            return true;
    } while (vq_kick_enable(q));
    return false;
}

void virtio_net_tx_ready(void *opaque, unsigned qi)
{
    struct virtio_net *n = opaque;

    virtio_queue_rerun(&n->vd, 2 * qi + 1);
}

/* ------------------------------------------------------------------ */
/* 控制队列                                                            */
/* ------------------------------------------------------------------ */

/* 按顺序读命令数据，数据可能被切成任意多段 */
struct ctrl_reader {
    const struct iovec *iov;
    int                 n;
    size_t              off;     /* 在 iov[0] 里已经读过的字节 */
    size_t              left;    /* 还没读的总字节数 */
};

static bool ctrl_read(struct ctrl_reader *r, void *dst, size_t len)
{
    uint8_t *d = dst;

    if (len > r->left)
        return false;
    r->left -= len;
    while (len) {
        size_t k = r->iov->iov_len - r->off;

        if (k > len)
            k = len;
        memcpy(d, (const uint8_t *)r->iov->iov_base + r->off, k);
        d += k;
        len -= k;
        r->off += k;
        if (r->off == r->iov->iov_len) {
            r->iov++;
            r->n--;
            r->off = 0;
        }
    }
    return true;
}

/* 命令出错时的诊断，值是 ack。是宏而不是函数，这样每种错误各自计数 */
#define ctrl_err(n, fmt, ...)                                                 \
    ({                                                                        \
        virtio_guest_warn(&(n)->vd, "control command refused: " fmt, ##__VA_ARGS__); \
        (uint8_t)VIRTIO_NET_ERR;                                              \
    })

/* 交给 vhost-net 时把 f 和本机地址 mac 设成 TAP 的过滤器。内核先用完 8 个精确
 * 匹配的位置，之后只剩组播还能按哈希匹配，所以单播排在前面 */
static int tap_filter(struct virtio_net *n, const struct virtio_net_filter *f,
                      const uint8_t mac[6])
{
    uint8_t a[2 + 2 * VIRTIO_NET_MAC_TABLE][6];
    unsigned c = 0;

    if (!n->net->vhost)
        return VMM_OK;
    if (!f->promisc && !f->uni_overflow) {
        memcpy(a[c++], mac, ETH_ALEN);
        memcpy(a[c], f->uni, f->n_uni * ETH_ALEN);
        c += f->n_uni;
        memset(a[c++], 0xFF, ETH_ALEN);
        memcpy(a[c], f->multi, f->n_multi * ETH_ALEN);
        c += f->n_multi;
    }
    return netdev_set_rx_filter(n->net, f->allmulti || f->multi_overflow,
                                (const uint8_t (*)[6])a, c);
}

static uint8_t ctrl_rx(struct virtio_net *n, uint8_t cmd, struct ctrl_reader *r)
{
    struct virtio_net_filter f = n->filter;
    uint8_t on;

    if (r->left != 1 || !ctrl_read(r, &on, 1))
        return ctrl_err(n, "RX command %u needs exactly one byte of data", cmd);
    switch (cmd) {
    case VIRTIO_NET_CTRL_RX_PROMISC:  f.promisc  = on; break;
    case VIRTIO_NET_CTRL_RX_ALLMULTI: f.allmulti = on; break;
    default:
        return ctrl_err(n, "RX command %u needs VIRTIO_NET_F_CTRL_RX_EXTRA", cmd);
    }
    if (tap_filter(n, &f, n->cfg.mac) != VMM_OK)
        return VIRTIO_NET_ERR;
    n->filter = f;
    vmm_dbg("%s: rx promisc %d allmulti %d", n->vd.name, n->filter.promisc,
            n->filter.allmulti);
    return VIRTIO_NET_OK;
}

/* 读一张 MAC 表（le32 个数，然后每项 6 字节）。装不下的部分只记 overflow */
static bool ctrl_mac_list(struct ctrl_reader *r, uint8_t (*t)[6], unsigned *cnt,
                          bool *overflow)
{
    uint8_t mac[ETH_ALEN];
    uint32_t entries, i;

    if (!ctrl_read(r, &entries, sizeof(entries)))
        return false;
    entries = le32toh(entries);
    if (entries > r->left / ETH_ALEN)
        return false;
    *cnt = 0;
    *overflow = entries > VIRTIO_NET_MAC_TABLE;
    for (i = 0; i < entries; i++) {
        ctrl_read(r, mac, ETH_ALEN);
        if (i < VIRTIO_NET_MAC_TABLE)
            memcpy(t[(*cnt)++], mac, ETH_ALEN);
    }
    return true;
}

static uint8_t ctrl_mac(struct virtio_net *n, uint8_t cmd, struct ctrl_reader *r)
{
    struct virtio_net_filter f = n->filter;
    uint8_t mac[ETH_ALEN];

    switch (cmd) {
    case VIRTIO_NET_CTRL_MAC_TABLE_SET:
        /* 两张表都读完、长度刚好用完才生效，错误的命令不留下半张表 */
        if (!ctrl_mac_list(r, f.uni, &f.n_uni, &f.uni_overflow) ||
            !ctrl_mac_list(r, f.multi, &f.n_multi, &f.multi_overflow) || r->left)
            return ctrl_err(n, "MAC table entries do not match the data length");
        if (tap_filter(n, &f, n->cfg.mac) != VMM_OK)
            return VIRTIO_NET_ERR;
        n->filter = f;
        vmm_dbg("%s: mac table %u unicast%s, %u multicast%s", n->vd.name, f.n_uni,
                f.uni_overflow ? " (overflow)" : "", f.n_multi,
                f.multi_overflow ? " (overflow)" : "");
        return VIRTIO_NET_OK;
    case VIRTIO_NET_CTRL_MAC_ADDR_SET:
        if (!negotiated(n, VIRTIO_NET_F_CTRL_MAC_ADDR))
            return ctrl_err(n, "MAC_ADDR_SET without VIRTIO_NET_F_CTRL_MAC_ADDR");
        if (r->left != ETH_ALEN)
            return ctrl_err(n, "MAC_ADDR_SET needs exactly 6 bytes of data");
        ctrl_read(r, mac, ETH_ALEN);
        if (tap_filter(n, &f, mac) != VMM_OK)
            return VIRTIO_NET_ERR;
        /* spec 要求在消费这条命令之前更新配置空间里的 mac */
        memcpy(n->cfg.mac, mac, ETH_ALEN);
        n->vd.config_generation++;
        vmm_dbg("%s: mac %02x:%02x:%02x:%02x:%02x:%02x", n->vd.name, n->cfg.mac[0],
                n->cfg.mac[1], n->cfg.mac[2], n->cfg.mac[3], n->cfg.mac[4], n->cfg.mac[5]);
        return VIRTIO_NET_OK;
    default:
        return ctrl_err(n, "unknown MAC command %u", cmd);
    }
}

static uint8_t ctrl_offloads(struct virtio_net *n, uint8_t cmd, struct ctrl_reader *r)
{
    uint64_t v, allowed = n->vd.driver_features & VIRTIO_NET_GUEST_OFFLOADS;

    if (cmd != VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET)
        return ctrl_err(n, "unknown GUEST_OFFLOADS command %u", cmd);
    if (r->left != sizeof(v) || !ctrl_read(r, &v, sizeof(v)))
        return ctrl_err(n, "GUEST_OFFLOADS_SET needs exactly 8 bytes of data");
    v = le64toh(v);
    if (v & ~allowed)
        return ctrl_err(n, "offloads 0x%llx were not negotiated (0x%llx)",
                        (unsigned long long)v, (unsigned long long)allowed);
    /* 收 TSO 帧必须能收部分校验和（GSO 帧总是带 NEEDS_CSUM），TAP 也这样要求 */
    if ((v & ~FEATURE(VIRTIO_NET_F_GUEST_CSUM)) && !(v & FEATURE(VIRTIO_NET_F_GUEST_CSUM)))
        return ctrl_err(n, "offloads 0x%llx enable TSO without GUEST_CSUM",
                        (unsigned long long)v);
    return set_guest_offloads(n, v) == VMM_OK ? VIRTIO_NET_OK : VIRTIO_NET_ERR;
}

/* 改成用 v 对。TAP 先跟上，再改 pairs：pairs 一变，本进程的接收就只往前 pairs
 * 对放。TAP 改不了时两边都保持原来的对数。
 *
 * 队列在本进程之外处理时，对方可能手里已经有帧要放进多出来的接收队列（vhost-net 会从 TAP
 * 预取），所以减少时先停它的接收，vhost-net 预取的帧退回 TAP、随着摘下一起清空，否则它们会在
 * 命令归还之后才进接收队列。增加时反过来，挂上之后才开始接收，对方不肯开始时由调用者退回 */
static int set_pairs(struct virtio_net *n, unsigned v)
{
    int r;

    if (v < n->pairs && outside_set_rx(n, v) != VMM_OK) {
        resume_rx(n);
        return VMM_ERR_SYS;
    }
    r = netdev_set_queues(n->net, v);
    if (r != VMM_OK) {
        netdev_set_queues(n->net, n->pairs);
        resume_rx(n);
        return r;
    }
    n->pairs = v;
    return outside_set_rx(n, v);
}

/* 改成用 pairs 对、按 c 分流，c 为 NULL 时是自动分流。对数增加时先挂上队列再换规则，减少时反过
 * 来，这样 TAP 上的程序选出的队列任何时刻都挂着。中途失败时退回原来的样子 */
static int set_steering(struct virtio_net *n, const struct rss_config *c, unsigned pairs)
{
    unsigned old = n->pairs;
    int r = pairs > old ? set_pairs(n, pairs) : VMM_OK;

    if (r == VMM_OK)
        r = netdev_set_rss(n->net, c);
    if (r == VMM_OK && pairs < old)
        r = set_pairs(n, pairs);
    if (r != VMM_OK) {
        netdev_set_rss(n->net, n->rss_on ? &n->rss : NULL);
        if (n->pairs != old)
            set_pairs(n, old);
        return r;
    }
    n->rss_on = c != NULL;
    return VMM_OK;
}

/* RSS_CONFIG 和 HASH_CONFIG 共同的结尾：key。它后面多出来的字节不算错：Linux 按结构体的大小发
 * 命令，末尾的对齐填充也在里面 */
static bool ctrl_rss_key(struct rss_config *c, struct ctrl_reader *r)
{
    uint8_t len, key[RSS_KEY_LEN];

    if (!ctrl_read(r, &len, 1) || len > sizeof(key) || r->left < len)
        return false;
    ctrl_read(r, key, len);
    rss_set_key(c, key, len);
    return true;
}

/* RSS_CONFIG：hash_types、间接表、发送队列数、key */
static uint8_t ctrl_rss_config(struct virtio_net *n, struct ctrl_reader *r)
{
    struct rss_config *c = &n->rss_new;
    struct { uint32_t types; uint16_t mask, unclassified; } h;
    unsigned i, last;
    uint16_t max_tx;

    if (!ctrl_read(r, &h, sizeof(h)))
        return ctrl_err(n, "RSS_CONFIG shorter than its fixed part");
    c->hash_types = le32toh(h.types);
    c->table_mask = le16toh(h.mask);
    c->unclassified = le16toh(h.unclassified);
    if (c->hash_types & ~VIRTIO_NET_HASH_TYPES)
        return ctrl_err(n, "RSS_CONFIG hash types 0x%x were not offered", c->hash_types);
    if (c->table_mask >= RSS_TABLE_LEN || (c->table_mask & (c->table_mask + 1)))
        return ctrl_err(n, "RSS_CONFIG table mask 0x%x is not 2^k - 1 below %u", c->table_mask,
                        RSS_TABLE_LEN);
    if (!ctrl_read(r, c->table, (c->table_mask + 1u) * sizeof(c->table[0])) ||
        !ctrl_read(r, &max_tx, sizeof(max_tx)) || !ctrl_rss_key(c, r))
        return ctrl_err(n, "RSS_CONFIG table and key do not match the data length");
    last = c->unclassified;
    for (i = 0; i <= c->table_mask; i++) {
        c->table[i] = le16toh(c->table[i]);
        if (c->table[i] > last)
            last = c->table[i];
    }
    if (last >= n->max_pairs)
        return ctrl_err(n, "RSS_CONFIG steers to pair %u of %u", last, n->max_pairs);
    if (!max_tx || le16toh(max_tx) > n->max_pairs)
        return ctrl_err(n, "RSS_CONFIG max_tx_vq %u outside 1..%u", le16toh(max_tx),
                        n->max_pairs);
    if (set_steering(n, c, last + 1) != VMM_OK)
        return VIRTIO_NET_ERR;
    n->rss = *c;
    vmm_dbg("%s: rss over %u queue pairs, hash types 0x%x, %u table entries", n->vd.name,
            n->pairs, c->hash_types, c->table_mask + 1u);
    return VIRTIO_NET_OK;
}

/* HASH_CONFIG：只设置报告给 guest 的哈希怎么算，分流是自动的 */
static uint8_t ctrl_hash_config(struct virtio_net *n, struct ctrl_reader *r)
{
    struct rss_config *c = &n->rss_new;
    uint8_t reserved[8];
    uint32_t types;

    /* reserved 不检查：spec 要求是 0，但 Linux 把队列对数写在里面 */
    if (!ctrl_read(r, &types, sizeof(types)) || !ctrl_read(r, reserved, sizeof(reserved)) ||
        !ctrl_rss_key(c, r))
        return ctrl_err(n, "HASH_CONFIG key does not match the data length");
    c->hash_types = le32toh(types);
    if (c->hash_types & ~VIRTIO_NET_HASH_TYPES)
        return ctrl_err(n, "HASH_CONFIG hash types 0x%x were not offered", c->hash_types);
    if (set_steering(n, NULL, n->pairs) != VMM_OK)
        return VIRTIO_NET_ERR;
    n->rss = *c;
    vmm_dbg("%s: reported hash types 0x%x", n->vd.name, c->hash_types);
    return VIRTIO_NET_OK;
}

/* MQ 类命令（spec 5.1.6.5.6）。三条命令各自以一个 feature 为前提，最后一条决定怎样分流 */
static uint8_t ctrl_mq(struct virtio_net *n, uint8_t cmd, struct ctrl_reader *r)
{
    uint16_t v;

    if (cmd == VIRTIO_NET_CTRL_MQ_RSS_CONFIG && negotiated(n, VIRTIO_NET_F_RSS))
        return ctrl_rss_config(n, r);
    if (cmd == VIRTIO_NET_CTRL_MQ_HASH_CONFIG && negotiated(n, VIRTIO_NET_F_HASH_REPORT))
        return ctrl_hash_config(n, r);
    if (cmd != VIRTIO_NET_CTRL_MQ_VQ_PAIRS_SET || !negotiated(n, VIRTIO_NET_F_MQ))
        return ctrl_err(n, "the feature MQ command %u needs was not negotiated", cmd);
    if (r->left != sizeof(v) || !ctrl_read(r, &v, sizeof(v)))
        return ctrl_err(n, "VQ_PAIRS_SET needs exactly 2 bytes of data");
    v = le16toh(v);
    if (v < VIRTIO_NET_CTRL_MQ_VQ_PAIRS_MIN || v > n->max_pairs)
        return ctrl_err(n, "VQ_PAIRS_SET %u outside 1..%u", v, n->max_pairs);
    if (set_steering(n, NULL, v) != VMM_OK)
        return VIRTIO_NET_ERR;
    vmm_dbg("%s: %u queue pairs", n->vd.name, v);
    return VIRTIO_NET_OK;
}

static uint8_t ctrl_exec(struct virtio_net *n, uint8_t cls, uint8_t cmd, struct ctrl_reader *r)
{
    switch (cls) {
    case VIRTIO_NET_CTRL_RX:
    case VIRTIO_NET_CTRL_MAC:
        /* spec 5.1.6.5.2.2：MAC 类命令同样以 CTRL_RX 为前提 */
        if (!negotiated(n, VIRTIO_NET_F_CTRL_RX))
            return ctrl_err(n, "class %u needs VIRTIO_NET_F_CTRL_RX", cls);
        return cls == VIRTIO_NET_CTRL_RX ? ctrl_rx(n, cmd, r) : ctrl_mac(n, cmd, r);
    case VIRTIO_NET_CTRL_GUEST_OFFLOADS:
        if (!negotiated(n, VIRTIO_NET_F_CTRL_GUEST_OFFLOADS))
            return ctrl_err(n, "class %u needs VIRTIO_NET_F_CTRL_GUEST_OFFLOADS", cls);
        return ctrl_offloads(n, cmd, r);
    case VIRTIO_NET_CTRL_MQ:
        return ctrl_mq(n, cmd, r);
    default:
        return ctrl_err(n, "unsupported class %u command %u", cls, cmd);
    }
}

/* 执行一条命令并还回去。没有地方写 ack 时返回 false，队列已 broken */
static bool ctrl_one(struct virtio_net *n, struct vq *q, struct vq_elem *e)
{
    uint64_t out = vq_seg_len(e->seg, e->n_out);
    struct ctrl_reader r;
    uint8_t c[2], ack;

    if (!e->n_in) {
        vq_fail_elem(q, e, "control command has no device-writable ack byte");
        return false;
    }
    r.n    = vq_seg_slice(n->ctrl_iov, e->seg, e->n_out, 0, out);
    r.iov  = n->ctrl_iov;
    r.off  = 0;
    r.left = out;
    if (ctrl_read(&r, c, sizeof(c)))
        ack = ctrl_exec(n, c[0], c[1], &r);
    else
        ack = ctrl_err(n, "command shorter than class and command");
    /* ack 是命令的最后一个字节；设备可写的部分只有它有意义，写在开头 */
    *(uint8_t *)e->seg[e->n_out].hva = ack;
    vq_push(q, e, 1);
    return true;
}

static bool ctrl_run(struct virtio_net *n, unsigned qi)
{
    struct vq *q = queue(n, qi);
    struct vq_elem e = { .seg = n->ctrl_seg, .cap = VIRTIO_NET_QUEUE_SIZE };
    unsigned left = VIRTIO_NET_TX_BATCH;

    do {
        vq_kick_disable(q);
        while (left && vq_pop(q, &e) == VQ_GOT && ctrl_one(n, q, &e))
            left--;
        vq_flush(q);
        virtio_queue_notify(&n->vd, qi);
        if (vq_broken(q) || !left)
            return !vq_broken(q);
    } while (vq_kick_enable(q));
    return false;
}

/* ------------------------------------------------------------------ */
/* 设备                                                                */
/* ------------------------------------------------------------------ */

/* 控制队列的位置跟随协商结果（spec 5.1.2）：协商了 MQ 或 RSS 时在所有收发对之后，
 * 没协商在第一对之后 */
static unsigned ctrl_index(const struct virtio_net *n)
{
    return n->mq ? 2 * n->max_pairs : VIRTIO_NET_CTRLQ;
}

static bool net_exclusive(struct virtio_dev *vd, unsigned qi)
{
    return qi == ctrl_index((struct virtio_net *)vd);
}

static bool net_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_net *n = (struct virtio_net *)vd;
    unsigned ctrl = ctrl_index(n);

    if (qi == ctrl)
        return ctrl_run(n, qi);
    if (qi > ctrl) {
        /* 没协商 MQ 时 3..2N 不是任何队列，驱动本不该启用它们 */
        virtio_guest_warn(vd, "queue %u is not used without VIRTIO_NET_F_MQ or RSS", qi);
        return false;
    }
    if (qi & 1)
        return tx_run(n, qi / 2);
    /* 驱动补充了接收缓冲。平时不需要它 kick（帧到达时设备自己去取），只有环满
     * 暂停期间才打开（virtio_net_receive），所以收到一次就关掉 */
    vq_kick_disable(queue(n, qi));
    netdev_rx_resume(n->net, qi / 2);
    return false;
}

/* spec 5.1.3.1 的 feature 依赖，只列提供了的 feature */
static const struct { uint8_t feature, requires; } feature_deps[] = {
    { VIRTIO_NET_F_GUEST_TSO4,           VIRTIO_NET_F_GUEST_CSUM },
    { VIRTIO_NET_F_GUEST_TSO6,           VIRTIO_NET_F_GUEST_CSUM },
    { VIRTIO_NET_F_HOST_TSO4,            VIRTIO_NET_F_CSUM },
    { VIRTIO_NET_F_HOST_TSO6,            VIRTIO_NET_F_CSUM },
    { VIRTIO_NET_F_CTRL_RX,              VIRTIO_NET_F_CTRL_VQ },
    { VIRTIO_NET_F_CTRL_MAC_ADDR,        VIRTIO_NET_F_CTRL_VQ },
    { VIRTIO_NET_F_CTRL_GUEST_OFFLOADS,  VIRTIO_NET_F_CTRL_VQ },
    { VIRTIO_NET_F_MQ,                   VIRTIO_NET_F_CTRL_VQ },
    { VIRTIO_NET_F_RSS,                  VIRTIO_NET_F_CTRL_VQ },
};

static bool net_accept_features(struct virtio_dev *vd, uint64_t f)
{
    struct virtio_net *n = (struct virtio_net *)vd;
    size_t i;

    for (i = 0; i < sizeof(feature_deps) / sizeof(feature_deps[0]); i++)
        if ((f & FEATURE(feature_deps[i].feature)) && !(f & FEATURE(feature_deps[i].requires))) {
            virtio_guest_warn(vd, "FEATURES_OK refused: feature %u requires feature %u",
                              feature_deps[i].feature, feature_deps[i].requires);
            return false;
        }
    if (n->handler && n->handler->ops->set_features &&
        n->handler->ops->set_features(n->handler, f) != VMM_OK)
        return false;
    /* 协商时 guest 接受的 offload 全部打开（spec 5.1.6.5.8.1）。TAP 设不上是 host
     * 的问题（原因已打印），拒绝协商让驱动报错，而不是让 guest 以为有 offload */
    if (set_guest_offloads(n, f & VIRTIO_NET_GUEST_OFFLOADS) != VMM_OK)
        return false;
    n->mrg_rxbuf = f & FEATURE(VIRTIO_NET_F_MRG_RXBUF);
    n->mq = f & (FEATURE(VIRTIO_NET_F_MQ) | FEATURE(VIRTIO_NET_F_RSS));
    n->hash_report = f & FEATURE(VIRTIO_NET_F_HASH_REPORT);
    n->hdr_len = n->hash_report ? sizeof(struct virtio_net_rx_hdr) : HDR_LEN;
    return true;
}

static void net_reset(struct virtio_dev *vd)
{
    struct virtio_net *n = (struct virtio_net *)vd;
    unsigned i;

    /* 下面改 TAP 之前先停：返回之后别人不能再碰 guest 内存 */
    if (n->handler)
        n->handler->ops->stop(n->handler);
    if (memcmp(n->cfg.mac, n->perm_mac, ETH_ALEN)) {
        memcpy(n->cfg.mac, n->perm_mac, ETH_ALEN);
        vd->config_generation++;
    }
    n->mrg_rxbuf = false;
    memset(&n->filter, 0, sizeof(n->filter));
    n->filter.promisc = true;
    tap_filter(n, &n->filter, n->cfg.mac);
    for (i = 0; i < n->max_pairs; i++)
        n->pair[i].rx_pushed = false;
    /* 复位后只用第一对（spec 5.1.6.5.6.1）。TAP 摘不下时接收照样只往第一对放，
     * 别的队列来的帧丢弃（virtio_net_receive） */
    n->mq = false;
    n->hash_report = false;
    n->hdr_len = HDR_LEN;
    netdev_set_rss(n->net, NULL);
    n->rss_on = false;
    n->rss.hash_types = 0;
    n->pairs = 1;
    netdev_set_queues(n->net, 1);
    /* TAP 关不掉时 guest_offloads 照样清零：每一帧都按它检查，guest 不会收到
     * 它没协商的帧 */
    if (n->guest_offloads)
        set_guest_offloads(n, 0);
    n->guest_offloads = 0;
}

/* MQ 和 RSS 都没协商时只有第一对是收发队列，2 号是控制队列，留在本进程 */
static void net_driver_ok(struct virtio_dev *vd)
{
    struct virtio_net *n = (struct virtio_net *)vd;

    if (n->handler &&
        n->handler->ops->start(n->handler, n->mq ? n->max_pairs : 1, n->pairs) != VMM_OK)
        virtio_device_error(vd, "whoever processes the queues did not take them");
}

static void net_irq_routing_changed(struct virtio_dev *vd)
{
    struct virtio_net *n = (struct virtio_net *)vd;

    if (n->handler)
        n->handler->ops->irq_routing_changed(n->handler);
}

static const struct virtio_dev_ops net_ops = {
    .handle_queue        = net_handle_queue,
    .exclusive           = net_exclusive,
    .accept_features     = net_accept_features,
    .reset               = net_reset,
    .driver_ok           = net_driver_ok,
    .irq_routing_changed = net_irq_routing_changed,
};

void virtio_net_backend_close(void *opaque)
{
    struct virtio_net *n = opaque;

    if (n->handler && n->handler->ops->close)
        n->handler->ops->close(n->handler);
}

void virtio_net_link_down(struct virtio_net *n)
{
    n->cfg.status &= ~htole16(VIRTIO_NET_S_LINK_UP);
    virtio_config_changed(&n->vd);
}

void virtio_net_init(struct virtio_net *n, const char *name, struct netdev *net,
                     const uint8_t mac[6])
{
    struct virtio_dev *vd = &n->vd;
    unsigned i;

    n->net = net;
    n->max_pairs = net->nr_queues;
    n->pairs = 1;
    n->hdr_len = HDR_LEN;
    memcpy(n->perm_mac, mac, ETH_ALEN);
    memcpy(n->cfg.mac, mac, ETH_ALEN);
    n->cfg.status = htole16(VIRTIO_NET_S_LINK_UP);
    n->cfg.max_virtqueue_pairs = htole16((uint16_t)n->max_pairs);
    n->filter.promisc = true;

    vd->name         = name;
    vd->device_id    = VIRTIO_ID_NET;
    vd->ops          = &net_ops;
    vd->nr_queues    = 2 * n->max_pairs + 1;
    vd->queue_size   = VIRTIO_NET_QUEUE_SIZE;
    vd->config       = &n->cfg;
    /* 单队列时不提供 MQ，配置空间里也就没有 max_virtqueue_pairs（spec 5.1.4） */
    vd->config_len   = n->max_pairs > 1 ? VIRTIO_NET_CONFIG_LEN_MQ : VIRTIO_NET_CONFIG_LEN;
    /* 收发队列在本进程之外处理时，启停和错误都在控制面上，不必分组 */
    vd->nr_groups    = netdev_is_outside(net) ? 0 : n->max_pairs;
    for (i = 0; i < 2 * vd->nr_groups; i++)
        vd->queues[i].group = &vd->groups[i / 2];
    for (i = 0; i < n->max_pairs; i++)
        vd->unordered_queues |= 1u << (2 * i + 1);  /* 发送的完成只是归还 buffer */
    vd->dev_features = OFFERED | (netdev_has_offload(net) ? OFFERED_OFFLOADS : 0) |
                       (n->max_pairs > 1 ? FEATURE(VIRTIO_NET_F_MQ) : 0);
}

void virtio_net_offer_rss(struct virtio_net *n, bool steer, bool report)
{
    n->vd.dev_features |= (steer ? FEATURE(VIRTIO_NET_F_RSS) : 0) |
                          (report ? FEATURE(VIRTIO_NET_F_HASH_REPORT) : 0);
    if (!steer && !report)
        return;
    n->vd.config_len = VIRTIO_NET_CONFIG_LEN_RSS;
    n->cfg.rss_max_key_size = RSS_KEY_LEN;
    n->cfg.rss_max_indirection_table_length = htole16(steer ? RSS_TABLE_LEN : 0);
    n->cfg.supported_hash_types = htole32(VIRTIO_NET_HASH_TYPES);
}

/* ------------------------------------------------------------------ */
/* --device virtio-net-pci / virtio-net-mmio                           */
/* ------------------------------------------------------------------ */

/* vdpa= 时网卡整个由 vDPA 设备提供（vhost/vdpa.h），net 不用；vhost 只在 netdev
 * 的 vhost=on 时用，user 只在 netdev 是 vhost-user 时用 */
struct net_glue {
    struct virtio_bind bind;
    struct virtio_net  net;
    union {
        struct vhost_net      vhost;
        struct vhost_user_net user;
    };
    uint8_t            mac[ETH_ALEN];
    bool               rss, hash;
    char              *vdpa_path;
    struct vdpa_dev    vdpa;
};

static const struct netdev_frontend net_frontend = {
    .receive      = virtio_net_receive,
    .rx_batch_end = virtio_net_rx_batch_end,
    .tx_ready     = virtio_net_tx_ready,
    .close        = virtio_net_backend_close,
    .outside      = true,
    .vnet_hdr     = true,
};

static int net_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                      const char *name)
{
    const char *vdpa = opts_get(o, "vdpa");
    struct net_glue *d;
    uint8_t mac[ETH_ALEN];

    /* MAC、分流和收发帧的去处都由 vDPA 设备决定 */
    if (vdpa && (opts_get(o, "netdev") || opts_get(o, "mac") || opts_get(o, "rss") ||
                 opts_get(o, "hash"))) {
        vmm_err("%s: vdpa= takes the NIC from the vDPA device, "
                "netdev=, mac=, rss= and hash= do not apply", name);
        return VMM_ERR_INVAL;
    }
    if (vdpa && opts_get(o, "iothreads")) {
        vmm_err("%s: iothreads= does not apply, the vDPA device processes the queues", name);
        return VMM_ERR_INVAL;
    }
    if ((!vdpa && !opts_require(o, "netdev")) ||
        opts_get_mac(o, "mac", VIRTIO_NET_DEFAULT_MAC, mac) != VMM_OK)
        return VMM_ERR_INVAL;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    if (virtio_bind_get_opts(&d->bind, kind, name, o) != VMM_OK ||
        opts_get_bool(o, "rss", false, &d->rss) != VMM_OK ||
        opts_get_bool(o, "hash", false, &d->hash) != VMM_OK ||
        (vdpa && !(d->vdpa_path = strdup(vdpa)))) {
        free(d);
        return VMM_ERR_INVAL;
    }
    memcpy(d->mac, mac, ETH_ALEN);
    *dev = d;
    return VMM_OK;
}

static int net_pci_create(const struct opts *o, void **dev)
{
    return net_create(o, dev, VIRTIO_BIND_PCI, "virtio-net-pci");
}

static int net_mmio_create(const struct opts *o, void **dev)
{
    return net_create(o, dev, VIRTIO_BIND_MMIO, "virtio-net-mmio");
}

/* 命令行给的组合能不能用。能不能用取决于 netdev=，解析 --device 时还不知道它 */
static int net_check(const struct net_glue *d, const struct vmm_device *dev)
{
    const char *name = d->bind.name, *id = dev->net->id;
    bool outside = netdev_is_outside(dev->net);
    const char *who = dev->net->vhost ? "vhost=on on" : "vhost-user as";

    if (dev->net->nr_queues > VIRTIO_NET_MAX_PAIRS) {
        vmm_err("%s: netdev %s has %u queues, at most %u queue pairs fit", name, id,
                dev->net->nr_queues, VIRTIO_NET_MAX_PAIRS);
        return VMM_ERR_INVAL;
    }
    if (outside && d->bind.packed) {
        vmm_err("%s: packed=on does not work with %s netdev %s, the queues are handed over as "
                "split virtqueues", name, who, id);
        return VMM_ERR_INVAL;
    }
    if (outside && dev->nr_iothreads) {
        vmm_err("%s: iothreads= does not work with %s netdev %s, this process does not "
                "process the queues", name, who, id);
        return VMM_ERR_INVAL;
    }
    if (outside && d->hash) {
        vmm_err("%s: hash=on does not work with %s netdev %s, whoever processes the queues "
                "does not fill in the hash", name, who, id);
        return VMM_ERR_INVAL;
    }
    if (outside && !dev->net->vhost && d->rss) {
        vmm_err("%s: rss=on does not work with vhost-user as netdev %s, the back end chooses "
                "the queue of each packet", name, id);
        return VMM_ERR_INVAL;
    }
    if (d->rss && dev->net->nr_queues == 1) {
        vmm_err("%s: rss=on needs more than one queue, set queues= on netdev %s", name, id);
        return VMM_ERR_INVAL;
    }
    return VMM_OK;
}

static int net_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct net_glue *d = dev->dev;
    int r;

    if (d->vdpa_path) {
        r = vdpa_dev_open(&d->vdpa, d->vdpa_path, VIRTIO_ID_NET, d->bind.name,
                          ctx->vm, ctx->loop);
        return r != VMM_OK ? r : virtio_bind_attach(&d->bind, &d->vdpa.vd, ctx);
    }
    if (net_check(d, dev) != VMM_OK)
        return VMM_ERR_INVAL;
    if (d->rss && netdev_rss_open(dev->net) != VMM_OK)
        return VMM_ERR_SYS;
    virtio_net_init(&d->net, d->bind.name, dev->net, d->mac);
    virtio_net_offer_rss(&d->net, d->rss, d->hash);
    r = virtio_spread_groups(&d->net.vd, dev->iothreads, dev->nr_iothreads);
    if (r != VMM_OK)
        return r;
    /* 第 k 对和 TAP 队列 k 要在同一个循环上：接收队列的 kick 会恢复读 TAP */
    netdev_set_loops(dev->net, dev->iothreads, dev->nr_iothreads);
    if (dev->net->vhost) {
        r = vhost_net_open(&d->vhost, &d->net.vd, dev->net, ctx->vm, ctx->loop);
        d->net.handler = &d->vhost.h;
    } else if (netdev_is_outside(dev->net)) {
        r = vhost_user_net_open(&d->user, netdev_vhost_user_path(dev->net), &d->net, ctx->vm,
                                ctx->loop);
        d->net.handler = &d->user.h;
    }
    if (r != VMM_OK)
        return r;
    netdev_set_frontend(dev->net, &net_frontend, &d->net);
    /* 复位状态只用第一对，TAP 打开时就只挂第一个队列 */
    netdev_set_queues(dev->net, 1);
    vmm_info("virtio-net: mac %02x:%02x:%02x:%02x:%02x:%02x, netdev %s", d->mac[0],
             d->mac[1], d->mac[2], d->mac[3], d->mac[4], d->mac[5], dev->net->id);
    return virtio_bind_attach(&d->bind, &d->net.vd, ctx);
}

static void net_glue_reset(void *dev)
{
    struct net_glue *d = dev;

    virtio_bind_reset(&d->bind);
}

#define NET_PROPS "netdev", "mac", "vdpa", "iothreads", "rss", "hash"

static const char *const net_pci_props[] = {
    "driver", NET_PROPS, VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, NULL
};

static const char *const net_mmio_props[] = {
    "driver", NET_PROPS, VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, NULL
};

#define NET_DESC                                                                          \
    " on netdev= (optional mac=, iothreads=ID1[:ID2...] spreads the queue pairs over "    \
    "--iothread threads, rss=on lets the guest steer flows, hash=on reports the hash of " \
    "each packet) or vdpa=/dev/vhost-vdpa-N, "

VMM_DEVICE_TYPE(virtio_net_pci_device_type) = {
    .name   = "virtio-net-pci",
    .desc   = "virtio NIC (modern virtio-pci)" NET_DESC "ioeventfd=/irqfd= default on",
    .props  = net_pci_props,
    .create = net_pci_create,
    .attach = net_attach,
    .reset  = net_glue_reset,
};

VMM_DEVICE_TYPE(virtio_net_mmio_device_type) = {
    .name   = "virtio-net-mmio",
    .desc   = "virtio NIC (virtio-mmio)" NET_DESC
              "discovery=acpi|cmdline (default acpi), ioeventfd= default on",
    .props  = net_mmio_props,
    .create = net_mmio_create,
    .attach = net_attach,
    .reset  = net_glue_reset,
};
