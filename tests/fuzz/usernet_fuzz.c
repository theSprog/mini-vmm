/* tests/fuzz/usernet_fuzz.c — 用户态协议栈的 libFuzzer target
 *
 * 被测是 src/usernet/：guest 发来的每个字节都由它解析，里面有几层长度字段，DHCP 的选项还各有自
 * 己的长度，分片的次序和重叠、TCP 的序号和窗口也由 guest 决定。输入是一串帧，喂给同一个实例，所以
 * 地址表、租约、流、连接和拼到一半的包的状态也在变异范围内。host 的 socket 是替身，从外面来的数据
 * 报、差错消息和连接的变化也是输入的一部分。
 *
 * oracle 是 sanitizer 加几条接口契约，不需要知道每一帧该怎么处理：
 *   1. 任何输入都不得触发 ASan/UBSan 报告，必须有限时间内返回；
 *   2. 输出的每一帧都是 guest 会接受的：长度合法，源地址是协议栈的主机或者外面的主机，每一层的
 *      首部自洽，校验和都对，补齐的字节是 0，只有 DHCP 的回答和 ARP 请求可以广播。检查用这里自己
 *      的解析代码，不调用被测代码；
 *   3. 一次输入最多引出三个包（ARP 的回答或请求、正在等这个地址的包、对输入的回应），一个包的几个
 *      分片只算一个，不会被用来放大流量。之后 usernet_flush 发出的不算，那是连接上的数据；
 *   4. 交给 host 的数据报和连接只发往外面的主机、127.0.0.1（没有禁止的话）或 DNS 服务器；从转发的
 *      端口发出的，只发给联系过这个端口的人。开着的 socket 有上限，销毁之后一个不剩，转发的端口除外；
 *   5. TCP 两个方向的内容不多、不少、不乱：每个字节的值由它的位置决定（见 stream_byte），位置错一个
 *      就对不上。发给 guest 的段可以重复，但是不跳过、不超出 guest 给过的窗口；SACK 只报告确认号
 *      和窗口右边界之间的；通告过的窗口不收回（RFC 9293 3.8.6）。
 *
 * 输入格式：一条记录接一条记录，直到数据用完
 *   [0]      标志，见 enum
 *   [1..2]   内容的长度，小端，超过剩下的数据时取剩下的。最高位是 F_RELATIVE
 *   之后     内容。放进大小正好的堆内存，多读一个字节就会报告。通常是一帧；有 F_HOST 时是 host 的
 *            一个 socket 收到的东西，见 host_input
 *
 * 校验和是 fuzz 过不去的坎：随机改一个字节几乎总是先被它挡住。标志可以让 harness 在喂进去之前
 * 重新填好校验和，后面的代码才走得到；不修的那一半仍然覆盖校验和检查本身。TCP 的初始序号是同样的
 * 坎，F_RELATIVE 让首部和 SACK 里的序号、确认号从这条连接现在的位置算起。
 */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "usernet/tcp.h"

int vmm_log_level = -1;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    (void)level; (void)file; (void)line; (void)fmt;
}

enum {
    F_FIX_IP    = 1,            /* 填好 IPv4 首部的校验和 */
    F_FIX_UPPER = 2,            /* 填好 IPv4 里面的内容的校验和，不是 UDP 和 TCP 的都按 ICMP */
    F_REFUSE    = 4,            /* 输出的帧对方都收不下 */
    F_LATER     = 8,            /* 离上一帧过了这么久：一秒，加上下一位是一分钟 */
    F_MUCH      = 16,           /* 只有它时是 50 毫秒，一次往返 */
    F_HOST      = 32,           /* 内容来自外面，不是 guest 的帧 */
    F_NO_SOCKET = 64,           /* host 开不了 socket */
    F_SEND_FAIL = 128,          /* 发送或者开始连接失败，原因由内容的长度决定 */
    F_RELATIVE  = 0x8000,       /* 在长度字段里 */
};

/* 编译器会把各处的 trap 合并成一个，栈回溯里的行号不可信，所以自己说是哪个条件 */
#define ENSURE(cond)                                                        \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "ENSURE line %d: %s\n", __LINE__, #cond);       \
            __builtin_trap();                                               \
        }                                                                   \
    } while (0)

