/* tests/unit/usernet_ipv6_harness.h — 用户态协议栈的 IPv6 测试共用的部分
 *
 * send6 拼一个 IPv6 包喂进去，out6 解析协议栈发出的一帧并检查每一帧都该满足的：地址、长度、校验和、
 * 补齐的字节。解析和校验和都是这里自己的写法，不调用被测代码。
 */
#ifndef USERNET_IPV6_HARNESS_H
#define USERNET_IPV6_HARNESS_H

#include "usernet_harness.h"

/* IPv6 首部各字段在帧里的位置，和扩展首部、上层协议开始的地方 */
enum {
    IP6_HDR = 14, IP6_LEN = 18, IP6_NEXT = 20, IP6_HOPS = 21, IP6_SRC = 22, IP6_DST = 38,
    IP6_DATA = 54,
};

#define P_HOP_BY_HOP  0
#define P_TCP         6
#define P_UDP         17
#define P_ROUTING     43
#define P_FRAGMENT    44
#define P_ICMP6       58
#define P_NONE        59
#define P_DST_OPTS    60

/* 常用的地址，写成文字由 ADDR 转换 */
#define GUEST6     "fd6d:766d:6d00:0:5054:ff:fe12:3456"
#define GUEST_LL   "fe80::5054:ff:fe12:3456"
#define GATEWAY6   "fd6d:766d:6d00::2"
#define GATEWAY_LL "fe80::2"
#define DNS6       "fd6d:766d:6d00::3"
#define FAR6       "2001:db8::7"
#define ROUTER6    "2001:db8:1::1"

static inline struct in6_addr ADDR(const char *text)
{
    struct in6_addr a;

    if (inet_pton(AF_INET6, text, &a) != 1) {
        fprintf(stderr, "%s is not an IPv6 address\n", text);
        exit(2);
    }
    return a;
}

/* guest 在问 GATEWAY6 的 MAC。协议栈由此学到 GUEST6 的 */
__attribute__((unused))
static const uint8_t who_is_gateway[] = {
    0x33, 0x33, 0xff, 0x00, 0x00, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x86, 0xdd, 0x60, 0x00, 0x00, 0x00, 0x00, 0x20, 0x3a, 0xff, 0xfd, 0x6d,
    0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x50, 0x54, 0x00, 0xff, 0xfe, 0x12,
    0x34, 0x56, 0xff, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0xff, 0x00, 0x00, 0x02, 0x87, 0x00, 0xad, 0x6a, 0x00, 0x00,
    0x00, 0x00, 0xfd, 0x6d, 0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x01, 0x01, 0x52, 0x54, 0x00, 0x12,
    0x34, 0x56,
};

/* RFC 8200 8.1 的校验和，填好了的话结果是 0 */
static inline uint16_t ref_checksum6(const uint8_t *addresses, uint8_t protocol, const uint8_t *p,
                                     size_t len)
{
    return (uint16_t)~ref_sum(ref_sum((uint32_t)len + protocol, addresses, 32), p, len);
}

/* 上层协议的校验和字段在它的哪里，0 表示没有 */
static inline size_t checksum_at(uint8_t protocol)
{
    return protocol == P_ICMP6 ? 2 : protocol == P_UDP ? 6 : protocol == P_TCP ? 16 : 0;
}

/* 在 g_f 里拼一个包，内容是 data。校验和按 protocol 填在 data 的 upper_at 处开始的上层协议里 */
static inline void make6(const char *src, const char *dst, uint8_t next, uint8_t hops,
                         const void *data, size_t len, uint8_t protocol, size_t upper_at)
{
    struct in6_addr s = ADDR(src), d = ADDR(dst);
    size_t at = checksum_at(protocol);

    memcpy(g_f, un_gateway_mac, 6);
    if (d.s6_addr[0] == 0xff) {
        g_f[0] = g_f[1] = 0x33;
        memcpy(g_f + 2, &d.s6_addr[12], 4);
    }
    memcpy(g_f + ETH_SRC, arp_request + ETH_SRC, 6);
    put16(ETH_TYPE, 0x86dd);
    memcpy(g_f + IP6_HDR, "\x60\0\0", 4);
    put16(IP6_LEN, (uint16_t)len);
    g_f[IP6_NEXT] = next;
    g_f[IP6_HOPS] = hops;
    memcpy(g_f + IP6_SRC, &s, 16);
    memcpy(g_f + IP6_DST, &d, 16);
    memcpy(g_f + IP6_DATA, data, len);
    g_len = IP6_DATA + len;
    if (at && len >= upper_at + at + 2) {
        uint8_t *upper = g_f + IP6_DATA + upper_at;

        memset(upper + at, 0, 2);
        put16(IP6_DATA + upper_at + at,
              ref_checksum6(g_f + IP6_SRC, protocol, upper, len - upper_at));
    }
}

