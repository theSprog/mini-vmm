/* tools/guest/udpping.c — 发一个 UDP 数据报，报告得到的是回答还是 ICMP 错误
 *
 * BusyBox 的 nc 只能看出“没有回答”。这里打开 IP_RECVERR（IPv6 是 IPV6_RECVERR），把每一种结果都打印出来：错误码、是哪
 * 一种 ICMP 消息、由谁发出，以及内核从中学到的路径 MTU。
 *
 * 用法：udpping [-d | -f] [-t] [-p SPORT] HOST PORT SIZE
 *   -d  不许分片（IPv4 设 DF），超过已知的路径 MTU 时内核拒绝发送
 *   -f  不设 DF，路上可以分片。IPv6 的路由器从不分片，由发送者按网卡的 MTU 切开
 *   两个都不给时是内核的默认做法：设 DF，得知路径 MTU 之后由自己分片
 *   -t  把回答当作文字打印，不和发出的内容比较
 * HOST 是 IPv4 或 IPv6 地址，不解析名字。
 * 输出一行，成功时退出码 0：
 *   UDP SIZE ok
 *   UDP SIZE reply TEXT
 *   UDP SIZE corrupt
 *   UDP SIZE timeout
 *   UDP SIZE error ERRNO (icmp TYPE/CODE from ADDRESS | local) mtu N
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <linux/errqueue.h>

/* 两种 IP 的同一组 socket 选项 */
static const struct ip_options {
    int level, recverr, mtu_discover, mtu;
    unsigned char origin;       /* 错误来自一条 ICMP 消息 */
} IPV4_OPTIONS = { IPPROTO_IP, IP_RECVERR, IP_MTU_DISCOVER, IP_MTU, SO_EE_ORIGIN_ICMP },
  IPV6_OPTIONS = { IPPROTO_IPV6, IPV6_RECVERR, IPV6_MTU_DISCOVER, IPV6_MTU, SO_EE_ORIGIN_ICMP6 };

/* 路由器要问几次 ARP 才报告主机不可达，等得比那更久。兜的是数据报丢失、没有任何消息的情况 */
#define WAIT_MS 6000

static uint8_t sent[65536], got[65536];

static void print_error(int fd, const struct ip_options *o, size_t size, int err)
{
    char control[512];
    struct msghdr m = { .msg_control = control, .msg_controllen = sizeof(control) };
    struct cmsghdr *c;
    int mtu = 0;
    socklen_t len = sizeof(mtu);

    printf("UDP %zu error %s", size, strerrorname_np(err));
    if (recvmsg(fd, &m, MSG_ERRQUEUE | MSG_DONTWAIT) >= 0) {
        for (c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
            const struct sock_extended_err *e = (const void *)CMSG_DATA(c);
            char from[NI_MAXHOST] = "?";

            if (c->cmsg_level != o->level || c->cmsg_type != o->recverr)
                continue;
            if (e->ee_origin != o->origin) {
                printf(" local");
                continue;
            }
            getnameinfo(SO_EE_OFFENDER(e), o == &IPV4_OPTIONS ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6),
                        from, sizeof(from), NULL, 0, NI_NUMERICHOST);
            printf(" icmp %u/%u from %s", e->ee_type, e->ee_code, from);
        }
    }
    getsockopt(fd, o->level, o->mtu, &mtu, &len);
    printf(" mtu %d\n", mtu);
}

static int ping(int fd, const struct ip_options *o, size_t size, int text)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    ssize_t n;
    int err = 0;
    socklen_t len = sizeof(err);

    if (send(fd, sent, size, 0) < 0) {
        print_error(fd, o, size, errno);
        return 1;
    }
    if (poll(&p, 1, WAIT_MS) != 1) {
        printf("UDP %zu timeout\n", size);
        return 1;
    }
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
    if (err) {
        print_error(fd, o, size, err);
        return 1;
    }
    n = recv(fd, got, sizeof(got), 0);
    if (n < 0) {
        print_error(fd, o, size, errno);
        return 1;
    }
    if (text) {
        printf("UDP %zu reply %.*s\n", size, (int)n, (char *)got);
        return 0;
    }
    if ((size_t)n != size || memcmp(got, sent, size)) {
        printf("UDP %zu corrupt\n", size);
        return 1;
    }
    printf("UDP %zu ok\n", size);
    return 0;
}

/* 已经连到 to、从端口 sport 发送的 socket */
static int open_socket(const struct addrinfo *to, const struct ip_options *o, const char *sport, int discover)
{
    struct addrinfo hints = { .ai_family = to->ai_family, .ai_socktype = SOCK_DGRAM,
                              .ai_flags = AI_PASSIVE | AI_NUMERICHOST | AI_NUMERICSERV };
    struct addrinfo *local;
    int fd = socket(to->ai_family, SOCK_DGRAM, 0), one = 1;

    if (fd < 0 || getaddrinfo(NULL, sport, &hints, &local) || bind(fd, local->ai_addr, local->ai_addrlen) ||
        setsockopt(fd, o->level, o->recverr, &one, sizeof(one)) ||
        setsockopt(fd, o->level, o->mtu_discover, &discover, sizeof(discover)) ||
        connect(fd, to->ai_addr, to->ai_addrlen)) {
        perror("udpping");
        exit(1);
    }
    return fd;
}

int main(int argc, char **argv)
{
    struct addrinfo hints = { .ai_socktype = SOCK_DGRAM, .ai_flags = AI_NUMERICHOST | AI_NUMERICSERV };
    struct addrinfo *to;
    const struct ip_options *o;
    const char *sport = "0";
    /* 三个取值在 IPv4 和 IPv6 里是同样的数 */
    int opt, discover = IP_PMTUDISC_WANT, text = 0;
    size_t size, i;

    while ((opt = getopt(argc, argv, "dftp:")) != -1) {
        switch (opt) {
        case 'd': discover = IP_PMTUDISC_DO; break;
        case 'f': discover = IP_PMTUDISC_DONT; break;
        case 't': text = 1; break;
        case 'p': sport = optarg; break;
        default: return 2;
        }
    }
    if (argc - optind != 3 || getaddrinfo(argv[optind], argv[optind + 1], &hints, &to)) {
        fprintf(stderr, "usage: udpping [-d | -f] [-t] [-p SPORT] HOST PORT SIZE\n");
        return 2;
    }
    size = strtoul(argv[optind + 2], NULL, 10);
    if (size > sizeof(sent))
        return 2;
    /* 251 是质数，错开一个分片的内容不会恰好和原来一样 */
    for (i = 0; i < size; i++)
        sent[i] = (uint8_t)(i % 251);
    o = to->ai_family == AF_INET ? &IPV4_OPTIONS : &IPV6_OPTIONS;
    return ping(open_socket(to, o, sport, discover), o, size, text);
}
