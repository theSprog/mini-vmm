/* tools/guest/ethchan.c — 在 guest 里查看或设置网卡的队列数，相当于
 * "ethtool -l IFACE" 和 "ethtool -L IFACE combined N"
 *
 * BusyBox 没有 ethtool。virtio-net 把一对收发队列报成一个 combined 通道
 * （drivers/net/virtio_net.c 的 virtnet_get_channels / virtnet_set_channels），
 * 设置时驱动经控制队列发 VIRTIO_NET_CTRL_MQ_VQ_PAIRS_SET，设备拒绝时 ioctl
 * 返回错误。
 *
 * 用法：ethchan IFACE [N]   先设置（给了 N 时），再打印
 *       "CHANNELS max=<max_combined> combined=<combined_count>"
 */
#define _GNU_SOURCE
#include <errno.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>

static int ethtool(int s, const char *ifname, void *cmd)
{
    struct ifreq ifr;

    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    ifr.ifr_data = cmd;
    return ioctl(s, SIOCETHTOOL, &ifr);
}

int main(int argc, char **argv)
{
    struct ethtool_channels ch;
    int s;

    if (argc < 2 || argc > 3) {
        fprintf(stderr, "usage: ethchan IFACE [COMBINED]\n");
        return 2;
    }
    s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        perror("socket");
        return 1;
    }
    memset(&ch, 0, sizeof(ch));
    ch.cmd = ETHTOOL_GCHANNELS;
    if (ethtool(s, argv[1], &ch) < 0) {
        fprintf(stderr, "ETHTOOL_GCHANNELS %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    if (argc == 3) {
        ch.cmd = ETHTOOL_SCHANNELS;
        ch.combined_count = (unsigned)strtoul(argv[2], NULL, 0);
        if (ethtool(s, argv[1], &ch) < 0) {
            fprintf(stderr, "ETHTOOL_SCHANNELS %s combined %s: %s\n", argv[1], argv[2],
                    strerror(errno));
            return 1;
        }
        ch.cmd = ETHTOOL_GCHANNELS;
        if (ethtool(s, argv[1], &ch) < 0) {
            fprintf(stderr, "ETHTOOL_GCHANNELS %s: %s\n", argv[1], strerror(errno));
            return 1;
        }
    }
    printf("CHANNELS max=%u combined=%u\n", ch.max_combined, ch.combined_count);
    close(s);
    return 0;
}
