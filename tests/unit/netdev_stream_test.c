/* tests/unit/netdev_stream_test.c — --netdev stream：字节流上的帧、流控、断开与重连（src/net/stream.c、
 * src/net/frame_reader.c、src/net/sock_addr.c）
 *
 * 判据来源：QEMU qapi/net.json 的 NetdevStreamOptions 和 net/stream_data.c（每一帧前面是 4 字节大端的
 * 长度，不带网络头），include/net/netdev.h 的约定（顺序不变、退回的帧不丢）。对面的进程由测试扮
 * 演，直接读写字节，不用被测代码的拼帧部分。
 */
#define _GNU_SOURCE
#include "netdev_socket_harness.h"

static char g_dir[] = "/tmp/netdev_stream_test.XXXXXX";
static char g_path[64];
static char g_unix[128], g_unix_server[160], g_unix_again[160];

/* ------------------------------------------------------------------ */
/* 对面的进程                                                          */
/* ------------------------------------------------------------------ */

static int peer_listen(void)
{
    struct sockaddr_un a = unix_addr(g_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

    unlink(g_path);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 4) < 0) {
        printf("cannot listen on %s: %s\n", g_path, strerror(errno));
        exit(2);
    }
    return fd;
}

static int peer_accept(int listen_fd)
{
    const bool came = ready(listen_fd, POLLIN);

    CHECK(came, "nobody connects");
    return !came ? -1 : accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
}

static int peer_connect(void)
{
    struct sockaddr_un a = unix_addr(g_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);

    CHECK(connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0, "connect: %s", strerror(errno));
    return fd;
}

static void peer_write(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;

    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);

        if (n < 0 && errno == EAGAIN && ready(fd, POLLOUT))
            continue;
        if (n <= 0) {
            CHECK(false, "send: %s", strerror(errno));
            return;
        }
        p += n;
        len -= (size_t)n;
    }
}

/* 一条记录，返回它的长度 */
static size_t record(uint8_t *p, size_t len, uint32_t tag)
{
    const uint32_t prefix = htonl((uint32_t)len);

    memcpy(p, &prefix, 4);
    fill_frame(p + 4, len, tag);
    return 4 + len;
}

static void peer_send(int fd, size_t len, uint32_t tag)
{
    static uint8_t buf[4 + FRAME_MAX];

    peer_write(fd, buf, record(buf, len, tag));
}

