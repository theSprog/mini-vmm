/* tests/fuzz/usernet_fuzz.c — 用户态协议栈的 libFuzzer target
 *
 * 被测是 src/usernet/：guest 发来的每个字节都由它解析，里面有几层长度字段，DHCP 的选项还各有自
 * 己的长度，分片的次序和重叠也由 guest 决定。输入是一串帧，喂给同一个实例，所以地址表、租约、
 * 流和拼到一半的包的状态也在变异范围内。host 的 socket 是替身，从外面来的数据报和差错消息也是
 * 输入的一部分。
 *
 * oracle 是 sanitizer 加几条接口契约，不需要知道每一帧该怎么处理：
 *   1. 任何输入都不得触发 ASan/UBSan 报告，必须有限时间内返回；
 *   2. 输出的每一帧都是 guest 会接受的：长度合法，源地址是协议栈的主机或者外面的主机，每一层的
 *      首部自洽，校验和都对，补齐的字节是 0，只有 DHCP 的回答和 ARP 请求可以广播。检查用这里自己
 *      的解析代码，不调用被测代码；
 *   3. 一次输入最多引出三个包（ARP 的回答或请求、正在等这个地址的包、对输入的回应），一个包的几个
 *      分片只算一个，不会被用来放大流量；
 *   4. 交给 host 的数据报只发往外面的主机、127.0.0.1 或 DNS 服务器，开着的 socket 有上限，销毁
 *      之后一个不剩。
 *
 * 输入格式：一条记录接一条记录，直到数据用完
 *   [0]      标志，见 enum
 *   [1..2]   内容的长度，小端，超过剩下的数据时取剩下的
 *   之后     内容。放进大小正好的堆内存，多读一个字节就会报告。通常是一帧；有 F_HOST 时是 host 的
 *            一个 socket 收到的东西，见 host_input
 *
 * 校验和是 fuzz 过不去的坎：随机改一个字节几乎总是先被它挡住。标志可以让 harness 在喂进去之前
 * 重新填好校验和，后面的代码才走得到；不修的那一半仍然覆盖校验和检查本身。
 */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "usernet/usernet.h"

int vmm_log_level = -1;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    (void)level; (void)file; (void)line; (void)fmt;
}

enum {
    F_FIX_IP    = 1,            /* 填好 IPv4 首部的校验和 */
    F_FIX_UPPER = 2,            /* 填好 IPv4 里面的内容的校验和，协议是 UDP 时按 UDP，否则按 ICMP */
    F_REFUSE    = 4,            /* 输出的帧对方都收不下 */
    F_LATER     = 8,            /* 离上一帧过了这么久：一秒，或者（加上下一位）一分钟 */
    F_MUCH      = 16,
    F_HOST      = 32,           /* 内容来自外面，不是 guest 的帧 */
    F_NO_SOCKET = 64,           /* host 开不了 socket */
    F_SEND_FAIL = 128,          /* 发送失败，原因由内容的长度决定 */
};

#define ENSURE(cond)  do { if (!(cond)) __builtin_trap(); } while (0)

static const uint8_t gateway_mac[6] = { 0x52, 0x55, 10, 0, 2, 2 };
static const uint8_t gateway_ip[4] = { 10, 0, 2, 2 };
static const uint8_t everybody[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static unsigned outputs;
static uint8_t flags;
static size_t input_len;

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

    ENSURE(s->flow && d->ttl >= 1 && d->len <= 65515);
    ENSURE(d->addr == LOOPBACK || is_outside(d->addr));
    if (d->len)                         /* 两端都读得到 */
        (void)(data[0] + data[d->len - 1]);
    *mtu = 1300;
    return flags & F_SEND_FAIL ? errors[input_len % 5] : 0;
}

