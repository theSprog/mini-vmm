/* src/usernet/flow.c — 流：guest 的一个端点和 host 的一个 socket（RFC 4787、RFC 5508）
 *
 * 地址转换的全部状态就是这张表。guest 发出第一个包时加一项、开一个 socket，之后两个方向都按它
 * 改地址：
 *
 *   guest 看到的                          host 的 socket 看到的
 *   10.0.2.15:40000 → 192.0.2.7:9     ⇔   host:随机端口 → 192.0.2.7:9
 *   10.0.2.15:40000 → 10.0.2.2:9      ⇔   host:同一个   → 127.0.0.1:9
 *   10.0.2.15:50000 → 10.0.2.3:53     ⇔   host:另一个   → host 的 DNS 服务器:53
 *
 * 外面先来联系 guest 的，走的是 host 上为它开的端口。那个 socket 由所有的对方共用，所以每个对方一项，
 * guest 回答时按它发往的地址和端口找到是哪一个：
 *
 *   10.0.2.15:53 → 10.0.2.2:50000     ⇔   127.0.0.1:5353 → 127.0.0.1:50000
 *
 * UDP 没有“结束”的标志，所以一条流什么时候不再需要只能靠猜：多久没有包经过就收回。收早了，外面
 * 晚到的回答就找不到主人。
 */
#include <string.h>
#include <arpa/inet.h>
#include <linux/icmp.h>

#include "usernet/stack.h"

/* 空闲多久收回。UDP 不能短于 2 分钟，建议 5 分钟（RFC 4787 REQ-5）；ping 不能短于 1 分钟（RFC
 * 5508 REQ-2）。DNS 可以更短（REQ-5a），而且应该更短：解析器每次查询都换一个端口，一问一答就用
 * 完了，这个时间只要比它重试的时间长 */
#define UDP_IDLE_MS   300000
#define DNS_IDLE_MS   30000
#define PING_IDLE_MS  60000

static uint64_t expires_ms(const struct usernet_flow *f)
{
    if (f->protocol == IPPROTO_ICMP)
        return f->used_ms + PING_IDLE_MS;
    return f->used_ms + (f->resolver ? DNS_IDLE_MS : UDP_IDLE_MS);
}

static void flow_close(struct usernet *un, struct usernet_flow *f)
{
    /* 转发的端口还开着，等下一个对方 */
    if (!f->inbound)
        un->ops->close(f->socket);
    f->socket = NULL;
}

/* ------------------------------------------------------------------ */
/* 两边的地址                                                          */
/* ------------------------------------------------------------------ */

/* 外面的一个地址在 guest 看来是谁，没有合适的就返回 0 */
static uint32_t seen_by_guest(const struct usernet_flow *f, uint32_t addr)
{
    if (f->inbound && addr == f->outside)
        return f->peer;
    if (f->resolver && addr == f->resolver)
        return UN_DNS;
    if (addr >> 24 == 127)
        return UN_GATEWAY;
    /* host 所在的网络可能也用 10.0.2.0/24，那里的主机和 guest 这边的重名，guest 不会相信它们在
     * 网关的另一边 */
    return un_is_outside(addr) ? addr : 0;
}

/* ------------------------------------------------------------------ */
/* guest → 外面                                                        */
/* ------------------------------------------------------------------ */

/* guest 从端口 id 发往 dst:port 的，是不是在回答一个外面的对方 */
static struct usernet_flow *flow_find_inbound(struct usernet *un, uint32_t guest, uint16_t id,
                                              uint32_t dst, uint16_t port)
{
    size_t i;

    for (i = 0; i < FLOW_TABLE_SIZE; i++) {
        struct usernet_flow *f = &un->flows[i];

        if (f->socket && f->inbound && f->guest == guest && f->id == id && f->peer == dst &&
            f->peer_port == port)
            return f;
    }
    return NULL;
}

static struct usernet_flow *flow_find(struct usernet *un, const struct usernet_flow *key)
{
    size_t i;

