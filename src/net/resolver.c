/* src/net/resolver.c — 从 resolv.conf 里找出 DNS 服务器，约定见 include/net/resolver.h */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <arpa/inet.h>

#include "net/resolver.h"
#include "usernet/addr.h"

struct in6_addr resolver_address(const char *path)
{
    static const char keyword[] = "nameserver";
    char line[512], *value, *save;
    struct in_addr v4;
    struct in6_addr v6;
    bool any = false;
    FILE *f = fopen(path, "re");

    while (f && fgets(line, sizeof(line), f)) {
        /* 关键字必须从行首开始，后面隔着空白 */
        if (strncmp(line, keyword, sizeof(keyword) - 1) ||
            !strchr(" \t", line[sizeof(keyword) - 1]))
            continue;
        value = strtok_r(line + sizeof(keyword) - 1, " \t\r\n", &save);
        if (!value)
            continue;
        any = true;
        if (inet_pton(AF_INET, value, &v4) == 1 || inet_pton(AF_INET6, value, &v6) == 1) {
            fclose(f);
            return strchr(value, ':') ? v6 : addr_v4(ntohl(v4.s_addr));
        }
    }
    if (f)
        fclose(f);
    return any ? in6addr_any : addr_v4(INADDR_LOOPBACK);
}
