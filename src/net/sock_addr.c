/* src/net/sock_addr.c — 见 include/net/sock_addr.h */
#include <netdb.h>
#include <stdio.h>
#include <string.h>

#include "vmm.h"
#include "opts.h"
#include "net/sock_addr.h"

static const char *get(const struct opts *o, const char *prefix, const char *name)
{
    char key[32];

    snprintf(key, sizeof(key), "%s%s", prefix, name);
    return opts_get(o, key);
}

static int parse_unix(const struct opts *o, const char *prefix, struct sock_addr *a)
{
    const char *path = get(o, prefix, "path");

    if (!path || !path[0] || strlen(path) >= sizeof(a->un.sun_path) ||
        get(o, prefix, "host") || get(o, prefix, "port")) {
        vmm_err("%s %s: %stype=unix takes %spath= with 1 to %zu bytes", o->what, o->arg, prefix,
                prefix, sizeof(a->un.sun_path) - 1);
        return VMM_ERR_INVAL;
    }
    a->un.sun_family = AF_UNIX;
    memcpy(a->un.sun_path, path, strlen(path) + 1);
    a->len = sizeof(a->un);
    snprintf(a->text, sizeof(a->text), "%s", path);
    return VMM_OK;
}

static int parse_inet(const struct opts *o, const char *prefix, struct sock_addr *a)
{
    static const struct addrinfo numeric = { .ai_flags = AI_NUMERICHOST | AI_NUMERICSERV,
                                             .ai_socktype = SOCK_STREAM };
    const char *host = get(o, prefix, "host"), *port = get(o, prefix, "port");
    struct addrinfo *found;
    char key[32];
    unsigned nr;

    /* getaddrinfo 不检查端口的范围，只取低 16 位 */
    snprintf(key, sizeof(key), "%sport", prefix);
    if (opts_get_uint(o, key, 1, 65535, 0, &nr) != VMM_OK)
        return VMM_ERR_INVAL;
    if (!host || !host[0] || !port || get(o, prefix, "path") ||
        getaddrinfo(host, port, &numeric, &found) != 0) {
        vmm_err("%s %s: %stype=inet takes %shost= with a numeric address and %sport= with a "
                "number", o->what, o->arg, prefix, prefix, prefix);
        return VMM_ERR_INVAL;
    }
    memcpy(&a->storage, found->ai_addr, found->ai_addrlen);
    a->len = found->ai_addrlen;
    freeaddrinfo(found);
    snprintf(a->text, sizeof(a->text), a->sa.sa_family == AF_INET6 ? "[%s]:%s" : "%s:%s", host,
             port);
    return VMM_OK;
}

int sock_addr_parse(const struct opts *o, const char *prefix, struct sock_addr *a)
{
    const char *type = get(o, prefix, "type");

    memset(a, 0, sizeof(*a));
    if (type && !strcmp(type, "unix"))
        return parse_unix(o, prefix, a);
    if (type && !strcmp(type, "inet"))
        return parse_inet(o, prefix, a);
    vmm_err("%s %s: %stype= must be unix or inet", o->what, o->arg, prefix);
    return VMM_ERR_INVAL;
}