    for (i = 0; i < FLOW_TABLE_SIZE; i++) {
        struct usernet_flow *f = &un->flows[i];

        if (f->socket && !f->inbound && f->guest == key->guest && f->id == key->id &&
            f->protocol == key->protocol && !f->resolver == !key->resolver)
            return f;
    }
    return NULL;
}

/* 一个空项，没有时让最久没用的让位 */
static struct usernet_flow *flow_slot(struct usernet *un)
{
    struct usernet_flow *f = &un->flows[0];
    size_t i;

    for (i = 0; i < FLOW_TABLE_SIZE && f->socket; i++)
        if (!un->flows[i].socket || un->flows[i].used_ms < f->used_ms)
            f = &un->flows[i];
    if (f->socket) {
        un->counters[USERNET_FLOW_EVICTED]++;
        flow_close(un, f);
    }
    return f;
}

static struct usernet_flow *flow_new(struct usernet *un, const struct usernet_flow *key)
{
    struct usernet_flow *f = flow_slot(un);

    *f = *key;
    f->socket = un->ops->open(un->opaque, key->protocol, f);
    if (!f->socket)
        return NULL;
    un->counters[USERNET_FLOW_OPENED]++;
    return f;
}

uint32_t un_host_address(struct usernet *un, uint32_t dst)
{
    if (dst == UN_DNS)          /* 每次都问，host 换了网络之后跟着换 */
        return un->ops->resolver(un->opaque);
    if (dst == UN_GATEWAY)
        return un->host_loopback ? INADDR_LOOPBACK : 0;
    return dst;
}

void un_flow_output(struct usernet *un, const struct ipv4_info *ip, uint16_t id, uint16_t port,
                    const struct rx_pkt *data)
{
    struct usernet_flow key = { .guest = ip->src, .id = id, .protocol = ip->protocol }, *f;
    struct usernet_dgram d = {
        .port = port,
        /* 转发给别的主机才减一。un_ipv4_deliver 保证减完至少是 1 */
        .ttl = un_is_outside(ip->dst) ? ip->ttl - 1 : UINT8_MAX,
        .dont_fragment = ip->dont_fragment,
        .data = data->data,
        .len = data->len,
    };
    uint16_t mtu = 0;
    int r;

    f = ip->protocol == IPPROTO_UDP ? flow_find_inbound(un, ip->src, id, ip->dst, port) : NULL;
    if (f) {
        d.addr = f->outside;
        d.port = f->outside_port;
        d.local = f->local;
    } else {
        d.addr = un_host_address(un, ip->dst);
        if (!d.addr) {
            un_drop(un, FLOW_NO_SOCKET, "nobody answers for " IPV4_FMT, IPV4_ARG(ip->dst));
            un_icmp_error(un, ip, ICMP_DEST_UNREACH, ICMP_PORT_UNREACH, 0);
            return;
        }
        key.resolver = ip->dst == UN_DNS ? d.addr : 0;
        f = flow_find(un, &key);
        if (!f)
            f = flow_new(un, &key);
    }
    if (!f) {
        un_drop(un, FLOW_NO_SOCKET, "for " IPV4_FMT " id %u", IPV4_ARG(ip->src), id);
        un_icmp_error(un, ip, ICMP_DEST_UNREACH, ICMP_PKT_FILTERED, 0); /* RFC 5508 REQ-8 */
        return;
    }
    f->resolver = key.resolver;         /* host 可能换了一个 */
    f->used_ms = un->now_ms;
    r = un->ops->send(f->socket, &d, &mtu);
    if (r < 0) {
        un_drop(un, FLOW_SEND_FAILED, "to " IPV4_FMT ", errno %d", IPV4_ARG(ip->dst), -r);
        un_icmp_error_errno(un, ip, r, mtu);
        return;
    }
    un->counters[USERNET_FLOW_TX]++;
}

/* ------------------------------------------------------------------ */
/* 外面 → guest                                                        */
/* ------------------------------------------------------------------ */