static const uint8_t gateway_mac[6] = { 0x52, 0x55, 10, 0, 2, 2 };
static const uint8_t gateway_ip[4] = { 10, 0, 2, 2 };
static const uint8_t everybody[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static unsigned outputs;
static unsigned flags;
static size_t input_len;
static struct usernet *un;
static bool host_loopback;

/* ------------------------------------------------------------------ */
/* 替身：host 的 socket                                                */
/* ------------------------------------------------------------------ */

#define MAX_SOCKETS   256
#define RESOLVER      0xcb007135u       /* 203.0.113.53 */
#define LOOPBACK      0x7f000001u
#define DHCP_PORT     67

struct usernet_socket {
    struct usernet_flow *flow;          /* NULL 表示没有打开 */
};

static struct usernet_socket sockets[MAX_SOCKETS];

/* 转发的端口，和联系过它们的人。记不下的那些就不检查了 */
#define NR_FORWARDS   2
#define MAX_CLIENTS   512
static struct usernet_socket forwards[NR_FORWARDS];
static struct {
    const struct usernet_socket *s;
    uint32_t addr;
    uint16_t port;
} clients[MAX_CLIENTS];
static unsigned nr_clients;

static bool is_client(const struct usernet_socket *s, uint32_t addr, uint16_t port)
{
    unsigned i;

    for (i = 0; i < nr_clients && i < MAX_CLIENTS; i++)
        if (clients[i].s == s && clients[i].addr == addr && clients[i].port == port)
            return true;
    return nr_clients > MAX_CLIENTS;
}

static bool is_forward(const struct usernet_socket *s)
{
    return s >= forwards && s < forwards + NR_FORWARDS;
}

static uint8_t stream_byte(uint32_t pos)
{
    return (uint8_t)(pos * 0x9e3779b1u >> 24);
}

/* 外面的一个单播地址 */
static bool is_outside(uint32_t ip)
{
    return ip >> 8 != 0x0a0002 && ip >> 24 != 0 && ip >> 24 != 127 && ip >> 28 < 14;
}

static struct usernet_socket *fake_open(void *opaque, int protocol, struct usernet_flow *flow)
{
    size_t i;

    (void)opaque;
    ENSURE((protocol == 1 || protocol == 17) && flow);
    if (flags & F_NO_SOCKET)
        return NULL;
    for (i = 0; i < MAX_SOCKETS && sockets[i].flow; i++)
        ;
    ENSURE(i < MAX_SOCKETS);
    sockets[i].flow = flow;
    return &sockets[i];
}

static int fake_send(struct usernet_socket *s, const struct usernet_dgram *d, uint16_t *mtu)
{
    static const int errors[] = { -EMSGSIZE, -ENETUNREACH, -EHOSTUNREACH, -EPERM, -EAGAIN };
    const volatile uint8_t *data = d->data;

    ENSURE(d->ttl >= 1 && d->len <= 65515);
    if (is_forward(s))
        ENSURE(is_client(s, d->addr, d->port));
    else
        ENSURE(s->flow && (is_outside(d->addr) || (host_loopback && d->addr == LOOPBACK)));
    if (d->len)                         /* 两端都读得到 */
        (void)(data[0] + data[d->len - 1]);
    *mtu = 1300;
    return flags & F_SEND_FAIL ? errors[input_len % 5] : 0;
}

static void fake_close(struct usernet_socket *s)
{
    ENSURE(!is_forward(s));
    ENSURE(s->flow);
    s->flow = NULL;
}

/* 一条连接在 host 那一侧的 socket */
struct usernet_stream {
    struct usernet_conn *conn;          /* NULL 表示没有打开 */
    bool     connected, broken, eof, shut;
    bool     inbound;                   /* 外面连进来的，还没有写过东西 */
    uint32_t readable, writable;        /* 还能读、写多少字节 */
    uint32_t nr_read;
    uint32_t next_seq;                  /* 下一个写进来的字节在 guest 那里的序号 */
    uint8_t  key[12];                   /* 同 tcp_model */
    uint8_t  guest_shift;               /* guest 的 SYN 里的窗口移位 */
};

static struct usernet_stream streams[MAX_SOCKETS];
/* guest 正在发的这个 SYN：它的序号，它属于哪条连接，窗口的移位 */
static uint32_t syn_seq;
static uint8_t syn_key[12], syn_shift;
/* guest 用分片发过 TCP：内容不是 stream_byte 填的，写给 host 的就不检查了 */
static bool tcp_in_fragments;

static void forget_model(const uint8_t key[12]);

static struct usernet_stream *fake_connect(void *opaque, uint32_t addr, uint16_t port,
                                           struct usernet_conn *c, int *err)
{
    static const int errors[] = { -ECONNREFUSED, -ENETUNREACH, -EHOSTUNREACH, -EACCES, -EMFILE };
    size_t i;

    (void)opaque; (void)port;
    ENSURE(c && (addr == RESOLVER || is_outside(addr) || (host_loopback && addr == LOOPBACK)));
    if (flags & F_SEND_FAIL) {
        *err = errors[input_len % 5];
        return NULL;
    }
    for (i = 0; i < MAX_SOCKETS && streams[i].conn; i++)
        ;
    ENSURE(i < MAX_SOCKETS);
    streams[i] = (struct usernet_stream){
        .conn = c, .next_seq = syn_seq + 1, .guest_shift = syn_shift,
    };
    memcpy(streams[i].key, syn_key, 12);
    forget_model(syn_key);
    return &streams[i];
}

static ssize_t fake_read(struct usernet_stream *s, const struct iovec *iov, int n)
{
    size_t total = 0, i;
    int k;

    ENSURE(s->conn && s->connected);
    if (s->broken)
        return -ECONNRESET;
    for (k = 0; k < n; k++)
        for (i = 0; i < iov[k].iov_len && s->readable; i++, total++, s->readable--)
            ((uint8_t *)iov[k].iov_base)[i] = stream_byte(s->nr_read++);
    if (total)
        return (ssize_t)total;
    return s->eof ? 0 : -EAGAIN;
}

static ssize_t fake_write(struct usernet_stream *s, const struct iovec *iov, int n)
{
    size_t total = 0, i;
    int k;

    ENSURE(s->conn && s->connected && !s->shut);
    if (s->broken)
        return -EPIPE;
    if (s->inbound) {                   /* guest 的初始序号到这时才定下来 */
        s->next_seq = s->conn->irs + 1;
        s->inbound = false;
    }
    for (k = 0; k < n; k++)
        for (i = 0; i < iov[k].iov_len && s->writable; i++, total++, s->writable--) {
            uint8_t want = stream_byte(s->next_seq++);

            ENSURE(((const uint8_t *)iov[k].iov_base)[i] == want || tcp_in_fragments);
        }
    return total ? (ssize_t)total : -EAGAIN;
}

static void fake_shutdown(struct usernet_stream *s)
{
    ENSURE(s->conn && s->connected && !s->shut);
    s->shut = true;
}

static void fake_hangup(struct usernet_stream *s, bool reset)
{
    (void)reset;
    ENSURE(s->conn);
    s->conn = NULL;
}

static uint32_t fake_resolver(void *opaque)
{
    (void)opaque;
    return RESOLVER;
}

/* ------------------------------------------------------------------ */
/* 检查输出                                                            */
/* ------------------------------------------------------------------ */

static unsigned rd16(const uint8_t *p)
{
    return (unsigned)p[0] << 8 | p[1];
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)rd16(p) << 16 | rd16(p + 2);
}

