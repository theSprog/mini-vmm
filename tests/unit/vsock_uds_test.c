/* tests/unit/vsock_uds_test.c — vsock 的 unix socket 后端：握手、连接、关闭
 *
 * 链接真实的 vsock/uds.c 和 unix_listen.c，用真的 unix socket。协议层是替身，只记下被怎样
 * 调用。事件循环是一个由用例手动驱动的 epoll：fd 用边沿触发登记，漏读一次就再也等不到
 * 事件，只有真的 epoll 才测得出来；手动驱动则让每一步都有确定的先后。
 *
 * 判据取自 include/vsock/uds.h 里的约定（和 Firecracker 的 docs/vsock.md 相同）：
 * host 连 PATH，发 "CONNECT <port>\n"，得到 "OK <port>\n"；guest 连端口 P 时本后端去连
 * PATH_P。
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "vsock/uds.h"
#include "harness.h"

int vmm_log_level = -1;
static char g_last_log[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* 手动驱动的事件循环                                                   */
/* ------------------------------------------------------------------ */

static int g_ep;
static struct slot { int fd; evl_handler_fn fn; void *opaque; } g_slot[256];

static struct slot *slot_of(int fd)
{
    unsigned i;

    for (i = 0; i < 256; i++)
        if (g_slot[i].fn && g_slot[i].fd == fd)
            return &g_slot[i];
    return NULL;
}

static struct epoll_event event_for(struct slot *s, uint32_t events)
{
    return (struct epoll_event){ .events = events, .data.ptr = s };
}

int evl_add(struct event_loop *l, int fd, uint32_t events, evl_handler_fn fn, void *opaque)
{
    struct slot *s = g_slot;
    struct epoll_event e;

    (void)l;
    while (s->fn)
        s++;
    *s = (struct slot){ fd, fn, opaque };
    e = event_for(s, events);
    return epoll_ctl(g_ep, EPOLL_CTL_ADD, fd, &e) == 0 ? VMM_OK : VMM_ERR_SYS;
}

int evl_mod(struct event_loop *l, int fd, uint32_t events)
{
    struct epoll_event e = event_for(slot_of(fd), events);

    (void)l;
    return epoll_ctl(g_ep, EPOLL_CTL_MOD, fd, &e) == 0 ? VMM_OK : VMM_ERR_SYS;
}

int evl_del(struct event_loop *l, int fd)
{
    struct slot *s = slot_of(fd);

    (void)l;
    CHECK(s, "only registered fds are removed");
    CHECK(epoll_ctl(g_ep, EPOLL_CTL_DEL, fd, NULL) == 0, "the fd is still open");
    s->fn = NULL;
    return VMM_OK;
}

/* 处理到没有事件为止，返回回调的次数。epoll_wait 一次只取一个，这样槽位不会在一批里被
 * 复用。次数有上限：水平触发的事件没有人处理时会一直报 */
static unsigned run(void)
{
    struct epoll_event e;
    unsigned n = 0;

    while (n < 1000 && epoll_wait(g_ep, &e, 1, 0) == 1) {
        struct slot *s = e.data.ptr;

        s->fn(s->opaque, s->fd, e.events);
        n++;
    }
    CHECK(n < 1000, "events come to an end");
    return n;
}

/* ------------------------------------------------------------------ */
/* 协议层的替身                                                        */
/* ------------------------------------------------------------------ */

struct vsock_conn { struct vsock_stream *s; unsigned r, w, hup; };
static struct vsock_conn g_conn[8];
static unsigned g_nr_conn;
static uint32_t g_port;
static bool g_full;

struct vsock_conn *vsock_host_connect(struct vsock *v, struct vsock_stream *s, uint32_t port)
{
    struct vsock_conn *c = &g_conn[g_nr_conn];

    CHECK_PTR(v, (void *)0x1234, "the protocol instance");
    if (g_full)
        return NULL;
    g_nr_conn++;
    *c = (struct vsock_conn){ .s = s };
    g_port = port;
    return c;
}

void vsock_host_ready(struct vsock_conn *c, bool r, bool w, bool hup)
{
    c->r += r;
    c->w += w;
    c->hup += hup;
}

/* ------------------------------------------------------------------ */
/* host 的程序                                                         */
/* ------------------------------------------------------------------ */

static char g_dir[] = "/tmp/vsock_uds_test.XXXXXX";
static char g_path[64];
static struct vmm_vm g_vm;
static struct vsock_uds g_u = { .name = "vsock", .path = g_path, .vm = &g_vm,
                                .vsock = (struct vsock *)0x1234 };
static const struct vsock_host_ops *ops = &vsock_uds_ops;

