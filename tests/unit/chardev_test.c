/* tests/unit/chardev_test.c — chardev 的参数、引用、socket 后端的流控和 stdio 的转义
 *
 * 链接真实的 chardev.c、socket.c、stdio.c，事件循环换成用 poll 实现的桩：
 * 记下每个 fd 关心的事件，io_drain 把就绪的回调跑到没有为止。socket 是真的
 * unix socket，测试自己当客户端；stdin 用 dup2 换成一根管道。
 *
 * 判据取自 include/chardev/chardev.h 的约定：前端少收时剩下的留在后端、
 * 停止读 fd、chardev_resume 之后接着交；对端断开前发的字节都交给前端之后
 * 才报 CLOSED；没有对端时输出丢弃并返回全部长度；写不全时可写之后回调
 * writable。参数的写法对照 QEMU 的 -chardev socket,path=,server=on,wait=off。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "devices/device.h"
#include "chardev/chardev.h"
#include "harness.h"

int vmm_log_level = -1;
static char g_last_log[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
    if (level <= vmm_log_level)
        fprintf(stderr, "       [vmm] %s\n", g_last_log);
}

/* ------------------------------------------------------------------ */
/* poll 实现的事件循环桩                                                */
/* ------------------------------------------------------------------ */

static struct { int fd; uint32_t events; evl_handler_fn fn; void *opaque; bool on; } g_evl[32];

static int slot(int fd)
{
    int i;

    for (i = 0; i < 32; i++)
        if (g_evl[i].on && g_evl[i].fd == fd)
            return i;
    return -1;
}

int evl_add(struct event_loop *l, int fd, uint32_t events, evl_handler_fn fn, void *opaque)
{
    int i;

    (void)l;
    for (i = 0; i < 32 && g_evl[i].on; i++)
        ;
    g_evl[i].fd = fd;
    g_evl[i].events = events;
    g_evl[i].fn = fn;
    g_evl[i].opaque = opaque;
    g_evl[i].on = true;
    return VMM_OK;
}

int evl_del(struct event_loop *l, int fd)
{
    int i = slot(fd);

    (void)l;
    CHECK(i >= 0, "fd %d is removed from the event loop, but is not in it", fd);
    if (i < 0)
        return VMM_ERR_INVAL;
    g_evl[i].on = false;
    return VMM_OK;
}

int evl_mod(struct event_loop *l, int fd, uint32_t events)
{
    int i = slot(fd);

    (void)l;
    if (i < 0)
        return VMM_ERR_INVAL;
    g_evl[i].events = events;
    return VMM_OK;
}

/* EPOLLIN/OUT/ERR/HUP 和 POLLIN/OUT/ERR/HUP 的取值相同 */
static unsigned io_run(void)
{
    unsigned i, n = 0;

    for (i = 0; i < 32; i++) {
        struct pollfd p = { .fd = g_evl[i].fd, .events = (short)g_evl[i].events };

        if (g_evl[i].on && poll(&p, 1, 0) == 1) {
            g_evl[i].fn(g_evl[i].opaque, p.fd, (uint32_t)p.revents);
            n++;
        }
    }
    return n;
}

/* 跑到没有就绪的 fd 为止。上限只防测试自己挂住：暂停读之后 fd 不再就绪 */
static void io_drain(void)
{
    int i;

    for (i = 0; i < 1000 && io_run(); i++)
        ;
    CHECK(i < 1000, "event loop keeps spinning");
}

/* 登记着的、已接受的连接（不是监听 socket，也不是 eventfd） */
static int accepted_fd(void)
{
    int i, v;
    socklen_t l = sizeof(v);

    for (i = 0; i < 32; i++)
        if (g_evl[i].on && getsockopt(g_evl[i].fd, SOL_SOCKET, SO_ACCEPTCONN, &v, &l) == 0 && !v)
            return g_evl[i].fd;
    return -1;
}

static uint32_t events_of(int fd)
{
    int i = slot(fd);

    return i < 0 ? 0xdead : g_evl[i].events;
}

/* ------------------------------------------------------------------ */
/* 前端替身                                                            */
/* ------------------------------------------------------------------ */

struct fe {
    size_t   take;              /* 每次 receive 最多收多少 */
    uint8_t  got[65536];
    size_t   len;
    unsigned opened, closed, resized, writable;
    size_t   len_at_close;      /* CLOSED 时已经收到的字节数 */
};

static size_t fe_receive(void *opaque, const uint8_t *buf, size_t len)
{
    struct fe *f = opaque;
    size_t n = len < f->take ? len : f->take;

    memcpy(f->got + f->len, buf, n);
    f->len += n;
    return n;
}