void usernet_flow_input(struct usernet *un, struct usernet_flow *f, const struct usernet_dgram *d)
{
    uint32_t src = seen_by_guest(f, d->addr);

    /* 谁都可以往这个端口发，不限于 guest 联系过的：RFC 4787 REQ-8 说看重对程序透明时该这样，点
     * 对点的程序靠它打洞。查 DNS 的流例外，它只该收到那一台服务器的回答 */
    if (!src || (f->resolver && (src != UN_DNS || d->port != DNS_PORT))) {
        un_drop(un, FLOW_BAD_SENDER, IPV4_FMT " port %u", IPV4_ARG(d->addr), d->port);
        return;
    }
    if (d->len > UN_IP_DATA_MAX - sizeof(struct icmphdr)) {
        un_drop(un, FLOW_BAD_DATA, "%zu bytes", d->len);
        return;
    }
    f->used_ms = un->now_ms;
    if (f->protocol == IPPROTO_ICMP)
        un_icmp_from_host(un, f, src, d);
    else
        un_udp_from_host(un, f, src, d);
}

static struct usernet_flow *flow_find_outside(struct usernet *un, const struct usernet_socket *s,
                                              uint32_t addr, uint16_t port)
{
    size_t i;

    for (i = 0; i < FLOW_TABLE_SIZE; i++) {
        struct usernet_flow *f = &un->flows[i];

        if (f->socket == s && f->inbound && f->outside == addr && f->outside_port == port)
            return f;
    }
    return NULL;
}

void usernet_forward_input(struct usernet *un, struct usernet_socket *s, uint32_t guest,
                           uint16_t port, const struct usernet_dgram *d)
{
    struct usernet_flow *f = flow_find_outside(un, s, d->addr, d->port);
    struct usernet_dgram seen = *d;
    uint16_t peer_port = d->port;

    if (!f) {
        while (flow_find_inbound(un, guest, port, un_outside_address(d->addr), peer_port))
            peer_port = un_next_port(peer_port);
        f = flow_slot(un);
        *f = (struct usernet_flow){
            .socket = s, .guest = guest, .id = port, .protocol = IPPROTO_UDP, .inbound = true,
            .outside = d->addr, .outside_port = d->port,
            .peer = un_outside_address(d->addr), .peer_port = peer_port,
        };
        un->counters[USERNET_FLOW_ACCEPTED]++;
    }
    f->local = d->local;
    seen.port = f->peer_port;
    usernet_flow_input(un, f, &seen);
}

void usernet_forward_error(struct usernet *un, struct usernet_socket *s,
                           const struct usernet_error *e)
{
    struct usernet_flow *f = flow_find_outside(un, s, e->about.addr, e->about.port);
    struct usernet_error seen = *e;

    if (!f) {
        un_drop(un, FLOW_BAD_DATA, "an error about nothing the guest sent");
        return;
    }
    seen.about.port = f->peer_port;
    usernet_flow_error(un, f, &seen);
}

void usernet_forward_closed(struct usernet *un, struct usernet_socket *s)
{
    size_t i;

    for (i = 0; i < FLOW_TABLE_SIZE; i++)
        if (un->flows[i].inbound && un->flows[i].socket == s)
            flow_close(un, &un->flows[i]);
}

/* 差错消息里要带着出错的包，guest 的内核靠里面的端口找到该告诉谁。host 只给了内容的开头，而且
 * 那是改过地址的包，所以照着 guest 当初发的重新做一个 */