static uint16_t sum16_from(uint64_t sum, const uint8_t *p, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++)
        sum += i & 1 ? p[i] : (uint64_t)p[i] << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static uint16_t sum16(const uint8_t *p, size_t len)
{
    return sum16_from(0, p, len);
}

/* ip 是没有选项的 IPv4 首部，p 是里面的 UDP 包或 TCP 段，连同伪首部一起算 */
static uint16_t sum_pseudo(const uint8_t *ip, const uint8_t *p, size_t len)
{
    return sum16_from((uint16_t)~sum16_from(ip[9] + len, ip + 12, 8), p, len);
}

/* 协议栈的主机的两个地址 */
static bool is_local(const uint8_t *ip)
{
    return !memcmp(ip, gateway_ip, 3) && (ip[3] == 2 || ip[3] == 3);
}

/* 10.0.2.x，不是协议栈的、网络或广播地址；allow_none 时 0.0.0.0 也行 */
static void check_peer(const uint8_t *ip, bool allow_none)
{
    static const uint8_t none[4];

    if (allow_none && !memcmp(ip, none, 4))
        return;
    ENSURE(!memcmp(ip, gateway_ip, 3) && ip[3] != 0 && ip[3] != 2 && ip[3] != 3 && ip[3] != 255);
}

static void check_zero(const uint8_t *p, const uint8_t *end)
{
    for (; p < end; p++)
        ENSURE(*p == 0);
}

/* DHCP 服务器的回答。p 是 UDP 包，broadcast 表示它是广播 */
static void check_dhcp(const uint8_t *ip, const uint8_t *p, size_t len, bool broadcast)
{
    const uint8_t *m = p + 8, *end = p + len, *opt;
    uint8_t type = 0;

    ENSURE(rd16(p) == 67 && rd16(p + 2) == 68 && len >= 308 && rd16(p + 4) == len);
    ENSURE(rd16(p + 6) != 0 && sum_pseudo(ip, p, len) == 0);
    ENSURE(!memcmp(ip + 12, gateway_ip, 4) && m[0] == 2);
    for (opt = m + 240; *opt != 255; opt += 2 + opt[1]) {
        ENSURE(opt + 2 < end && opt + 2 + opt[1] < end);
        if (opt[0] == 53)
            type = opt[2];
    }
    ENSURE(type == 2 || type == 5 || (type == 6 && broadcast));
    if (m[16])                      /* 给了一个地址，一定在池里 */
        ENSURE(!memcmp(m + 16, gateway_ip, 3) && m[19] >= 15 && m[19] < 31);
}