static void fe_event(void *opaque, enum chardev_event ev)
{
    struct fe *f = opaque;

    if (ev == CHARDEV_OPENED)
        f->opened++;
    if (ev == CHARDEV_CLOSED) {
        f->closed++;
        f->len_at_close = f->len;
    }
    if (ev == CHARDEV_RESIZED)
        f->resized++;
}

static void fe_writable(void *opaque) { ((struct fe *)opaque)->writable++; }

static const struct chardev_frontend g_fe_ops = {
    .receive = fe_receive, .event = fe_event, .writable = fe_writable,
};

static char g_dir[64];

static const char *path(const char *name)
{
    static char p[2][128];
    static int k;

    k ^= 1;
    snprintf(p[k], sizeof(p[k]), "%s/%s", g_dir, name);
    return p[k];
}

static struct chardev *add(const char *arg)
{
    struct chardev *c = NULL;

    return chardev_parse("--chardev", arg, false, &c) == VMM_OK ? c : NULL;
}

static int client(const char *p)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);

    strcpy(sa.sun_path, p);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_parse(void)
{
    char arg[256];
    struct chardev *c;

    T_CASE("--chardev arguments (QEMU socket,path=,server=on,wait=off)");
    snprintf(arg, sizeof(arg), "socket,id=s0,path=%s", path("x"));
    CHECK(!add(arg), "server= and wait= must be given");
    snprintf(arg, sizeof(arg), "socket,id=s0,path=%s,server=off,wait=off", path("x"));
    CHECK(!add(arg) && strstr(g_last_log, "only server=on,wait=off"), "server=off: %s",
          g_last_log);
    snprintf(arg, sizeof(arg), "socket,id=s0,path=%s,server=on,wait=on", path("x"));
    CHECK(!add(arg), "wait=on");
    CHECK(!add("socket,id=s0,server=on,wait=off"), "path missing");
    CHECK(!add("socket,id=0s,path=/x,server=on,wait=off"), "bad id");
    CHECK(!add("socket,id=s0,path=/x,server=on,wait=off,port=1"), "unknown property");
    CHECK(!add("tcp,id=s0"), "unknown backend");
    memset(arg, 'a', sizeof(arg));
    memcpy(arg, "socket,id=s0,server=on,wait=off,path=", 37);
    arg[37 + 108] = 0;
    CHECK(!add(arg), "path longer than sun_path");

    snprintf(arg, sizeof(arg), "socket,id=s0,path=%s,server=on,wait=off", path("x"));
    c = add(arg);
    CHECK(c && chardev_find("s0") == c, "socket parsed and registered");
    CHECK(!add("stdio,id=s0"), "duplicate id");
    CHECK(add("stdio,id=con") != NULL, "stdio named");
    CHECK(chardev_stdio() == chardev_find("con"), "the named stdio is the terminal");
    CHECK(!add("stdio,id=con2") && strstr(g_last_log, "only one stdio"),
          "a second stdio: %s", g_last_log);
    chardev_close_all();
    CHECK(chardev_next(NULL) == NULL, "close_all empties the table");
}

static void case_link(void)
{
    struct vmm_device d[3] = { { .arg = "a", .chardev_id = "s0" },
                               { .arg = "b", .chardev_id = "s0" },
                               { .arg = "c" } };
    char arg[128];
    struct chardev *s0, *s1;

    T_CASE("chardev= references: must exist, one frontend each, unused is fine");
    snprintf(arg, sizeof(arg), "socket,id=s0,path=%s,server=on,wait=off", path("a"));
    s0 = add(arg);
    snprintf(arg, sizeof(arg), "socket,id=s1,path=%s,server=on,wait=off", path("b"));
    s1 = add(arg);
    CHECK(chardev_link(d, 1) == VMM_OK && d[0].chr == s0 && s0->user, "linked");
    CHECK(s1->user == NULL, "s1 unused is allowed (for device_add later)");
    s0->user = NULL;
    CHECK(chardev_link(d, 2) != VMM_OK, "two devices on one chardev");
    d[2].chardev_id = "nope";
    s0->user = NULL;
    CHECK(chardev_link(d + 2, 1) != VMM_OK, "unknown id");
    CHECK(chardev_claim("t", "s1", "dev") == s1 && !chardev_claim("t", "s1", "dev2"),
          "claim once");
    chardev_release(s1);
    CHECK(s1->user == NULL, "released");
    chardev_close_all();
}

static struct chardev *open_socket(const char *name, struct fe *f)
{
    char arg[128];
    struct chardev *c;