static struct sockaddr_un addr(const char *suffix)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };

    snprintf(a.sun_path, sizeof(a.sun_path), "%s%s", g_path, suffix);
    return a;
}

static int client(void)
{
    struct sockaddr_un a = addr("");
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);

    CHECK(connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0, "connect: %s", strerror(errno));
    return fd;
}

static int server(const char *suffix, int backlog)
{
    struct sockaddr_un a = addr(suffix);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);

    unlink(a.sun_path);
    CHECK(bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(fd, backlog) == 0, "listen");
    return fd;
}

static void say(int fd, const char *text)
{
    CHECK(send(fd, text, strlen(text), MSG_NOSIGNAL) == (ssize_t)strlen(text), "client sends");
    run();
}

/* 对端已经关闭：读到 EOF，或者还有它没读的数据时是 ECONNRESET */
static bool closed_by_peer(int fd)
{
    char c;
    ssize_t n = recv(fd, &c, 1, 0);

    return n == 0 || (n < 0 && errno == ECONNRESET);
}

static unsigned open_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    unsigned n = 0;

    while (readdir(d))
        n++;
    closedir(d);
    return n;
}

static struct vsock_conn *connected(int fd, const char *line)
{
    unsigned before = g_nr_conn;

    say(fd, line);
    CHECK_U64(g_nr_conn, before + 1, "handshake complete");
    return &g_conn[g_nr_conn - 1];
}

/* 收尾：没有流留在后端里，fd 数回到开始时 */
static void finish(unsigned fds)
{
    while (g_nr_conn)
        ops->close(g_conn[--g_nr_conn].s);
    run();
    CHECK(LIST_EMPTY(&g_u.handshakes) && LIST_EMPTY(&g_u.closing), "no stream left");
    CHECK_U64(g_u.nr_handshakes, 0, "no handshake left");
    CHECK_U64(open_fds(), fds, "no fd left");
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_handshake(void)
{
    static const struct { const char *what, *part[3]; uint32_t port; const char *data; } t[] = {
        { "in one piece", { "CONNECT 80\n" }, 80, "" },
        { "in pieces", { "CONN", "ECT 8", "0\n" }, 80, "" },
        { "with data right behind it", { "CONNECT 7\nhello\n" }, 7, "hello\n" },
        { "largest port", { "CONNECT 4294967295\nx" }, UINT32_MAX, "x" },
    };
    unsigned i, j, fds = open_fds();
    char buf[64];

    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        struct iovec iov[2] = { { buf, 2 }, { buf + 2, sizeof(buf) - 2 } };
        const size_t len = strlen(t[i].data);
        struct vsock_stream *s;
        int fd = client();

        T_CASE(t[i].what);
        for (j = 0; j < 3 && t[i].part[j]; j++) {
            CHECK_U64(g_nr_conn, 0, "not before the line is complete");
            say(fd, t[i].part[j]);
        }
        CHECK_U64(g_nr_conn, 1, "handed to the protocol layer");
        CHECK_U64(g_port, t[i].port, "guest port");
        s = g_conn[0].s;
        CHECK(recv(fd, buf, sizeof(buf), 0) < 0 && errno == EAGAIN, "no answer yet");
        ops->accepted(s, 1073741824);
        CHECK_U64(recv(fd, buf, sizeof(buf), 0), 14, "one line");
        CHECK(!memcmp(buf, "OK 1073741824\n", 14), "answer");
        CHECK_U64(ops->read(s, iov, 2), len ? len : (uint64_t)-EAGAIN, "only data is left");
        CHECK(!memcmp(buf, t[i].data, len), "data");
        close(fd);
        finish(fds);
    }
}

static void case_bad_handshake(void)
{
    static const char *const t[] = {
        "HELLO 80\n", "CONNECT\n", "CONNECT \n", "CONNECT 80x\n", "CONNECT -1\n", "CONNECT  8\n",
        "CONNECT 4294967296\n", "CONNECT 0000000000000080\n", "\n", "connect 80\n",
        "no newline in sight anywhere",
    };
    unsigned i, fds = open_fds();
    int fd;

    T_CASE("anything but CONNECT is refused");
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        fd = client();
        say(fd, t[i]);
        CHECK_U64(g_nr_conn, 0, "%s", t[i]);
        CHECK(closed_by_peer(fd), "closed after %s", t[i]);
        close(fd);
    }
    T_CASE("the client gives up during the handshake");
    fd = client();
    run();
    close(fd);
    run();
    fd = client();
    say(fd, "CONNECT 8");
    shutdown(fd, SHUT_WR);
    run();
    CHECK(closed_by_peer(fd), "a line that will never be complete");
    close(fd);
    T_CASE("the protocol layer has no room");
    g_full = true;
    fd = client();
    say(fd, "CONNECT 80\n");
    CHECK(closed_by_peer(fd), "closed");
    g_full = false;
    close(fd);
    finish(fds);
}