static void check_icmp(const uint8_t *ip, const uint8_t *p, size_t len)
{
    ENSURE(len >= 8 && sum16(p, len) == 0);
    if (p[0] == 0) {
        ENSURE(p[1] == 0);
        return;
    }
    /* 差错消息，带回的包是 guest 自己发的 */
    ENSURE((p[0] == 3 || p[0] == 11 || p[0] == 12) && len >= 28 && len <= 556);
    ENSURE(p[8] >> 4 == 4 && !memcmp(p + 8 + 12, ip + 16, 4));
}

/* 从双方的段里看到的一条连接 */
struct tcp_model {
    uint8_t  key[12];                   /* 协议栈的地址、guest 的地址、两个端口 */
    bool     used;
    bool     synced;                    /* 协议栈确认过 guest 的 SYN，确认号和窗口有意义 */
    uint32_t iss, next;                 /* 协议栈的初始序号，下一个新的字节的序号 */
    uint32_t acked, edge;               /* 它的确认号，窗口的右边界 */
    uint32_t guest_edge;                /* guest 给过的窗口最远到哪里 */
    uint8_t  shift, guest_shift;
};

static struct tcp_model models[MAX_SOCKETS];
static unsigned nr_models;

static struct tcp_model *find_model(const uint8_t key[12])
{
    size_t i;

    for (i = 0; i < MAX_SOCKETS; i++)
        if (models[i].used && !memcmp(models[i].key, key, 12))
            return &models[i];
    return NULL;
}

/* 同样的地址和端口上开始了新的一条连接 */
static void forget_model(const uint8_t key[12])
{
    struct tcp_model *m = find_model(key);

    if (m)
        m->used = false;
}

/* 段的第一个种类为 kind、长度为 len（0 表示不限）的选项，没有就是 NULL */
static uint8_t *find_option(uint8_t *p, size_t hdr, uint8_t kind, uint8_t len)
{
    size_t i;

    for (i = 20; i < hdr && p[i]; i += p[i] == 1 ? 1 : p[i + 1]) {
        if (p[i] == 1)
            continue;
        if (i + 1 >= hdr || p[i + 1] < 2 || i + p[i + 1] > hdr)
            return NULL;
        if (p[i] == kind && (!len || p[i + 1] == len))
            return p + i;
    }
    return NULL;
}

/* 协议栈在这条连接上收窗口时的移位 */
static uint8_t rcv_shift(const uint8_t key[12])
{
    size_t i;

    for (i = 0; i < TCP_TABLE_SIZE; i++) {
        const struct usernet_conn *c = un->conns[i];

        if (c && c->peer == rd32(key) && c->guest == rd32(key + 4) && c->peer_port == rd16(key + 8) &&
            c->guest_port == rd16(key + 10))
            return c->rcv_shift;
    }
    ENSURE(!"a segment of no connection");
    return 0;
}

/* 协议栈的 SYN：外面来的一条新的连接，或者重发的 */
static void check_syn(const uint8_t key[12], uint8_t *p, size_t hdr, size_t len)
{
    struct tcp_model *m = find_model(key);
    const uint8_t *scale = find_option(p, hdr, 3, 3);

    ENSURE(len == hdr && hdr == 44 && p[20] == 2 && p[21] == 4 && rd16(p + 22) == 1460);
    ENSURE(scale && scale[2] == TCP_WND_SHIFT && find_option(p, hdr, 4, 2) && !rd32(p + 8));
    if ((m && !m->synced && m->iss == rd32(p + 4)) || (flags & F_REFUSE))
        return;
    if (!m)
        m = &models[nr_models++ % MAX_SOCKETS];
    *m = (struct tcp_model){
        .used = true, .iss = rd32(p + 4), .next = rd32(p + 4) + 1, .guest_edge = rd32(p + 4) + 1,
    };
    memcpy(m->key, key, 12);
}

/* SYN,ACK：一条新的连接，或者重发的。装不下时最早的让位，它之后的段就不检查了 */
static void check_syn_ack(const uint8_t key[12], uint8_t *p, size_t hdr, size_t len)
{
    struct tcp_model *m = find_model(key);
    const uint8_t *scale = find_option(p, hdr, 3, 3);

    ENSURE(len == hdr && hdr >= 24 && p[20] == 2 && p[21] == 4 && rd16(p + 22) == 1460);
    if (m && !m->synced && m->iss == rd32(p + 4)) {     /* 两边同时打开 */
        m->synced = true;
        m->acked = rd32(p + 8);
        m->edge = m->acked + rd16(p + 14);
        m->shift = scale ? scale[2] : 0;
        return;
    }
    if (m && m->iss == rd32(p + 4) && m->acked == rd32(p + 8))
        return;
    if (flags & F_REFUSE)
        return;
    if (!m)
        m = &models[nr_models++ % MAX_SOCKETS];
    *m = (struct tcp_model){
        .used = true, .synced = true, .iss = rd32(p + 4), .next = rd32(p + 4) + 1,
        .acked = rd32(p + 8), .edge = rd32(p + 8) + rd16(p + 14),
        .guest_edge = rd32(p + 4) + 1,
        .shift = scale ? scale[2] : 0,
    };
    for (size_t i = 0; scale && i < MAX_SOCKETS; i++)
        if (streams[i].conn && !memcmp(streams[i].key, key, 12))
            m->guest_shift = streams[i].guest_shift;
    memcpy(m->key, key, 12);
}