static bool peer_read(int fd, void *buf, size_t len)
{
    uint8_t *p = buf;

    while (len) {
        ssize_t n = read(fd, p, len);

        if (n < 0 && errno == EAGAIN && ready(fd, POLLIN))
            continue;
        if (n <= 0)
            return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

/* 下一条记录必须是这一帧 */
static void peer_expect(int fd, size_t len, uint32_t tag)
{
    static uint8_t frame[FRAME_MAX];
    uint32_t prefix;

    if (!peer_read(fd, &prefix, sizeof(prefix))) {
        CHECK(false, "frame %u did not arrive", tag);
        return;
    }
    CHECK_U64(ntohl(prefix), len, "length of frame %u", tag);
    if (ntohl(prefix) == len)
        CHECK(peer_read(fd, frame, len) && frame_ok(frame, len, tag), "frame %u is damaged", tag);
}

static void peer_expect_eof(int fd)
{
    uint8_t b;

    CHECK(!peer_read(fd, &b, 1), "the connection is still open");
}

/* ------------------------------------------------------------------ */

static void expect_bad(const char *props, const char *why)
{
    struct netdev *nd = NULL;
    char arg[512];

    log_clear();
    snprintf(arg, sizeof(arg), "stream,id=n0%s", props);
    CHECK(netdev_parse(arg, &nd) != VMM_OK && log_has(why), "'%s': expected '%s', got: %s", arg,
          why, g_log);
}

static void case_parse(void)
{
    char longer[200];

    T_CASE("parse: an address is unix with a path, or inet with a number and a port");
    expect_bad("", "addr.type= must be unix or inet");
    expect_bad(",addr.type=fd,addr.path=3", "must be unix or inet");
    expect_bad(",addr.type=unix", "takes addr.path=");
    expect_bad(",addr.type=unix,addr.path=", "takes addr.path=");
    expect_bad(",addr.type=unix,addr.path=/x,addr.port=1", "takes addr.path=");
    expect_bad(",addr.type=inet,addr.host=127.0.0.1", "takes addr.host=");
    expect_bad(",addr.type=inet,addr.port=1", "takes addr.host=");
    expect_bad(",addr.type=inet,addr.host=localhost,addr.port=1", "numeric address");
    expect_bad(",addr.type=inet,addr.host=127.0.0.1,addr.port=http", "with a number");
    expect_bad(",addr.type=inet,addr.host=::1,addr.port=1,addr.path=/x", "takes addr.host=");
    memset(longer, 'x', sizeof(longer));
    memcpy(longer, ",addr.type=unix,addr.path=/", 27);
    longer[27 + 107] = '\0';
    expect_bad(longer, "1 to 107 bytes");

    T_CASE("parse: only the side that connects can do so again");
    expect_bad(",addr.type=unix,addr.path=/x,server=on,reconnect-ms=5", "reconnect-ms=");
    expect_bad(",addr.type=unix,addr.path=/x,queues=2", "unknown property 'queues'");
}

/* 一个方向上每帧的内容都不同，长度取边界 */
static void case_frames(bool vnet_hdr)
{
    static const size_t len[] = { FRAME_MIN, 60, 1514, 65534, FRAME_MAX };
    int l = peer_listen(), fd;
    unsigned i;

    CHECK(nic_start(g_unix, vnet_hdr), "netdev_open: %s", g_log);
    fd = peer_accept(l);
    wait_log("connected, to");
    for (i = 0; i < sizeof(len) / sizeof(len[0]); i++) {
        CHECK_U64(nic_send(len[i], 100 + i), VMM_OK, "send %zu bytes", len[i]);
        peer_expect(fd, len[i], 100 + i);
        peer_send(fd, len[i], 200 + i);
        nic_expect(i, len[i], 200 + i);
    }
    CHECK(!netdev_has_offload(g_nic.nd), "there is no place for a virtio header on the stream");
    nic_stop();
    peer_expect_eof(fd);
    close(fd);
    close(l);
}

/* 三条记录，切成每次 step 字节：前缀和内容的每个位置都会成为边界 */
/* 比接收缓冲长的一段流。缓冲的大小不是一条记录的整数倍，末尾总会切断一帧 */
#define LONG_STREAM  20
#define LONG_LEN     40000

static void case_split(void)
{
    static uint8_t buf[256], stream[LONG_STREAM * (4 + LONG_LEN)];
    size_t len = 0, step, off;
    unsigned n = 0;
    int l = peer_listen(), fd;

    T_CASE("receive: frames cut at any position are put together again");
    len += record(buf, FRAME_MIN, 1);
    len += record(buf + len, 60, 2);
    len += record(buf + len, 23, 3);
    CHECK(nic_start(g_unix, true), "netdev_open: %s", g_log);
    fd = peer_accept(l);
    for (step = 1; step <= len && !t_case_fails; step++) {
        for (off = 0; off < len; off += step) {
            peer_write(fd, buf + off, len - off < step ? len - off : step);
            if (step < 16)
                nic_barrier();          /* 每一小段都是单独读到的 */
        }
        nic_expect(n++, FRAME_MIN, 1);
        nic_expect(n++, 60, 2);
        nic_expect(n++, 23, 3);
    }

    T_CASE("receive: a stream that never pauses between two frames");
    for (step = 0; step < LONG_STREAM; step++)
        record(stream + step * (4 + LONG_LEN), LONG_LEN, 100 + (uint32_t)step);
    /* 每次读到的都停在一帧中间，缓冲因此从来不会空，只能一直往后用 */
    for (off = 0; off < sizeof(stream); off += len) {
        len = off ? 4 + LONG_LEN : 1000;
        len = len < sizeof(stream) - off ? len : sizeof(stream) - off;
        peer_write(fd, stream + off, len);
        nic_barrier();
    }
    for (step = 0; step < LONG_STREAM; step++)
        nic_expect(n++, LONG_LEN, 100 + (uint32_t)step);
    nic_stop();
    close(fd);
    close(l);
}

static void case_bad_length(void)
{
    static const uint32_t bad[] = { 0, FRAME_MIN - 1, FRAME_MAX + 1, UINT32_MAX };
    uint8_t buf[8] = { 0 };
    int l = peer_listen(), fd;
    char why[64];
    unsigned i;

    T_CASE("receive: a length no frame can have ends the connection, the frames before it count");
    CHECK(nic_start(g_unix_again, true), "netdev_open: %s", g_log);
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        const uint32_t prefix = htonl(bad[i]);

        fd = peer_accept(l);
        peer_send(fd, 60, i);
        memcpy(buf, &prefix, 4);
        peer_write(fd, buf, sizeof(buf));
        nic_expect(i, 60, i);
        snprintf(why, sizeof(why), "it sent a frame length of %u", bad[i]);
        wait_log(why);
        peer_expect_eof(fd);
        close(fd);
    }
    nic_stop();
    close(l);
}

/* 每帧带着自己的编号，少一帧、多一帧、换了次序都对不上 */
#define FLOOD_LEN  30000

static void case_rx_backpressure(void)
{
    static uint8_t buf[4 + FLOOD_LEN];
    int l = peer_listen(), fd;
    unsigned sent = 0, i;
    size_t left = 0;
    ssize_t n;

    T_CASE("receive: a NIC without buffers stops the sender, no frame is lost");
    CHECK(nic_start(g_unix, true), "netdev_open: %s", g_log);
    fd = peer_accept(l);
    nic_set_full(true);
    peer_send(fd, FLOOD_LEN, sent++);
    nic_wait_refused();
    /* 写到写不动，并且对方处理完之后还是写不动 */
    while (sent < MAX_FRAMES) {
        size_t len = record(buf, FLOOD_LEN, sent);

        if (!left)
            left = len;
        n = send(fd, buf + len - left, left, MSG_NOSIGNAL);
        if (n < 0) {
            struct pollfd p = { .fd = fd, .events = POLLOUT };

            nic_barrier();
            nic_barrier();
            if (poll(&p, 1, 0) == 0)
                break;
            continue;
        }
        left -= (size_t)n;
        sent += !left;
    }
    CHECK(sent > 1 && sent < MAX_FRAMES, "%u frames were taken from the sender", sent);
    CHECK_U64(nic_received(), 0, "frames given to a NIC without buffers");
    nic_check_idle();
    nic_set_full(false);
    if (left) {
        size_t len = record(buf, FLOOD_LEN, sent++);

        peer_write(fd, buf + len - left, left);
    }
    for (i = 0; i < sent && !t_case_fails; i++)
        nic_expect(i, FLOOD_LEN, i);
    nic_stop();
    close(fd);
    close(l);
}

/* pcap 文件里有几条记录：24 字节的文件头，每条前面 16 字节，第三个字段是长度 */
static unsigned pcap_records(const char *path)
{
    uint32_t h[4];
    unsigned n = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);

    if (fd < 0 || lseek(fd, 24, SEEK_SET) < 0)
        return 0;
    while (read(fd, h, sizeof(h)) == sizeof(h) && lseek(fd, h[2], SEEK_CUR) > 0)
        n++;
    close(fd);
    return n;
}

