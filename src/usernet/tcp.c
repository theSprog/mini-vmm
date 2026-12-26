/* src/usernet/tcp.c — TCP 连接的产生和消失，和 host 的 socket 之间的读写，见 usernet/tcp.h */
#include <errno.h>
#include <stdlib.h>
#include <arpa/inet.h>
#include <linux/icmp.h>

#include "usernet/tcp.h"

/* 序号从一个每 4 微秒加一的时钟取（RFC 9293 3.4.1）。那里还建议加上一个别人猜不出的数，防的是网络
 * 上别的主机冒充一端；这根网线上只有 guest 一个，它本来就看得到所有的序号 */
#define ISS_PER_MS       250
/* 沿用刚结束的连接的地址端口时，新的序号至少比旧的大这么多 */
#define ISS_GAP          65536

/* 2MSL。MSL 是一个段在网络里最多能活多久，这里的“网络”是一根虚拟网线，取多少都够长；一分钟是
 * Linux 等的时间 */
#define TIME_WAIT_MS     60000
/* 多久没有动静就放弃。下限由 RFC 5382 REQ-5 规定：建立了的 2 小时 4 分钟（TCP 保活的间隔是 2 小时），
 * 没有建立的 4 分钟 */
#define IDLE_MS          (124ull * 60 * 1000)
#define CONNECTING_MS    (4ull * 60 * 1000)

const char *tcp_state_name(enum tcp_state s)
{
    static const char *const names[] = {
        [TCPS_CLOSED] = "CLOSED",         [TCPS_LISTEN] = "LISTEN",
        [TCPS_SYN_SENT] = "SYN-SENT",
        [TCPS_SYN_RECEIVED] = "SYN-RECEIVED", [TCPS_ESTABLISHED] = "ESTABLISHED",
        [TCPS_FIN_WAIT_1] = "FIN-WAIT-1", [TCPS_FIN_WAIT_2] = "FIN-WAIT-2",
        [TCPS_CLOSE_WAIT] = "CLOSE-WAIT", [TCPS_CLOSING] = "CLOSING",
        [TCPS_LAST_ACK] = "LAST-ACK",     [TCPS_TIME_WAIT] = "TIME-WAIT",
    };

    return names[s];
}

void tcp_set_state(struct usernet *un, struct usernet_conn *c, enum tcp_state s)
{
    vmm_dbg("usernet %s: " IPV4_FMT ":%u %s " IPV4_FMT ":%u: %s -> %s", un->name,
            IPV4_ARG(c->guest), c->guest_port, c->inbound ? "<-" : "->", IPV4_ARG(c->peer), c->peer_port,
            tcp_state_name(c->state), tcp_state_name(s));
    c->state = s;
    c->used_ms = un->now_ms;
}

/* ------------------------------------------------------------------ */
/* 结束                                                                */
/* ------------------------------------------------------------------ */

static void hang_up(struct usernet *un, struct usernet_conn *c, bool reset)
{
    if (!c->stream)
        return;
    un->ops->hangup(c->stream, reset);
    c->stream = NULL;
}

static void free_buffers(struct usernet_conn *c)
{
    free(c->tx.mem);
    free(c->rx.mem);
    c->tx = c->rx = (struct tcp_ring){ 0 };
}

void tcp_abort(struct usernet *un, struct usernet_conn *c, bool tell_guest)
{
    un->counters[USERNET_TCP_ABORTED]++;
    c->rto_at_ms = c->probe_at_ms = c->mac_at_ms = 0;
    hang_up(un, c, true);
    tcp_set_state(un, c, TCPS_CLOSED);
    c->rst_now = tell_guest;
    c->dirty = true;
}