/* 报告的每一段都是收下了、但是前面还有缺口的 */
static void check_sack(uint8_t *p, size_t hdr, uint32_t ack, uint32_t edge)
{
    const uint8_t *o = find_option(p, hdr, 5, 0);
    size_t i;

    ENSURE(!o || (o[1] > 2 && o[1] % 8 == 2));
    for (i = 2; o && i < o[1]; i += 8) {
        uint32_t start = rd32(o + i) - ack, end = rd32(o + i + 4) - ack;

        ENSURE(0 < start && start < end && end <= edge - ack);
    }
}

static void check_tcp(const uint8_t *ip, uint8_t *p, size_t len)
{
    size_t hdr = (p[12] >> 4) * 4u, i;
    uint32_t seq = rd32(p + 4), edge, end;
    struct tcp_model *m;
    uint8_t key[12];

    ENSURE(len >= 20 && hdr >= 20 && hdr <= len && sum_pseudo(ip, p, len) == 0);
    memcpy(key, ip + 12, 8);
    memcpy(key + 8, p, 4);
    m = find_model(key);
    if (p[13] & 4) {                    /* RST */
        ENSURE(!(p[13] & 3) && len == hdr);
        if (m && !(flags & F_REFUSE))
            m->used = false;
        return;
    }
    if (p[13] == 2) {
        check_syn(key, p, hdr, len);
        return;
    }
    ENSURE(p[13] & 16);
    if (p[13] & 2) {
        check_syn_ack(key, p, hdr, len);
        return;
    }
    if (!m || tcp_in_fragments)
        return;
    if (!m->synced) {
        m->synced = true;
        m->shift = rcv_shift(key);
        m->acked = rd32(p + 8);
        m->edge = m->acked + ((uint32_t)rd16(p + 14) << m->shift);
    }
    end = seq + (uint32_t)(len - hdr) + (p[13] & 1);
    ENSURE((int32_t)(seq - m->iss) >= 0 && (int32_t)(m->next - seq) >= 0);
    ENSURE(end == seq || (int32_t)(m->guest_edge - end) >= 0);
    for (i = hdr; i < len; i++)
        ENSURE(p[i] == stream_byte(seq + (uint32_t)(i - hdr) - m->iss - 1));
    edge = rd32(p + 8) + ((uint32_t)rd16(p + 14) << m->shift);
    ENSURE((int32_t)(rd32(p + 8) - m->acked) >= 0);
    /* 首部里的窗口以 2^shift 字节为单位，去掉的零头会让右边界看上去退回一点（RFC 7323 2.4） */
    ENSURE((int32_t)(edge - m->edge) > -(1 << m->shift));
    check_sack(p, hdr, rd32(p + 8), edge + (1u << m->shift));
    if (flags & F_REFUSE)
        return;
    if ((int32_t)(end - m->next) > 0)
        m->next = end;
    m->acked = rd32(p + 8);
    m->edge = edge;
}

/* 分片单独看不出上层对不对，只检查它的位置。返回是不是一个包的第一片 */
static bool check_fragment(const uint8_t *ip, size_t len)
{
    size_t off = (rd16(ip + 6) & 0x1fff) * 8u;
    bool more = ip[6] & 0x20;

    ENSURE(!(ip[6] & 0xc0) && len > 0 && off + len <= 65515 && (!more || len % 8 == 0));
    return off == 0;
}

static void check_upper(const uint8_t *ip, uint8_t *p, size_t len, bool broadcast)
{
    if (ip[9] == 1) {
        check_icmp(ip, p, len);
    } else if (ip[9] == 6) {
        ENSURE(!broadcast);
        check_tcp(ip, p, len);
    } else if (ip[9] == 17 && !memcmp(ip + 12, gateway_ip, 4) && rd16(p) == DHCP_PORT) {
        check_dhcp(ip, p, len, broadcast);
    } else {
        ENSURE(ip[9] == 17 && !broadcast && len >= 8 && rd16(p + 4) == len);
        ENSURE(rd16(p + 6) != 0 && sum_pseudo(ip, p, len) == 0);
    }
}