static void fake_close(struct usernet_socket *s)
{
    ENSURE(s->flow);
    s->flow = NULL;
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

/* ip 是没有选项的 IPv4 首部，p 是里面的 UDP 包，连同伪首部一起算 */
static uint16_t sum_udp(const uint8_t *ip, const uint8_t *p, size_t len)
{
    return sum16_from((uint16_t)~sum16_from(17 + len, ip + 12, 8), p, len);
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
    ENSURE(rd16(p + 6) != 0 && sum_udp(ip, p, len) == 0);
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

/* 分片单独看不出上层对不对，只检查它的位置。返回是不是一个包的第一片 */
static bool check_fragment(const uint8_t *ip, size_t len)
{
    size_t off = (rd16(ip + 6) & 0x1fff) * 8u;
    bool more = ip[6] & 0x20;

    ENSURE(!(ip[6] & 0xc0) && len > 0 && off + len <= 65515 && (!more || len % 8 == 0));
    return off == 0;
}

static void check_upper(const uint8_t *ip, const uint8_t *p, size_t len, bool broadcast)
{
    if (ip[9] == 1) {
        check_icmp(ip, p, len);
    } else if (ip[9] == 17 && !memcmp(ip + 12, gateway_ip, 4) && rd16(p) == DHCP_PORT) {
        check_dhcp(ip, p, len, broadcast);
    } else {
        ENSURE(ip[9] == 17 && !broadcast && len >= 8 && rd16(p + 4) == len);
        ENSURE(rd16(p + 6) != 0 && sum_udp(ip, p, len) == 0);
    }
}

static bool check_output(void *opaque, const uint8_t *f, size_t len)
{
    const uint8_t *p = f + 14;
    size_t total;

    (void)opaque;
    ENSURE(len >= 60 && len <= USERNET_FRAME_MAX);
    ENSURE(!memcmp(f + 6, gateway_mac, 6));
    if (rd16(f + 12) == ETH_P_ARP) {
        static const uint8_t fixed[6] = { 0, 1, 8, 0, 6, 4 };

        ENSURE(!memcmp(p, fixed, 6) && (rd16(p + 6) == 1 || rd16(p + 6) == 2));
        outputs++;
        ENSURE(!memcmp(p + 8, gateway_mac, 6) && is_local(p + 14));
        /* 问的时候广播，答的时候只给问的人 */
        ENSURE((f[0] & 1) == (rd16(p + 6) == 1));
        check_peer(p + 24, rd16(p + 6) == 2);
        check_zero(p + 28, f + len);
        return !(flags & F_REFUSE);
    }
    ENSURE(rd16(f + 12) == ETH_P_IP);
    total = rd16(p + 2);
    ENSURE(p[0] == 0x45 && total > 20 && total <= len - 14);
    ENSURE(sum16(p, 20) == 0 && p[8] > 0 && (p[9] == 1 || p[9] == 17));
    ENSURE(is_local(p + 12) || is_outside((uint32_t)rd16(p + 12) << 16 | rd16(p + 14)));
    if (f[0] & 1)
        ENSURE(p[9] == 17 && !memcmp(f, everybody, 6) && !memcmp(p + 16, everybody, 4));
    else
        check_peer(p + 16, false);
    if (rd16(p + 6) & 0x3fff) {
        outputs += check_fragment(p, total - 20);
    } else {
        outputs++;
        check_upper(p, p + 20, total - 20, f[0] & 1);
    }
    check_zero(p + total, f + len);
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
    if ((flags & F_FIX_UPPER) && f[14 + 9] == 17 && n >= 8) {
        /* 长度字段对不上的包到不了校验和那一步 */
        if (rd16(p + 4) >= 8 && rd16(p + 4) < n)
            n = rd16(p + 4);
        put_sum(p + 6, 0);
        put_sum(p + 6, sum_udp(f + 14, p, n));
    } else if ((flags & F_FIX_UPPER) && n >= 4) {
        put_sum(p + 2, 0);
        put_sum(p + 2, sum16(p, n));
    }
    if (flags & F_FIX_IP) {
        put_sum(f + 14 + 10, 0);
        put_sum(f + 14 + 10, sum16(f + 14, hdr));
    }
}

/* 一个 socket 收到的东西：[0] 哪个 socket，[1] 是 0 表示数据报，否则是差错的 ICMP 类型，[2] 代码，
 * [3..6] 地址，[7..8] 端口，[9..12] 报告差错的人，之后是数据 */
static void host_input(struct usernet *un, const uint8_t *p, size_t len)
{
    struct usernet_socket *s;
    struct usernet_dgram d;
    uint8_t *mem;

    if (len < 13 || !sockets[p[0]].flow)
        return;
    /* 它会变成 10.0.2.2 的 67 端口发来的，检查输出时和 DHCP 服务器分不开 */
    if (p[3] == 127 && rd16(p + 7) == DHCP_PORT)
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
    if (!p[1]) {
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

static void guest_input(struct usernet *un, const uint8_t *data, size_t len)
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
        check_output, fake_open, fake_send, fake_close, fake_resolver,
    };
    struct usernet *un = usernet_create("fuzz", &ops, NULL);
    uint64_t now = 1;
    size_t i;

    ENSURE(un);
    while (size >= 3) {
        flags = data[0];
        input_len = data[1] | (size_t)data[2] << 8;
        data += 3; size -= 3;
        if (input_len > size)
            input_len = size;
        if (flags & F_LATER)
            now += flags & F_MUCH ? 60000 : 1000;
        usernet_set_time(un, now);
        usernet_expire(un);
        ENSURE(usernet_deadline(un) > now);
        outputs = 0;
        if (flags & F_HOST)
            host_input(un, data, input_len);
        else
            guest_input(un, data, input_len);
        ENSURE(outputs <= 3);
        data += input_len; size -= input_len;
    }
    usernet_destroy(un);
    for (i = 0; i < MAX_SOCKETS; i++)
        ENSURE(!sockets[i].flow);
    return 0;
}
