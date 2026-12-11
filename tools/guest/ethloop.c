/* tools/guest/ethloop.c — 经一块会把发出的帧原样送回的网卡（vdpa_sim 的网卡）
 * 发帧、收回、逐字节比对
 *
 * 帧的目的和源地址都是网卡自己的 MAC（环回设备只送回广播、组播和发给它自己
 * MAC 的帧），以太类型用 IEEE 留给本地实验的 0x88B5。负载是 4 字节序号加
 * 由序号决定的伪随机字节，长度在最短帧和 1500 字节负载之间变化，所以帧
 * 错位、截断、串内容都会被发现。一次发一帧、等它回来再发下一帧：环回设备
 * 的接收队列满了会丢帧，一来一回不依赖队列深度。
 *
 * AF_PACKET 套接字也会收到自己发出的帧（PACKET_OUTGOING），按 sll_pkttype
 * 跳过。
 *
 * 用法：ethloop IFACE COUNT
 * 输出：ETHLOOP-ok-N-bad-B-lost-L，以及一行 "ETHLOOP KB/s" 吞吐（只作参考）。
 * 全部收回且内容正确时退出码 0。
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <net/if.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>

#define ETHERTYPE_LOCAL 0x88B5
#define MIN_PAYLOAD     46
#define MAX_PAYLOAD     1500
/* 一帧回来的等待上限：兜的是帧丢了的情况，正常一来一回远小于它 */
#define WAIT_MS         1000

static void fill(uint8_t *p, uint32_t seq, size_t len)
{
    uint32_t x = seq * 2654435761u + 1;
    size_t i;

    memcpy(p, &seq, sizeof(seq));
    for (i = sizeof(seq); i < len; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        p[i] = (uint8_t)x;
    }
}

static size_t payload_len(uint32_t seq)
{
    return MIN_PAYLOAD + (seq * 97u) % (MAX_PAYLOAD - MIN_PAYLOAD + 1);
}

/* 等第 seq 帧回来：1 收到且正确，0 收到但内容不对，-1 超时 */
static int wait_frame(int s, uint32_t seq, const uint8_t *want, size_t len)
{
    uint8_t buf[ETH_FRAME_LEN + 64];
    struct pollfd p = { .fd = s, .events = POLLIN };

    for (;;) {
        struct sockaddr_ll from;
        socklen_t fl = sizeof(from);
        ssize_t n;
        uint32_t got;

        if (poll(&p, 1, WAIT_MS) != 1)
            return -1;
        n = recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        if (n < 0 || from.sll_pkttype == PACKET_OUTGOING)
            continue;
        if ((size_t)n < ETH_HLEN + sizeof(got))
            return 0;
        memcpy(&got, buf + ETH_HLEN, sizeof(got));
        /* 序号更小的是之前判为丢失、后来才到的帧 */
        if (got < seq)
            continue;
        return (size_t)n == ETH_HLEN + len && !memcmp(buf, want, ETH_HLEN + len);
    }
}

int main(int argc, char **argv)
{
    uint8_t frame[ETH_FRAME_LEN];
    struct sockaddr_ll addr = { .sll_family = AF_PACKET };
    struct ifreq ifr = { 0 };
    struct timespec t0, t1;
    unsigned long ok = 0, bad = 0, lost = 0, bytes = 0, count;
    uint32_t seq;
    double sec;
    int s;

    if (argc != 3) {
        fprintf(stderr, "usage: ethloop IFACE COUNT\n");
        return 2;
    }
    count = strtoul(argv[2], NULL, 0);
    s = socket(AF_PACKET, SOCK_RAW, htons(ETHERTYPE_LOCAL));
    if (s < 0) {
        perror("socket");
        return 1;
    }
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", argv[1]);
    if (ioctl(s, SIOCGIFHWADDR, &ifr) < 0) {
        perror("SIOCGIFHWADDR");
        return 1;
    }
    addr.sll_protocol = htons(ETHERTYPE_LOCAL);
    addr.sll_ifindex = (int)if_nametoindex(argv[1]);
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        return 1;
    }
    memcpy(frame, ifr.ifr_hwaddr.sa_data, ETH_ALEN);
    memcpy(frame + ETH_ALEN, ifr.ifr_hwaddr.sa_data, ETH_ALEN);
    frame[12] = ETHERTYPE_LOCAL >> 8;
    frame[13] = ETHERTYPE_LOCAL & 0xFF;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (seq = 0; seq < count; seq++) {
        size_t len = payload_len(seq);

        fill(frame + ETH_HLEN, seq, len);
        if (send(s, frame, ETH_HLEN + len, 0) < 0) {
            perror("send");
            return 1;
        }
        switch (wait_frame(s, seq, frame, len)) {
        case 1:  ok++; bytes += ETH_HLEN + len; break;
        case 0:  bad++; break;
        default: lost++; break;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    sec = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    printf("ETHLOOP-ok-%lu-bad-%lu-lost-%lu\n", ok, bad, lost);
    printf("ETHLOOP %.0f KB/s\n", sec > 0 ? (double)bytes / 1024 / sec : 0);
    return ok == count ? 0 : 1;
}