static bool check_output(void *opaque, const uint8_t *f, size_t len)
{
    uint8_t copy[USERNET_FRAME_MAX], *p = copy;
    size_t total;

    (void)opaque;
    ENSURE(len >= 60 && len <= USERNET_FRAME_MAX);
    memcpy(copy, f + 14, len - 14);
    ENSURE(!memcmp(f + 6, gateway_mac, 6));
    if (rd16(f + 12) == ETH_P_ARP) {
        static const uint8_t fixed[6] = { 0, 1, 8, 0, 6, 4 };

        ENSURE(!memcmp(p, fixed, 6) && (rd16(p + 6) == 1 || rd16(p + 6) == 2));
        outputs++;
        ENSURE(!memcmp(p + 8, gateway_mac, 6) && is_local(p + 14));
        /* 问的时候广播，答的时候只给问的人 */
        ENSURE((f[0] & 1) == (rd16(p + 6) == 1));
        check_peer(p + 24, rd16(p + 6) == 2);
        check_zero(p + 28, p + len - 14);
        return !(flags & F_REFUSE);
    }
    ENSURE(rd16(f + 12) == ETH_P_IP);
    total = rd16(p + 2);
    ENSURE(p[0] == 0x45 && total > 20 && total <= len - 14);
    ENSURE(sum16(p, 20) == 0 && p[8] > 0 && (p[9] == 1 || p[9] == 6 || p[9] == 17));
    ENSURE(is_local(p + 12) || is_outside((uint32_t)rd16(p + 12) << 16 | rd16(p + 14)));
    if (f[0] & 1)
        ENSURE(p[9] == 17 && !memcmp(f, everybody, 6) && !memcmp(p + 16, everybody, 4));
    else
        check_peer(p + 16, false);
    if (rd16(p + 6) & 0x3fff) {
        ENSURE(p[9] != 6);
        outputs += check_fragment(p, total - 20);
    } else {
        outputs++;
        check_upper(p, p + 20, total - 20, f[0] & 1);
    }
    check_zero(p + total, p + len - 14);
    ENSURE(len == 60 || total == len - 14);
    return !(flags & F_REFUSE);
}

/* ------------------------------------------------------------------ */
/* 输入                                                                */
/* ------------------------------------------------------------------ */

static void put_sum(uint8_t *field, uint16_t sum)
{
    field[0] = (uint8_t)(sum >> 8);
    field[1] = (uint8_t)sum;
}

static void add32(uint8_t *field, uint32_t n)
{
    n += rd32(field);
    field[0] = (uint8_t)(n >> 24);
    field[1] = (uint8_t)(n >> 16);
    field[2] = (uint8_t)(n >> 8);
    field[3] = (uint8_t)n;
}

/* guest 给了窗口。它的段不一定会被接受，所以这是上限 */
static void widen_window(struct tcp_model *m, const uint8_t *p)
{
    /* SYN 里的不移位 */
    unsigned shift = p[13] & 2 ? 0 : m->guest_shift;
    uint32_t ack = rd32(p + 8), edge = ack + ((uint32_t)rd16(p + 14) << shift);

    if ((p[13] & 16) && ack - m->iss <= m->next - m->iss && (int32_t)(edge - m->guest_edge) > 0)
        m->guest_edge = edge;
}

/* 把 guest 的一个段变成它此刻真的可能发出的：序号按 F_RELATIVE 换算，内容按位置填好 */
static void fix_tcp(const uint8_t *ip, uint8_t *p, size_t len)
{
    size_t hdr = (p[12] >> 4) * 4u, i;
    struct tcp_model *m;
    uint8_t *o;

    if (hdr < 20 || hdr > len)
        return;
    memcpy(syn_key, ip + 16, 4);
    memcpy(syn_key + 4, ip + 12, 4);
    memcpy(syn_key + 8, p + 2, 2);
    memcpy(syn_key + 10, p, 2);
    o = find_option(p, hdr, 3, 3);
    syn_shift = !o ? 0 : o[2] > 14 ? 14 : o[2];
    m = find_model(syn_key);
    /* 协议栈接受了哪一个 SYN 不知道，取最大的 */
    if (m && !m->synced && (p[13] & 2) && syn_shift > m->guest_shift)
        m->guest_shift = syn_shift;
    if (m && (flags & F_RELATIVE)) {
        add32(p + 4, m->acked);
        add32(p + 8, m->next);
        o = find_option(p, hdr, 5, 0);
        for (i = 2; o && i + 4 <= o[1]; i += 4)
            add32(o + i, m->next);
    }
    if (m)
        widen_window(m, p);
    syn_seq = rd32(p + 4);
    /* SYN 自己占一个序号，内容排在它后面 */
    for (i = hdr; i < len; i++)
        p[i] = stream_byte(syn_seq + (p[13] >> 1 & 1) + (uint32_t)(i - hdr));
}

