/* tests/unit/virtio_kv_test.c — virtio-kv 设备：请求、等待与取消、配置空间、属性和 monitor 命令
 *
 * 链接真实的 virtio/kv*.c 和 virtio 层，用例扮演驱动，见 virtio_driver.h。桩只有 transport 的挂
 * 载和 monitor。
 *
 * 判据是 include/virtio/kv_abi.h 里的规定。编号和布局在这里手工写成数字，不引用头文件里的结构
 * 体：请求头 24 字节 le16 type、le16 flags、le32 key_len、le64 version、le64 tag，响应头 16 字
 * 节 le32 status、le32 value_len、le64 version，配置空间 le32 max_key_len、le32 max_value_len、
 * le64 capacity。
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>

#include "monitor.h"
#include "opts.h"
#include "virtio/bind.h"
#include "virtio/kv.h"
#include "virtio_driver.h"

enum { GET = 1, SET, DEL, NEXT, CANCEL, WAIT };
enum { OK, NOENT, MISMATCH, NOSPC, TOOSMALL, INVAL, UNSUPP, CANCELED };
enum { REQ, WAITS };
#define F_WAIT 1u
#define F_CAS  2u
#define COST   64
#define IF_VER 1

int vmm_log_level = -1;
static char g_last_log[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
}

static struct virtio_dev *g_bound;

int virtio_bind_get_opts(struct virtio_bind *b, enum virtio_bind_kind kind, const char *name,
                         const struct opts *o)
{
    (void)o;
    b->kind = kind;
    b->name = name;
    return VMM_OK;
}

int virtio_bind_attach(struct virtio_bind *b, struct virtio_dev *vd,
                       const struct vmm_attach_ctx *ctx)
{
    (void)b; (void)ctx;
    g_bound = vd;
    return VMM_OK;
}

void virtio_bind_reset(struct virtio_bind *b) { (void)b; virtio_set_status(g_bound, 0); }

/* ------------------------------------------------------------------ */
/* monitor 的替身                                                      */
/* ------------------------------------------------------------------ */

struct mon_req { FILE *f; char *text; size_t len; char err[256]; };

static struct mon_cmd g_cmd, g_info;

FILE *mon_out(struct mon_req *r) { return r->f; }

int mon_err(struct mon_req *r, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(r->err, sizeof(r->err), fmt, ap);
    va_end(ap);
    return MON_ERR;
}

int monitor_register(struct monitor *m, enum mon_table t, const struct mon_cmd *c)
{
    (void)m;
    *(t == MON_TOP ? &g_cmd : &g_info) = *c;
    return VMM_OK;
}

/* 执行 "kv ..."，line 是 NULL 时执行 "info kv"。返回输出，出错时是 "ERR " 加原因 */
static const char *mon(const char *line)
{
    static char text[65536];
    char buf[300], name[] = "kv", *argv[8] = { name }, *save = NULL;
    struct mon_req r = { 0 };
    int argc = 1, rc;

    snprintf(buf, sizeof(buf), "%s", line ? line : "");
    while (argc < 8 && (argv[argc] = strtok_r(argc == 1 ? buf : NULL, " ", &save)))
        argc++;
    r.f = open_memstream(&r.text, &r.len);
    rc = line ? g_cmd.fn(&r, argc, argv) : g_info.fn(&r, 1, argv);
    fclose(r.f);
    snprintf(text, sizeof(text), "%s%s", rc == MON_OK ? "" : "ERR ",
             rc == MON_OK ? r.text : r.err);
    free(r.text);
    return text;
}

/* ------------------------------------------------------------------ */
/* 驱动                                                                */
/* ------------------------------------------------------------------ */

static struct virtio_kv *g_kv;

struct req {
    unsigned    type, flags;
    const char *key;
    const char *value;
    uint64_t    version, tag;
    unsigned    room;               /* 响应头之后留多少字节 */
};

static void put_header(uint8_t *p, const struct req *r, uint32_t key_len)
{
    uint16_t type = (uint16_t)r->type, flags = (uint16_t)r->flags;

    memcpy(p, &type, 2);
    memcpy(p + 2, &flags, 2);
    memcpy(p + 4, &key_len, 4);
    memcpy(p + 8, &r->version, 8);
    memcpy(p + 16, &r->tag, 8);
}

/* 放进队列，不通知设备。请求头、键、值、响应头都切成不在字段边界上的两段 */
static struct chain post(unsigned qi, struct req r)
{
    uint32_t klen = r.key ? (uint32_t)strlen(r.key) : 0;
    uint32_t vlen = r.value ? (uint32_t)strlen(r.value) : 0;
    uint32_t len = 24 + klen + vlen;
    struct chain c;
    char spec[64];