static void case_handshake_limit(void)
{
    int fd[VSOCK_UDS_MAX_HANDSHAKES + 1];
    unsigned i, fds = open_fds();

    T_CASE("clients that never say CONNECT");
    for (i = 0; i <= VSOCK_UDS_MAX_HANDSHAKES; i++) {
        fd[i] = client();
        run();
    }
    CHECK(closed_by_peer(fd[VSOCK_UDS_MAX_HANDSHAKES]), "one too many");
    connected(fd[0], "CONNECT 80\n");
    close(fd[VSOCK_UDS_MAX_HANDSHAKES]);
    fd[VSOCK_UDS_MAX_HANDSHAKES] = client();
    connected(fd[VSOCK_UDS_MAX_HANDSHAKES], "CONNECT 81\n");
    for (i = 0; i <= VSOCK_UDS_MAX_HANDSHAKES; i++)
        close(fd[i]);
    run();
    finish(fds);
}

static void case_guest_connects(void)
{
    unsigned fds = open_fds(), i;
    struct vsock_conn c = { 0 };
    struct sockaddr_un a = addr("_5000");
    struct iovec iov = { (void *)"abc", 3 };
    int l, fd;

    T_CASE("the guest connects");
    CHECK(!ops->connect(&g_u, 5000, &c), "no socket");
    l = server("_5000", 0);
    c.s = ops->connect(&g_u, 5000, &c);
    CHECK(c.s, "connected");
    run();
    CHECK(c.w && !c.r && !c.hup, "writable, nothing to read");
    CHECK(!ops->connect(&g_u, 5000, &c), "a full backlog counts as nobody listening");
    CHECK(!ops->connect(&g_u, 50, &c), "another port");
    fd = accept(l, NULL, NULL);
    CHECK_U64(ops->write(c.s, &iov, 1), 3, "write");
    CHECK_U64(send(fd, "de", 2, 0), 2, "the server writes");
    run();
    CHECK_U64(c.r, 1, "told once");
    CHECK_U64(run(), 0, "and not again");
    CHECK_U64(send(fd, "f", 1, 0), 1, "the server writes more");
    run();
    CHECK_U64(c.r, 2, "new data is a new event even if the old was not read");
    ops->close(c.s);
    i = c.r + c.w + c.hup;
    run();
    CHECK_U64(c.r + c.w + c.hup, i, "no event after close");
    close(fd);
    close(l);
    CHECK(!ops->connect(&g_u, 5000, &c), "a socket file without a listener");
    unlink(a.sun_path);
    finish(fds);
}

static void case_flow(void)
{
    static char block[65536];
    unsigned fds = open_fds(), w;
    struct iovec iov = { block, sizeof(block) };
    struct vsock_conn *c;
    int fd = client();
    ssize_t r;
    uint64_t total = 0, got = 0;

    T_CASE("the host reads slowly");
    c = connected(fd, "CONNECT 1\n");
    while ((r = ops->write(c->s, &iov, 1)) > 0)
        total += (uint64_t)r;
    CHECK_U64(r, -EAGAIN, "no room");
    run();
    w = c->w;
    while ((r = recv(fd, block, sizeof(block), 0)) > 0)
        got += (uint64_t)r;
    CHECK_U64(got, total, "nothing lost");
    run();
    CHECK(c->w > w, "told when there is room again");
    CHECK_U64(ops->write(c->s, &iov, 1), sizeof(block), "and there is");
    close(fd);
    finish(fds);
}

