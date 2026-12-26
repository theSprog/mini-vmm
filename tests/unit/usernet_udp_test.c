/* tests/unit/usernet_udp_test.c — 用户态协议栈的 UDP，和报告送不到的包的 ICMP 消息
 *
 * 判据来源：
 *   - 首部、长度、校验和（伪首部，0 表示没有算，算出 0 时写 0xffff）：RFC 768。
 *   - 没有服务的端口回答 port unreachable，不认识的协议回答 protocol unreachable，对广播都不
 *     回答，差错消息里带回出错的包：RFC 1122 3.2.2、3.2.2.1、4.1.3.1。
 *   - 参考帧按这些格式拼成，由 tshark（打开 IP 和 UDP 的校验和检查）确认过。
 *
 * 帧里最后一个补齐的字节不是 0：把补齐算进 UDP 的话，带回去的包和校验和都不对。
 */
#include "usernet_harness.h"

static const uint8_t udp_probe[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x21, 0xbe, 0xef, 0x40, 0x00, 0x40, 0x11,
    0x63, 0xcb, 0x0a, 0x00, 0x02, 0x0f, 0x0a, 0x00, 0x02, 0x03, 0x9c, 0x40,
    0x82, 0x9a, 0x00, 0x0d, 0x84, 0x12, 0x70, 0x72, 0x6f, 0x62, 0x65, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xee,
};
static const uint8_t port_unreachable[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x3d, 0x00, 0x00, 0x40, 0x00, 0x40, 0x01,
    0x22, 0xaf, 0x0a, 0x00, 0x02, 0x03, 0x0a, 0x00, 0x02, 0x0f, 0x03, 0x03,
    0x15, 0x2d, 0x00, 0x00, 0x00, 0x00, 0x45, 0x00, 0x00, 0x21, 0xbe, 0xef,
    0x40, 0x00, 0x40, 0x11, 0x63, 0xcb, 0x0a, 0x00, 0x02, 0x0f, 0x0a, 0x00,
    0x02, 0x03, 0x9c, 0x40, 0x82, 0x9a, 0x00, 0x0d, 0x84, 0x12, 0x70, 0x72,
    0x6f, 0x62, 0x65,
};

/* 上一帧因为没有人要而被报告：恰好一个丢弃计数，恰好一帧输出 */
static void expect_reported(int counter, const char *what)
{
    expect_drop(counter, what);
    CHECK_U64(g_nr_out, 1, "%s: frames sent", what);
}

static void case_unreachable(void)
{
    size_t i;

    T_CASE("UDP: a port nobody listens on is reported, with the packet that caused it");
    fresh();
    INPUT(arp_request);
    INPUT(udp_probe);
    expect_reported(USERNET_UDP_NO_LISTENER, "port 33434");
    expect_out(0, port_unreachable, sizeof(port_unreachable), "port 33434");
    CHECK_U64(delta(USERNET_UDP_RX), 1, "udp.rx");

    T_CASE("UDP: the DHCP server is only at the address of the gateway");
    BASE(udp_probe);
    put16(UDP_DPORT, 67);
    fix_udp();
    input(g_f, g_len);
    expect_reported(USERNET_UDP_NO_LISTENER, "10.0.2.3 port 67");

    T_CASE("UDP: a broadcast to such a port is not reported");
    for (i = 0; i < 2; i++) {
        BASE(udp_probe);
        memset(g_f, 0xff, 6);
        memcpy(g_f + IP_DST, i ? "\xff\xff\xff\xff" : "\x0a\0\2\xff", 4);
        fix_ip();
        fix_udp();
        input(g_f, g_len);
        expect_dropped(USERNET_UDP_NO_LISTENER, "broadcast");
    }

    T_CASE("IPv4: an unknown protocol is reported as protocol unreachable");
    BASE(udp_probe);
    g_f[IP_PROTO] = 253;
    fix_ip();
    input(g_f, g_len);
    expect_reported(USERNET_IP_UNKNOWN_PROTO, "protocol 253");
    CHECK(!memcmp(g_out[0].data + ICMP_HDR, "\3\2", 2), "type 3, code 2");
    CHECK(!memcmp(g_out[0].data + IP_SRC, "\x0a\0\2\3", 4), "from the host it was sent to");

    T_CASE("IPv4: for another host the gateway says that it does not pass it on");
    memcpy(g_f + IP_DST, "\xc0\0\2\7", 4);
    fix_ip();
    input(g_f, g_len);
    expect_reported(USERNET_IP_UNKNOWN_PROTO, "protocol 253 to 192.0.2.7");
    CHECK(!memcmp(g_out[0].data + ICMP_HDR, "\3\x0d", 2), "type 3, code 13");
    CHECK(!memcmp(g_out[0].data + IP_SRC, "\x0a\0\2\2", 4), "from the gateway");
}

