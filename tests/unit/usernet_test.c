/* tests/unit/usernet_test.c — 用户态协议栈（src/usernet/）：以太网、ARP、IPv4、ICMP echo
 *
 * 判据来源：
 *   - 帧的字节写成常量，不调用被测代码生成。它们按 RFC 826、791、792 的格式拼成，再由 Wireshark
 *     的解析器（tshark -o ip.check_checksum:TRUE）确认过：地址、类型、两种校验和都对，回应和请求
 *     配成一对。改了常量之后同样可以存成 pcap 用它重新确认。
 *   - 丢弃的理由和次序：RFC 791 3.1（各字段）、RFC 1122 3.2.1（主机收包时的检查）、RFC 826 的
 *     Packet Reception、RFC 5227 2.1.1（探测）。
 *   - ARP 的时限和等待的包：RFC 1122 2.3.2.1、2.3.2.2。
 *   - 校验和：RFC 1071 第 3 节的例子。
 *
 * 坏帧由好帧改一处得到。改在 IP 首部里时，除了专门测校验和的，都重新填好校验和，否则每种错误
 * 都会先被校验和挡住，看不出要测的那条检查在不在。每个坏帧要求恰好一个丢弃计数加一、没有任何
 * 输出：只看“没有回应”的话，被别的检查挡住的也算通过。
 *
 * 输入放在大小正好的堆内存里，多读一个字节 ASan 就会报告。
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "usernet/stack.h"
#include "harness.h"

int vmm_log_level = -1;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    if (level > vmm_log_level)
        return;
    va_start(ap, fmt);
    fprintf(stderr, "       [log] ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* 参考帧。guest 是 10.0.2.15、52:54:00:12:34:56                       */
/* ------------------------------------------------------------------ */