    snprintf(arg, sizeof(arg), "socket,id=s0,path=%s,server=on,wait=off", path(name));
    c = add(arg);
    if (!c || chardev_open(c, NULL) != VMM_OK)
        return NULL;
    if (f) {
        f->take = SIZE_MAX;
        chardev_set_frontend(c, &g_fe_ops, f);
    }
    return c;
}

static void case_socket_input(void)
{
    static struct fe f;
    struct chardev *c;
    int cl, sfd;

    T_CASE("socket input: partial accept pauses reading, resume continues in order");
    memset(&f, 0, sizeof(f));
    c = open_socket("in", &f);
    CHECK(c != NULL, "opened");
    CHECK(!chardev_connected(c), "no client yet");
    cl = client(path("in"));
    io_drain();
    CHECK(chardev_connected(c) && f.opened == 1, "OPENED after accept");

    f.take = 2;
    CHECK(write(cl, "hello", 5) == 5, "client writes");
    io_drain();
    /* 收了 2、再试一次（resume 可能抢先）又收 2，剩下的等 resume */
    sfd = accepted_fd();
    CHECK(f.len == 4 && c->len == 1, "front took 4, 1 byte held: %zu %zu", f.len, c->len);
    CHECK_U64(events_of(sfd), 0, "client fd no longer polled for input");
    CHECK(write(cl, "world", 5) == 5, "client writes more");
    io_drain();
    CHECK_U64(f.len, 4, "nothing read while paused");
    f.take = SIZE_MAX;
    chardev_resume(c);
    io_drain();
    CHECK(f.len == 10 && !memcmp(f.got, "helloworld", 10), "all in order: %.*s",
          (int)f.len, f.got);
    CHECK_U64(c->stats.rx_bytes, 10, "rx counted");

    /* 断开前发的字节交完才报 CLOSED，即使断开时还在暂停 */
    f.take = 0;
    CHECK(write(cl, "xyz", 3) == 3, "last bytes");
    close(cl);
    io_drain();
    CHECK(f.closed == 0, "CLOSED held while bytes are pending");
    f.take = SIZE_MAX;
    chardev_resume(c);
    io_drain();
    CHECK(f.closed == 1 && f.len_at_close == 13, "CLOSED after the last 3 bytes (%zu)",
          f.len_at_close);
    CHECK(!chardev_connected(c), "disconnected");

    cl = client(path("in"));
    io_drain();
    CHECK(chardev_connected(c) && f.opened == 2 && c->stats.connects == 2,
          "listening again: next client accepted");
    close(cl);
    io_drain();
    CHECK_U64(f.closed, 2, "second client gone");
    chardev_close_all();
    CHECK(access(path("in"), F_OK) != 0, "socket file removed");
}

static void case_socket_output(void)
{
    static struct fe f;
    static uint8_t big[1 << 20];
    struct chardev *c;
    size_t n;
    int cl;
    char buf[16];

    T_CASE("socket output: no client drops, a full socket writes short then reports writable");
    memset(&f, 0, sizeof(f));
    c = open_socket("out", &f);
    CHECK_U64(chardev_write(c, "lost", 4), 4, "no client: whole length returned");
    CHECK_U64(c->stats.tx_dropped, 4, "dropped counted");
    cl = client(path("out"));
    io_drain();
    CHECK_U64(chardev_write(c, "ping", 4), 4, "written");
    CHECK(read(cl, buf, sizeof(buf)) == 4 && !memcmp(buf, "ping", 4), "client got it");

    n = chardev_write(c, big, sizeof(big));
    CHECK(n < sizeof(big), "socket buffer fills: %zu of %zu", n, sizeof(big));
    CHECK_U64(chardev_write(c, big, 10), 0, "nothing more until writable");
    io_drain();
    CHECK_U64(f.writable, 0, "not writable yet");
    fcntl(cl, F_SETFL, O_NONBLOCK);
    while (read(cl, big, sizeof(big)) > 0)
        ;
    io_drain();
    CHECK_U64(f.writable, 1, "writable after the client drained");
    CHECK(chardev_write(c, "x", 1) == 1, "writes again");

    close(cl);
    io_drain();
    CHECK(f.closed == 1 && chardev_write(c, "y", 1) == 1, "after hangup output is dropped");
    chardev_close_all();
}