static void case_quote_limit(void)
{
    T_CASE("ICMP: the report quotes no more than fits into 576 bytes");
    fresh();
    INPUT(arp_request);
    BASE(udp_probe);
    memset(g_f + g_len, 0x5a, USERNET_FRAME_MAX - g_len);
    g_len = USERNET_FRAME_MAX;
    put16(IP_LEN, UN_MTU);
    put16(UDP_LEN, UN_MTU - 20);
    fix_ip();
    fix_udp();
    input(g_f, g_len);
    expect_reported(USERNET_UDP_NO_LISTENER, "1500 bytes");
    CHECK_U64(g_out[0].len, 14 + 576, "length");
    CHECK_U64(ref_checksum(g_out[0].data + ICMP_HDR, 556), 0, "ICMP checksum");
    CHECK(!memcmp(g_out[0].data + ICMP_HDR + 8, g_f + IP_HDR, 548), "quoted packet");
}

static void case_udp_bad(void)
{
    static const struct { uint16_t ip_len, udp_len; const char *what; } bad[] = {
        { 27, 13, "7 bytes" },
        { 33, 7, "a length of 7" },
        { 33, 0, "a length of 0" },
        { 33, 14, "one byte more than the packet" },
    };
    size_t i;

    T_CASE("UDP: the length covers the header and lies within the packet");
    fresh();
    INPUT(arp_request);
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        BASE(udp_probe);
        put16(IP_LEN, bad[i].ip_len);
        put16(UDP_LEN, bad[i].udp_len);
        fix_ip();
        fix_udp();
        input(g_f, g_len);
        expect_dropped(USERNET_UDP_BAD_LENGTH, bad[i].what);
    }

    T_CASE("UDP: a flipped bit in the header or the data fails the checksum");
    for (i = UDP_HDR; i < UDP_DATA + 5; i++) {
        if (i == UDP_LEN || i == UDP_LEN + 1)
            continue;
        BASE(udp_probe);
        g_f[i] ^= 0x01;
        input(g_f, g_len);
        expect_dropped(USERNET_UDP_BAD_CHECKSUM, "flipped bit");
    }

    T_CASE("UDP: the checksum covers the addresses, both of them");
    for (i = 0; i < 2; i++) {
        BASE(udp_probe);
        g_f[(i ? IP_DST : IP_SRC) + 3] = i ? 2 : 16;
        fix_ip();
        input(g_f, g_len);
        expect_dropped(USERNET_UDP_BAD_CHECKSUM, i ? "destination" : "source");
    }
}

static void case_udp_accepted(void)
{
    T_CASE("UDP: a checksum of 0 means that there is none");
    fresh();
    INPUT(arp_request);
    BASE(udp_probe);
    put16(UDP_CSUM, 0);
    input(g_f, g_len);
    expect_reported(USERNET_UDP_NO_LISTENER, "no checksum");

    T_CASE("UDP: bytes of the IP packet after the UDP length do not count");
    BASE(udp_probe);
    put16(UDP_LEN, 11);
    fix_udp();
    input(g_f, g_len);
    expect_reported(USERNET_UDP_NO_LISTENER, "shorter than the packet");
}

/* 只有一种数据让校验和算出来是 0，全试一遍就一定会碰到 */
static void case_udp_header(void)
{
    static const uint8_t addresses[8] = { 10, 0, 2, 2, 10, 0, 2, 15 };
    static struct tx_pkt p;
    unsigned v, ones = 0, wrong = 0;
    uint8_t *data;

    T_CASE("UDP: a computed checksum of 0 is sent as 0xffff");
    for (v = 0; v < 0x10000; v++) {
        tx_init(&p);
        data = tx_append(&p, 2);
        data[0] = (uint8_t)(v >> 8);
        data[1] = (uint8_t)v;
        un_udp_header(&p, addr_v4(UN_GATEWAY), 67, addr_v4(UN_NET + 15), 68);
        ones += p.data[6] == 0xff && p.data[7] == 0xff;
        wrong += (!p.data[6] && !p.data[7]) ||
                 ref_sum(ref_sum(17 + 10, addresses, 8), p.data, 10) != 0xffff;
    }
    CHECK_U64(wrong, 0, "headers with a wrong checksum");
    CHECK_U64(ones, 1, "headers with 0xffff");
    CHECK(!memcmp(p.data, "\0\x43\0\x44\0\x0a", 6), "ports and length");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    if (argc > 1 && !strcmp(argv[1], "-v"))
        vmm_log_level = 3;
    /* 只兜死循环，正常是毫秒级 */
    T_HANG_GUARD(30);
    case_unreachable();
    case_quote_limit();
    case_udp_bad();
    case_udp_accepted();
    case_udp_header();
    usernet_destroy(g_un);
    return T_SUMMARY();
}