static void case_tx_backpressure(void)
{
    int l = peer_listen(), fd, r = VMM_OK;
    char arg[256], pcap[80];
    unsigned sent = 0, i;

    T_CASE("transmit: a slow peer stops the NIC, which is told to go on, no frame is lost");
    snprintf(pcap, sizeof(pcap), "%s/pcap", g_dir);
    snprintf(arg, sizeof(arg), "%s,pcap=%s", g_unix, pcap);
    CHECK(nic_start(arg, true), "netdev_open: %s", g_log);
    fd = peer_accept(l);
    wait_log("connected, to");
    while (sent < MAX_FRAMES) {
        r = nic_send(FLOOD_LEN, sent);
        if (r == VMM_OK) {
            sent++;
            continue;
        }
        /* 网线满了，但后端可能还没有来得及搬走。搬过之后还是满的才是对方太慢 */
        nic_barrier();
        if (sem_trywait(&g_nic.tx_ready) != 0)
            break;
    }
    CHECK_U64(r, NETDEV_TX_FULL, "result");
    CHECK(sent > 1 && sent < MAX_FRAMES, "%u frames were taken from the NIC", sent);
    nic_check_idle();
    for (i = 0; i < sent && !t_case_fails; i++)
        peer_expect(fd, FLOOD_LEN, i);
    sem_wait_for(&g_nic.tx_ready, "the call to go on");
    CHECK_U64(nic_send(60, 7), VMM_OK, "the frame that was refused");
    peer_expect(fd, 60, 7);
    nic_stop();
    CHECK(log_has("pauses, 0 errors"), "a frame was lost: %s", g_log);
    /* 最后一帧先被退回、再发出，只算一次。它之前退回的那些后来也都发了 */
    CHECK_U64(pcap_records(pcap), sent + 1, "frames in the pcap file");
    unlink(pcap);
    close(fd);
    close(l);
}