/* 两段都结束了的连接，留着的东西能还的都还掉。c 在这之后可能已经不在 */
static void reap(struct usernet *un, size_t i)
{
    struct usernet_conn *c = un->conns[i];

    if (c->stream && c->eof && c->shut)
        hang_up(un, c, false);
    if (c->stream)
        return;
    if (c->state == TCPS_CLOSED || c->state == TCPS_TIME_WAIT)
        free_buffers(c);
    if (c->state == TCPS_CLOSED && !c->rst_now) {
        un->counters[USERNET_TCP_CLOSED]++;
        free(c);
        un->conns[i] = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* 开始                                                                */
/* ------------------------------------------------------------------ */

/* 找一个空项，没有时让最早进入 TIME-WAIT 的让位。还在用的不会被顶掉：程序看到的会是一条好好的连接
 * 突然断了，而拒绝新的连接，程序马上得到一个错误 */
static struct usernet_conn **find_slot(struct usernet *un)
{
    struct usernet_conn **oldest = NULL;
    size_t i;

    for (i = 0; i < TCP_TABLE_SIZE; i++) {
        struct usernet_conn *c = un->conns[i];

        if (!c)
            return &un->conns[i];
        if (c->state == TCPS_TIME_WAIT && !c->stream &&
            (!oldest || c->used_ms < (*oldest)->used_ms))
            oldest = &un->conns[i];
    }
    if (oldest) {
        un->counters[USERNET_TCP_CLOSED]++;
        free_buffers(*oldest);
        free(*oldest);
        *oldest = NULL;
    }
    return oldest;
}

/* host 连不上外面的主机，err 是负的 errno。让 guest 的 connect 得到同样的错误：拒绝是目的主机的
 * RST，不可达是路上的 ICMP 消息，超时是什么也没有收到 */
static void connect_failed(struct usernet *un, struct usernet_conn *c, int err)
{
    struct ipv4_info ip = { .src = c->guest, .dst = c->peer, .protocol = IPPROTO_TCP };
    struct tx_pkt syn;

    un->counters[USERNET_TCP_CONNECT_FAILED]++;
    vmm_dbg("usernet %s: connecting to " IPV4_FMT ":%u: errno %d", un->name, IPV4_ARG(c->peer),
            c->peer_port, -err);
    tcp_abort(un, c, err == -ECONNREFUSED || err == -ECONNRESET);
    if (err == -ECONNREFUSED || err == -ECONNRESET || err == -ETIMEDOUT)
        return;
    /* ICMP 消息要带着出错的 SYN，guest 的内核核对端口和序号之后才相信它 */
    tx_init(&syn);
    *(struct tcphdr *)tx_append(&syn, sizeof(struct tcphdr)) = (struct tcphdr){
        .source = htons(c->guest_port), .dest = htons(c->peer_port), .seq = htonl(c->irs),
        .doff = sizeof(struct tcphdr) / 4, .syn = 1,
    };
    un_ipv4_header(&syn, c->guest, c->peer, IPPROTO_TCP);
    ip.packet = (struct rx_pkt){ .data = syn.data, .len = syn.len };
    /* 其余的错误是 host 自己的问题，例如 fd 用完了。说成“不放行”，好过让 guest 一直等到超时 */
    if (err != -ENETUNREACH && err != -EHOSTUNREACH)
        err = -EACCES;
    un_icmp_error_errno(un, &ip, err, 0);
}

/* 新连接第一个字节的序号。old 不是 NULL 时不能和它用过的重叠 */
static uint32_t choose_iss(const struct usernet *un, const struct usernet_conn *old)
{
    uint32_t iss = (uint32_t)(un->now_ms * ISS_PER_MS);

    return old && seq_lt(iss, old->snd_nxt + ISS_GAP) ? old->snd_nxt + ISS_GAP : iss;
}

void tcp_take_syn(struct usernet_conn *c, const struct tcp_seg *seg)
{
    /* MSS 不算选项（RFC 9293 3.7.1），每个段都有的时间戳要自己减掉 */
    c->snd_mss = (uint16_t)((seg->mss < TCP_MAX_MSS ? seg->mss : TCP_MAX_MSS) -
                            (seg->has_ts ? TCP_TS_LEN : 0));
    c->snd_shift = seg->wscale;
    c->irs = seg->seq;
    c->rcv_nxt = seg->seq + 1;
    c->rcv_wnd = TCP_BUF_SIZE;
    c->rcv_shift = seg->has_wscale ? TCP_WND_SHIFT : 0;
    c->sack_ok = seg->sack_ok;
    c->ts_ok = seg->has_ts;
    c->ts_recent = seg->ts_val;
}

void tcp_open(struct usernet *un, const struct ipv4_info *ip, uint16_t sport, uint16_t dport,
              const struct tcp_seg *seg, struct usernet_conn *old)
{
    uint32_t ack = seg->seq + 1, iss = choose_iss(un, old), addr;
    struct usernet_conn **slot, *c;
    int err = -ENOMEM;

    if (old && old->state == TCPS_LISTEN)
        tcp_abort(un, old, false);
    else if (old)
        tcp_set_state(un, old, TCPS_CLOSED);
    if (old)
        old->dirty = true;
    addr = ip->dst == UN_DNS && dport != DNS_PORT ? 0 : un_host_address(un, ip->dst);
    if (!addr) {
        un_drop(un, TCP_NO_CONNECTION, "to " IPV4_FMT " port %u", IPV4_ARG(ip->dst), dport);
        tcp_send_rst(un, ip->dst, dport, ip->src, sport, 0, &ack);
        return;
    }
    slot = find_slot(un);
    c = slot ? calloc(1, sizeof(*c)) : NULL;
    if (!c) {
        un_drop(un, TCP_TABLE_FULL, "to " IPV4_FMT " port %u", IPV4_ARG(ip->dst), dport);
        un_icmp_error(un, ip, ICMP_DEST_UNREACH, ICMP_PKT_FILTERED, 0);
        return;
    }
    *slot = c;
    *c = (struct usernet_conn){
        .state = TCPS_LISTEN,
        .guest = ip->src, .guest_port = sport, .peer = ip->dst, .peer_port = dport,
        .iss = iss, .used_ms = un->now_ms,
    };
    tcp_take_syn(c, seg);
    un->counters[USERNET_TCP_OPENED]++;
    c->stream = un->ops->connect(un->opaque, addr, dport, c, &err);
    if (!c->stream)
        connect_failed(un, c, err);
}

static bool alloc_buffers(struct usernet_conn *c)
{
    c->tx.mem = malloc(TCP_BUF_SIZE);
    c->rx.mem = malloc(TCP_BUF_SIZE);
    return c->tx.mem && c->rx.mem;
}

void usernet_conn_connected(struct usernet *un, struct usernet_conn *c, int err)
{
    if (!err && !alloc_buffers(c))
        err = -ENOMEM;
    if (err) {
        connect_failed(un, c, err);
        return;
    }
    c->snd_una = c->snd_nxt = c->iss;
    c->readable = c->writable = c->dirty = true;
    tcp_set_state(un, c, TCPS_SYN_RECEIVED);
}

static bool tuple_used(const struct usernet *un, const struct usernet_conn *key)
{
    size_t i;

    for (i = 0; i < TCP_TABLE_SIZE; i++) {
        const struct usernet_conn *c = un->conns[i];

        if (c && c->guest == key->guest && c->guest_port == key->guest_port &&
            c->peer == key->peer && c->peer_port == key->peer_port)
            return true;
    }
    return false;
}

struct usernet_conn *usernet_conn_accept(struct usernet *un, struct usernet_stream *s,
                                         uint32_t from, uint16_t from_port, uint32_t guest,
                                         uint16_t port)
{
    struct usernet_conn **slot = find_slot(un), *c = slot ? calloc(1, sizeof(*c)) : NULL;

    if (!c || !alloc_buffers(c)) {
        un_drop(un, TCP_TABLE_FULL, "to " IPV4_FMT " port %u of the guest", IPV4_ARG(guest), port);
        if (c)
            free_buffers(c);
        free(c);
        return NULL;
    }
    c->state = TCPS_SYN_SENT;
    c->inbound = true;
    c->guest = guest;
    c->guest_port = port;
    c->peer = un_outside_address(from);
    c->peer_port = from_port;
    while (tuple_used(un, c))
        c->peer_port = un_next_port(c->peer_port);
    c->iss = c->snd_una = c->snd_nxt = choose_iss(un, NULL);
    c->rcv_wnd = TCP_BUF_SIZE;
    c->rcv_shift = TCP_WND_SHIFT;
    c->sack_ok = c->ts_ok = true;
    c->stream = s;
    c->readable = c->writable = c->dirty = true;
    c->used_ms = un->now_ms;
    *slot = c;
    un->counters[USERNET_TCP_ACCEPTED]++;
    return c;
}

/* ------------------------------------------------------------------ */
/* 和 host 的 socket 之间                                              */
/* ------------------------------------------------------------------ */

void usernet_conn_ready(struct usernet *un, struct usernet_conn *c)
{
    (void)un;
    c->readable = c->writable = c->dirty = true;
}

/* 读写都不会阻塞。返回 false 表示连接坏了，外面的主机发来了 RST，或者 host 等它的确认超时了 */
static bool write_to_host(struct usernet *un, struct usernet_conn *c)
{
    struct iovec iov[2];
    ssize_t n;

    while (c->writable && c->rx.len) {
        n = un->ops->write(c->stream, iov, ring_iov(&c->rx, 0, c->rx.len, iov));
        if (n == -EAGAIN)
            c->writable = false;
        else if (n < 0)
            return false;
        else
            ring_drop(&c->rx, (uint32_t)n);
    }
    /* guest 的 FIN 排在它的数据后面，写完了才能告诉外面 */
    if (c->fin_received && !c->rx.len && !c->shut) {
        un->ops->shutdown(c->stream);
        c->shut = true;
    }
    return true;
}

static bool read_from_host(struct usernet *un, struct usernet_conn *c)
{
    struct iovec iov[2];
    ssize_t n;

    while (c->readable && !c->eof && ring_space(&c->tx)) {
        n = un->ops->read(c->stream, iov, ring_iov(&c->tx, c->tx.len, ring_space(&c->tx), iov));
        if (n == -EAGAIN)
            c->readable = false;
        else if (n < 0)
            return false;
        else if (n == 0)
            c->eof = true;
        else
            c->tx.len += (uint32_t)n;
    }
    return true;
}

/* 处理一条连接上攒下的事。返回 false 表示没有做完 */
static bool flush_conn(struct usernet *un, struct usernet_conn *c)
{
    /* 握手完成之前不读，guest 可能已经不想要这条连接了 */
    if (c->stream && !tcp_opening(c)) {
        c->used_ms = c->state == TCPS_TIME_WAIT ? c->used_ms : un->now_ms;
        if (!write_to_host(un, c) || !read_from_host(un, c))
            tcp_abort(un, c, c->state != TCPS_CLOSED && c->state != TCPS_TIME_WAIT);
    }
    return tcp_output(un, c);
}

void usernet_flush(struct usernet *un)
{
    size_t n, i;

    un->link_full = false;
    for (n = 0; n < TCP_TABLE_SIZE; n++) {
        i = un->next_conn;
        /* 先移到下一条再处理这一条：它可能总也发不完，网线满了停在它这里的话，别的连接就轮不到 */
        un->next_conn = (i + 1) % TCP_TABLE_SIZE;
        if (!un->conns[i] || !un->conns[i]->dirty)
            continue;
        un->conns[i]->dirty = !flush_conn(un, un->conns[i]);
        if (un->link_full)
            return;
        reap(un, i);
    }
}

/* ------------------------------------------------------------------ */
/* 时限                                                                */
/* ------------------------------------------------------------------ */

static uint64_t idle_deadline(const struct usernet_conn *c)
{
    if (c->state == TCPS_TIME_WAIT && !c->stream)
        return c->used_ms + TIME_WAIT_MS;
    if (tcp_opening(c))
        return c->used_ms + CONNECTING_MS;
    return c->used_ms + IDLE_MS;
}

uint64_t un_tcp_deadline(const struct usernet *un)
{
    uint64_t d = UINT64_MAX;
    size_t i;

    for (i = 0; i < TCP_TABLE_SIZE; i++) {
        const struct usernet_conn *c = un->conns[i];

        if (c && idle_deadline(c) < d)
            d = idle_deadline(c);
        if (c && c->rto_at_ms && c->rto_at_ms < d)
            d = c->rto_at_ms;
        /* 还有事没做完，说明网线满了，等的是 usernet_flush，不是时间 */
        if (c && c->probe_at_ms && !c->dirty && c->probe_at_ms < d)
            d = c->probe_at_ms;
        if (c && c->mac_at_ms && c->mac_at_ms < d)
            d = c->mac_at_ms;
    }
    return d;
}

static bool is_due(const struct usernet *un, uint64_t at_ms)
{
    return at_ms && at_ms <= un->now_ms;
}

void un_tcp_expire(struct usernet *un)
{
    size_t i;

    for (i = 0; i < TCP_TABLE_SIZE; i++) {
        struct usernet_conn *c = un->conns[i];
        bool ask_mac;

        if (!c)
            continue;
        if (is_due(un, c->rto_at_ms))
            tcp_timeout(un, c);
        ask_mac = is_due(un, c->mac_at_ms);
        if (ask_mac)                    /* 还要不要再等，由接下来的 usernet_flush 决定 */
            c->mac_at_ms = 0;
        if ((ask_mac || is_due(un, c->probe_at_ms)) && !tcp_give_up(un, c))
            c->dirty = true;
        if (idle_deadline(c) > un->now_ms)
            continue;
        c->dirty = true;
        if (c->state == TCPS_TIME_WAIT && !c->stream) {
            tcp_set_state(un, c, TCPS_CLOSED);
        } else {
            un->counters[USERNET_TCP_EXPIRED]++;
            tcp_abort(un, c, c->state != TCPS_LISTEN && c->state != TCPS_SYN_SENT &&
                             c->state != TCPS_CLOSED);
        }
    }
}

void un_tcp_destroy(struct usernet *un)
{
    size_t i;

    for (i = 0; i < TCP_TABLE_SIZE; i++) {
        if (!un->conns[i])
            continue;
        /* 用 RST：没有传完的内容不能看起来像是传完了 */
        hang_up(un, un->conns[i], true);
        free_buffers(un->conns[i]);
        free(un->conns[i]);
        un->conns[i] = NULL;
    }
}

void un_tcp_report(const struct usernet *un, FILE *f)
{
    size_t i;

    for (i = 0; i < TCP_TABLE_SIZE; i++) {
        const struct usernet_conn *c = un->conns[i];

        if (!c)
            continue;
        fprintf(f, "tcp " IPV4_FMT ":%u %s " IPV4_FMT ":%u %s snd-wnd %u rcv-wnd %u cwnd %u "
                "unacked %u to-guest %u to-host %u\n", IPV4_ARG(c->guest), c->guest_port,
                c->inbound ? "<-" : "->", IPV4_ARG(c->peer), c->peer_port, tcp_state_name(c->state),
                c->snd_wnd, c->rcv_wnd, c->cc.cwnd, c->snd_nxt - c->snd_una, c->tx.len, c->rx.len);
    }
}