/* 内容直接是上层协议 */
static inline void send6(const char *src, const char *dst, uint8_t protocol, uint8_t hops,
                         const void *data, size_t len)
{
    make6(src, dst, protocol, hops, data, len, protocol, 0);
    input(g_f, g_len);
}

/* 重新填好 g_f 里的校验和，上层协议紧跟着 IPv6 首部 */
static inline void fix6(void)
{
    size_t len = (size_t)(g_f[IP6_LEN] << 8 | g_f[IP6_LEN + 1]), at = checksum_at(g_f[IP6_NEXT]);

    put16(IP6_DATA + at, 0);
    put16(IP6_DATA + at, ref_checksum6(g_f + IP6_SRC, g_f[IP6_NEXT], g_f + IP6_DATA, len));
}

struct out6 {
    struct in6_addr src, dst;
    uint8_t         next, hops;
    const uint8_t  *data;
    size_t          len;
};

/* 上一次输入引出的第 i 帧 */
static inline struct out6 out6(unsigned i, const char *what)
{
    static const uint8_t none[USERNET_FRAME_MAX];
    struct out6 o = { .data = none };
    const uint8_t *f = g_out[i].data;
    size_t k;

    CHECK(i < g_nr_out, "%s: only %u frames sent", what, g_nr_out);
    if (i >= g_nr_out)
        return o;
    CHECK(f[ETH_TYPE] == 0x86 && f[ETH_TYPE + 1] == 0xdd && f[IP6_HDR] == 0x60, "%s: not IPv6", what);
    o = (struct out6){
        .next = f[IP6_NEXT], .hops = f[IP6_HOPS], .data = f + IP6_DATA,
        .len = (size_t)(f[IP6_LEN] << 8 | f[IP6_LEN + 1]),
    };
    memcpy(&o.src, f + IP6_SRC, 16);
    memcpy(&o.dst, f + IP6_DST, 16);
    CHECK(IP6_DATA + o.len <= g_out[i].len, "%s: longer than its frame", what);
    for (k = IP6_DATA + o.len; k < g_out[i].len; k++)
        CHECK(!f[k], "%s: padding byte %zu is %02x", what, k, f[k]);
    if (checksum_at(o.next))
        CHECK_U64(ref_checksum6(f + IP6_SRC, o.next, o.data, o.len), 0, "%s: checksum", what);
    return o;
}

/* 上一次输入恰好引出一条 ICMPv6 差错，带回了 g_f 里的包。from 报告的 */
static inline void expect_error6(int counter, const char *from, uint8_t type, uint8_t code,
                                 uint32_t info, const char *what)
{
    struct out6 o;
    size_t sent = g_len - IP6_HDR, quoted;

    expect_drop(counter, what);
    CHECK_U64(g_nr_out, 1, "%s: frames sent", what);
    o = out6(0, what);
    if (o.len < 8)
        return;
    check_addr(o.src, ADDR(from), what);
    CHECK(!memcmp(&o.dst, g_f + IP6_SRC, 16), "%s: sent to %s", what, ADDR_TEXT(o.dst));
    CHECK(o.next == P_ICMP6 && o.data[0] == type && o.data[1] == code, "%s: type %u code %u", what,
          o.data[0], o.data[1]);
    CHECK_U64((uint32_t)o.data[4] << 24 | o.data[5] << 16 | o.data[6] << 8 | o.data[7], info,
              "%s: number in the header", what);
    /* 尽量多，但是整个包不超过最小的 MTU（RFC 4443 2.4 (c)） */
    quoted = sent < 1280 - 48 ? sent : 1280 - 48;
    CHECK_U64(o.len - 8, quoted, "%s: length quoted", what);
    CHECK(!memcmp(o.data + 8, g_f + IP6_HDR, quoted), "%s: packet quoted", what);
}

/* 协议栈知道 GUEST6 和 GUEST_LL 的 MAC */
static inline void fresh6(void)
{
    fresh();
    INPUT(who_is_gateway);
    make6(GUEST_LL, "ff02::1:ff00:2", P_ICMP6, 255, who_is_gateway + IP6_DATA, 32, P_ICMP6, 0);
    input(g_f, g_len);
}

#endif /* USERNET_IPV6_HARNESS_H */
