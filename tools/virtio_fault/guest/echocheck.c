/* echocheck — 和 host 上的回显服务来回传数据，核对每个字节
 *
 *   echocheck load TARGET      一直收发，直到收到 SIGTERM
 *   echocheck verify TARGET    每个流完成固定数量的往返就结束
 *
 * TARGET 是 tcp ADDR PORT、vsock CID PORT 或 port PATH（virtio console 的端口设备）。
 *
 * 一条消息发出去，原样收回来，再发下一条。设备被拿走会丢数据，连接会断，这时重新连接再来；
 * 收到的内容却绝不能和发出的不同。端口设备没有连接的概念，上一次打开时留在路上的数据可能
 * 现在才回来，所以打开之后先跳过字节，直到认出这一次的第一条消息。
 *
 * 退出码：0 内容都对，1 内容错误，2 用法错误，3 没有错误内容，但设备没了或一次往返都没做成
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <linux/vm_sockets.h>

#define STREAMS        8u
#define MAX_WORDS      (32u * 1024 / 4)
#define VERIFY_ROUNDS  30u
#define VERIFY_SECONDS 40       /* 只兜底设备不再工作 */
#define MAGIC          0x65c40a11u

struct message { uint32_t magic, session, seq, words; uint32_t body[MAX_WORDS]; };

static char **g_target;
static int g_verify;
static time_t g_deadline;
static volatile sig_atomic_t g_stop;
static atomic_int g_bad;
static atomic_uint g_rounds, g_complete;

static void on_term(int sig) { (void)sig; g_stop = 1; }

static int stopped(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return g_stop || g_bad || (g_verify && now.tv_sec > g_deadline);
}

static int is_port(void) { return !strcmp(g_target[0], "port"); }

static int dial(void)
{
    struct sockaddr_in in = { .sin_family = AF_INET };
    struct sockaddr_vm vm = { .svm_family = AF_VSOCK };
    int tcp = !strcmp(g_target[0], "tcp"), fd, rc;

    if (is_port())
        return open(g_target[1], O_RDWR | O_NONBLOCK);
    fd = socket(tcp ? AF_INET : AF_VSOCK, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -1;
    if (tcp) {
        in.sin_port = htons((uint16_t)atoi(g_target[2]));
        inet_pton(AF_INET, g_target[1], &in.sin_addr);
        rc = connect(fd, (struct sockaddr *)&in, sizeof(in));
    } else {
        vm.svm_cid = (unsigned)atoi(g_target[1]);
        vm.svm_port = (unsigned)atoi(g_target[2]);
        rc = connect(fd, (struct sockaddr *)&vm, sizeof(vm));
    }
    if (rc && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    return fd;
}

/* 传完 n 字节返回 0；连接断了、设备没了或该停了返回 -1 */
static int transfer(int fd, int out, void *buf, size_t n)
{
    struct pollfd p = { .fd = fd, .events = out ? POLLOUT : POLLIN };
    char *c = buf;

    while (n) {
        ssize_t r;

        if (stopped())
            return -1;
        if (poll(&p, 1, 100) <= 0)
            continue;
        r = out ? write(fd, c, n) : read(fd, c, n);
        if (r < 0 && (errno == EAGAIN || errno == EINTR))
            continue;
        if (r <= 0)
            return -1;
        c += r;
        n -= (size_t)r;
    }
    return 0;
}

static uint32_t word(const struct message *m, uint32_t i)
{
    return (m->session ^ m->seq * 0x9e3779b1u) + i;
}

/* 只留最后一个头那么长的字节，对上了才停 */
static int skip_to(int fd, const struct message *sent, struct message *got)
{
    const size_t head = offsetof(struct message, body);

    if (transfer(fd, 0, got, head))
        return -1;
    while (memcmp(sent, got, head)) {
        memmove(got, (char *)got + 1, head - 1);
        if (transfer(fd, 0, (char *)got + head - 1, 1))
            return -1;
    }
    return 0;
}

static void compare(const struct message *sent, const struct message *got)
{
    const uint32_t *a = (const uint32_t *)sent, *b = (const uint32_t *)got;
    uint32_t i;

    for (i = 0; i < 4 + sent->words; i++)
        if (a[i] != b[i]) {
            printf("echocheck: message %u of %u bytes: got %08x at offset %u, sent %08x\n",
                   sent->seq, 16 + 4 * sent->words, b[i], 4 * i, a[i]);
            g_bad = 1;
            return;
        }
}

/* 在一条连接上来回传，返回做成的次数 */
static unsigned converse(int fd, unsigned *seed, struct message *sent, struct message *got)
{
    const size_t head = offsetof(struct message, body);
    unsigned done;
    uint32_t i;

    sent->magic = MAGIC;
    if (getrandom(&sent->session, sizeof(sent->session), 0) < 0)
        exit(2);
    for (done = 0; !g_verify || done < VERIFY_ROUNDS; done++) {
        sent->seq = done;
        sent->words = (unsigned)rand_r(seed) % (done % 4 ? 256 : MAX_WORDS);
        for (i = 0; i < sent->words; i++)
            sent->body[i] = word(sent, i);
        if (transfer(fd, 1, sent, head + 4 * sent->words))
            break;
        if (!done && is_port() ? skip_to(fd, sent, got) : transfer(fd, 0, got, head))
            break;
        if (transfer(fd, 0, got->body, 4 * sent->words))
            break;
        compare(sent, got);
        if (g_bad)
            break;
        if (!g_rounds++ && !g_verify)
            close(creat("/run/load.ready", 0600));
    }
    return done;
}

static void *stream(void *arg)
{
    unsigned seed = (unsigned)(uintptr_t)arg + 1;
    struct message *m = malloc(2 * sizeof(*m));

    if (!m)
        exit(2);
    while (!stopped()) {
        int fd = dial();

        if (fd >= 0) {
            unsigned done = converse(fd, &seed, &m[0], &m[1]);

            close(fd);
            if (g_verify && done == VERIFY_ROUNDS) {
                g_complete++;
                break;
            }
        }
        if (is_port())
            break;
        usleep(20000);
    }
    free(m);
    return NULL;
}

int main(int argc, char **argv)
{
    struct sigaction sa = { .sa_handler = on_term };
    pthread_t t[STREAMS];
    struct timespec now;
    unsigned i, n;

    if (argc < 4 || (strcmp(argv[1], "load") && strcmp(argv[1], "verify"))) {
        fprintf(stderr, "usage: echocheck load|verify tcp ADDR PORT|vsock CID PORT|port PATH\n");
        return 2;
    }
    g_verify = !strcmp(argv[1], "verify");
    g_target = argv + 2;
    clock_gettime(CLOCK_MONOTONIC, &now);
    g_deadline = now.tv_sec + VERIFY_SECONDS;
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    n = is_port() ? 1 : STREAMS;        /* 一个端口只能打开一次 */
    for (i = 0; i < n; i++)
        pthread_create(&t[i], NULL, stream, (void *)(uintptr_t)i);
    for (i = 0; i < n; i++)
        pthread_join(t[i], NULL);
    printf("echocheck: %u messages echoed\n", g_rounds);
    if (g_bad)
        return 1;
    if (g_verify)
        return g_complete == n ? 0 : 3;
    return g_rounds && (g_stop || !is_port()) ? 0 : 3;
}