    snprintf(spec, sizeof(spec), "o5 o%u i7 i%u", len - 5, 9 + r.room);
    c = drv_post(qi, spec);
    put_header(c.out, &r, klen);
    if (klen)
        memcpy(c.out + 24, r.key, klen);
    if (vlen)
        memcpy(c.out + 24 + klen, r.value, vlen);
    return c;
}

/* 响应：头正确，数据正好是 data，设备没有多写一个字节 */
static void check_reply(const struct chain *c, unsigned status, uint64_t version,
                        const char *data, const char *why)
{
    uint32_t st, len, want = data ? (uint32_t)strlen(data) : 0;
    uint64_t ver;

    memcpy(&st, c->in, 4);
    memcpy(&len, c->in + 4, 4);
    memcpy(&ver, c->in + 8, 8);
    CHECK_U64(st, status, why);
    CHECK_U64(ver, version, why);
    if (status == TOOSMALL) {
        CHECK_U64(drv_written_after(c, 16), 0, why);
        return;
    }
    CHECK_U64(len, want, why);
    CHECK(!want || !memcmp(c->in + 16, data, want), "%s: data %.*s", why, (int)want, c->in + 16);
    CHECK_U64(drv_written_after(c, 16 + want), 0, why);
}

/* 在 requests 上做一个请求，检查响应 */
static void ask(struct req r, unsigned status, uint64_t version, const char *data,
                const char *why)
{
    uint16_t used = drv_used(REQ);
    struct chain c;

    if (!r.room)
        r.room = data ? (uint32_t)strlen(data) + 3 : 3;
    c = post(REQ, r);
    drv_run(&g_kv->vd, REQ);
    CHECK_U64((uint16_t)(drv_used(REQ) - used), 1, why);
    CHECK_U64(drv_used_len(REQ, used), 16 + (status == OK && data ? strlen(data) : 0), why);
    check_reply(&c, status, version, data, why);
}

/* 用过的设备还登记在事件循环的桩里，所以都留到最后，由 main 释放 */
static struct virtio_kv *g_all[32];
static unsigned g_nr_all;

static struct virtio_kv *new_kv(uint64_t capacity, uint32_t max_value, bool wait, bool cas)
{
    struct virtio_kv *kv = calloc(1, sizeof(*kv));

    g_all[g_nr_all++] = kv;
    virtio_kv_init(kv, "kv", capacity, max_value, wait, cas);
    drv_attach(&kv->vd);
    return kv;
}