static void case_socket_hup_while_paused(void)
{
    static struct fe f;
    struct chardev *c;
    int cl;

    T_CASE("client hangs up while input is paused: no busy loop, data then CLOSED");
    memset(&f, 0, sizeof(f));
    c = open_socket("hup", &f);
    cl = client(path("hup"));
    io_drain();
    f.take = 0;
    CHECK(write(cl, "abc", 3) == 3, "client writes");
    io_drain();
    CHECK(write(cl, "def", 3) == 3, "more stays in the socket");
    close(cl);
    io_drain();     /* EPOLLHUP 不受事件掩码约束，不摘 fd 的话这里会空转 */
    CHECK(f.closed == 0 && f.len == 0, "nothing delivered yet");
    f.take = SIZE_MAX;
    chardev_resume(c);
    io_drain();
    CHECK(f.len == 6 && !memcmp(f.got, "abcdef", 6) && f.closed == 1,
          "all 6 bytes then CLOSED: %zu bytes, closed %u", f.len, f.closed);
    chardev_close_all();
}

static void case_socket_files(void)
{
    char arg[128];
    struct chardev *c;
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    int fd;

    T_CASE("socket path: stale socket replaced, other files refused, removed on remove");
    strcpy(sa.sun_path, path("stale"));
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0, "stale socket file");
    close(fd);
    c = open_socket("stale", NULL);
    CHECK(c != NULL, "stale socket replaced");
    chardev_remove(c);
    CHECK(access(path("stale"), F_OK) != 0, "chardev_remove deletes it");

    fd = open(path("file"), O_CREAT | O_WRONLY, 0600);
    close(fd);
    snprintf(arg, sizeof(arg), "socket,id=f,path=%s,server=on,wait=off", path("file"));
    c = add(arg);
    CHECK(c && chardev_open(c, NULL) != VMM_OK && strstr(g_last_log, "not a socket"),
          "regular file kept: %s", g_last_log);
    CHECK(access(path("file"), F_OK) == 0, "file still there");
    unlink(path("file"));
    chardev_close_all();
}

static void case_late_frontend(void)
{
    static struct fe f;
    struct chardev *c;
    int cl;

    T_CASE("input that arrived before any frontend is delivered when one attaches");
    memset(&f, 0, sizeof(f));
    c = open_socket("late", NULL);
    cl = client(path("late"));
    io_drain();
    CHECK(write(cl, "early", 5) == 5, "client writes");
    io_drain();
    f.take = SIZE_MAX;
    chardev_set_frontend(c, &g_fe_ops, &f);
    io_drain();
    CHECK(f.len == 5 && !memcmp(f.got, "early", 5), "delivered after attach");
    close(cl);
    chardev_close_all();
}

static unsigned g_quits;
static void quit(void *opaque) { (void)opaque; g_quits++; }

static void case_stdio(void)
{
    static struct fe f;
    static char flood[CHARDEV_BUF + 100];
    struct chardev *c;
    int p[2];

    T_CASE("stdio: Ctrl-A escapes, input keeps being read (and dropped) while the front is full");
    CHECK(pipe(p) == 0, "pipe");
    dup2(p[0], STDIN_FILENO);
    close(p[0]);
    memset(&f, 0, sizeof(f));
    CHECK(chardev_stdio_open(NULL, quit, NULL) == VMM_OK, "opened");
    c = chardev_stdio();
    f.take = SIZE_MAX;
    chardev_set_frontend(c, &g_fe_ops, &f);
    CHECK(chardev_connected(c), "always connected");
    CHECK(write(p[1], "ab\x01\x01" "c\x01z", 7) == 7, "type");
    io_drain();
    CHECK(f.len == 6 && !memcmp(f.got, "ab\x01" "c\x01z", 6),
          "Ctrl-A Ctrl-A -> Ctrl-A, Ctrl-A z -> both: %zu", f.len);

    f.take = 0;
    memset(flood, 'q', sizeof(flood));
    CHECK(write(p[1], flood, sizeof(flood)) == (ssize_t)sizeof(flood), "flood");
    io_drain();
    CHECK(c->len == CHARDEV_BUF && c->stats.rx_dropped == 100,
          "buffer full, rest dropped: held %zu dropped %llu", c->len,
          (unsigned long long)c->stats.rx_dropped);
    CHECK(write(p[1], "\x01x", 2) == 2, "Ctrl-A x");
    io_drain();
    CHECK_U64(g_quits, 1, "quit still reaches the VMM while the guest takes nothing");
    close(p[1]);
    chardev_close_all();
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    snprintf(g_dir, sizeof(g_dir), "/tmp/chardev_test.XXXXXX");
    if (!mkdtemp(g_dir))
        return 1;
    case_parse();
    case_link();
    case_socket_input();
    case_socket_output();
    case_socket_hup_while_paused();
    case_socket_files();
    case_late_frontend();
    case_stdio();
    rmdir(g_dir);
    return T_SUMMARY();
}
