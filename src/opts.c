/* src/opts.c — QEMU 风格参数值解析，语法和与 QEMU 的差异见 include/opts.h */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "opts.h"

static int opts_fail(const struct opts *o, const char *fmt, ...)
{
    char msg[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    vmm_err("%s %s: %s", o->what, o->arg, msg);
    return VMM_ERR_INVAL;
}

/* 从 p 拷一个值到 *out：",," 变成 ","，遇到单个 ',' 或串尾停下。
 * 返回停下的位置（指向 ',' 或 '\0'），*out 前进到写入的 '\0' 之后。 */
static const char *copy_value(const char *p, char **out)
{
    char *d = *out;

    for (;;) {
        if (*p == ',' && p[1] == ',') {
            *d++ = ',';
            p += 2;
        } else if (*p == ',' || *p == '\0') {
            break;
        } else {
            *d++ = *p++;
        }
    }
    *d++ = '\0';
    *out = d;
    return p;
}

int opts_parse(struct opts *o, const char *what, const char *arg,
               const char *implied_key)
{
    const char *p = arg;
    char *out;

    memset(o, 0, sizeof(*o));
    o->what = what;
    o->arg  = arg;
    if (!*arg)
        return opts_fail(o, "empty value");

    /* 去转义只会变短，每个键和值各多一个 '\0'，正好顶替 '=' 和 ','；
     * 隐含键不拷贝。所以原长度 + 1 一定够用。 */
    o->buf = malloc(strlen(arg) + 1);
    if (!o->buf)
        return VMM_ERR_NOMEM;
    out = o->buf;

    for (;;) {
        size_t len = strcspn(p, "=,");
        struct opts_pair *kv;

        if (o->n == OPTS_MAX_PAIRS) {
            opts_fail(o, "more than %d properties", OPTS_MAX_PAIRS);
            goto fail;
        }
        kv = &o->pairs[o->n];

        if (p[len] != '=') {
            if (o->n == 0 && implied_key) {
                kv->key = implied_key;
                kv->val = out;
                p = copy_value(p, &out);
                if (!*kv->val) {
                    opts_fail(o, "empty %s", implied_key);
                    goto fail;
                }
            } else if (len == 0) {
                opts_fail(o, "empty element at offset %zu", (size_t)(p - arg));
                goto fail;
            } else {
                opts_fail(o, "'%.*s' has no value; write %.*s=<value> "
                          "(short-form flags are not supported)",
                          (int)len, p, (int)len, p);
                goto fail;
            }
        } else {
            if (len == 0) {
                opts_fail(o, "empty property name at offset %zu",
                          (size_t)(p - arg));
                goto fail;
            }
            memcpy(out, p, len);
            out[len] = '\0';
            kv->key = out;
            out += len + 1;
            kv->val = out;
            p = copy_value(p + len + 1, &out);
        }

        o->n++;

        if (*p == ',')
            p++;
        if (!*p)
            return VMM_OK;
    }

fail:
    opts_free(o);
    return VMM_ERR_INVAL;
}

const char *opts_get(const struct opts *o, const char *key)
{
    return opts_get_nth(o, key, 0);
}

const char *opts_get_nth(const struct opts *o, const char *key, int n)
{
    int i;

    for (i = 0; i < o->n; i++)
        if (!strcmp(o->pairs[i].key, key) && n-- == 0)
            return o->pairs[i].val;
    return NULL;
}

const char *opts_require(const struct opts *o, const char *key)
{
    const char *v = opts_get(o, key);

    if (!v)
        opts_fail(o, "missing property '%s'", key);
    return v;
}

int opts_get_bool(const struct opts *o, const char *key, bool def, bool *out)
{
    static const char *const yes[] = { "on", "yes", "true", "y", NULL };
    static const char *const no[]  = { "off", "no", "false", "n", NULL };
    const char *v = opts_get(o, key);
    int i;

    if (!v) {
        *out = def;
        return VMM_OK;
    }
    for (i = 0; yes[i]; i++)
        if (!strcmp(v, yes[i])) {
            *out = true;
            return VMM_OK;
        }
    for (i = 0; no[i]; i++)
        if (!strcmp(v, no[i])) {
            *out = false;
            return VMM_OK;
        }
    return opts_fail(o, "property '%s' must be 'on' or 'off', not '%s'", key, v);
}

int opts_get_mac(const struct opts *o, const char *key, const char *def, uint8_t mac[6])
{
    const char *v = opts_get(o, key);
    unsigned b[6];
    char tail;
    int i;

    if (!v)
        v = def;
    if (sscanf(v, "%2x:%2x:%2x:%2x:%2x:%2x%c", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5],
               &tail) != 6 || strspn(v, "0123456789abcdefABCDEF:") != strlen(v))
        return opts_fail(o, "%s '%s' is not of the form xx:xx:xx:xx:xx:xx", key, v);
    if (b[0] & 1)
        return opts_fail(o, "%s '%s' is a multicast address", key, v);
    for (i = 0; i < 6; i++)
        mac[i] = (uint8_t)b[i];
    return VMM_OK;
}