/* 换一个空表的设备，协商 features */
static void fresh(uint32_t features)
{
    g_nr_evl = 0;
    g_kv = new_kv(1024, 100, true, true);
    drv_start(&g_kv->vd, features);
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_identity(void)
{
    struct virtio_kv *kv = new_kv(0x1122334455, 0x3000, true, true);
    uint8_t cfg[16];

    T_CASE("device ID, features, queues, configuration space");
    CHECK_U64(kv->vd.device_id, 63, "device ID");
    CHECK_U64(virtio_get_device_features(&kv->vd, 0) & 3, F_WAIT | F_CAS, "both features");
    CHECK_U64(kv->vd.nr_queues, 2, "requests and waits");
    virtio_config_read(&kv->vd, 0, 16, cfg);
    CHECK(!memcmp(cfg, "\0\1\0\0" "\0\x30\0\0" "\x55\x44\x33\x22\x11\0\0\0", 16), "layout");
    CHECK(!virtio_config_write(&kv->vd, 8, 4, cfg), "read-only");
    kv = new_kv(1, 1, false, true);
    CHECK_U64(virtio_get_device_features(&kv->vd, 0) & 3, F_CAS, "wait=off");
    CHECK_U64(kv->vd.nr_queues, 1, "no waits queue");
    kv = new_kv(1, 1, true, false);
    CHECK_U64(virtio_get_device_features(&kv->vd, 0) & 3, F_WAIT, "cas=off");
}

static void case_requests(void)
{
    T_CASE("SET, GET, DEL and the version numbers");
    fresh(0);
    ask((struct req){ GET, .key = "a" }, NOENT, 0, NULL, "nothing yet");
    ask((struct req){ SET, .key = "a", .value = "one" }, OK, 1, NULL, "create");
    ask((struct req){ SET, .key = "b", .value = "two" }, OK, 2, NULL, "one counter for all keys");
    ask((struct req){ GET, .key = "a" }, OK, 1, "one", "read back");
    ask((struct req){ SET, .key = "a", .value = "" }, OK, 3, NULL, "an empty value is a value");
    ask((struct req){ GET, .key = "a" }, OK, 3, NULL, "empty");
    ask((struct req){ DEL, .key = "a" }, OK, 0, NULL, "delete");
    ask((struct req){ DEL, .key = "a" }, NOENT, 0, NULL, "delete again");
    ask((struct req){ GET, .key = "a" }, NOENT, 0, NULL, "gone");
    ask((struct req){ SET, .key = "a", .value = "x" }, OK, 4, NULL, "never an old version");

    T_CASE("a buffer that is too small says how much is needed");
    ask((struct req){ GET, .key = "b", .room = 2 }, TOOSMALL, 2, NULL, "GET");
    ask((struct req){ GET, .key = "b", .room = 3 }, OK, 2, "two", "exactly enough");
}

static void case_next(void)
{
    T_CASE("NEXT goes through the keys in byte order while the table changes");
    fresh(0);
    ask((struct req){ .type = NEXT }, NOENT, 0, NULL, "empty table");
    ask((struct req){ SET, .key = "b", .value = "1" }, OK, 1, NULL, "b");
    ask((struct req){ SET, .key = "ab", .value = "2" }, OK, 2, NULL, "ab");
    ask((struct req){ SET, .key = "a", .value = "3" }, OK, 3, NULL, "a");
    ask((struct req){ SET, .key = "\xff", .value = "4" }, OK, 4, NULL, "bytes are unsigned");
    ask((struct req){ .type = NEXT }, OK, 3, "a", "first");
    ask((struct req){ NEXT, .key = "a" }, OK, 2, "ab", "a prefix comes first");
    ask((struct req){ DEL, .key = "ab" }, OK, 0, NULL, "delete where we are");
    ask((struct req){ NEXT, .key = "ab" }, OK, 1, "b", "the key need not exist");
    ask((struct req){ NEXT, .key = "b", .room = 1 }, OK, 4, "\xff", "last");
    ask((struct req){ NEXT, .key = "\xff" }, NOENT, 0, NULL, "end");
}

static void case_zero_bytes(void)
{
    static const uint8_t keys[3][3] = { { 'k', 0, 1 }, { 'k', 0, 2 }, { 'k', 0, 0 } };
    unsigned i;

    T_CASE("a zero byte is an ordinary part of a key and of a value");
    fresh(0);
    for (i = 0; i < 3; i++)
        CHECK_U64(virtio_kv_set(g_kv, keys[i], 3, keys[i], 3), KV_OK, "key %u", i);
    CHECK_U64(virtio_kv_set(g_kv, "k", 1, "", 0), KV_OK, "their prefix");
    CHECK_U64(g_kv->store.nr, 4, "four different keys");
    for (i = 0; i < 3; i++) {
        const struct kv_entry *e = kv_store_get(&g_kv->store, keys[i], 3);

        CHECK(e && e->value_len == 3 && !memcmp(kv_value(e), keys[i], 3), "value of key %u", i);
    }
    CHECK(!memcmp(kv_store_next(&g_kv->store, "k", 1)->data, keys[2], 3), "zero sorts first");
}

static void case_cas(void)
{
    T_CASE("IF_VERSION");
    fresh(F_CAS);
    ask((struct req){ SET, IF_VER, "k", "a", .version = 1 }, MISMATCH, 0, NULL, "no such key");
    ask((struct req){ SET, IF_VER, "k", "a", .version = 0 }, OK, 1, NULL, "create only");
    ask((struct req){ SET, IF_VER, "k", "b", .version = 0 }, MISMATCH, 1, NULL, "exists");
    ask((struct req){ GET, .key = "k" }, OK, 1, "a", "unchanged");
    ask((struct req){ SET, IF_VER, "k", "b", .version = 1 }, OK, 2, NULL, "current");
    ask((struct req){ DEL, IF_VER, "k", .version = 1 }, MISMATCH, 2, NULL, "stale delete");
    ask((struct req){ DEL, IF_VER, "k", .version = 2 }, OK, 0, NULL, "delete");
    ask((struct req){ DEL, IF_VER, "k", .version = 0 }, NOENT, 0, NULL, "absent as expected");

    T_CASE("IF_VERSION without the feature");
    fresh(F_WAIT);
    ask((struct req){ SET, IF_VER, "k", "a", .version = 0 }, INVAL, 0, NULL, "refused");
    ask((struct req){ GET, .key = "k" }, NOENT, 0, NULL, "nothing was written");
}

static void case_invalid(void)
{
    static char key[258], value[102];
    static const struct { struct req r; unsigned status; const char *why; } t[] = {
        { { .type = GET }, INVAL, "GET without a key" },
        { { SET, .value = "x" }, INVAL, "SET without a key" },
        { { .type = DEL }, INVAL, "DEL without a key" },
        { { GET, .key = "k", .value = "v" }, INVAL, "GET with a value" },
        { { DEL, .key = "k", .value = "v" }, INVAL, "DEL with a value" },
        { { NEXT, .value = "v" }, INVAL, "NEXT with a value" },
        { { CANCEL, .key = "k" }, INVAL, "CANCEL with a key" },
        { { GET, .flags = 1, .key = "k" }, INVAL, "GET with IF_VERSION" },
        { { SET, .flags = 2, .key = "k", .value = "v" }, INVAL, "an unknown flag" },
        { { GET, .key = key }, INVAL, "a key of 257 bytes" },
        { { SET, .key = "k", .value = value }, INVAL, "a value of 101 bytes" },
        { { 0, .key = "k" }, UNSUPP, "type 0" },
        { { WAIT, .key = "k" }, UNSUPP, "WAIT on the requests queue" },
        { { 7, .key = "k" }, UNSUPP, "an unknown type" },
    };
    unsigned i;

    T_CASE("requests that break the rules are refused, the device goes on");
    fresh(F_CAS | F_WAIT);
    memset(key, 'k', 257);
    memset(value, 'v', 101);
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        ask(t[i].r, t[i].status, 0, NULL, t[i].why);
    CHECK_U64(g_kv->store.nr, 0, "nothing was written");
    key[256] = value[100] = 0;
    ask((struct req){ SET, .key = key, .value = value }, OK, 1, NULL, "the longest key and value");
    ask((struct req){ GET, .key = key }, OK, 1, value, "read back");
}

static void case_capacity(void)
{
    uint8_t gen = 0;
    uint64_t cap = 0;

    T_CASE("capacity");
    fresh(0);
    virtio_kv_set_capacity(g_kv, 2 * (COST + 3));
    gen = g_kv->vd.config_generation;
    virtio_config_read(&g_kv->vd, 8, 8, &cap);
    CHECK_U64(cap, 2 * (COST + 3), "the driver reads the new capacity");
    CHECK_U64(g_notify_config, 1, "and is told");
    ask((struct req){ SET, .key = "a", .value = "12" }, OK, 1, NULL, "half");
    ask((struct req){ SET, .key = "b", .value = "123" }, NOSPC, 0, NULL, "one byte too much");
    ask((struct req){ SET, .key = "b", .value = "12" }, OK, 2, NULL, "full");
    ask((struct req){ SET, .key = "a", .value = "123" }, NOSPC, 0, NULL, "cannot grow");
    ask((struct req){ GET, .key = "a" }, OK, 1, "12", "the old value stays");
    ask((struct req){ SET, .key = "a", .value = "21" }, OK, 3, NULL, "same size");
    virtio_kv_set_capacity(g_kv, COST);
    CHECK(g_kv->vd.config_generation != gen, "generation");
    ask((struct req){ SET, .key = "a", .value = "2" }, OK, 4, NULL, "over capacity, but smaller");
    ask((struct req){ SET, .key = "a", .value = "33" }, NOSPC, 0, NULL, "over capacity");
    ask((struct req){ DEL, .key = "a" }, OK, 0, NULL, "delete");
    ask((struct req){ DEL, .key = "b" }, OK, 0, NULL, "delete");
    CHECK_U64(g_kv->store.used, 0, "all given back");
}

/* WAIT 放进队列并通知。返回时设备可能已经归还它，也可能留着 */
static struct chain wait_for(const char *key, uint64_t version, uint64_t tag, unsigned room)
{
    struct chain c = post(WAITS, (struct req){ WAIT, 0, key, NULL, version, tag, room });

    drv_run(&g_kv->vd, WAITS);
    return c;
}

static void case_wait(void)
{
    struct chain a, b, c;

    T_CASE("WAIT answers at once when the version differs");
    fresh(F_WAIT);
    ask((struct req){ SET, .key = "k", .value = "v1" }, OK, 1, NULL, "k");
    a = wait_for("k", 0, 1, 10);
    CHECK_U64(drv_used(WAITS), 1, "created since");
    check_reply(&a, OK, 1, "v1", "content");
    a = wait_for("none", 1, 1, 10);
    CHECK_U64(drv_used(WAITS), 2, "deleted since");
    check_reply(&a, NOENT, 0, NULL, "gone");
    a = wait_for("k", 0, 1, 1);
    check_reply(&a, TOOSMALL, 1, NULL, "no room");

    T_CASE("WAIT stays until the key changes, however often others do");
    a = wait_for("k", 1, 1, 10);
    b = wait_for("k", 1, 2, 10);
    c = wait_for("new", 0, 3, 10);
    CHECK_U64(g_kv->nr_parked, 3, "parked");
    ask((struct req){ SET, .key = "other", .value = "x" }, OK, 2, NULL, "another key");
    ask((struct req){ GET, .key = "k" }, OK, 1, "v1", "reading is not a change");
    CHECK_U64(drv_used(WAITS), 3, "nobody woken");
    g_notify[WAITS] = 0;
    ask((struct req){ SET, .key = "k", .value = "v2" }, OK, 3, NULL, "k changes");
    CHECK_U64(drv_used(WAITS), 5, "both waiters");
    CHECK_U64(g_notify[WAITS], 1, "one notification");
    check_reply(&a, OK, 3, "v2", "first");
    check_reply(&b, OK, 3, "v2", "second");
    CHECK_U64(drv_written_after(&c, 0), 0, "the third one has not been touched");

    T_CASE("the host changes the table");
    CHECK_U64(virtio_kv_set(g_kv, "new", 3, "host", 4), KV_OK, "set");
    CHECK_U64(drv_used(WAITS), 6, "woken");
    check_reply(&c, OK, 4, "host", "created by the host");
    a = wait_for("new", 4, 1, 10);
    CHECK_U64(virtio_kv_del(g_kv, "new", 3), KV_OK, "del");
    check_reply(&a, NOENT, 0, NULL, "deleted by the host");
    CHECK_U64(g_kv->nr_parked, 0, "none left");
}

static void case_wait_invalid(void)
{
    struct chain a;

    T_CASE("bad requests on the waits queue");
    fresh(F_WAIT);
    a = wait_for(NULL, 0, 0, 0);
    check_reply(&a, INVAL, 0, NULL, "no key");
    a = post(WAITS, (struct req){ SET, .key = "k", .value = "v" });
    drv_run(&g_kv->vd, WAITS);
    check_reply(&a, UNSUPP, 0, NULL, "SET does not belong here");
    CHECK_U64(drv_used(WAITS), 2, "returned");

    T_CASE("the waits queue without its feature");
    fresh(0);
    a = wait_for("k", 1, 0, 0);
    CHECK_U64(drv_used(WAITS), 0, "left alone");
    CHECK(strstr(g_last_log, "without its feature"), "%s", g_last_log);
    CHECK_U64(virtio_kv_set(g_kv, "k", 1, "v", 1), KV_OK, "set");
    ask((struct req){ CANCEL, .tag = 0 }, NOENT, 0, NULL, "nothing to cancel");
    CHECK_U64(drv_used(WAITS), 0, "still alone");
}

static void case_cancel(void)
{
    struct chain a, b, c;

    T_CASE("CANCEL ends the waits with its tag");
    fresh(F_WAIT);
    a = wait_for("k", 0, 7, 0);
    b = wait_for("k", 0, 8, 10);
    c = wait_for("l", 0, 7, 0);
    ask((struct req){ CANCEL, .tag = 9 }, NOENT, 0, NULL, "unknown tag");
    CHECK_U64(drv_used(WAITS), 0, "all stay");
    ask((struct req){ CANCEL, .tag = 7 }, OK, 0, NULL, "two of them");
    CHECK_U64(drv_used(WAITS), 2, "returned");
    check_reply(&a, CANCELED, 0, NULL, "a");
    check_reply(&c, CANCELED, 0, NULL, "c");
    ask((struct req){ CANCEL, .tag = 7 }, NOENT, 0, NULL, "already done");
    ask((struct req){ SET, .key = "k", .value = "v" }, OK, 1, NULL, "the other one still waits");
    check_reply(&b, OK, 1, "v", "b");

    T_CASE("CANCEL overtakes the notification of its WAIT");
    a = post(WAITS, (struct req){ WAIT, .key = "z", .tag = 5 });
    b = post(WAITS, (struct req){ WAIT, .key = "k", .tag = 5, .room = 10 });
    ask((struct req){ CANCEL, .tag = 5 }, OK, 0, NULL, "found in the queue");
    check_reply(&a, CANCELED, 0, NULL, "taken and canceled");
    check_reply(&b, OK, 1, "v", "this one had its answer already");
    drv_run(&g_kv->vd, WAITS);
    CHECK_U64(drv_used(WAITS), 5, "each returned once");
}

static void case_full(void)
{
    struct chain c[64];
    unsigned i;

    T_CASE("as many waits as the queue holds, and requests still work");
    fresh(F_WAIT);
    for (i = 0; i < 64; i++) {
        c[i] = drv_post(WAITS, "o25 i16");
        put_header(c[i].out, &(struct req){ WAIT, .tag = i }, 1);
        c[i].out[24] = 'k';
        drv_run(&g_kv->vd, WAITS);
    }
    CHECK_U64(g_kv->nr_parked, 64, "all parked");
    ask((struct req){ CANCEL, .tag = 63 }, OK, 0, NULL, "cancel one");
    ask((struct req){ SET, .key = "k", .value = "" }, OK, 1, NULL, "change the key");
    CHECK_U64(drv_used(WAITS), 64, "all returned");
    check_reply(&c[63], CANCELED, 0, NULL, "canceled");
    for (i = 0; i < 63; i++)
        check_reply(&c[i], OK, 1, NULL, "woken");
}

/* 驱动出错：设备要求复位，之后不再处理任何队列 */
static void expect_broken(const char *why)
{
    CHECK(g_kv->vd.status & DRV_NEEDS_RESET, "%s: NEEDS_RESET", why);
}

static void case_malformed(void)
{
    static const struct { const char *spec; uint32_t key_len; const char *why; } t[] = {
        { "o23 i16", 0, "request header cut short" },
        { "o24 i15", 0, "no room for the response header" },
        { "o24", 0, "no writable part" },
        { "o26 i16", 3, "key longer than the readable part" },
        { "o26 i16", 0xffffffff, "key length overflows" },
    };
    struct chain c;
    unsigned i, qi;

    T_CASE("requests without a complete header or key");
    for (qi = REQ; qi <= WAITS; qi++) {
        for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
            fresh(F_WAIT);
            c = drv_post(qi, t[i].spec);
            put_header(c.out, &(struct req){ .type = qi ? WAIT : GET }, t[i].key_len);
            drv_run(&g_kv->vd, qi);
            expect_broken(t[i].why);
            CHECK_U64(drv_used(qi), 0, t[i].why);
        }
    }

    T_CASE("CANCEL finds a broken waits queue");
    fresh(F_WAIT);
    c = drv_post(WAITS, "o3 i16");
    post(REQ, (struct req){ .type = CANCEL });
    drv_run(&g_kv->vd, REQ);
    expect_broken("cancel");
    CHECK_U64(drv_used(REQ), 0, "not answered");
    CHECK_U64(virtio_kv_set(g_kv, "k", 1, "v", 1), KV_OK, "the host can still write");

    T_CASE("more waits in flight than the queue holds");
    fresh(F_WAIT);
    for (i = 0; i < 65; i++) {
        c = drv_post(WAITS, "o25 i16");
        put_header(c.out, &(struct req){ .type = WAIT }, 1);
        drv_run(&g_kv->vd, WAITS);
    }
    expect_broken("65 waits");
}

