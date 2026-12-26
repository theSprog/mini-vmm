/* tools/guest/ethrss.c — 在 guest 里查看或设置网卡的 RSS，相当于 "ethtool -x IFACE"、
 * "ethtool -X IFACE" 和 "ethtool -n|-N IFACE rx-flow-hash"
 *
 * BusyBox 没有 ethtool。
 *
 * 用法：ethrss IFACE                 打印间接表、key 和各种流用来算哈希的字段
 *       ethrss IFACE table Q0,Q1,..  设置间接表，给的项数不足表长时循环使用
 *       ethrss IFACE key HEX         设置 key
 *       ethrss IFACE fields TYPE sd|sdfn   TYPE 是 tcp4、udp4、tcp6 或 udp6；
 *                                    sd 只用地址，sdfn 再加端口
 */
#define _GNU_SOURCE
#include <errno.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>

#define MAX_TABLE 1024
#define MAX_KEY   256
#define SD        (RXH_IP_SRC | RXH_IP_DST)
#define SDFN      (SD | RXH_L4_B_0_1 | RXH_L4_B_2_3)

static const struct { const char *name; uint32_t type; } flows[] = {
    { "tcp4", TCP_V4_FLOW }, { "udp4", UDP_V4_FLOW },
    { "tcp6", TCP_V6_FLOW }, { "udp6", UDP_V6_FLOW },
};
#define NR_FLOWS (sizeof(flows) / sizeof(flows[0]))

static int g_sock;
static const char *g_if;

static void ethtool(void *cmd, const char *what)
{
    struct ifreq ifr;

    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", g_if);
    ifr.ifr_data = cmd;
    if (ioctl(g_sock, SIOCETHTOOL, &ifr) < 0) {
        fprintf(stderr, "%s %s: %s\n", what, g_if, strerror(errno));
        exit(1);
    }
}

/* rss_config 里先是间接表，后面接着 key */
static struct ethtool_rxfh *get_sizes(void)
{
    struct ethtool_rxfh *r = calloc(1, sizeof(*r) + 4 * MAX_TABLE + MAX_KEY);

    if (!r)
        exit(1);
    r->cmd = ETHTOOL_GRSSH;
    ethtool(r, "ETHTOOL_GRSSH");
    if (r->indir_size > MAX_TABLE || r->key_size > MAX_KEY) {
        fprintf(stderr, "table of %u or key of %u is too large\n", r->indir_size, r->key_size);
        exit(1);
    }
    return r;
}

static void show(void)
{
    struct ethtool_rxfh *r = get_sizes();
    const uint8_t *key = (const uint8_t *)(r->rss_config + r->indir_size);
    struct ethtool_rxnfc nfc;
    unsigned i;

    ethtool(r, "ETHTOOL_GRSSH");
    printf("RSS-TABLE ");
    for (i = 0; i < r->indir_size; i++)
        printf("%s%u", i ? "," : "", r->rss_config[i]);
    printf("\nRSS-KEY ");
    for (i = 0; i < r->key_size; i++)
        printf("%02x", key[i]);
    printf("\nRSS-FIELDS");
    for (i = 0; i < NR_FLOWS; i++) {
        memset(&nfc, 0, sizeof(nfc));
        nfc.cmd = ETHTOOL_GRXFH;
        nfc.flow_type = flows[i].type;
        ethtool(&nfc, "ETHTOOL_GRXFH");
        printf(" %s=%s", flows[i].name, nfc.data == SDFN ? "sdfn" : nfc.data == SD ? "sd" : "-");
    }
    printf("\n");
    free(r);
}

static void set_table(char *list)
{
    struct ethtool_rxfh *r = get_sizes();
    unsigned i, n = 0;
    char *tok;

    for (tok = strtok(list, ","); tok && n < r->indir_size; tok = strtok(NULL, ","))
        r->rss_config[n++] = (uint32_t)strtoul(tok, NULL, 0);
    for (i = n; n && i < r->indir_size; i++)
        r->rss_config[i] = r->rss_config[i % n];
    r->cmd = ETHTOOL_SRSSH;
    r->key_size = 0;
    r->hfunc = 0;       /* 0 是不改哈希函数 */
    ethtool(r, "ETHTOOL_SRSSH");
    free(r);
}

static void set_key(const char *hex)
{
    struct ethtool_rxfh *r = get_sizes();
    uint8_t *key = (uint8_t *)r->rss_config;    /* 不改表，key 就在最前面 */
    unsigned i, v;

    if (strlen(hex) != 2 * r->key_size) {
        fprintf(stderr, "the key has %u bytes\n", r->key_size);
        exit(2);
    }
    for (i = 0; i < r->key_size; i++) {
        if (sscanf(hex + 2 * i, "%2x", &v) != 1)
            exit(2);
        key[i] = (uint8_t)v;
    }
    r->cmd = ETHTOOL_SRSSH;
    r->indir_size = ETH_RXFH_INDIR_NO_CHANGE;
    r->hfunc = 0;       /* 0 是不改哈希函数 */
    ethtool(r, "ETHTOOL_SRSSH");
    free(r);
}

static int set_fields(const char *type, const char *f)
{
    struct ethtool_rxnfc nfc = { .cmd = ETHTOOL_SRXFH };
    unsigned i;

    for (i = 0; i < NR_FLOWS && strcmp(type, flows[i].name); i++)
        ;
    if (i == NR_FLOWS || (strcmp(f, "sd") && strcmp(f, "sdfn")))
        return -1;
    nfc.flow_type = flows[i].type;
    nfc.data = strcmp(f, "sd") ? SDFN : SD;
    ethtool(&nfc, "ETHTOOL_SRXFH");
    return 0;
}

int main(int argc, char **argv)
{
    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    g_if = argc > 1 ? argv[1] : "";
    if (argc == 4 && !strcmp(argv[2], "table"))
        set_table(argv[3]);
    else if (argc == 4 && !strcmp(argv[2], "key"))
        set_key(argv[3]);
    else if (!(argc == 5 && !strcmp(argv[2], "fields") && !set_fields(argv[3], argv[4])) &&
             argc != 2) {
        fprintf(stderr, "usage: ethrss IFACE [table Q0,Q1,.. | key HEX | "
                        "fields tcp4|udp4|tcp6|udp6 sd|sdfn]\n");
        return 2;
    }
    show();
    return 0;
}
