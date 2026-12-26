/* tests/unit/usernet_offload_test.c — 协议栈把校验和与分段留给 guest，也收下 guest 留下的
 *
 * 留下的事做完之后，线上的段应该和没有 offload 时一样：这由夹具里扮演网卡的 finish_frame 保证，TCP 的
 * 全部用例都这样跑过两遍（usernet_tcp_test 等）。这里查的是它看不出来的：什么时候留、留了多少、怎么说。
 *
 * 判据来源：VirtIO 1.x 5.1.6.2（csum_start、csum_offset、gso_size、hdr_len，NEEDS_CSUM 时字段里是伪首部
 * 的和）；RFC 9293 3.7.1、3.8.6；IP 首部的长度字段是 16 位。
 */
#include "usernet_tcp_harness.h"

#define ALL   (USERNET_CSUM | USERNET_TSO4 | USERNET_TSO6)
#define MSS4  1460
#define MSS6  1440

static uint8_t g_content[TCP_BUF_SIZE];

static void begin_with(unsigned offload, const char *dst6)
{
    g_offload = offload;
    start(false);
    if (dst6)
        INPUT(who_is_gateway);
    g_dst6 = dst6;
}

/* 恰好交出一帧，TCP 首部在 tcp，里面的数据按 gso 切。没有选项 */
static void expect_raw(size_t len, uint16_t tcp, uint16_t gso, const char *what)
{
    const struct usernet_offload *t = &g_raw[0].todo;

    CHECK_U64(g_nr_raw, 1, "%s: frames", what);
    CHECK_U64(g_raw[0].len, len, "%s: length", what);
    CHECK_U64(t->csum_start, tcp, "%s: csum_start", what);
    CHECK_U64(t->csum_offset, tcp ? 16 : 0, "%s: csum_offset", what);
    CHECK_U64(t->gso_size, gso, "%s: gso_size", what);
    CHECK_U64(t->hdr_len, gso ? tcp + 20 : 0, "%s: hdr_len", what);
}

/* ------------------------------------------------------------------ */
/* 发给 guest                                                          */
/* ------------------------------------------------------------------ */

static void case_checksum(void)
{
    T_CASE("offload: only TCP leaves its checksum, the frame is no longer than before");
    begin_with(USERNET_CSUM, NULL);
    expect_raw(60, 0, 0, "ARP");
    say_syn(linux_opt, sizeof(linux_opt), 64240);
    connected(0);
    expect_raw(62, 34, 0, "SYN,ACK");
    say(ACK, 1, 1);
    say_data(ACK, 1, 1, WND, "GET /", 5);
    expect_raw(60, 34, 0, "ACK");
    host_sends(g_content, 100);
    expect_raw(154, 34, 0, "data");
    host_sends(g_content, 2 * MSS4);
    CHECK_U64(g_nr_raw, 2, "two segments, two frames");
    CHECK_U64(g_raw[0].todo.gso_size, 0, "not allowed");
    host_fails(-ECONNRESET);
    expect_raw(60, 34, 0, "RST");

    T_CASE("offload: changing the mind of the guest works in the middle of a connection");
    begin_with(0, NULL);
    open_conn();
    no_congestion();
    usernet_set_offload(g_un, ALL);
    host_sends(g_content, 3 * MSS4);
    g_offload = ALL;
    expect_raw(54 + 3 * MSS4, 34, MSS4, "allowed");
    usernet_set_offload(g_un, 0);
    host_sends(g_content + 3 * MSS4, 3 * MSS4);
    CHECK_U64(g_nr_raw, 3, "no longer allowed: frames");
    CHECK_U64(g_raw[0].todo.csum_start, 0, "no longer allowed: checksum");
}