/* 首部说自己有多长就算多长，但不超出这一帧 */
static void fix_checksums(uint8_t *f, size_t len)
{
    size_t hdr, total, n;
    uint8_t *p;

    if (len < 14 + 20)
        return;
    hdr = (f[14] & 15) * 4u;
    total = rd16(f + 16);
    if (hdr < 20 || total < hdr || total > len - 14)
        return;
    p = f + 14 + hdr;
    n = total - hdr;
    if (f[14 + 9] == 6 && (rd16(f + 14 + 6) & 0x3fff))
        tcp_in_fragments = true;
    else if (f[14 + 9] == 6 && n >= 20)
        fix_tcp(f + 14, p, n);
    if ((flags & F_FIX_UPPER) && f[14 + 9] == 17 && n >= 8) {
        /* 长度字段对不上的包到不了校验和那一步 */
        if (rd16(p + 4) >= 8 && rd16(p + 4) < n)
            n = rd16(p + 4);
        put_sum(p + 6, 0);
        put_sum(p + 6, sum_pseudo(f + 14, p, n));
    } else if ((flags & F_FIX_UPPER) && f[14 + 9] == 6 && n >= 20) {
        put_sum(p + 16, 0);
        put_sum(p + 16, sum_pseudo(f + 14, p, n));
    } else if ((flags & F_FIX_UPPER) && n >= 4) {
        put_sum(p + 2, 0);
        put_sum(p + 2, sum16(p, n));
    }
    if (flags & F_FIX_IP) {
        put_sum(f + 14 + 10, 0);
        put_sum(f + 14 + 10, sum16(f + 14, hdr));
    }
}

enum {
    S_CONNECTED = 0x80, S_FAILED, S_READABLE, S_WRITABLE, S_EOF, S_BROKEN,
    /* 以下不属于哪个流 socket，见 outside_event */
    S_ACCEPT, S_FORWARD, S_FORWARD_ERROR, S_FORWARD_CLOSED, S_LOOPBACK, S_REPORT,
};

/* 一个流 socket 的变化：[0] 哪个，[1] 是上面的一种，[2..3] 多少字节，或者是哪一种错误 */
static void stream_event(const uint8_t *p)
{
    static const int errors[] = { -ECONNREFUSED, -ENETUNREACH, -EHOSTUNREACH, -ETIMEDOUT, -EPERM };
    struct usernet_stream *s = &streams[p[0]];

    if (!s->conn || s->connected != (p[1] != S_CONNECTED && p[1] != S_FAILED))
        return;
    switch (p[1]) {
    case S_CONNECTED:
        s->connected = true;
        s->readable = s->writable = rd16(p + 2);
        usernet_conn_connected(un, s->conn, 0);
        return;
    case S_FAILED:
        usernet_conn_connected(un, s->conn, errors[p[2] % 5]);
        return;
    case S_READABLE:
        s->readable += s->eof ? 0 : rd16(p + 2);
        break;
    case S_WRITABLE:
        s->writable += rd16(p + 2);
        break;
    case S_EOF:
        s->eof = true;
        break;
    case S_BROKEN:
        s->broken = true;
        break;
    }
    usernet_conn_ready(un, s->conn);
}

/* 外面的 from:port 连上了转发的端口，通向 guest_port */
static void accept_event(uint32_t guest, uint32_t from, uint16_t port, uint16_t guest_port)
{
    struct usernet_stream *s = streams;
    uint32_t at[2];
    uint16_t ports[2];

    while (s < streams + MAX_SOCKETS && s->conn)
        s++;
    if (s == streams + MAX_SOCKETS)
        return;
    *s = (struct usernet_stream){ .connected = true, .inbound = true };
    s->conn = usernet_conn_accept(un, s, from, port, guest, guest_port);
    if (!s->conn)
        return;
    ENSURE(s->conn->peer == UN_GATEWAY || s->conn->peer == from);
    at[0] = __builtin_bswap32(s->conn->peer);
    at[1] = __builtin_bswap32(guest);
    ports[0] = __builtin_bswap16(s->conn->peer_port);
    ports[1] = __builtin_bswap16(guest_port);
    memcpy(s->key, at, 8);
    memcpy(s->key + 8, ports, 4);
    forget_model(s->key);
}

static void report_event(void)
{
    char *text = NULL, *line;
    size_t len;
    FILE *f = open_memstream(&text, &len);

    ENSURE(f);
    usernet_report(un, f);
    ENSURE(fclose(f) == 0);
    for (line = strtok(text, "\n"); line; line = strtok(NULL, "\n"))
        ENSURE(!strncmp(line, "tcp 10.0.2.", 11) || !strncmp(line, "udp 10.0.2.", 11) ||
               !strncmp(line, "icmp 10.0.2.", 12));
    free(text);
}

/* 和转发有关的：[0] 哪个转发的端口，[2] guest 的地址的最后一个字节，[3..6] 外面的地址，[7..8] 端口，
 * [9..10] guest 的端口，之后同 host_input */
