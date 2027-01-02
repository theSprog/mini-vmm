/* tools/guest/ethdiag.c — 在 guest 里读网卡驱动自己的计数，或者让它自检，相当于
 * "ethtool -S IFACE" 和 "ethtool -t IFACE online|offline"
 *
 * BusyBox 没有 ethtool。两者的名字和个数都由驱动决定：先用 ETHTOOL_GSSET_INFO 问
 * 有几项，再用 ETHTOOL_GSTRINGS 取名字，最后取数值。
 *
 * 用法：ethdiag IFACE stats             每行 "名字: 数值"
 *       ethdiag IFACE online|offline    每行 "名字: 结果"，0 是通过；最后一行是总的结论
 */
#define _GNU_SOURCE
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>

static int g_sock;
static const char *g_ifname;

static void ethtool(const char *what, void *cmd)
{
    struct ifreq ifr;

    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", g_ifname);
    ifr.ifr_data = cmd;
    if (ioctl(g_sock, SIOCETHTOOL, &ifr) < 0) {
        perror(what);
        exit(1);
    }
}

static void *zalloc(size_t size)
{
    void *p = calloc(1, size);

    if (!p) {
        perror("calloc");
        exit(1);
    }
    return p;
}

static struct ethtool_gstrings *names(uint32_t set)
{
    struct { struct ethtool_sset_info info; uint32_t n; } q = {
        .info = { .cmd = ETHTOOL_GSSET_INFO, .sset_mask = 1ull << set },
    };
    struct ethtool_gstrings *s;

    ethtool("ETHTOOL_GSSET_INFO", &q);
    s = zalloc(sizeof(*s) + (size_t)q.n * ETH_GSTRING_LEN);
    s->cmd = ETHTOOL_GSTRINGS;
    s->string_set = set;
    s->len = q.n;
    ethtool("ETHTOOL_GSTRINGS", s);
    return s;
}

static void print(const struct ethtool_gstrings *s, const uint64_t *v)
{
    uint32_t i;

    for (i = 0; i < s->len; i++)
        printf("%.*s: %llu\n", ETH_GSTRING_LEN, (const char *)s->data + i * ETH_GSTRING_LEN,
               (unsigned long long)v[i]);
}

static void stats(void)
{
    struct ethtool_gstrings *s = names(ETH_SS_STATS);
    struct ethtool_stats *v = zalloc(sizeof(*v) + s->len * sizeof(uint64_t));

    v->cmd = ETHTOOL_GSTATS;
    v->n_stats = s->len;
    ethtool("ETHTOOL_GSTATS", v);
    print(s, (const uint64_t *)v->data);
}

static int self_test(uint32_t flags)
{
    struct ethtool_gstrings *s = names(ETH_SS_TEST);
    struct ethtool_test *v = zalloc(sizeof(*v) + s->len * sizeof(uint64_t));

    v->cmd = ETHTOOL_TEST;
    v->flags = flags;
    v->len = s->len;
    ethtool("ETHTOOL_TEST", v);
    print(s, (const uint64_t *)v->data);
    printf("SELFTEST %s\n", v->flags & ETH_TEST_FL_FAILED ? "failed" : "passed");
    return v->flags & ETH_TEST_FL_FAILED ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc == 3) {
        g_ifname = argv[1];
        g_sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (g_sock < 0) {
            perror("socket");
            return 1;
        }
        if (!strcmp(argv[2], "stats")) {
            stats();
            return 0;
        }
        if (!strcmp(argv[2], "online"))
            return self_test(0);
        if (!strcmp(argv[2], "offline"))
            return self_test(ETH_TEST_FL_OFFLINE);
    }
    fprintf(stderr, "usage: ethdiag IFACE stats|online|offline\n");
    return 2;
}