static void case_reset(void)
{
    struct chain a;

    T_CASE("a reset forgets the waits and keeps the table");
    fresh(F_WAIT);
    ask((struct req){ SET, .key = "k", .value = "v" }, OK, 1, NULL, "k");
    a = wait_for("k", 1, 1, 10);
    CHECK_U64(g_kv->nr_parked, 1, "parked");
    virtio_set_status(&g_kv->vd, 0);
    CHECK_U64(g_kv->nr_parked, 0, "forgotten");
    CHECK_U64(virtio_kv_set(g_kv, "k", 1, "w", 1), KV_OK, "the host writes without a driver");
    CHECK_U64(drv_written_after(&a, 0), 0, "the old buffer is not touched");
    drv_start(&g_kv->vd, F_WAIT);
    ask((struct req){ GET, .key = "k" }, OK, 2, "w", "versions go on");
    a = wait_for("k", 2, 1, 10);
    CHECK_U64(g_kv->nr_parked, 1, "waiting works again");

    T_CASE("no completion while the device may not access memory");
    virtio_set_dma(&g_kv->vd, false);
    virtio_kv_set(g_kv, "k", 1, "x", 1);
    CHECK_U64(drv_written_after(&a, 0), 0, "not touched");
    virtio_set_dma(&g_kv->vd, true);
    drv_run(&g_kv->vd, WAITS);
    check_reply(&a, OK, 3, "x", "completed later");
}