static void outside_event(const uint8_t *p, const struct usernet_dgram *d)
{
    struct usernet_socket *s = &forwards[p[0] % NR_FORWARDS];
    uint32_t guest = UN_NET | p[2];

    switch (p[1]) {
    case S_FORWARD_ERROR:
        usernet_forward_error(un, s, &(struct usernet_error){
            .type = 3, .code = 3, .about = *d, .reporter = d->addr });
        return;
    case S_FORWARD_CLOSED:
        usernet_forward_closed(un, s);
        return;
    case S_LOOPBACK:
        host_loopback = p[2] & 1;
        usernet_set_host_loopback(un, host_loopback);
        return;
    case S_REPORT:
        report_event();
        return;
    }
    /* 规则里只会有 guest 的地址和不为 0 的端口 */
    if (!usernet_is_guest(guest) || !rd16(p + 9) || !d->port)
        return;
    if (p[1] == S_ACCEPT) {
        accept_event(guest, d->addr, d->port, rd16(p + 9));
        return;
    }
    if (nr_clients < MAX_CLIENTS) {
        clients[nr_clients].s = s;
        clients[nr_clients].addr = d->addr;
        clients[nr_clients].port = d->port;
    }
    nr_clients += nr_clients <= MAX_CLIENTS;
    usernet_forward_input(un, s, guest, rd16(p + 9), d);
}

/* 一个 socket 收到的东西：[0] 哪个 socket，[1] 是 0 表示数据报，否则是差错的 ICMP 类型，[2] 代码，
 * [3..6] 地址，[7..8] 端口，[9..12] 报告差错的人，之后是数据。[1] 从 S_CONNECTED 起是别的事件 */
static void host_input(const uint8_t *p, size_t len)
{
    struct usernet_socket *s;
    struct usernet_dgram d;
    uint8_t *mem;

    if (len >= 4 && p[1] >= S_CONNECTED && p[1] <= S_BROKEN) {
        stream_event(p);
        return;
    }
    if (len < 13 || p[1] > S_REPORT || (p[1] < S_CONNECTED && !sockets[p[0]].flow))
        return;
    /* 它会变成 10.0.2.2 的 67 端口发来的，检查输出时和 DHCP 服务器分不开 */
    if (!is_outside(rd32(p + 3)) && rd16(p + 7) == DHCP_PORT)
        return;
    s = &sockets[p[0]];
    d = (struct usernet_dgram){
        .addr = (uint32_t)rd16(p + 3) << 16 | rd16(p + 5),
        .port = (uint16_t)rd16(p + 7),
        .len = len - 13,
    };
    mem = malloc(d.len ? d.len : 1);
    ENSURE(mem);
    memcpy(mem, p + 13, d.len);
    d.data = mem;
    if (p[1] >= S_CONNECTED) {
        outside_event(p, &d);
    } else if (!p[1]) {
        usernet_flow_input(un, s->flow, &d);
    } else {
        struct usernet_error e = {
            .type = p[1], .code = p[2], .mtu = 1400, .about = d,
            .reporter = (uint32_t)rd16(p + 9) << 16 | rd16(p + 11),
        };

        usernet_flow_error(un, s->flow, &e);
    }
    free(mem);
}

static void guest_input(const uint8_t *data, size_t len)
{
    uint8_t *mem = malloc(USERNET_FRAME_ALIGN + len);

    ENSURE(mem);
    memcpy(mem + USERNET_FRAME_ALIGN, data, len);
    fix_checksums(mem + USERNET_FRAME_ALIGN, len);
    usernet_input(un, mem + USERNET_FRAME_ALIGN, len);
    free(mem);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static const struct usernet_ops ops = {
        .output = check_output,
        .open = fake_open, .send = fake_send, .close = fake_close,
        .connect = fake_connect, .read = fake_read, .write = fake_write,
        .shutdown = fake_shutdown, .hangup = fake_hangup,
        .resolver = fake_resolver,
    };
    uint64_t now = 1;
    size_t i;

    un = usernet_create("fuzz", &ops, NULL);
    ENSURE(un);
    host_loopback = true;
    nr_clients = 0;
    memset(models, 0, sizeof(models));
    nr_models = 0;
    tcp_in_fragments = false;
    while (size >= 3) {
        flags = data[0];
        input_len = data[1] | (size_t)data[2] << 8;
        flags |= input_len & F_RELATIVE;
        input_len &= F_RELATIVE - 1;
        data += 3; size -= 3;
        if (input_len > size)
            input_len = size;
        if (flags & F_LATER)
            now += flags & F_MUCH ? 60000 : 1000;
        else if (flags & F_MUCH)
            now += 50;
        usernet_set_time(un, now);
        usernet_expire(un);
        ENSURE(usernet_deadline(un) > now);
        outputs = 0;
        if (flags & F_HOST)
            host_input(data, input_len);
        else
            guest_input(data, input_len);
        ENSURE(outputs <= 3);
        usernet_flush(un);
        data += input_len; size -= input_len;
    }
    usernet_destroy(un);
    for (i = 0; i < MAX_SOCKETS; i++)
        ENSURE(!sockets[i].flow && !streams[i].conn);
    return 0;
}
