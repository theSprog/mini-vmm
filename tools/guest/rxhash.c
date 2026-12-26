/* tools/guest/rxhash.c — 在 guest 里看网卡给每一帧的哈希值，以及这一帧来自哪个接收队列
 *
 * 两样都是内核收到帧之后才有的信息，不在帧里面：
 *   哈希值    TPACKET_V3 的 tp_rxhash。网卡没有给时内核自己算一个，它的 key 是随机的，所以和
 *             按网卡的 key 算出来的值对不上。
 *   接收队列  AF_PACKET 不直接给出。BPF 过滤器能读到它（SKF_AD_QUEUE，值是队列号加 1），过滤器
 *             的返回值又是要保留的帧长，所以让它返回“刚好装得下端口的长度”加队列号，从收到的长度
 *             里读回来。帧本身不比这个长时读不出来，打印 q=?。
 *
 * 用法：rxhash IFACE N   先打印 "RXHASH-READY"，此后到达、目的端口在 PORT_LO 到 PORT_HI 的
 *       TCP 和 UDP 帧各打印一行 "RXHASH q=<队列> hash=<十六进制> <tcp|udp> <源地址> <源端口>
 *       <目的地址> <目的端口>"，满 N 帧退出，等不到时打印 "RXHASH-TIMEOUT" 并返回 1。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>

#define PORT_LO    7000
#define PORT_HI    7999
#define SNAP_V4    (ETH_HLEN + 20 + 4)     /* 以太网头、没有选项的 IP 头、端口 */
#define SNAP_V6    (ETH_HLEN + 40 + 4)
#define BLOCK      (1u << 16)
#define BLOCKS     8
#define TIMEOUT_MS 30000        /* 只兜底帧丢了的情形，正常不到一秒 */

static void die(const char *what)
{
    fprintf(stderr, "rxhash: %s: %s\n", what, strerror(errno));
    exit(1);
}

static uint8_t *open_ring(const char *ifname, int *fd)
{
    struct sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_H | BPF_ABS, offsetof(struct ethhdr, h_proto)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ETH_P_IPV6, 3, 0),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)(SKF_AD_OFF + SKF_AD_QUEUE)),
        BPF_STMT(BPF_ALU | BPF_ADD | BPF_K, SNAP_V4 - 1),
        BPF_STMT(BPF_RET | BPF_A, 0),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)(SKF_AD_OFF + SKF_AD_QUEUE)),
        BPF_STMT(BPF_ALU | BPF_ADD | BPF_K, SNAP_V6 - 1),
        BPF_STMT(BPF_RET | BPF_A, 0),
    };
    struct sock_fprog prog = { .len = sizeof(code) / sizeof(code[0]), .filter = code };
    struct tpacket_req3 req = {
        .tp_block_size = BLOCK, .tp_block_nr = BLOCKS, .tp_frame_size = 2048,
        .tp_frame_nr = BLOCK / 2048 * BLOCKS, .tp_retire_blk_tov = 10,
        .tp_feature_req_word = TP_FT_REQ_FILL_RXHASH,
    };
    struct sockaddr_ll sll = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL) };
    int s = socket(AF_PACKET, SOCK_RAW, 0), v = TPACKET_V3;     /* 绑定之前收不到帧 */
    uint8_t *ring;

    if (s < 0 || setsockopt(s, SOL_PACKET, PACKET_VERSION, &v, sizeof(v)) < 0 ||
        setsockopt(s, SOL_PACKET, PACKET_RX_RING, &req, sizeof(req)) < 0 ||
        setsockopt(s, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof(prog)) < 0)
        die("packet socket");
    ring = mmap(NULL, BLOCK * BLOCKS, PROT_READ | PROT_WRITE, MAP_SHARED, s, 0);
    sll.sll_ifindex = (int)if_nametoindex(ifname);
    if (ring == MAP_FAILED || bind(s, (struct sockaddr *)&sll, sizeof(sll)) < 0)
        die(ifname);
    *fd = s;
    return ring;
}

/* 一帧，返回它算不算数 */
static int one(const struct tpacket3_hdr *h)
{
    const struct sockaddr_ll *sll =
        (const void *)((const uint8_t *)h + (size_t)TPACKET_ALIGN(sizeof(*h)));
    const uint8_t *f = (const uint8_t *)h + h->tp_mac, *ip = f + ETH_HLEN, *l4;
    char src[INET6_ADDRSTRLEN], dst[INET6_ADDRSTRLEN], queue[12] = "?";
    unsigned type = (unsigned)f[12] << 8 | f[13], proto, dport, snap;

    if (sll->sll_pkttype == PACKET_OUTGOING)
        return 0;
    snap = type == ETH_P_IPV6 ? SNAP_V6 : SNAP_V4;
    if (h->tp_snaplen < snap)
        return 0;
    if (type == ETH_P_IP && ip[0] == 0x45) {
        proto = ip[9];
        l4 = ip + 20;
        inet_ntop(AF_INET, ip + 12, src, sizeof(src));
        inet_ntop(AF_INET, ip + 16, dst, sizeof(dst));
    } else if (type == ETH_P_IPV6) {
        proto = ip[6];
        l4 = ip + 40;
        inet_ntop(AF_INET6, ip + 8, src, sizeof(src));
        inet_ntop(AF_INET6, ip + 24, dst, sizeof(dst));
    } else {
        return 0;
    }
    dport = (unsigned)l4[2] << 8 | l4[3];
    if ((proto != IPPROTO_TCP && proto != IPPROTO_UDP) || dport < PORT_LO || dport > PORT_HI)
        return 0;
    if (h->tp_snaplen < h->tp_len)
        snprintf(queue, sizeof(queue), "%u", h->tp_snaplen - snap);
    printf("RXHASH q=%s hash=%08x %s %s %u %s %u\n", queue, h->hv1.tp_rxhash,
           proto == IPPROTO_TCP ? "tcp" : "udp", src, (unsigned)l4[0] << 8 | l4[1], dst, dport);
    return 1;
}

int main(int argc, char **argv)
{
    unsigned want, got = 0, b = 0, i;
    uint8_t *ring;
    int s;

    if (argc != 3) {
        fprintf(stderr, "usage: rxhash IFACE FRAMES\n");
        return 2;
    }
    want = (unsigned)strtoul(argv[2], NULL, 0);
    ring = open_ring(argv[1], &s);
    printf("RXHASH-READY\n");
    fflush(stdout);
    while (got < want) {
        struct tpacket_block_desc *d = (void *)(ring + b * BLOCK);
        struct pollfd p = { .fd = s, .events = POLLIN };
        const struct tpacket3_hdr *h;

        if (!(__atomic_load_n(&d->hdr.bh1.block_status, __ATOMIC_ACQUIRE) & TP_STATUS_USER)) {
            if (poll(&p, 1, TIMEOUT_MS) == 0) {
                printf("RXHASH-TIMEOUT after %u of %u frames\n", got, want);
                return 1;
            }
            continue;
        }
        h = (const void *)((uint8_t *)d + d->hdr.bh1.offset_to_first_pkt);
        for (i = 0; i < d->hdr.bh1.num_pkts; i++) {
            got += (unsigned)one(h);
            h = (const void *)((const uint8_t *)h + h->tp_next_offset);
        }
        __atomic_store_n(&d->hdr.bh1.block_status, TP_STATUS_KERNEL, __ATOMIC_RELEASE);
        b = (b + 1) % BLOCKS;
    }
    return 0;
}