/* 和一个只有几个键、线性查找的模型比较，键短而多样，前缀和相邻的情况都会出现 */
static void case_random(void)
{
    static struct { char key[4]; char value[8]; uint64_t version; } m[64];
    uint64_t seed = 12345, version = 0;
    unsigned i, j, n = 0, best;

    T_CASE("random operations against a naive model");
    fresh(0);
    virtio_kv_set_capacity(g_kv, 1u << 20);
    for (i = 0; i < 4000; i++) {
        char key[4] = { 0 }, value[8] = { 0 };

        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        for (j = 0; j < 1 + (seed >> 33) % 3; j++)
            key[j] = (char)('a' + (seed >> (40 + 4 * j)) % 3);
        snprintf(value, sizeof(value), "%u", i);
        for (j = 0; j < n && strcmp(m[j].key, key); j++)
            ;
        switch ((seed >> 60) % 4) {
        case 0:
            ask((struct req){ SET, .key = key, .value = value }, OK, ++version, NULL, "set");
            n += j == n;
            memcpy(m[j].key, key, 4);
            memcpy(m[j].value, value, 8);
            m[j].version = version;
            break;
        case 1:
            ask((struct req){ DEL, .key = key }, j < n ? OK : NOENT, 0, NULL, "del");
            if (j < n)
                m[j] = m[--n];
            break;
        case 2:
            ask((struct req){ GET, .key = key }, j < n ? OK : NOENT, j < n ? m[j].version : 0,
                j < n ? m[j].value : NULL, "get");
            break;
        default:
            for (j = 0, best = n; j < n; j++)
                if (strcmp(m[j].key, key) > 0 && (best == n || strcmp(m[j].key, m[best].key) < 0))
                    best = j;
            ask((struct req){ NEXT, .key = key }, best < n ? OK : NOENT,
                best < n ? m[best].version : 0, best < n ? m[best].key : NULL, "next");
        }
    }
    CHECK_U64(g_kv->store.nr, n, "number of keys");
}

