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
 * guest 用 IPv6 时也一样，地址换成对应的那几个。两边总是同一种 IP，只有 DNS 例外：查询经哪一种 IP 送到，
 * 不影响里面的内容，所以 guest 和 host 的 DNS 服务器可以各用各的。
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
#include <netinet/icmp6.h>
#include <linux/icmp.h>         /* 要在 glibc 的头文件之后，它们都定义 struct in6_addr */

#include "usernet/stack.h"

/* 空闲多久收回。UDP 不能短于 2 分钟，建议 5 分钟（RFC 4787 REQ-5）；ping 不能短于 1 分钟（RFC
 * 5508 REQ-2）。DNS 可以更短（REQ-5a），而且应该更短：解析器每次查询都换一个端口，一问一答就用
 * 完了，这个时间只要比它重试的时间长 */
#define UDP_IDLE_MS   300000
#define DNS_IDLE_MS   30000
#define PING_IDLE_MS  60000

static uint64_t expires_ms(const struct usernet_flow *f)
{
    if (f->protocol != IPPROTO_UDP)
        return f->used_ms + PING_IDLE_MS;
    return f->used_ms + (!addr_is_none(f->resolver) ? DNS_IDLE_MS : UDP_IDLE_MS);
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

static const struct in6_addr nobody;

static bool is_loopback(struct in6_addr a)
{
    return addr_is_v4(a) ? addr_to_v4(a) >> 24 == IN_LOOPBACKNET : IN6_IS_ADDR_LOOPBACK(&a);
}

/* 外面的一个地址在 guest 看来是谁，没有合适的就返回 nobody */
static struct in6_addr seen_by_guest(const struct usernet_flow *f, struct in6_addr addr)
{
    bool v4 = addr_is_v4(f->guest);

    if (f->inbound && addr_equal(addr, f->outside))
        return f->peer;
    if (!addr_is_none(f->resolver) && addr_equal(addr, f->resolver))
        return v4 ? addr_v4(UN_DNS) : un_dns6;
    if (addr_is_v4(addr) != v4)
        return nobody;
    if (is_loopback(addr))
        return un_gateway_for(f->guest);
    /* host 所在的网络可能也用 10.0.2.0/24，那里的主机和 guest 这边的重名，guest 不会相信它们在
     * 网关的另一边 */
    return un_is_outside(addr) ? addr : nobody;
}

/* ------------------------------------------------------------------ */
/* guest → 外面                                                        */
/* ------------------------------------------------------------------ */

/* guest 从端口 id 发往 dst:port 的，是不是在回答一个外面的对方 */
static struct usernet_flow *flow_find_inbound(struct usernet *un, struct in6_addr guest,
                                              uint16_t id, struct in6_addr dst, uint16_t port)
{
    size_t i;

    for (i = 0; i < FLOW_TABLE_SIZE; i++) {
        struct usernet_flow *f = &un->flows[i];

        if (f->socket && f->inbound && f->id == id && f->peer_port == port &&
            addr_equal(f->guest, guest) && addr_equal(f->peer, dst))
            return f;
    }
    return NULL;
}

/* 查询 DNS 的流换一个服务器还能接着用，除非换成了另一种 IP 的：socket 只能发一种 */
static bool same_kind(struct in6_addr a, struct in6_addr b)
{
    return addr_is_none(a) == addr_is_none(b) && addr_is_v4(a) == addr_is_v4(b);
}

static struct usernet_flow *flow_find(struct usernet *un, const struct usernet_flow *key)
{
    size_t i;

    for (i = 0; i < FLOW_TABLE_SIZE; i++) {
        struct usernet_flow *f = &un->flows[i];

        if (f->socket && !f->inbound && f->id == key->id && f->protocol == key->protocol &&
            addr_equal(f->guest, key->guest) && same_kind(f->resolver, key->resolver))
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

/* 发往 to 的一条新的流 */
static struct usernet_flow *flow_new(struct usernet *un, const struct usernet_flow *key,
                                     struct in6_addr to)
{
    struct usernet_flow *f = flow_slot(un);

    *f = *key;
    f->socket = un->ops->open(un->opaque, to, key->protocol, f);
    if (!f->socket)
        return NULL;
    un->counters[USERNET_FLOW_OPENED]++;
    return f;
}

struct in6_addr un_host_address(struct usernet *un, struct in6_addr dst)
{
    if (un_is_dns(dst))         /* 每次都问，host 换了网络之后跟着换 */
        return un->ops->resolver(un->opaque);
    if (un_is_gateway(dst) && un->host_loopback)
        return addr_is_v4(dst) ? addr_v4(INADDR_LOOPBACK) : in6addr_loopback;
    return un_is_outside(dst) ? dst : nobody;
}

/* guest 的包 ip 属于哪条流，没有就开一条，并且在 d 里填好发给谁。没有的话已经告诉了 guest，返回 NULL */
static struct usernet_flow *flow_for(struct usernet *un, const struct ip_info *ip, uint16_t id,
                                     uint16_t port, struct usernet_dgram *d)
{
    struct usernet_flow key = { .guest = ip->src, .id = id, .protocol = ip->protocol }, *f;

    f = ip->protocol == IPPROTO_UDP ? flow_find_inbound(un, ip->src, id, ip->dst, port) : NULL;
    if (f) {
        d->addr = f->outside;
        d->port = f->outside_port;
        d->local = f->local;
        return f;
    }
    d->addr = un_host_address(un, ip->dst);
    d->port = port;
    if (addr_is_none(d->addr)) {
        un_drop(un, FLOW_NO_SOCKET, "nobody answers for %s", ADDR_TEXT(ip->dst));
        un_ip_error(un, ip, UN_ERR_PORT, 0);
        return NULL;
    }
    if (un_is_dns(ip->dst))
        key.resolver = d->addr;
    f = flow_find(un, &key);
    if (!f)
        f = flow_new(un, &key, d->addr);
    if (!f) {
        un_drop(un, FLOW_NO_SOCKET, "for %s id %u", ADDR_TEXT(ip->src), id);
        un_ip_error(un, ip, UN_ERR_PROHIBITED, 0);      /* RFC 5508 REQ-8 */
        return NULL;
    }
    f->resolver = key.resolver;         /* host 可能换了一个 */
    return f;
}

void un_flow_output(struct usernet *un, const struct ip_info *ip, uint16_t id, uint16_t port,
                    const struct rx_pkt *data)
{
    struct usernet_dgram d = {
        /* 转发给别的主机才减一。un_ip_deliver 保证减完至少是 1 */
        .ttl = un_is_outside(ip->dst) ? ip->ttl - 1 : UINT8_MAX,
        .data = data->data,
        .len = data->len,
    };
    struct usernet_flow *f = flow_for(un, ip, id, port, &d);
    uint32_t mtu = 0;
    int r;

    if (!f)
        return;
    /* 换了一种 IP 的话，那边的 MTU 和 guest 这边的包对不上，让 host 自己去分片 */
    d.dont_fragment = ip->dont_fragment && addr_is_v4(d.addr) == addr_is_v4(ip->dst);
    f->used_ms = un->now_ms;
    r = un->ops->send(f->socket, &d, &mtu);
    if (r < 0) {
        un_drop(un, FLOW_SEND_FAILED, "to %s, errno %d", ADDR_TEXT(ip->dst), -r);
        un_ip_error_errno(un, ip, r, mtu);
        return;
    }
    un->counters[USERNET_FLOW_TX]++;
}

/* ------------------------------------------------------------------ */
/* 外面 → guest                                                        */
/* ------------------------------------------------------------------ */

void usernet_flow_input(struct usernet *un, struct usernet_flow *f, const struct usernet_dgram *d)
{
    struct in6_addr src = seen_by_guest(f, d->addr);
    bool asks_dns = !addr_is_none(f->resolver);

    /* 谁都可以往这个端口发，不限于 guest 联系过的：RFC 4787 REQ-8 说看重对程序透明时该这样，点
     * 对点的程序靠它打洞。查 DNS 的流例外，它只该收到那一台服务器的回答 */
    if (addr_is_none(src) || (asks_dns && (!un_is_dns(src) || d->port != DNS_PORT))) {
        un_drop(un, FLOW_BAD_SENDER, "%s port %u", ADDR_TEXT(d->addr), d->port);
        return;
    }
    if (d->len > un_ip_data_max(f->guest) - sizeof(struct icmphdr)) {
        un_drop(un, FLOW_BAD_DATA, "%zu bytes", d->len);
        return;
    }
    f->used_ms = un->now_ms;
    if (f->protocol == IPPROTO_UDP)
        un_udp_from_host(un, f, src, d);
    else
        un_icmp_from_host(un, f, src, d);
}

static struct usernet_flow *flow_find_outside(struct usernet *un, const struct usernet_socket *s,
                                              struct in6_addr addr, uint16_t port)
{
    size_t i;

    for (i = 0; i < FLOW_TABLE_SIZE; i++) {
        struct usernet_flow *f = &un->flows[i];

        if (f->socket == s && f->inbound && f->outside_port == port && addr_equal(f->outside, addr))
            return f;
    }
    return NULL;
}

void usernet_forward_input(struct usernet *un, struct usernet_socket *s, struct in6_addr guest,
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
static bool rebuild_packet(struct tx_pkt *p, const struct usernet_flow *f, struct in6_addr dst,
                           const struct usernet_dgram *d)
{
    /* 带得回去的总长度减去两个首部 */
    size_t max = un_icmp_quote_max(dst) - un_ip_header_len(dst) - sizeof(struct icmphdr);
    size_t len = d->len < max ? d->len : max;
    const struct icmphdr *sent = d->data;
    struct icmphdr *echo;

    tx_init(p);
    if (f->protocol != IPPROTO_UDP) {
        if (len < sizeof(*sent))
            return false;
        memcpy(tx_append(p, len), sent, len);
        echo = (struct icmphdr *)p->data;
        echo->un.echo.id = htons(f->id);
        echo->checksum = 0;
        echo->checksum = un_icmp_checksum(f->guest, dst, p->data, p->len);
    } else {
        if (len)
            memcpy(tx_append(p, len), d->data, len);
        un_udp_header(p, f->guest, f->id, dst, d->port);
    }
    un_ip_header(p, f->guest, dst, f->protocol);
    return true;
}

/* 其余的类型要么是建议（重定向、源抑制），要么不是差错 */
static bool is_error(bool v4, uint8_t type)
{
    if (v4)
        return type == ICMP_DEST_UNREACH || type == ICMP_TIME_EXCEEDED ||
               type == ICMP_PARAMETERPROB;
    return type >= ICMP6_DST_UNREACH && type <= ICMP6_PARAM_PROB;
}

void usernet_flow_error(struct usernet *un, struct usernet_flow *f, const struct usernet_error *e)
{
    struct in6_addr dst = seen_by_guest(f, e->about.addr), from = seen_by_guest(f, e->reporter);
    bool v4 = addr_is_v4(f->guest);
    uint8_t type = e->type, code = e->code;
    uint32_t info = e->info;
    struct tx_pkt sent;

    if (!is_error(addr_is_v4(e->about.addr), type)) {
        un_drop(un, FLOW_BAD_DATA, "ICMP type %u is no error", type);
        return;
    }
    if (addr_is_none(dst) || !rebuild_packet(&sent, f, dst, &e->about)) {
        un_drop(un, FLOW_BAD_DATA, "an error about nothing the guest sent");
        return;
    }
    /* 说的是另一种 IP 的事，只能是查 DNS。编号对不上，在 guest 看来都是那台服务器没有在听 */
    if (addr_is_v4(e->about.addr) != v4) {
        type = v4 ? ICMP_DEST_UNREACH : ICMP6_DST_UNREACH;
        code = v4 ? ICMP_PORT_UNREACH : ICMP6_DST_UNREACH_NOPORT;
        info = 0;
    }
    /* 报告的人是谁不影响怎么处理，只有 traceroute 会显示它。这里不更新 used_ms，也不关闭这条流：
     * 差错消息谁都能伪造（RFC 4787 REQ-12、RFC 5508 REQ-6） */
    un->counters[USERNET_FLOW_ERROR]++;
    un_icmp_error_output(un, addr_is_none(from) ? un_gateway_for(f->guest) : from, f->guest, type,
                         code, info, &(struct rx_pkt){ .data = sent.data, .len = sent.len });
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
        fprintf(f, "%s %s ", w->protocol == IPPROTO_UDP ? "udp" : "icmp",
                ENDPOINT_TEXT(w->guest, w->id));
        if (w->inbound)
            fprintf(f, "<- %s ", ENDPOINT_TEXT(w->peer, w->peer_port));
        else if (!addr_is_none(w->resolver))
            fprintf(f, "-> %s ", ENDPOINT_TEXT(addr_is_v4(w->guest) ? addr_v4(UN_DNS) : un_dns6,
                                               DNS_PORT));
        else
            fprintf(f, "-> * ");
        fprintf(f, "idle %llu s\n", (unsigned long long)(un->now_ms - w->used_ms) / 1000);
    }
}