/* 内核把 unix 字节流上的一次写入分成几块，每块最多是发送缓冲的一半。一批比它大，连接就会在一批的
 * 中间写满，只写进去前面的部分 */
#define BATCH  4

static void case_tx_partial(void)
{
    int l = peer_listen(), fd;
    unsigned sent = 0, i;
    int r = VMM_OK;

    T_CASE("transmit: a write that takes only the first part of a batch");
    CHECK(nic_start(g_unix, true), "netdev_open: %s", g_log);
    fd = peer_accept(l);
    wait_log("connected, to");
    while (r == VMM_OK && sent < MAX_FRAMES) {
        nic_hold();
        for (i = 0; i < BATCH && (r = nic_send(FLOOD_LEN, sent)) == VMM_OK; i++)
            sent++;
        nic_release();
        nic_barrier();
    }
    CHECK(sent > BATCH && sent < MAX_FRAMES, "%u frames were taken from the NIC", sent);
    for (i = 0; i < sent && !t_case_fails; i++)
        peer_expect(fd, FLOOD_LEN, i);
    nic_stop();
    close(fd);
    close(l);
}

static void case_reconnect(void)
{
    uint8_t half[4 + 60];
    int l, fd;

    T_CASE("reconnect: the peer may start later than the guest");
    unlink(g_path);
    CHECK(nic_start(g_unix_again, true), "netdev_open: %s", g_log);
    CHECK(log_has("trying again"), "log: %s", g_log);
    CHECK_U64(nic_send(60, 1), VMM_OK, "a frame nobody can get");
    nic_barrier();
    l = peer_listen();
    fd = peer_accept(l);
    wait_log("connected, to");
    CHECK_U64(nic_send(60, 2), VMM_OK, "send");
    peer_expect(fd, 60, 2);             /* 之前的那一帧没有留到现在 */

    T_CASE("reconnect: half a frame of the old connection is not mixed into the new one");
    record(half, 60, 3);
    peer_write(fd, half, 30);
    nic_barrier();
    close(fd);
    wait_log("it closed the connection");
    fd = peer_accept(l);
    wait_log("connected, to");
    peer_send(fd, 60, 4);
    nic_expect(0, 60, 4);

    T_CASE("reconnect: neither is what the old peer did not read");
    while (nic_send(FLOOD_LEN, 5) == VMM_OK || (nic_barrier(), sem_trywait(&g_nic.tx_ready) == 0))
        ;
    close(fd);
    wait_log("disconnected from");
    fd = peer_accept(l);
    wait_log("connected, to");
    nic_barrier();
    CHECK_U64(nic_send(60, 6), VMM_OK, "send");
    peer_expect(fd, 60, 6);
    close(fd);
    close(l);
    nic_stop();
    CHECK(log_has("frames of the guest were dropped while nobody was connected"), "%s", g_log);
}