/* ------------------------------------------------------------------ */
/* --device 和 monitor                                                 */
/* ------------------------------------------------------------------ */

static struct vmm_device g_dev[2];

static int create(const struct vmm_device_type *type, const char *props, struct vmm_device *dev)
{
    struct opts o;
    int r;

    g_last_log[0] = 0;
    *dev = (struct vmm_device){ .type = type, .arg = "ARG" };
    if (opts_parse(&o, "--device", props, "driver") != VMM_OK)
        exit(2);
    r = type->create(&o, &dev->dev);
    dev->id = strdup(opts_get(&o, "id") ? opts_get(&o, "id") : "");
    opts_free(&o);
    return r;
}

static void case_properties(void)
{
    static const struct { const char *props, *says; } bad[] = {
        { "X", "id" },
        { "X,id=a,capacity=65M", "at most 64 MiB" },
        { "X,id=a,capacity=many", "capacity" },
        { "X,id=a,max-value=0", "1 to 65536" },
        { "X,id=a,max-value=65537", "1 to 65536" },
        { "X,id=a,wait=maybe", "wait" },
        { "X,id=a,cas=2", "cas" },
    };
    struct vmm_device dev;
    unsigned i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        T_CASE(bad[i].props);
        CHECK(create(&virtio_kv_pci_device_type, bad[i].props, &dev) != VMM_OK, "accepted");
        CHECK(strstr(g_last_log, bad[i].says), "log: %s", g_last_log);
        free(dev.id);
    }
}