int opts_get_uint(const struct opts *o, const char *key, unsigned min,
                  unsigned max, unsigned def, unsigned *out)
{
    const char *v = opts_get(o, key);
    unsigned long n;

    if (!v) {
        *out = def;
        return VMM_OK;
    }
    /* strtoul 接受前导空白和正负号，"-1" 会变成很大的数，所以先要求全是数字；
     * 溢出时它返回 ULONG_MAX，落在范围外 */
    n = strtoul(v, NULL, 10);
    if (!v[0] || strspn(v, "0123456789") != strlen(v) || n < min || n > max)
        return opts_fail(o, "property '%s' must be an integer in %u..%u, not '%s'",
                         key, min, max, v);
    *out = (unsigned)n;
    return VMM_OK;
}

int opts_get_ppm(const struct opts *o, const char *key, uint32_t *out)
{
    const char *v = opts_get(o, key), *p = v;
    uint32_t ppm = 0, unit = 10000;     /* 百分之一是一万个百万分之一 */

    *out = 0;
    if (!v)
        return VMM_OK;
    for (; *p >= '0' && *p <= '9' && ppm <= 100; p++)
        ppm = ppm * 10 + (uint32_t)(*p - '0');
    ppm *= 10000;
    if (p != v && *p == '.')
        for (p++; *p >= '0' && *p <= '9' && unit > 1; p++) {
            unit /= 10;
            ppm += (uint32_t)(*p - '0') * unit;
        }
    if (*p || p == v || p[-1] == '.' || ppm > 1000000)
        return opts_fail(o, "property '%s' must be a percentage from 0 to 100 with at most four "
                         "decimals, not '%s'", key, v);
    *out = ppm;
    return VMM_OK;
}

int opts_parse_size(const char *s, uint64_t *out)
{
    unsigned long long v;
    unsigned shift = 0;
    char *end;

    /* strtoull 接受前导空白和正负号，"-1" 会变成很大的数 */
    if (s[0] < '0' || s[0] > '9')
        return VMM_ERR_INVAL;
    errno = 0;
    v = strtoull(s, &end, 0);
    switch (*end) {
    case 'g': case 'G': shift = 30; end++; break;
    case 'm': case 'M': shift = 20; end++; break;
    case 'k': case 'K': shift = 10; end++; break;
    default: break;
    }
    if (*end || errno || v > UINT64_MAX >> shift)
        return VMM_ERR_INVAL;
    *out = v << shift;
    return VMM_OK;
}

int opts_get_size(const struct opts *o, const char *key, uint64_t def, uint64_t *out)
{
    const char *v = opts_get(o, key);

    *out = def;
    if (v && opts_parse_size(v, out) != VMM_OK)
        return opts_fail(o, "property '%s' must be a size such as 256M, not '%s'", key, v);
    return VMM_OK;
}

int opts_get_bus(const struct opts *o, char **id)
{
    const char *bus = opts_get(o, "bus");
    size_t n;

    *id = NULL;
    if (!bus)
        return VMM_OK;
    n = strlen(bus);
    if (n < 3 || strcmp(bus + n - 2, ".0"))
        return opts_fail(o, "bus=%s must be the id of a controller followed by .0", bus);
    *id = strndup(bus, n - 2);
    return *id ? VMM_OK : VMM_ERR_NOMEM;
}

bool opts_id_wellformed(const char *id)
{
    size_t i;

    if (!((id[0] >= 'a' && id[0] <= 'z') || (id[0] >= 'A' && id[0] <= 'Z')))
        return false;
    for (i = 1; id[i]; i++) {
        char c = id[i];

        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || strchr("-._", c)))
            return false;
    }
    return true;
}

/* allowed 里的一项是不是 key。*repeats 表示它可以重复 */
static bool key_matches(const char *allowed, const char *key, bool *repeats)
{
    size_t n = strlen(allowed);

    *repeats = n > 3 && !strcmp(allowed + n - 3, "...");
    if (*repeats)
        n -= 3;
    return strlen(key) == n && !strncmp(allowed, key, n);
}

int opts_check_keys(const struct opts *o, const char *const allowed[])
{
    bool repeats = false;
    char list[512];
    size_t n = 0;
    int i, j;

    for (i = 0; i < o->n; i++) {
        for (j = 0; allowed[j]; j++)
            if (key_matches(allowed[j], o->pairs[i].key, &repeats))
                break;
        if (allowed[j]) {
            if (!repeats && opts_get_nth(o, o->pairs[i].key, 1))
                return opts_fail(o, "property '%s' given twice", o->pairs[i].key);
            continue;
        }

        list[0] = '\0';
        for (j = 0; allowed[j] && n < sizeof(list); j++)
            n += (size_t)snprintf(list + n, sizeof(list) - n, "%s%s",
                                  j ? ", " : "", allowed[j]);
        return opts_fail(o, "unknown property '%s' (valid: %s)",
                         o->pairs[i].key, list);
    }
    return VMM_OK;
}

void opts_free(struct opts *o)
{
    free(o->buf);
    o->buf = NULL;
    o->n   = 0;
}