static void case_no_reconnect(void)
{
    int l, fd;

    T_CASE("no reconnect-ms: a peer that is not there is an error at the start");
    unlink(g_path);
    CHECK(!nic_start(g_unix, true), "opened");
    CHECK(log_has("cannot connect to"), "log: %s", g_log);

    T_CASE("no reconnect-ms: the guest goes on alone after the peer has left");
    l = peer_listen();
    CHECK(nic_start(g_unix, true), "netdev_open: %s", g_log);
    fd = peer_accept(l);
    wait_log("connected, to");
    close(fd);
    wait_log("disconnected from");
    nic_barrier();
    CHECK_U64(nic_send(60, 1), VMM_OK, "send");
    nic_stop();
    close(l);
}

static void case_server(void)
{
    struct stat st = { 0 };
    int first, second;

    T_CASE("server: only the same user can connect, the next client waits for the first to leave");
    CHECK(nic_start(g_unix_server, true), "netdev_open: %s", g_log);
    CHECK(stat(g_path, &st) == 0 && (st.st_mode & 0777) == 0600, "mode %o", st.st_mode & 0777);
    first = peer_connect();
    wait_log("connected, a client of");
    second = peer_connect();
    peer_send(second, 60, 20);
    peer_send(first, 60, 10);
    nic_expect(0, 60, 10);
    nic_barrier();
    CHECK_U64(nic_received(), 1, "frames, the second client is not connected yet");
    close(first);
    nic_expect(1, 60, 20);
    CHECK_U64(nic_send(60, 21), VMM_OK, "send");
    peer_expect(second, 60, 21);

    /* 网卡不收，所以也没有在读这个连接；它断开之后要让给下一个 */
    T_CASE("server: a client that leaves while the NIC has no buffers is noticed");
    nic_set_full(true);
    while (send(second, g_log, sizeof(g_log), MSG_NOSIGNAL) > 0 && !log_has("frame length"))
        ;
    close(second);
    first = peer_connect();
    wait_log("connected, a client of");
    nic_set_full(false);
    close(first);
    nic_stop();
    CHECK(access(g_path, F_OK) != 0, "the socket was left behind");
}

/* 挂断的时候线上还有整帧等着网卡 */
static void case_hangup_while_blocked(void)
{
    int fd, next, i;

    T_CASE("server: a client that leaves behind frames the NIC cannot take is replaced");
    CHECK(nic_start(g_unix_server, true), "netdev_open: %s", g_log);
    nic_set_full(true);
    fd = peer_connect();
    /* 网线装不下这么多，后端停在其中一帧上 */
    for (i = 0; i < 20; i++)
        peer_send(fd, FLOOD_LEN, 1);
    nic_wait_refused();
    nic_barrier();
    close(fd);
    wait_log("disconnected from");
    next = peer_connect();
    wait_log("connected, a client of");
    CHECK_U64(nic_send(60, 2), VMM_OK, "send");
    peer_expect(next, 60, 2);
    nic_stop();
    close(next);
}

/* ------------------------------------------------------------------ */
/* TCP                                                                 */
/* ------------------------------------------------------------------ */

#define PORT       40000
/* 别的用例没有用过，否则它可能还处于 TIME_WAIT，内核就不会选它 */
#define SELF_PORT  40001

static struct sockaddr_in loopback(uint16_t port)
{
    return (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(port),
                                 .sin_addr = { htonl(INADDR_LOOPBACK) } };
}