static const uint8_t arp_request[] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x06, 0x00, 0x01, 0x08, 0x00, 0x06, 0x04, 0x00, 0x01, 0x52, 0x54,
    0x00, 0x12, 0x34, 0x56, 0x0a, 0x00, 0x02, 0x0f, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x0a, 0x00, 0x02, 0x02,
};
static const uint8_t arp_reply[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x06, 0x00, 0x01, 0x08, 0x00, 0x06, 0x04, 0x00, 0x02, 0x52, 0x55,
    0x0a, 0x00, 0x02, 0x02, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12,
    0x34, 0x56, 0x0a, 0x00, 0x02, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t arp_question[] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x06, 0x00, 0x01, 0x08, 0x00, 0x06, 0x04, 0x00, 0x01, 0x52, 0x55,
    0x0a, 0x00, 0x02, 0x02, 0x0a, 0x00, 0x02, 0x02, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x0a, 0x00, 0x02, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t arp_answer[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x06, 0x00, 0x01, 0x08, 0x00, 0x06, 0x04, 0x00, 0x02, 0x52, 0x54,
    0x00, 0x12, 0x34, 0x56, 0x0a, 0x00, 0x02, 0x0f, 0x52, 0x55, 0x0a, 0x00,
    0x02, 0x02, 0x0a, 0x00, 0x02, 0x02,
};
static const uint8_t ping[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x35, 0xbe, 0xef, 0x40, 0x00, 0x40, 0x01,
    0x63, 0xc8, 0x0a, 0x00, 0x02, 0x0f, 0x0a, 0x00, 0x02, 0x02, 0x08, 0x00,
    0x6c, 0x1d, 0x12, 0x34, 0x00, 0x07, 0x70, 0x69, 0x6e, 0x67, 0x20, 0x64,
    0x61, 0x74, 0x61, 0x20, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
    0x38, 0x39, 0x20, 0x6f, 0x64, 0x64, 0x2e,
};
static const uint8_t pong[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x35, 0x00, 0x00, 0x40, 0x00, 0x40, 0x01,
    0x22, 0xb8, 0x0a, 0x00, 0x02, 0x02, 0x0a, 0x00, 0x02, 0x0f, 0x00, 0x00,
    0x74, 0x1d, 0x12, 0x34, 0x00, 0x07, 0x70, 0x69, 0x6e, 0x67, 0x20, 0x64,
    0x61, 0x74, 0x61, 0x20, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
    0x38, 0x39, 0x20, 0x6f, 0x64, 0x64, 0x2e,
};
static const uint8_t short_ping[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x1d, 0xbe, 0xef, 0x40, 0x00, 0x40, 0x01,
    0x63, 0xe0, 0x0a, 0x00, 0x02, 0x0f, 0x0a, 0x00, 0x02, 0x02, 0x08, 0x00,
    0x7f, 0xfd, 0x00, 0x01, 0x00, 0x01, 0x78, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xee,
};
static const uint8_t short_pong[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x1d, 0x00, 0x00, 0x40, 0x00, 0x40, 0x01,
    0x22, 0xd0, 0x0a, 0x00, 0x02, 0x02, 0x0a, 0x00, 0x02, 0x0f, 0x00, 0x00,
    0x87, 0xfd, 0x00, 0x01, 0x00, 0x01, 0x78, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t options_ping[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x00, 0x46, 0x00, 0x00, 0x24, 0x00, 0x00, 0x40, 0x00, 0x40, 0x01,
    0x1f, 0xc8, 0x0a, 0x00, 0x02, 0x0f, 0x0a, 0x00, 0x02, 0x02, 0x01, 0x01,
    0x01, 0x00, 0x08, 0x00, 0x14, 0x19, 0x00, 0x01, 0x00, 0x02, 0x6f, 0x70,
    0x74, 0x73,
};

/* 各字段在帧里的位置 */
enum {
    ETH_DST = 0, ETH_SRC = 6, ETH_TYPE = 12,
    ARP_HRD = 14, ARP_PRO = 16, ARP_HLN = 18, ARP_PLN = 19, ARP_OP = 20, ARP_SMAC = 22,
    ARP_SIP = 28, ARP_TIP = 38,
    IP_HDR = 14, IP_LEN = 16, IP_FRAG = 20, IP_PROTO = 23, IP_CSUM = 24, IP_SRC = 26, IP_DST = 30,
    ICMP_HDR = 34, ICMP_CSUM = 36, ICMP_SEQ = 40,
};

/* ------------------------------------------------------------------ */
/* 替身：记下输出                                                      */
/* ------------------------------------------------------------------ */

#define MAX_OUT  8

static struct {
    size_t  len;
    uint8_t data[USERNET_FRAME_MAX];
} g_out[MAX_OUT];
static unsigned g_nr_out;
static bool g_out_full;             /* 假装 guest 收不下 */
static struct usernet *g_un;
static uint64_t g_before[USERNET_NR_COUNTERS];

static bool record_output(void *opaque, const uint8_t *frame, size_t len)
{
    CHECK_PTR(opaque, g_out, "opaque");
    if (g_out_full)
        return false;
    CHECK(len >= 60 && len <= USERNET_FRAME_MAX, "output of %zu bytes", len);
    if (g_nr_out < MAX_OUT) {
        memcpy(g_out[g_nr_out].data, frame, len);
        g_out[g_nr_out].len = len;
    }
    g_nr_out++;
    return true;
}

static void fresh(void)
{
    usernet_destroy(g_un);
    g_un = usernet_create("test", record_output, g_out);
    if (!g_un)
        exit(2);
    g_out_full = false;
    usernet_set_time(g_un, 1000000);
}

/* 输入一帧。之前的输出和计数先清掉，所以后面的断言只说这一帧 */
static void input(const uint8_t *frame, size_t len)
{
    uint8_t *mem = malloc(USERNET_FRAME_ALIGN + len);
    int c;

    if (!mem)
        exit(2);
    for (c = 0; c < USERNET_NR_COUNTERS; c++)
        g_before[c] = usernet_counter(g_un, c);
    g_nr_out = 0;
    memcpy(mem + USERNET_FRAME_ALIGN, frame, len);
    usernet_input(g_un, mem + USERNET_FRAME_ALIGN, len);
    free(mem);
}

#define INPUT(f)  input(f, sizeof(f))

static uint64_t delta(int c)
{
    return usernet_counter(g_un, c) - g_before[c];
}

static bool is_drop(int c)
{
    return c != USERNET_ETH_RX && c != USERNET_ETH_TX && c != USERNET_ARP_RX &&
           c != USERNET_IPV4_RX && c != USERNET_ICMP_ECHO;
}

/* 上一帧恰好因为 want 丢掉；want 是 -1 表示没有任何东西被丢 */
static void expect_drop(int want, const char *what)
{
    int c;

    for (c = 0; c < USERNET_NR_COUNTERS; c++)
        if (is_drop(c))
            CHECK_U64(delta(c), c == want, "%s: %s", what, usernet_counter_name(c));
}

static void expect_dropped(int want, const char *what)
{
    expect_drop(want, what);
    CHECK_U64(g_nr_out, 0, "%s: frames sent", what);
}

static void expect_out(unsigned i, const uint8_t *want, size_t len, const char *what)
{
    size_t k;

    CHECK(i < g_nr_out, "%s: no output frame %u", what, i);
    if (i >= g_nr_out)
        return;
    CHECK_U64(g_out[i].len, len, "%s: length", what);
    for (k = 0; k < len && k < g_out[i].len && g_out[i].data[k] == want[k]; k++)
        ;
    CHECK(k >= len || k >= g_out[i].len, "%s: byte %zu is %02x, want %02x", what, k,
          g_out[i].data[k], want[k]);
}

#define EXPECT_ONE(f, what)                                                     \
    do {                                                                        \
        CHECK_U64(g_nr_out, 1, "%s: frames sent", what);                        \
        expect_out(0, f, sizeof(f), what);                                      \
        expect_drop(-1, what);                                                  \
    } while (0)

/* ------------------------------------------------------------------ */
/* 改帧                                                                */
/* ------------------------------------------------------------------ */

static uint8_t g_f[USERNET_FRAME_MAX + 1];
static size_t g_len;

static void base(const uint8_t *frame, size_t len)
{
    memcpy(g_f, frame, len);
    g_len = len;
}

#define BASE(f)  base(f, sizeof(f))

/* 和被测代码不同的写法：按大端读每个字，逐次折进位 */
static uint16_t ref_checksum(const uint8_t *p, size_t len)
{
    uint32_t sum = 0;
    size_t i;

    for (i = 0; i < len; i++) {
        sum += i & 1 ? p[i] : (uint32_t)p[i] << 8;
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

static void put16(size_t off, uint16_t v)
{
    g_f[off] = (uint8_t)(v >> 8);
    g_f[off + 1] = (uint8_t)v;
}

static void fix_ip(void)
{
    put16(IP_CSUM, 0);
    put16(IP_CSUM, ref_checksum(g_f + IP_HDR, (g_f[IP_HDR] & 15) * 4u));
}

static void fix_icmp(size_t len)
{
    put16(ICMP_CSUM, 0);
    put16(ICMP_CSUM, ref_checksum(g_f + ICMP_HDR, len));
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_checksum(void)
{
    static const uint8_t rfc[] = { 0x00, 0x01, 0xf2, 0x03, 0xf4, 0xf5, 0xf6, 0xf7 };
    static const uint8_t odd[] = { 0x12, 0x34, 0x56 };
    uint8_t ones[64], want[2];
    uint16_t got;

    T_CASE("checksum: the RFC 1071 example, odd length, carries");
    got = un_checksum(rfc, sizeof(rfc));
    want[0] = 0x22; want[1] = 0x0d;             /* ~0xddf2 */
    CHECK(!memcmp(&got, want, 2), "RFC 1071: 0x%04x as stored", got);
    got = un_checksum(odd, sizeof(odd));
    want[0] = 0x97; want[1] = 0xcb;             /* ~(0x1234 + 0x5600) */
    CHECK(!memcmp(&got, want, 2), "odd length: 0x%04x as stored", got);
    /* 反码加法里 0xffff 加自己还是 0xffff */
    memset(ones, 0xff, sizeof(ones));
    CHECK_U64(un_checksum(ones, sizeof(ones)), 0, "all ones");
    CHECK_U64(un_checksum(ones, 0), 0xffff, "empty");
}

static void case_arp_reply(void)
{
    T_CASE("ARP: a request for the gateway gets its MAC address, padded to 60 bytes with zeros");
    fresh();
    INPUT(arp_request);
    EXPECT_ONE(arp_reply, "reply");
    CHECK_U64(delta(USERNET_ARP_RX), 1, "arp.rx");

    T_CASE("ARP: only requests for the gateway are answered");
    BASE(arp_request);
    g_f[ARP_TIP + 3] = 3;
    input(g_f, g_len);
    CHECK_U64(g_nr_out, 0, "request for 10.0.2.3");
    expect_drop(-1, "request for 10.0.2.3");
    INPUT(arp_answer);
    CHECK_U64(g_nr_out, 0, "an answer is not answered");
    expect_drop(-1, "an answer");

    T_CASE("ARP: a probe from 0.0.0.0 is answered, the conflict must be visible to the prober");
    BASE(arp_request);
    memset(g_f + ARP_SIP, 0, 4);
    input(g_f, g_len);
    CHECK_U64(g_nr_out, 1, "answered");
    CHECK(!memcmp(g_out[0].data + ARP_SMAC, arp_reply + ARP_SMAC, 10), "with the MAC address");
    CHECK(!memcmp(g_out[0].data + ARP_TIP, "\0\0\0\0", 4), "to 0.0.0.0");
}

static void case_arp_bad(void)
{
    static const struct { int off; uint8_t v; int want; const char *what; } bad[] = {
        { ARP_HRD + 1, 6, USERNET_ARP_BAD_PACKET, "hardware type" },
        { ARP_PRO, 0x86, USERNET_ARP_BAD_PACKET, "protocol type" },
        { ARP_HLN, 8, USERNET_ARP_BAD_PACKET, "hardware address length" },
        { ARP_PLN, 16, USERNET_ARP_BAD_PACKET, "protocol address length" },
        { ARP_SMAC, 0x01, USERNET_ARP_BAD_SENDER, "group MAC address" },
        { ARP_SIP, 11, USERNET_ARP_BAD_SENDER, "other network" },
        { ARP_SIP + 3, 0, USERNET_ARP_BAD_SENDER, "network address" },
        { ARP_SIP + 3, 255, USERNET_ARP_BAD_SENDER, "broadcast address" },
        { ARP_SIP + 3, 2, USERNET_ARP_CONFLICT, "address of the gateway" },
    };
    size_t i;

    T_CASE("ARP: malformed packets and impossible senders are dropped");
    fresh();
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        BASE(arp_request);
        g_f[bad[i].off] = bad[i].v;
        input(g_f, g_len);
        expect_dropped(bad[i].want, bad[i].what);
        CHECK_U64(delta(USERNET_ARP_RX), 0, "%s: arp.rx", bad[i].what);
    }
    input(arp_request, sizeof(arp_request) - 1);
    expect_dropped(USERNET_ARP_BAD_PACKET, "one byte short");
}

static void case_echo(void)
{
    size_t i;

    T_CASE("ping: id, sequence and data come back, both checksums right");
    fresh();
    INPUT(arp_request);
    INPUT(ping);
    EXPECT_ONE(pong, "echo reply");
    CHECK_U64(delta(USERNET_IPV4_RX), 1, "ipv4.rx");
    CHECK_U64(delta(USERNET_ICMP_ECHO), 1, "icmp.echo");

    /* 补齐的最后一个字节不是 0，算进了 ICMP 的话校验和就不对 */
    T_CASE("ping: the padding of a short frame is not part of the packet");
    INPUT(short_ping);
    EXPECT_ONE(short_pong, "1 byte of data");

    T_CASE("ping: IP options are skipped");
    INPUT(options_ping);
    CHECK_U64(g_nr_out, 1, "answered");
    CHECK(!memcmp(g_out[0].data + ICMP_HDR, "\0\0\x1c\x19\0\1\0\2opts", 12),
          "reply without options");

    T_CASE("ping: the longest one that fits the MTU");
    BASE(ping);
    g_len = USERNET_FRAME_MAX;
    for (i = sizeof(ping); i < g_len; i++)
        g_f[i] = (uint8_t)(i * 7);
    put16(IP_LEN, UN_MTU);
    fix_ip();
    fix_icmp(UN_MTU - 20);
    input(g_f, g_len);
    expect_drop(-1, "1500 bytes");
    CHECK_U64(g_nr_out, 1, "answered");
    CHECK_U64(g_out[0].len, USERNET_FRAME_MAX, "length");
    CHECK(!memcmp(g_out[0].data + ICMP_HDR + 4, g_f + ICMP_HDR + 4, UN_MTU - 24), "data");
    CHECK_U64(ref_checksum(g_out[0].data + ICMP_HDR, UN_MTU - 20), 0, "ICMP checksum");
}

static void case_eth_bad(void)
{
    static const uint8_t multicast[] = { 0x33, 0x33, 0, 0, 0, 1 };

    T_CASE("Ethernet: length, addresses and type are checked");
    fresh();
    INPUT(arp_request);
    input(ping, 13);
    expect_dropped(USERNET_ETH_BAD_LENGTH, "13 bytes");
    input(ping, 0);
    expect_dropped(USERNET_ETH_BAD_LENGTH, "empty");
    /* 一个首部都对、只是后面多出很多补齐的帧 */
    BASE(ping);
    memset(g_f + g_len, 0, sizeof(g_f) - g_len);
    input(g_f, USERNET_FRAME_MAX);
    CHECK_U64(g_nr_out, 1, "1514 bytes");
    input(g_f, USERNET_FRAME_MAX + 1);
    expect_dropped(USERNET_ETH_BAD_LENGTH, "1515 bytes");
    BASE(ping);
    g_f[ETH_DST + 5] ^= 1;
    input(g_f, g_len);
    expect_dropped(USERNET_ETH_NOT_FOR_US, "another unicast address");
    BASE(ping);
    memcpy(g_f, multicast, 6);
    input(g_f, g_len);
    expect_dropped(USERNET_ETH_NOT_FOR_US, "multicast");
    BASE(ping);
    g_f[ETH_SRC] |= 1;
    input(g_f, g_len);
    expect_dropped(USERNET_ETH_BAD_SOURCE, "group address as the source");
    BASE(ping);
    put16(ETH_TYPE, 0x86dd);
    input(g_f, g_len);
    expect_dropped(USERNET_ETH_UNKNOWN_TYPE, "IPv6");
    CHECK_U64(usernet_counter(g_un, USERNET_ETH_RX), 9, "eth.rx counts all of them");
}

static void case_ipv4_bad(void)
{
    static const struct { int off; uint8_t v; int want; const char *what; } bad[] = {
        { IP_HDR, 0x65, USERNET_IPV4_BAD_VERSION, "version 6" },
        { IP_HDR, 0x44, USERNET_IPV4_BAD_HEADER_LEN, "header of 16 bytes" },
        { IP_HDR, 0x4f, USERNET_IPV4_BAD_HEADER_LEN, "header longer than the packet" },
        { IP_LEN + 1, 54, USERNET_IPV4_BAD_LENGTH, "one byte more than received" },
        { IP_LEN + 1, 19, USERNET_IPV4_BAD_HEADER_LEN, "total length of 19" },
        { IP_SRC + 3, 2, USERNET_IPV4_BAD_SOURCE, "from the gateway itself" },
        { IP_SRC + 3, 255, USERNET_IPV4_BAD_SOURCE, "from the broadcast address" },
        { IP_SRC + 3, 0, USERNET_IPV4_BAD_SOURCE, "from the network address" },
        { IP_SRC, 11, USERNET_IPV4_BAD_SOURCE, "from another network" },
        { IP_DST + 3, 9, USERNET_IPV4_NOT_FOR_US, "to another host" },
        { IP_FRAG, 0x20, USERNET_IPV4_FRAGMENT, "first fragment" },
        { IP_FRAG + 1, 0x01, USERNET_IPV4_FRAGMENT, "last fragment" },
        { IP_PROTO, 17, USERNET_IPV4_UNKNOWN_PROTO, "UDP" },
    };
    size_t i;

    T_CASE("IPv4: the header length against the total length, the total length against the frame");
    fresh();
    INPUT(arp_request);
    /* 首部 36 字节，包 29 字节，收到的有 46 字节：首部伸进了补齐的部分，没有越过帧 */
    BASE(short_ping);
    g_f[IP_HDR] = 0x49;
    input(g_f, g_len);
    expect_dropped(USERNET_IPV4_BAD_HEADER_LEN, "header reaches into the padding");
    /* 里面不是 ICMP，所以不检查长度的话会一直走到协议号，不会有人去读多出来的字节 */
    BASE(ping);
    put16(IP_LEN, 54);
    g_f[IP_PROTO] = 17;
    fix_ip();
    input(g_f, g_len);
    expect_dropped(USERNET_IPV4_BAD_LENGTH, "one byte more than received");

    T_CASE("IPv4: each header field is checked");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        BASE(ping);
        g_f[bad[i].off] = bad[i].v;
        if (bad[i].off != IP_HDR)
            fix_ip();
        input(g_f, g_len);
        expect_dropped(bad[i].want, bad[i].what);
    }
    input(ping, IP_HDR + 19);
    expect_dropped(USERNET_IPV4_BAD_LENGTH, "header cut short");

    T_CASE("IPv4: a flipped bit anywhere in the addresses fails the checksum");
    for (i = IP_CSUM; i < IP_DST + 4; i++) {
        BASE(ping);
        g_f[i] ^= 0x10;
        input(g_f, g_len);
        expect_dropped(USERNET_IPV4_BAD_CHECKSUM, "flipped bit");
    }
}

static void case_icmp_bad(void)
{
    size_t i;

    T_CASE("ICMP: length, checksum over the data, type");
    fresh();
    INPUT(arp_request);
    BASE(ping);
    put16(IP_LEN, 27);
    fix_ip();
    input(g_f, g_len);
    expect_dropped(USERNET_ICMP_BAD_LENGTH, "7 bytes");
    for (i = ICMP_HDR + 1; i < sizeof(ping); i++) {
        BASE(ping);
        g_f[i] ^= 0x01;
        input(g_f, g_len);
        expect_dropped(USERNET_ICMP_BAD_CHECKSUM, "flipped bit");
    }
    BASE(ping);
    g_f[ICMP_HDR] = 0;
    fix_icmp(sizeof(ping) - ICMP_HDR);
    input(g_f, g_len);
    expect_dropped(USERNET_ICMP_UNKNOWN_TYPE, "an echo reply");

    T_CASE("ICMP: a ping to the broadcast address is not answered");
    for (i = 0; i < 2; i++) {
        BASE(ping);
        memset(g_f + ETH_DST, 0xff, 6);
        memcpy(g_f + IP_DST, i ? "\xff\xff\xff\xff" : "\x0a\x00\x02\xff", 4);
        fix_ip();
        input(g_f, g_len);
        expect_dropped(USERNET_ICMP_BROADCAST, "broadcast");
    }
}

/* 序号是 seq 的 ping */
static void send_ping(uint8_t seq)
{
    BASE(ping);
    g_f[ICMP_SEQ + 1] = seq;
    fix_icmp(sizeof(ping) - ICMP_HDR);
    input(g_f, g_len);
}

static void case_resolve(void)
{
    T_CASE("ARP: a packet to an unknown address waits for the answer");
    fresh();
    INPUT(ping);
    EXPECT_ONE(arp_question, "the gateway asks");
    INPUT(arp_answer);
    EXPECT_ONE(pong, "the waiting reply goes out");
    INPUT(arp_answer);
    CHECK_U64(g_nr_out, 0, "only once");

    T_CASE("ARP: at most one request per second, the newest packet waits");
    fresh();
    send_ping(1);
    CHECK_U64(g_nr_out, 1, "first request");
    usernet_set_time(g_un, 1000999);
    send_ping(2);
    expect_dropped(USERNET_ARP_UNRESOLVED, "within the same second");
    usernet_set_time(g_un, 1001000);
    send_ping(3);
    CHECK_U64(g_nr_out, 1, "one second later");
    expect_out(0, arp_question, sizeof(arp_question), "one second later");
    INPUT(arp_answer);
    CHECK_U64(g_nr_out, 1, "one packet waited");
    CHECK_U64(g_out[0].data[ICMP_SEQ + 1], 3, "the newest one");

    T_CASE("ARP: an address is asked for again after 60 seconds without news");
    fresh();
    INPUT(arp_request);
    usernet_set_time(g_un, 1059999);
    INPUT(ping);
    EXPECT_ONE(pong, "still known");
    usernet_set_time(g_un, 1060000);
    INPUT(ping);
    EXPECT_ONE(arp_question, "too old");
    INPUT(arp_answer);
    EXPECT_ONE(pong, "confirmed");
    INPUT(ping);
    EXPECT_ONE(pong, "known again");
}

static void case_learn(void)
{
    T_CASE("ARP: an announcement updates a known host and does not add an unknown one");
    fresh();
    /* 向所有人宣布自己的地址：发送者和目标是同一个 IP */
    BASE(arp_request);
    memcpy(g_f + ARP_TIP, g_f + ARP_SIP, 4);
    input(g_f, g_len);
    CHECK_U64(g_nr_out, 0, "no answer to an announcement");
    INPUT(ping);
    EXPECT_ONE(arp_question, "not learned from it");
    INPUT(arp_answer);
    BASE(arp_request);
    memcpy(g_f + ARP_TIP, g_f + ARP_SIP, 4);
    g_f[ETH_SRC + 5] = g_f[ARP_SMAC + 5] = 0x99;
    input(g_f, g_len);
    INPUT(ping);
    CHECK_U64(g_nr_out, 1, "answered");
    CHECK_U64(g_out[0].data[ETH_DST + 5], 0x99, "to the new MAC address");

    T_CASE("ARP: a probe does not enter the table");
    fresh();
    BASE(arp_request);
    memset(g_f + ARP_SIP, 0, 4);
    input(g_f, g_len);
    CHECK_U64(g_un->arp[0].ip, 0, "first entry");
    CHECK(!g_un->arp[0].resolved, "first entry still empty");
}

/* 让 10.0.2.<host> 问一次网关的地址 */
static void host_asks(uint8_t host)
{
    BASE(arp_request);
    g_f[ARP_SIP + 3] = g_f[ETH_SRC + 5] = g_f[ARP_SMAC + 5] = host;
    input(g_f, g_len);
}

static void host_pings(uint8_t host)
{
    BASE(ping);
    g_f[IP_SRC + 3] = host;
    fix_ip();
    input(g_f, g_len);
}

static void case_table_full(void)
{
    int i;

    T_CASE("ARP: a full table forgets the host it heard from longest ago");
    fresh();
    for (i = 0; i < ARP_TABLE_SIZE; i++) {
        usernet_set_time(g_un, 1000000 + (uint64_t)i);
        host_asks((uint8_t)(100 + i));
    }
    /* 最早的一个又有了消息，最久没有消息的就成了第二个 */
    usernet_set_time(g_un, 1000100);
    host_asks(100);
    host_asks(200);
    host_pings(100);
    CHECK_U64(g_out[0].data[ETH_DST + 5], 100, "heard from again: kept");
    host_pings(200);
    CHECK_U64(g_out[0].data[ETH_DST + 5], 200, "the new one");
    host_pings(102);
    CHECK_U64(g_out[0].data[ETH_DST + 5], 102, "the third one: kept");
    host_pings(101);
    CHECK_U64(g_nr_out, 1, "one frame");
    CHECK_U64(g_out[0].data[ETH_TYPE + 1], 0x06, "the second one has to be asked for");
}

static void case_output_full(void)
{
    T_CASE("a frame the guest has no room for is dropped and counted");
    fresh();
    INPUT(arp_request);
    g_out_full = true;
    INPUT(ping);
    expect_dropped(USERNET_ETH_TX_DROPPED, "full");
    g_out_full = false;
    INPUT(ping);
    EXPECT_ONE(pong, "room again");
}

static void case_names(void)
{
    int c, k;

    T_CASE("every counter has its own name");
    for (c = 0; c < USERNET_NR_COUNTERS; c++) {
        CHECK(usernet_counter_name(c) && strchr(usernet_counter_name(c), '.'), "counter %d", c);
        for (k = 0; k < c; k++)
            CHECK(strcmp(usernet_counter_name(c), usernet_counter_name(k)), "%s twice",
                  usernet_counter_name(c));
    }
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    if (argc > 1 && !strcmp(argv[1], "-v"))
        vmm_log_level = 3;
    /* 只兜死循环，正常是毫秒级 */
    T_HANG_GUARD(30);
    case_checksum();
    case_arp_reply();
    case_arp_bad();
    case_echo();
    case_eth_bad();
    case_ipv4_bad();
    case_icmp_bad();
    case_resolve();
    case_learn();
    case_table_full();
    case_output_full();
    case_names();
    usernet_destroy(g_un);
    return T_SUMMARY();
}