static bool rebuild_packet(struct tx_pkt *p, const struct usernet_flow *f, uint32_t dst,
                           const struct usernet_dgram *d)
{
    /* 差错消息总长不超过 576 字节，外面的首部之外就只剩这么多 */
    enum { MAX = 576 - 2 * (sizeof(struct iphdr) + sizeof(struct icmphdr)) };
    size_t len = d->len < MAX ? d->len : MAX;
    const struct icmphdr *sent = d->data;
    struct icmphdr *echo;

    tx_init(p);
    if (f->protocol == IPPROTO_ICMP) {
        if (len < sizeof(*sent))
            return false;
        memcpy(tx_append(p, len), sent, len);
        echo = (struct icmphdr *)p->data;
        echo->un.echo.id = htons(f->id);
        echo->checksum = 0;
        echo->checksum = un_checksum(p->data, p->len);
    } else {
        if (len)
            memcpy(tx_append(p, len), d->data, len);
        un_udp_header(p, f->guest, f->id, dst, d->port);
    }
    un_ipv4_header(p, f->guest, dst, f->protocol);
    return true;
}

void usernet_flow_error(struct usernet *un, struct usernet_flow *f, const struct usernet_error *e)
{
    uint32_t dst = seen_by_guest(f, e->about.addr), reporter = seen_by_guest(f, e->reporter);
    struct tx_pkt sent;

    /* 其余的类型要么是建议（重定向、源抑制），要么不是差错 */
    if (e->type != ICMP_DEST_UNREACH && e->type != ICMP_TIME_EXCEEDED &&
        e->type != ICMP_PARAMETERPROB) {
        un_drop(un, FLOW_BAD_DATA, "ICMP type %u is no error", e->type);
        return;
    }
    if (!dst || !rebuild_packet(&sent, f, dst, &e->about)) {
        un_drop(un, FLOW_BAD_DATA, "an error about nothing the guest sent");
        return;
    }
    /* 报告的人是谁不影响怎么处理，只有 traceroute 会显示它。这里不更新 used_ms，也不关闭这条流：
     * 差错消息谁都能伪造（RFC 4787 REQ-12、RFC 5508 REQ-6） */
    un->counters[USERNET_FLOW_ERROR]++;
    un_icmp_error_output(un, reporter ? reporter : UN_GATEWAY, f->guest, e->type, e->code, e->mtu,
                         &(struct rx_pkt){ .data = sent.data, .len = sent.len });
}

/* ------------------------------------------------------------------ */
/* 时限                                                                */
/* ------------------------------------------------------------------ */

uint64_t un_flow_deadline(const struct usernet *un)
{
    uint64_t d = UINT64_MAX;
    size_t i;

    for (i = 0; i < FLOW_TABLE_SIZE; i++)
        if (un->flows[i].socket && expires_ms(&un->flows[i]) < d)
            d = expires_ms(&un->flows[i]);
    return d;
}

void un_flow_expire(struct usernet *un)
{
    size_t i;

    for (i = 0; i < FLOW_TABLE_SIZE; i++) {
        struct usernet_flow *f = &un->flows[i];

        if (!f->socket || expires_ms(f) > un->now_ms)
            continue;
        un->counters[USERNET_FLOW_EXPIRED]++;
        flow_close(un, f);
    }
}

void un_flow_destroy(struct usernet *un)
{
    size_t i;

    for (i = 0; i < FLOW_TABLE_SIZE; i++)
        if (un->flows[i].socket)
            flow_close(un, &un->flows[i]);
}

void un_flow_report(const struct usernet *un, FILE *f)
{
    size_t i;

    for (i = 0; i < FLOW_TABLE_SIZE; i++) {
        const struct usernet_flow *w = &un->flows[i];

        if (!w->socket)
            continue;
        fprintf(f, "%s " IPV4_FMT ":%u ", w->protocol == IPPROTO_ICMP ? "icmp" : "udp",
                IPV4_ARG(w->guest), w->id);
        if (w->inbound)
            fprintf(f, "<- " IPV4_FMT ":%u ", IPV4_ARG(w->peer), w->peer_port);
        else if (w->resolver)
            fprintf(f, "-> " IPV4_FMT ":%u ", IPV4_ARG(UN_DNS), DNS_PORT);
        else
            fprintf(f, "-> * ");
        fprintf(f, "idle %llu s\n", (unsigned long long)(un->now_ms - w->used_ms) / 1000);
    }
}