static void case_segments(void)
{
    static const uint8_t small_window[] = { 2, 4, 5, 0xb4 }, odd_mss[] = { 2, 4, 5, 0x55 };
    static const uint8_t syn_ts[] = { 2, 4, 5, 0xb4, 1, 1, 8, 10, 0, 0, 0, 9, 0, 0, 0, 0 };
    static const uint8_t ack_ts[] = { 1, 1, 8, 10, 0, 0, 0, 9, 0, 0, 0, 0 };
    size_t most4 = (65535 - 40) / MSS4 * MSS4, most6 = (65535 - 60) / MSS6 * MSS6;
    size_t full4 = sizeof(g_content) / most4;

    T_CASE("offload: as many whole segments as an IP packet can hold");
    begin_with(ALL, NULL);
    say_syn(linux_opt, sizeof(linux_opt), 64240);
    connected(0);
    say_data(ACK, 1, 1, sizeof(g_content) >> 7, NULL, 0);
    no_congestion();
    host_sends(g_content, sizeof(g_content));
    CHECK_U64(g_nr_raw, full4 + 1, "frames");
    CHECK_U64(g_raw[0].len, 54 + most4, "the first");
    CHECK_U64(g_raw[full4 - 1].len, 54 + most4, "the last full one");
    CHECK_U64(g_raw[full4].len, 54 + sizeof(g_content) - full4 * most4, "the rest");
    CHECK_U64(out_seg(g_nr_out - 1, "last").flags, ACK | PSH, "only the last one has PSH");
    CHECK_U64(out_seg(0, "first").flags, ACK, "not the first one");

    T_CASE("offload: the same over IPv6, whose headers are longer");
    begin_with(ALL, FAR6);
    say_syn(linux_opt, sizeof(linux_opt), 64240);
    connected(0);
    say_data(ACK, 1, 1, sizeof(g_content) >> 7, NULL, 0);
    no_congestion();
    host_sends(g_content, sizeof(g_content));
    CHECK_U64(g_raw[0].len, 74 + most6, "the first");
    CHECK_U64(g_raw[0].todo.csum_start, 54, "csum_start");
    CHECK_U64(g_raw[0].todo.gso_size, MSS6, "gso_size");
    CHECK_U64(g_raw[0].todo.hdr_len, 74, "hdr_len");

    T_CASE("offload: every segment gets the options of the large frame");
    begin_with(ALL, NULL);
    say_syn(syn_ts, sizeof(syn_ts), 64240);
    connected(0);
    g_opt = ack_ts;
    g_opt_len = sizeof(ack_ts);
    say_data(ACK, 1, 1, 64240, NULL, 0);
    host_sends(g_content, 3 * (MSS4 - 12));
    CHECK_U64(g_nr_raw, 1, "frames");
    CHECK_U64(g_raw[0].todo.gso_size, MSS4 - 12, "gso_size");
    CHECK_U64(g_raw[0].todo.hdr_len, 66, "hdr_len");

    T_CASE("offload: the headers count too, 48 of these segments would be 25 bytes too long");
    begin_with(ALL, NULL);
    say_syn(odd_mss, sizeof(odd_mss), 64240);
    connected(0);
    say_data(ACK, 1, 1, WND, NULL, 0);
    conn()->snd_wnd = sizeof(g_content);
    no_congestion();
    host_sends(g_content, sizeof(g_content));
    CHECK_U64(g_raw[0].len, 54 + 47 * 1365, "the first");

    T_CASE("offload: each IP has a switch of its own");
    begin_with(USERNET_CSUM | USERNET_TSO6, NULL);
    open_conn();
    host_sends(g_content, 3 * MSS4);
    CHECK_U64(g_nr_raw, 3, "IPv4");
    begin_with(USERNET_CSUM | USERNET_TSO4, FAR6);
    open_conn();
    host_sends(g_content, 3 * MSS6);
    CHECK_U64(g_nr_raw, 3, "IPv6");

    T_CASE("offload: the window of the guest, whole segments only");
    begin_with(ALL, NULL);
    say_syn(small_window, sizeof(small_window), 10000);
    connected(0);
    say_data(ACK, 1, 1, 10000, NULL, 0);
    no_congestion();
    host_sends(g_content, 20000);
    expect_raw(54 + 6 * MSS4, 34, MSS4, "10000 bytes of window");
    say_data(ACK, 1, 1 + 6 * MSS4, 10000, NULL, 0);
    expect_raw(54 + 6 * MSS4, 34, MSS4, "the next 10000");
    say_data(ACK, 1, 1 + 12 * MSS4, 10000, NULL, 0);
    expect_raw(54 + 20000 - 12 * MSS4, 34, MSS4, "the rest");

    T_CASE("offload: the congestion window, whole segments only");
    begin_with(ALL, NULL);
    open_conn();
    host_sends(g_content, sizeof(g_content));
    CHECK_U64(conn()->cc.cwnd / MSS4, 3, "initial window");
    expect_raw(54 + 3 * MSS4, 34, MSS4, "initial window");

    T_CASE("offload: what is lost is sent again segment by segment");
    later(usernet_deadline(g_un) - g_now);
    expect_raw(54 + MSS4, 34, 0, "retransmission");
}