static void case_tcp(void)
{
    struct sockaddr_in a = loopback(PORT);
    const int one = 1;
    int l, fd;

    T_CASE("tcp: connect");
    l = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(l, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(l, 1) < 0)
        exit(2);
    CHECK(nic_start("stream,id=n0,addr.type=inet,addr.host=127.0.0.1,addr.port=40000", true),
          "netdev_open: %s", g_log);
    fd = peer_accept(l);
    wait_log("connected, to 127.0.0.1:40000");
    CHECK_U64(nic_send(FRAME_MAX, 1), VMM_OK, "send");
    peer_expect(fd, FRAME_MAX, 1);
    peer_send(fd, FRAME_MAX, 2);
    nic_expect(0, FRAME_MAX, 2);
    nic_stop();
    close(fd);
    close(l);

    T_CASE("tcp: nobody listens, which is known only later");
    CHECK(nic_start("stream,id=n0,addr.type=inet,addr.host=127.0.0.1,addr.port=40000", true),
          "netdev_open: %s", g_log);
    wait_log("the guest has no network");
    nic_stop();

    T_CASE("tcp: listen, IPv6");
    CHECK(nic_start("stream,id=n0,server=on,addr.type=inet,addr.host=::1,addr.port=40000", true),
          "netdev_open: %s", g_log);
    CHECK(log_has("waiting for a client on [::1]:40000"), "%s", g_log);
    {
        struct sockaddr_in6 six = { .sin6_family = AF_INET6, .sin6_port = htons(PORT),
                                    .sin6_addr = IN6ADDR_LOOPBACK_INIT };

        fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
        CHECK(connect(fd, (struct sockaddr *)&six, sizeof(six)) == 0, "%s", strerror(errno));
        fcntl(fd, F_SETFL, O_NONBLOCK);
    }
    peer_send(fd, 60, 3);
    nic_expect(0, 60, 3);
    nic_stop();
    close(fd);
}

/* 让内核给发起连接的一方挑端口时只有这一个可挑 */
static void case_tcp_self(void)
{
    struct sockaddr_in a = loopback(SELF_PORT);
    const int one = 1;
    int l, fd;

    T_CASE("tcp: a connection to itself does not count");
    CHECK(write_text("/proc/sys/net/ipv4/ip_local_port_range", "40001 40001"), "port range");
    CHECK(nic_start("stream,id=n0,addr.type=inet,addr.host=127.0.0.1,addr.port=40001,"
                    "reconnect-ms=5", true), "netdev_open: %s", g_log);
    wait_log("cannot connect to 127.0.0.1:40001: Connection refused");
    CHECK(!log_has("connected, to"), "%s", g_log);
    CHECK(write_text("/proc/sys/net/ipv4/ip_local_port_range", "50000 60000"), "port range");
    /* 旧的端口范围下的最后一次尝试可能还占着端口，等它失败 */
    wait_log("cannot connect to");
    wait_log("cannot connect to");
    l = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    CHECK(bind(l, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(l, 1) == 0, "%s", strerror(errno));
    fd = peer_accept(l);
    wait_log("connected, to");
    CHECK_U64(nic_send(60, 1), VMM_OK, "send");
    peer_expect(fd, 60, 1);
    nic_stop();
    close(fd);
    close(l);
}

int main(int argc, char **argv)
{
    bool netns;

    T_MAIN_BEGIN();
    /* 只兜挂死，正常几秒 */
    T_HANG_GUARD(60);
    netns = enter_netns();
    if (!mkdtemp(g_dir))
        exit(2);
    snprintf(g_path, sizeof(g_path), "%s/s", g_dir);
    snprintf(g_unix, sizeof(g_unix), "stream,id=n0,addr.type=unix,addr.path=%s", g_path);
    snprintf(g_unix_again, sizeof(g_unix_again), "%s,reconnect-ms=5", g_unix);
    snprintf(g_unix_server, sizeof(g_unix_server), "%s,server=on", g_unix);

    case_parse();
    T_CASE("frames: 4 bytes of length in front, nothing else, both directions");
    case_frames(false);
    T_CASE("frames: the same for a NIC with virtio net headers, which stay on this side");
    case_frames(true);
    case_split();
    case_bad_length();
    case_rx_backpressure();
    case_tx_backpressure();
    case_tx_partial();
    case_reconnect();
    case_no_reconnect();
    case_server();
    case_hangup_while_blocked();
    if (netns) {
        case_tcp();
        case_tcp_self();
    } else {
        printf("  SKIP TCP: no unprivileged user namespaces\n");
    }
    unlink(g_path);
    rmdir(g_dir);
    return T_SUMMARY();
}
