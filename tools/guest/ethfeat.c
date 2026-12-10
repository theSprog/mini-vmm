/* tools/guest/ethfeat.c — 在 guest 里按名字开关网卡的一个 feature，相当于
 * "ethtool -K IFACE FEATURE on|off"
 *
 * BusyBox 没有 ethtool。像 rx-gro-hw 这样的 feature 没有旧式的单项 ioctl
 * （ETHTOOL_SGRO 一类），只能走 ETHTOOL_SFEATURES：先用 ETHTOOL_GSTRINGS
 * 取 ETH_SS_FEATURES 字符串表，按名字找到 bit，再在对应的 32 位块里同时置
 * valid 和 requested。SFEATURES 的块数必须恰好等于内核的
 * ETHTOOL_DEV_FEATURE_WORDS（多了少了都是 EINVAL），这个数随内核的 feature
 * 个数变化，所以先发一次 ETHTOOL_GFEATURES：内核把它写回 size。内核按依赖
 * 关系可能改不动（返回值带 ETHTOOL_F_WISH），所以最后再读一次 active 位，
 * 打印实际状态。
 *
 * 用法：ethfeat IFACE FEATURE on|off   打印 "FEATURE: on|off"（设置之后的实际状态）
 */
#define _GNU_SOURCE
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>

/* GFEATURES 的缓冲按这么多块分配，内核只填它实际有的块数，并把块数写回 size */
#define MAX_BLOCKS 8

static int g_sock;
static struct ifreq g_ifr;

static int ethtool(void *cmd)
{
    g_ifr.ifr_data = cmd;
    return ioctl(g_sock, SIOCETHTOOL, &g_ifr);
}

static void *zalloc(size_t len)
{
    void *p = calloc(1, len);

    if (!p) {
        perror("calloc");
        exit(1);
    }
    return p;
}

/* feature 名对应的 bit；没有这个名字返回 -1 */
static int feature_bit(const char *name)
{
    struct ethtool_sset_info *info = zalloc(sizeof(*info) + sizeof(info->data[0]));
    struct ethtool_gstrings *s;
    uint32_t i;
    int bit = -1;

    info->cmd = ETHTOOL_GSSET_INFO;
    info->sset_mask = 1ULL << ETH_SS_FEATURES;
    if (ethtool(info) < 0 || !info->sset_mask) {
        perror("ETHTOOL_GSSET_INFO");
        exit(1);
    }
    s = zalloc(sizeof(*s) + (size_t)info->data[0] * ETH_GSTRING_LEN);
    s->cmd = ETHTOOL_GSTRINGS;
    s->string_set = ETH_SS_FEATURES;
    s->len = info->data[0];
    free(info);
    if (ethtool(s) < 0) {
        perror("ETHTOOL_GSTRINGS");
        exit(1);
    }
    for (i = 0; i < s->len && bit < 0; i++)
        if (!strncmp((const char *)s->data + i * ETH_GSTRING_LEN, name, ETH_GSTRING_LEN))
            bit = (int)i;
    free(s);
    return bit;
}

/* get 至少有 MAX_BLOCKS 块；内核的块数比它多时报错（读不全 active 位） */
static int read_features(struct ethtool_gfeatures *get)
{
    get->cmd = ETHTOOL_GFEATURES;
    get->size = MAX_BLOCKS;
    if (ethtool(get) < 0) {
        perror("ETHTOOL_GFEATURES");
        return -1;
    }
    if (get->size > MAX_BLOCKS) {
        fprintf(stderr, "ethfeat: the kernel has %u feature words, more than %d\n",
                get->size, MAX_BLOCKS);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct ethtool_sfeatures *set;
    struct ethtool_gfeatures *get;
    uint32_t blocks;
    int bit, on;

    if (argc != 4 || (strcmp(argv[3], "on") && strcmp(argv[3], "off"))) {
        fprintf(stderr, "usage: ethfeat IFACE FEATURE on|off\n");
        return 2;
    }
    on = !strcmp(argv[3], "on");
    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    snprintf(g_ifr.ifr_name, sizeof(g_ifr.ifr_name), "%s", argv[1]);
    bit = feature_bit(argv[2]);
    get = zalloc(sizeof(*get) + MAX_BLOCKS * sizeof(get->features[0]));
    if (read_features(get) < 0)
        return 1;
    blocks = get->size;
    if (bit < 0 || (uint32_t)bit >= 32 * blocks) {
        fprintf(stderr, "ethfeat: %s has no feature named %s\n", argv[1], argv[2]);
        return 1;
    }

    set = zalloc(sizeof(*set) + blocks * sizeof(set->features[0]));
    set->cmd = ETHTOOL_SFEATURES;
    set->size = blocks;
    set->features[bit / 32].valid = 1u << (bit % 32);
    set->features[bit / 32].requested = on ? 1u << (bit % 32) : 0;
    if (ethtool(set) < 0) {
        perror("ETHTOOL_SFEATURES");
        return 1;
    }

    if (read_features(get) < 0)
        return 1;
    printf("%s: %s\n", argv[2],
           get->features[bit / 32].active & (1u << (bit % 32)) ? "on" : "off");
    return 0;
}