static void case_waiting(void)
{
    static const uint8_t answer[] = {
        0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x99,
        0x08, 0x06, 0x00, 0x01, 0x08, 0x00, 0x06, 0x04, 0x00, 0x02, 0x52, 0x54,
        0x00, 0x12, 0x34, 0x99, 0x0a, 0x00, 0x02, 0x10, 0x52, 0x55, 0x0a, 0x00,
        0x02, 0x02, 0x0a, 0x00, 0x02, 0x02,
    };

    T_CASE("offload: what is left to do is not forgotten while the MAC address is asked for");
    begin_with(ALL, NULL);
    make(SYN, 0, 0, WND, NULL, 0);
    put32(IP_DST, IPV4(10, 0, 2, 3));       /* 那里只有 DNS，会得到 RST */
    g_f[IP_SRC + 3] = 16;                   /* 没有露过面的主机 */
    fix_ip();
    put16(TCP_CSUM, 0);
    put16(TCP_CSUM, (uint16_t)~ref_sum(ref_sum(6 + 20, g_f + IP_SRC, 8), g_f + TCP_HDR, 20));
    input(g_f, g_len);
    expect_raw(60, 0, 0, "ARP request");
    INPUT(answer);
    expect_raw(60, 34, 0, "RST");
    CHECK(g_nr_out == 1 && g_out[0].data[TCP_FLAGS] == (RST | ACK), "RST");
    CHECK_U64(ref_sum(ref_sum(6 + 20, g_out[0].data + IP_SRC, 8), g_out[0].data + TCP_HDR, 20), 0xffff,
              "checksum");
}

/* ------------------------------------------------------------------ */
/* 从 guest 收                                                         */
/* ------------------------------------------------------------------ */

static const struct usernet_offload unsummed = { .csum_start = 34, .csum_offset = 16 };
static const struct usernet_offload large = {
    .csum_start = 34, .csum_offset = 16, .gso_size = MSS4, .hdr_len = 54,
};

static void case_unsummed(void)
{
    static const uint8_t question[] = { 0x9c, 0x41, 0, 9, 0, 13, 0, 0, 'h', 'e', 'l', 'l', 'o' };

    T_CASE("offload: a checksum the guest has not computed is not checked");
    begin_with(0, NULL);                    /* 收不收和允许协议栈做什么无关 */
    open_conn();
    make(ACK, 1, 1, WND, "GET /", 5);
    put16(TCP_CSUM, 0x1234);
    input(g_f, g_len);
    expect_dropped(USERNET_TCP_BAD_CHECKSUM, "TCP without a word about it");
    input_todo(g_f, g_len, &unsummed);
    expect_seg(ACK, 1, 6, 0, "TCP");
    CHECK(g_stream->out_len == 5 && !memcmp(g_stream->out, "GET /", 5), "content");

    memcpy(g_f, syn, TCP_HDR);
    memcpy(g_f + UDP_HDR, question, sizeof(question));
    g_f[IP_PROTO] = 17;
    put16(IP_LEN, 20 + sizeof(question));
    put16(UDP_CSUM, 0x1234);
    fix_ip();
    memset(g_f + UDP_HDR + sizeof(question), 0, 60 - UDP_HDR - sizeof(question));
    input(g_f, 60);
    expect_dropped(USERNET_UDP_BAD_CHECKSUM, "UDP without a word about it");
    input_todo(g_f, 60, &unsummed);
    expect_sent(V4(192, 0, 2, 7), 9, "hello", 5, "UDP");

    T_CASE("offload: the checksums that are not left to others are still checked");
    put16(IP_CSUM, 0x1234);
    input_todo(g_f, 60, &unsummed);
    expect_dropped(USERNET_IPV4_BAD_CHECKSUM, "IPv4 header");
    g_f[IP_PROTO] = 1;
    g_f[UDP_HDR] = 8;
    fix_ip();
    input_todo(g_f, 60, &unsummed);
    expect_dropped(USERNET_ICMP_BAD_CHECKSUM, "ICMP");
}

