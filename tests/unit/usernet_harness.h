/* tests/unit/usernet_harness.h — 用户态协议栈的单元测试共用的部分
 *
 * 协议栈的输出由 record_output 记下来；INPUT 喂一帧，之后的 expect_* 只说这一帧引出了什么。
 * 坏帧由好帧改一处得到（BASE 复制，put16 改，fix_* 重新填好校验和），改完要求恰好一个丢弃计数加
 * 一、没有任何输出：只看“没有回应”的话，被别的检查挡住的也算通过。
 *
 * 输入放在大小正好的堆内存里，多读一个字节 ASan 就会报告。
 */
#ifndef USERNET_HARNESS_H
#define USERNET_HARNESS_H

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

/* 各字段在帧里的位置 */
enum {
    ETH_DST = 0, ETH_SRC = 6, ETH_TYPE = 12,
    ARP_HRD = 14, ARP_PRO = 16, ARP_HLN = 18, ARP_PLN = 19, ARP_OP = 20, ARP_SMAC = 22,
    ARP_SIP = 28, ARP_TIP = 38,
    IP_HDR = 14, IP_LEN = 16, IP_FRAG = 20, IP_PROTO = 23, IP_CSUM = 24, IP_SRC = 26, IP_DST = 30,
    ICMP_HDR = 34, ICMP_CSUM = 36, ICMP_SEQ = 40,
    UDP_HDR = 34, UDP_DPORT = 36, UDP_LEN = 38, UDP_CSUM = 40, UDP_DATA = 42,
};

/* guest 是 10.0.2.15、52:54:00:12:34:56，在问网关的 MAC。协议栈由此学到 guest 的 */
__attribute__((unused))
static const uint8_t arp_request[] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x06, 0x00, 0x01, 0x08, 0x00, 0x06, 0x04, 0x00, 0x01, 0x52, 0x54,
    0x00, 0x12, 0x34, 0x56, 0x0a, 0x00, 0x02, 0x0f, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x0a, 0x00, 0x02, 0x02,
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

static inline bool record_output(void *opaque, const uint8_t *frame, size_t len)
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

static inline void fresh(void)
{
    usernet_destroy(g_un);
    g_un = usernet_create("test", record_output, g_out);
    if (!g_un)
        exit(2);
    g_out_full = false;
    usernet_set_time(g_un, 1000000);
}

/* 输入一帧。之前的输出和计数先清掉，所以后面的断言只说这一帧 */
static inline void input(const uint8_t *frame, size_t len)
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

static inline uint64_t delta(int c)
{
    return usernet_counter(g_un, c) - g_before[c];
}

static inline bool is_drop(int c)
{
    return c != USERNET_ETH_RX && c != USERNET_ETH_TX && c != USERNET_ARP_RX &&
           c != USERNET_IPV4_RX && c != USERNET_ICMP_ECHO && c != USERNET_UDP_RX &&
           c != USERNET_DHCP_RX && c != USERNET_DHCP_ACK && c != USERNET_DHCP_NAK;
}

/* 上一帧恰好因为 want 丢掉；want 是 -1 表示没有任何东西被丢 */
static inline void expect_drop(int want, const char *what)
{
    int c;

    for (c = 0; c < USERNET_NR_COUNTERS; c++)
        if (is_drop(c))
            CHECK_U64(delta(c), c == want, "%s: %s", what, usernet_counter_name(c));
}

static inline void expect_dropped(int want, const char *what)
{
    expect_drop(want, what);
    CHECK_U64(g_nr_out, 0, "%s: frames sent", what);
}

static inline void expect_out(unsigned i, const uint8_t *want, size_t len, const char *what)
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

static inline void base(const uint8_t *frame, size_t len)
{
    memcpy(g_f, frame, len);
    g_len = len;
}

#define BASE(f)  base(f, sizeof(f))

/* 和被测代码不同的写法：按大端读每个字，逐次折进位。返回还没有取反的和 */
static inline uint16_t ref_sum(uint32_t sum, const uint8_t *p, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++) {
        sum += i & 1 ? p[i] : (uint32_t)p[i] << 8;
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return (uint16_t)sum;
}

static inline uint16_t ref_checksum(const uint8_t *p, size_t len)
{
    return (uint16_t)~ref_sum(0, p, len);
}

/* 一帧（IP 首部 20 字节）里 UDP 包的校验和，连同伪首部。校验和字段填好了的话，结果是 0 */
static inline uint16_t ref_udp_checksum(const uint8_t *f)
{
    size_t len = (size_t)(f[UDP_LEN] << 8 | f[UDP_LEN + 1]);

    return (uint16_t)~ref_sum(ref_sum(17 + (uint32_t)len, f + IP_SRC, 8), f + UDP_HDR, len);
}

static inline void put16(size_t off, uint16_t v)
{
    g_f[off] = (uint8_t)(v >> 8);
    g_f[off + 1] = (uint8_t)v;
}

static inline void fix_ip(void)
{
    put16(IP_CSUM, 0);
    put16(IP_CSUM, ref_checksum(g_f + IP_HDR, (g_f[IP_HDR] & 15) * 4u));
}

static inline void fix_icmp(size_t len)
{
    put16(ICMP_CSUM, 0);
    put16(ICMP_CSUM, ref_checksum(g_f + ICMP_HDR, len));
}

static inline void fix_udp(void)
{
    put16(UDP_CSUM, 0);
    put16(UDP_CSUM, ref_udp_checksum(g_f));
}

#endif /* USERNET_HARNESS_H */