static void case_ends(void)
{
    char b[16];
    struct iovec iov = { b, sizeof(b) };
    unsigned fds = open_fds();
    struct vsock_conn *c;
    int fd;

    T_CASE("the host finishes sending, then closes");
    fd = client();
    c = connected(fd, "CONNECT 1\nab");
    shutdown(fd, SHUT_WR);
    run();
    CHECK(c->r && !c->hup, "end of data is a read event, not a hangup");
    CHECK_U64(ops->read(c->s, &iov, 1), 2, "data first");
    CHECK_U64(ops->read(c->s, &iov, 1), 0, "then the end");
    CHECK_U64(ops->write(c->s, &iov, 1), 16, "the other direction is open");
    CHECK_U64(recv(fd, b, 16, 0), 16, "the host reads it");
    close(fd);
    run();
    CHECK(c->hup, "hangup");
    CHECK_U64(ops->write(c->s, &iov, 1), -EPIPE, "nobody reads any more");
    ops->shutdown(c->s, SHUT_WR);

    T_CASE("the host closes with unread data");
    fd = client();
    c = connected(fd, "CONNECT 1\n");
    CHECK_U64(ops->write(c->s, &iov, 1), 16, "data for the host");
    close(fd);
    run();
    CHECK(c->hup && c->r, "hangup");
    CHECK_U64(ops->read(c->s, &iov, 1), -ECONNRESET, "the host threw data away");

    T_CASE("what the host sees when the guest shuts down");
    fd = client();
    c = connected(fd, "CONNECT 1\n");
    ops->shutdown(c->s, SHUT_WR);
    CHECK_U64(recv(fd, b, 1, 0), 0, "end of data");
    CHECK_U64(send(fd, "x", 1, MSG_NOSIGNAL), 1, "still allowed to send");
    ops->shutdown(c->s, SHUT_RD);
    CHECK(send(fd, "x", 1, MSG_NOSIGNAL) < 0 && errno == EPIPE, "not any more");
    close(fd);
    finish(fds);
}

/* close 和 listen 会在 vCPU 线程上调用 */
static void *close_all(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_vm.io_lock);
    ops->close(g_conn[0].s);
    ops->close(g_conn[1].s);
    ops->listen(&g_u, false);
    pthread_mutex_unlock(&g_vm.io_lock);
    return NULL;
}

static void case_reset(void)
{
    unsigned fds = open_fds();
    pthread_t t;
    int a = client(), b = client(), late;

    T_CASE("device reset from another thread");
    connected(a, "CONNECT 1\n");
    connected(b, "CONNECT 2\n");
    CHECK(send(b, "pending", 7, 0) == 7, "an event that arrives together with the close");
    pthread_create(&t, NULL, close_all, NULL);
    pthread_join(t, NULL);
    g_nr_conn = 0;
    run();
    CHECK(closed_by_peer(a) && closed_by_peer(b), "clients see it");
    late = client();
    CHECK(send(late, "CONNECT 3\n", 10, 0) == 10, "a client while the driver is not ready");
    CHECK_U64(run(), 0, "waits in the backlog");
    ops->listen(&g_u, true);
    run();
    CHECK_U64(g_nr_conn, 1, "served once the driver is back");
    close(a);
    close(b);
    close(late);
    finish(fds);
}

static void case_paths(void)
{
    char longest[200];
    struct stat st;
    unsigned n;
    int fd;

    T_CASE("the socket file");
    CHECK(stat(g_path, &st) == 0 && S_ISSOCK(st.st_mode), "exists");
    CHECK_U64(st.st_mode & 0777, 0600, "for the user only");
    vsock_uds_close(&g_u);
    CHECK(stat(g_path, &st) != 0, "removed at the end");
    close(server("", 1));
    CHECK(vsock_uds_open(&g_u) == VMM_OK, "a file left by a crash is replaced");
    vsock_uds_close(&g_u);
    fd = open(g_path, O_CREAT | O_WRONLY, 0600);
    CHECK(vsock_uds_open(&g_u) != VMM_OK, "a regular file is not");
    CHECK(strstr(g_last_log, "not a socket"), "reason: %s", g_last_log);
    vsock_uds_close(&g_u);
    CHECK(stat(g_path, &st) == 0, "and stays");
    close(fd);
    unlink(g_path);

    T_CASE("path length");
    memset(longest, 'a', sizeof(longest));
    for (n = sizeof(longest) - 1; n && (longest[n] = 0, 1); n--)
        if (vsock_uds_check_path("vsock", longest) == VMM_OK)
            break;
    /* "_4294967295" 是 11 个字符，再加结尾的 NUL */
    CHECK_U64(n, sizeof(((struct sockaddr_un *)0)->sun_path) - 12, "room for any port");
    CHECK(vsock_uds_check_path("vsock", "") != VMM_OK, "empty path");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    if (!mkdtemp(g_dir) || (g_ep = epoll_create1(0)) < 0)
        return 2;
    snprintf(g_path, sizeof(g_path), "%s/v", g_dir);
    pthread_mutex_init(&g_vm.io_lock, NULL);
    if (vsock_uds_open(&g_u) != VMM_OK) {
        fprintf(stderr, "%s\n", g_last_log);
        return 2;
    }
    ops->listen(&g_u, true);
    case_handshake();
    case_bad_handshake();
    case_handshake_limit();
    case_guest_connects();
    case_flow();
    case_ends();
    case_reset();
    case_paths();
    rmdir(g_dir);
    close(g_ep);
    return T_SUMMARY();
}