/* 重组之后的校验和是整个包的，分片的网络头说不了它 */
static void case_fragments(void)
{
    uint8_t part[16] = { 0x9c, 0x41, 0, 9, 0, 16, 0x12, 0x34 };
    int i;

    T_CASE("offload: a reassembled packet is checked");
    begin_with(0, NULL);
    for (i = 0; i < 2; i++) {
        memcpy(g_f, syn, TCP_HDR);
        g_f[IP_PROTO] = 17;
        put16(IP_LEN, 28);
        put16(IP_FRAG, i ? 1 : 0x2000);
        fix_ip();
        memcpy(g_f + UDP_HDR, part + 8 * i, 8);
        memset(g_f + UDP_HDR + 8, 0, 60 - UDP_HDR - 8);
        input_todo(g_f, 60, &unsummed);
    }
    expect_dropped(USERNET_UDP_BAD_CHECKSUM, "both fragments");
}

static void case_large(void)
{
    const uint32_t most = 65535 - 40, fit = TCP_BUF_SIZE / most;
    struct seg s;
    unsigned i;

    T_CASE("offload: a frame that is not cut into segments yet");
    begin_with(0, NULL);
    open_conn();
    make(ACK, 1, 1, WND, g_content, most);
    input(g_f, g_len);
    expect_dropped(USERNET_ETH_BAD_LENGTH, "no segment size: such a frame cannot be on the wire");
    input_todo(g_f, g_len, &large);
    s = expect_seg(ACK, 1, 1 + most, 0, "one ACK for all of it");
    CHECK(s.wnd << TCP_WND_SHIFT == TCP_BUF_SIZE, "window %u", s.wnd);
    CHECK(g_stream->out_len == most && !memcmp(g_stream->out, g_content, most), "content");
    g_f[g_len] = 0;
    input_todo(g_f, 14 + 65535 + 1, &large);
    expect_dropped(USERNET_ETH_BAD_LENGTH, "longer than an IP packet can be");

    T_CASE("offload: only the part that fits into the window is taken");
    g_stream->room = 0;
    for (i = 0; i <= fit; i++) {            /* 前 fit 个放得下，最后一个只放得下开头 */
        make(ACK, 1 + (1 + i) * most, 1, WND, g_content + i, most);
        input_todo(g_f, g_len, &large);
    }
    s = expect_seg(ACK, 1, 1 + most + TCP_BUF_SIZE, 0, "the buffer is full");
    CHECK_U64(s.wnd, 0, "window");
    g_stream->room = sizeof(g_stream->out);
    ready();
    CHECK_U64(g_stream->out_len, most + TCP_BUF_SIZE, "bytes written");
    for (i = 0; i <= fit; i++)
        CHECK(!memcmp(g_stream->out + (1 + i) * most, g_content + i,
                      i < fit ? most : TCP_BUF_SIZE - fit * most), "content of segment %u", i);
}

int main(int argc, char **argv)
{
    size_t i;

    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    for (i = 0; i < sizeof(g_content); i++)
        g_content[i] = (uint8_t)(i * 7 + i / 256);
    case_checksum();
    case_segments();
    case_waiting();
    case_unsummed();
    case_fragments();
    case_large();
    usernet_destroy(g_un);
    return T_SUMMARY();
}