static void case_monitor(void)
{
    const struct vmm_attach_ctx ctx = { .vm = &g_vm };
    struct virtio_kv *a, *b;
    char line[300];
    unsigned i;

    T_CASE("two devices");
    CHECK(!*mon(NULL), "none yet");
    CHECK(!strcmp(mon("a list"), "ERR kv: there is no virtio-kv device 'a'"), "%s", mon("a list"));
    CHECK_U64(create(&virtio_kv_pci_device_type, "X,id=a", &g_dev[0]), VMM_OK, "create a");
    CHECK_U64(g_dev[0].type->attach(&g_dev[0], &ctx), VMM_OK, "attach a");
    a = (struct virtio_kv *)g_bound;
    CHECK_U64(create(&virtio_kv_mmio_device_type,
                     "X,id=b,capacity=128K,max-value=5,wait=off,cas=off", &g_dev[1]), VMM_OK,
              "create b");
    CHECK_U64(g_dev[1].type->attach(&g_dev[1], &ctx), VMM_OK, "attach b");
    b = (struct virtio_kv *)g_bound;
    CHECK(!strcmp(mon(NULL), "  a: virtio-kv-pci, keys 0, used 0 of 1048576 bytes, waits 0\n"
                             "  b: virtio-kv-mmio, keys 0, used 0 of 131072 bytes, waits 0\n"),
          "%s", mon(NULL));
    CHECK_U64(le32toh(a->cfg.max_value_len), 4096, "default max-value");
    CHECK_U64(le32toh(b->cfg.max_value_len), 5, "max-value");
    CHECK_U64(a->vd.dev_features, F_WAIT | F_CAS, "both features by default");
    CHECK_U64(b->vd.dev_features, 0, "wait=off,cas=off");

    T_CASE("kv commands");
    CHECK(!*mon("a set k v1"), "set");
    CHECK(!*mon("a set j v2"), "set");
    CHECK(!strcmp(mon("a list"), "  j version=2 value=v2\n  k version=1 value=v1\n"), "%s",
          mon("a list"));
    CHECK(!*mon("b list"), "b is another table");
    CHECK(!strcmp(mon("a get k"), "  k version=1 value=v1\n"), "%s", mon("a get k"));
    CHECK(!strcmp(mon("a get x"), "ERR kv: there is no key 'x'"), "%s", mon("a get x"));
    CHECK(!*mon("a del k"), "del");
    CHECK(!strcmp(mon("a del k"), "ERR kv: there is no key 'k'"), "%s", mon("a del k"));
    CHECK(strstr(mon("b set k 123456"), "a value at most 5"), "%s", mon("b set k 123456"));
    snprintf(line, sizeof(line), "a set %0257d v", 0);
    CHECK(strstr(mon(line), "a key has at most 256 bytes"), "%s", mon(line));
    CHECK_U64(virtio_kv_set(a, "\x01\\z", 3, "\n~", 2), KV_OK, "binary");
    CHECK(!strcmp(mon("a list"), "  \\x01\\x5cz version=3 value=\\x0a~\n  j version=2 value=v2\n"),
          "%s", mon("a list"));
    CHECK(!*mon("a capacity 0"), "capacity");
    CHECK_U64(le64toh(a->cfg.capacity), 0, "in the configuration space");
    CHECK(!strcmp(mon("a set n v"), "ERR kv: no space, 136 of 0 bytes are used"), "%s",
          mon("a set n v"));
    CHECK(strstr(mon("a capacity 67108865"), "is not a number"), "too large");
    CHECK(strstr(mon("a capacity -1"), "is not a number"), "negative");
    CHECK(strstr(mon("a capacity 5k"), "is not a number"), "a unit");
    CHECK(strstr(mon("a capacity"), "expected list"), "missing argument");
    CHECK(strstr(mon("a list x"), "expected list"), "extra argument");
    CHECK(strstr(mon("a drop x"), "expected list"), "unknown operation");

    T_CASE("a long list is cut short");
    for (i = 0; i < 300; i++) {
        snprintf(line, sizeof(line), "b set k%03u v", i);
        CHECK(!*mon(line), "%s", mon(line));
    }
    CHECK(strstr(mon("b list"), "  k255 version=256 value=v\n  ... and 44 more keys\n"), "%s",
          mon("b list") + 6000);
    memset(line, 0, sizeof(line));
    CHECK(!*mon("a capacity 1000"), "capacity");
    CHECK_U64(virtio_kv_set(a, "z", 1, line, 65), KV_OK, "a long value");
    CHECK(strstr(mon("a list"), "\\x00... (65 bytes)\n"), "%s", mon("a list"));
    CHECK(!strstr(mon("a get z"), "..."), "get prints all of it");

    T_CASE("system reset through the device type");
    drv_attach(&b->vd);
    drv_start(&b->vd, 0);
    g_dev[1].type->reset(g_dev[1].dev);
    CHECK_U64(b->vd.status, 0, "the device is reset");
    CHECK_U64(b->store.nr, 300, "the table belongs to the host");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    CHECK_U64((uint64_t)virtio_kv_pci_device_type.monitor(NULL), VMM_OK, "register");
    case_identity();
    case_requests();
    case_next();
    case_zero_bytes();
    case_cas();
    case_invalid();
    case_capacity();
    case_wait();
    case_wait_invalid();
    case_cancel();
    case_full();
    case_malformed();
    case_reset();
    case_random();
    case_properties();
    case_monitor();
    while (g_nr_all) {
        struct virtio_kv *kv = g_all[--g_nr_all];

        kv_store_destroy(&kv->store);
        free(kv);
    }
    free(g_dev[0].id);
    free(g_dev[1].id);
    return T_SUMMARY();
}
