/* tools/guest/vsock.c — 在 guest 里用 AF_VSOCK 收发数据，BusyBox 的 nc 只有 TCP/UDP
 *
 * 用法：
 *   vsock connect CID PORT    连过去，标准输入发给对方，收到的写到标准输出
 *   vsock listen PORT         等一个连接，之后同上
 *   vsock echo PORT           一直监听，每个连接收到什么就发回什么
 *   vsock echo-records PORT   同 echo，但用 SOCK_SEQPACKET，一条记录发回一条记录
 *   vsock hold CID PORT N     开 N 个连接，全部连上后打印 "held N" 并等着被杀掉
 *
 * connect 和 listen：标准输入读完时只关发送方向（对方看到 EOF），对方也发完之后退出。
 * 出错时打印 "vsock: <哪一步>: <原因>" 并返回 1。
 */
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <linux/vm_sockets.h>

static int fail(const char *what)
{
    fprintf(stderr, "vsock: %s: %s\n", what, strerror(errno));
    return 1;
}

static int write_all(int fd, const char *p, ssize_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, (size_t)n);

        if (w < 0)
            return -1;
        p += w;
        n -= w;
    }
    return 0;
}

/* 把 from 读到的一段写到 to。返回 0 表示 EOF，-1 表示出错 */
static ssize_t copy(int from, int to)
{
    static char buf[65536];
    ssize_t n = read(from, buf, sizeof(buf));

    return n > 0 && write_all(to, buf, n) ? -1 : n;
}

static int relay(int fd)
{
    struct pollfd p[2] = { { .fd = fd, .events = POLLIN }, { .fd = 0, .events = POLLIN } };
    ssize_t n;

    for (;;) {
        if (poll(p, 2, -1) < 0)
            return fail("poll");
        if (p[1].revents) {
            n = copy(0, fd);
            if (n < 0)
                return fail("send");
            if (n == 0) {
                shutdown(fd, SHUT_WR);
                p[1].fd = -1;
            }
        }
        if (p[0].revents) {
            n = copy(fd, 1);
            if (n < 0)
                return fail("receive");
            if (n == 0)
                return 0;
        }
    }
}

static int open_to(unsigned cid, unsigned port)
{
    struct sockaddr_vm a = { .svm_family = AF_VSOCK, .svm_cid = cid, .svm_port = port };
    int fd = socket(AF_VSOCK, SOCK_STREAM, 0);

    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0)
        return -1;
    return fd;
}

static int listen_on(unsigned port, int type)
{
    struct sockaddr_vm a = { .svm_family = AF_VSOCK, .svm_cid = VMADDR_CID_ANY,
                             .svm_port = port };
    int fd = socket(AF_VSOCK, type, 0);

    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 128) != 0)
        return -1;
    return fd;
}

static int echo(int lfd)
{
    signal(SIGCHLD, SIG_IGN);
    for (;;) {
        int fd = accept(lfd, NULL, NULL);

        if (fd < 0)
            return fail("accept");
        if (fork() == 0) {
            while (copy(fd, fd) > 0)
                ;
            _exit(0);
        }
        close(fd);
    }
}

static int hold(unsigned cid, unsigned port, int count)
{
    int i;

    for (i = 0; i < count; i++)
        if (open_to(cid, port) < 0) {
            printf("held %d\n", i);
            return fail("connect");
        }
    printf("held %d\n", i);
    fflush(stdout);
    pause();
    return 0;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    int fd;

    signal(SIGPIPE, SIG_IGN);
    if (!strcmp(mode, "connect") && argc == 4) {
        fd = open_to((unsigned)strtoul(argv[2], NULL, 0), (unsigned)strtoul(argv[3], NULL, 0));
        return fd < 0 ? fail("connect") : relay(fd);
    }
    if (!strcmp(mode, "hold") && argc == 5)
        return hold((unsigned)strtoul(argv[2], NULL, 0), (unsigned)strtoul(argv[3], NULL, 0),
                    atoi(argv[4]));
    if ((!strcmp(mode, "listen") || !strncmp(mode, "echo", 4)) && argc == 3) {
        fd = listen_on((unsigned)strtoul(argv[2], NULL, 0),
                       strcmp(mode, "echo-records") ? SOCK_STREAM : SOCK_SEQPACKET);
        if (fd < 0)
            return fail("listen");
        if (mode[0] == 'e')
            return echo(fd);
        fd = accept(fd, NULL, NULL);
        return fd < 0 ? fail("accept") : relay(fd);
    }
    fprintf(stderr, "usage: vsock connect CID PORT | listen PORT | echo PORT | "
            "echo-records PORT | hold CID PORT N\n");
    return 2;
}
