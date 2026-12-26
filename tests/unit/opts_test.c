/* tests/unit/opts_test.c — QEMU 风格参数值解析（src/opts.c）
 *
 * 判据来源：
 *   - 隐含键、",," 转义、键里不转义：QEMU util/qemu-option.c 的
 *     get_opt_name_value / get_opt_value。合法输入的解析结果和 QEMU 一致
 *     才能把 QEMU 命令行原样搬过来对照。
 *   - 重复键、短格式布尔、空元素报错：include/opts.h 写明的、比 QEMU
 *     更严格的三处。
 *
 * 错误路径同时检查返回值和日志：日志是用户唯一能看到的东西，报错信息里
 * 必须带出原始参数和出错的那个键。
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "opts.h"
#include "harness.h"

/* vmm_log 桩：最后一条日志留下来给用例比对 */
int vmm_log_level = -1;
static char g_last_log[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
    if (vmm_log_level >= 0)
        fprintf(stderr, "       [log] %s\n", g_last_log);
}

/* 按顺序列出所有键值对："k=v|k=v"，一次比对整个解析结果 */
static const char *dump(const struct opts *o)
{
    static char s[512];
    size_t n = 0;
    int i;

    s[0] = '\0';
    for (i = 0; i < o->n; i++)
        n += (size_t)snprintf(s + n, sizeof(s) - n, "%s%s=%s", i ? "|" : "",
                              o->pairs[i].key, o->pairs[i].val);
    return s;
}

static void expect_ok(const char *arg, const char *implied, const char *want)
{
    struct opts o;
    int r = opts_parse(&o, "--device", arg, implied);

    CHECK_U64(r, VMM_OK, "parse \"%s\"", arg);
    if (r == VMM_OK) {
        CHECK(!strcmp(dump(&o), want), "\"%s\" -> \"%s\", want \"%s\"",
              arg, dump(&o), want);
        opts_free(&o);
    }
}

static void expect_err(const char *arg, const char *implied, const char *msg)
{
    struct opts o;
    char head[256];

    g_last_log[0] = '\0';
    CHECK_U64(opts_parse(&o, "--device", arg, implied), VMM_ERR_INVAL,
              "\"%s\" must be rejected", arg);
    snprintf(head, sizeof(head), "--device %s: ", arg);
    CHECK(!strncmp(g_last_log, head, strlen(head)),
          "error names the option and the raw value: \"%s\"", g_last_log);
    CHECK(strstr(g_last_log, msg) != NULL, "error for \"%s\" mentions \"%s\": \"%s\"",
          arg, msg, g_last_log);
    CHECK(o.buf == NULL && o.n == 0, "rejected parse leaves nothing to free");
}

static void case_implied(void)
{
    T_CASE("隐含键：第一个元素没有 '=' 时是 driver 的值，也可以显式写");
    expect_ok("e1000", "driver", "driver=e1000");
    expect_ok("e1000,netdev=n0,mac=52:54:00:12:34:56", "driver",
              "driver=e1000|netdev=n0|mac=52:54:00:12:34:56");
    expect_ok("driver=e1000,netdev=n0", "driver", "driver=e1000|netdev=n0");
    /* 第一个元素带 '=' 时就不是隐含键，driver 由调用方判缺 */
    expect_ok("netdev=n0", "driver", "netdev=n0");
    expect_ok("tap,id=n0,ifname=tap0", "type", "type=tap|id=n0|ifname=tap0");
    expect_ok("e1000,", "driver", "driver=e1000");
    expect_ok("id=n0", NULL, "id=n0");
}

static void case_escape(void)
{
    T_CASE("转义：值里 ',,' 是一个逗号，可以出现在开头、结尾、连续出现");
    expect_ok("tap,ifname=a,,b", "type", "type=tap|ifname=a,b");
    expect_ok("tap,ifname=,,a", "type", "type=tap|ifname=,a");
    expect_ok("tap,ifname=a,,", "type", "type=tap|ifname=a,");
    expect_ok("tap,ifname=a,,,,b,id=x", "type", "type=tap|ifname=a,,b|id=x");
    expect_ok("a,,b,id=x", "type", "type=a,b|id=x");
    /* '=' 只有第一个分隔键和值，值里的 '=' 原样保留 */
    expect_ok("tap,ifname=a=b", "type", "type=tap|ifname=a=b");
    /* 空值合法，由取值方决定能不能接受 */
    expect_ok("tap,ifname=", "type", "type=tap|ifname=");
}

static void case_errors(void)
{
    T_CASE("语法错误：在启动前报出，信息里带原始参数和出错的键");
    expect_err("", "driver", "empty value");
    expect_err(",a=1", "driver", "empty driver");
    expect_err("e1000,flag", "driver", "'flag' has no value");
    expect_err("e1000,noflag", "driver", "write noflag=<value>");
    expect_err("e1000,=1", "driver", "empty property name");
    expect_err("e1000,a=1,,,b", "driver", "'b' has no value");
    expect_err("e1000", NULL, "'e1000' has no value");
    expect_err("e1000,a=1,a=2,a=3,a=4,a=5,a=6,a=7,a=8,a=9,a=10,a=11,a=12,a=13,a=14,a=15,a=16,"
               "a=17,a=18,a=19,a=20,a=21,a=22,a=23,a=24,a=25,a=26,a=27,a=28,a=29,a=30,a=31,a=32",
               "driver", "more than 32 properties");
}

static void case_escape_first(void)
{
    /* "e1000,," 是 driver="e1000," 而不是空元素：转义先于分隔 */
    T_CASE("第一个元素里的 ',,' 也是转义");
    expect_ok("e1000,,", "driver", "driver=e1000,");
}

static void case_check_keys(void)
{
    static const char *const allowed[] = { "driver", "netdev", "mac", NULL };
    struct opts o;

    T_CASE("opts_check_keys：未知键报错并列出合法键；opts_get/require");
    CHECK_U64(opts_parse(&o, "--device", "e1000,netdev=n0", "driver"), VMM_OK, "parse");
    CHECK_U64(opts_check_keys(&o, allowed), VMM_OK, "known keys pass");
    CHECK(!strcmp(opts_get(&o, "netdev"), "n0"), "opts_get netdev");
    CHECK(opts_get(&o, "mac") == NULL, "absent key reads NULL");
    g_last_log[0] = '\0';
    CHECK(opts_require(&o, "mac") == NULL, "require of an absent key fails");
    CHECK(strstr(g_last_log, "missing property 'mac'") != NULL,
          "missing property logged: \"%s\"", g_last_log);
    opts_free(&o);

    CHECK_U64(opts_parse(&o, "--device", "e1000,netdve=n0", "driver"), VMM_OK, "parse typo");
    g_last_log[0] = '\0';
    CHECK_U64(opts_check_keys(&o, allowed), VMM_ERR_INVAL, "typo rejected");
    CHECK(!strcmp(g_last_log, "--device e1000,netdve=n0: unknown property "
                  "'netdve' (valid: driver, netdev, mac)"),
          "unknown key message: \"%s\"", g_last_log);
    opts_free(&o);
}

static void case_repeated(void)
{
    static const char *const allowed[] = { "driver", "mac", "port...", NULL };
    static const char *const bad[][2] = {
        { "e1000,mac=1,mac=2", "property 'mac' given twice" },
        { "e1000,port=1,driver=x", "property 'driver' given twice" },
        { "e1000,port...=1", "unknown property 'port...'" },
        { "e1000,por=1", "unknown property 'por'" },
    };
    struct opts o;
    size_t i;

    T_CASE("opts_check_keys: a key may be given twice only if it is marked for it");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK_U64(opts_parse(&o, "--device", bad[i][0], "driver"), VMM_OK, "parse %s", bad[i][0]);
        g_last_log[0] = '\0';
        CHECK_U64(opts_check_keys(&o, allowed), VMM_ERR_INVAL, "%s", bad[i][0]);
        CHECK(strstr(g_last_log, bad[i][1]), "%s: %s", bad[i][0], g_last_log);
        opts_free(&o);
    }
    CHECK_U64(opts_parse(&o, "--device", "e1000,port=1,mac=2,port=3", "driver"), VMM_OK, "parse");
    CHECK_U64(opts_check_keys(&o, allowed), VMM_OK, "port twice");
    CHECK(!strcmp(opts_get_nth(&o, "port", 0), "1") && !strcmp(opts_get_nth(&o, "port", 1), "3") &&
          !opts_get_nth(&o, "port", 2), "values in order");
    opts_free(&o);
}

static void case_bool(void)
{
    static const char *const yes[] = { "on", "yes", "true", "y" };
    static const char *const no[]  = { "off", "no", "false", "n" };
    char arg[64];
    struct opts o;
    bool v;
    size_t i;

    T_CASE("布尔属性：取值集合同 QEMU 的 qapi_bool_parse，缺省时取默认值");
    for (i = 0; i < 4; i++) {
        snprintf(arg, sizeof(arg), "id=d0,readonly=%s", yes[i]);
        CHECK_U64(opts_parse(&o, "--drive", arg, NULL), VMM_OK, "parse %s", arg);
        v = false;
        CHECK_U64(opts_get_bool(&o, "readonly", false, &v), VMM_OK, "%s accepted", arg);
        CHECK(v, "%s is true", arg);
        opts_free(&o);

        snprintf(arg, sizeof(arg), "id=d0,readonly=%s", no[i]);
        CHECK_U64(opts_parse(&o, "--drive", arg, NULL), VMM_OK, "parse %s", arg);
        v = true;
        CHECK_U64(opts_get_bool(&o, "readonly", true, &v), VMM_OK, "%s accepted", arg);
        CHECK(!v, "%s is false", arg);
        opts_free(&o);
    }

    CHECK_U64(opts_parse(&o, "--drive", "id=d0", NULL), VMM_OK, "parse without the key");
    v = false;
    CHECK_U64(opts_get_bool(&o, "readonly", true, &v), VMM_OK, "absent key accepted");
    CHECK(v, "absent key takes the default");
    opts_free(&o);

    /* 大小写和空串都不认：QEMU 用 g_str_equal 精确比较 */
    CHECK_U64(opts_parse(&o, "--drive", "id=d0,readonly=ON", NULL), VMM_OK, "parse ON");
    g_last_log[0] = '\0';
    CHECK_U64(opts_get_bool(&o, "readonly", false, &v), VMM_ERR_INVAL, "ON rejected");
    CHECK(!strcmp(g_last_log, "--drive id=d0,readonly=ON: property 'readonly' "
                  "must be 'on' or 'off', not 'ON'"),
          "bad bool message: \"%s\"", g_last_log);
    opts_free(&o);
    CHECK_U64(opts_parse(&o, "--drive", "id=d0,readonly=", NULL), VMM_OK, "parse empty");
    CHECK_U64(opts_get_bool(&o, "readonly", false, &v), VMM_ERR_INVAL, "empty rejected");
    opts_free(&o);
}

static void case_uint(void)
{
    static const char *const bad[] = { "0", "33", "", "-1", "+4", " 4", "4x", "0x4",
                                       "99999999999999999999" };
    char arg[64];
    struct opts o;
    unsigned v;
    size_t i;

    T_CASE("整数属性：只认十进制数字，必须在范围内，缺省时取默认值");
    CHECK_U64(opts_parse(&o, "--device", "a=1,b=32,c=007", NULL), VMM_OK, "parse");
    CHECK_U64(opts_get_uint(&o, "a", 1, 32, 0, &v), VMM_OK, "lower bound");
    CHECK_U64(v, 1, "a");
    CHECK_U64(opts_get_uint(&o, "b", 1, 32, 0, &v), VMM_OK, "upper bound");
    CHECK_U64(v, 32, "b");
    CHECK_U64(opts_get_uint(&o, "c", 1, 32, 0, &v), VMM_OK, "leading zeros");
    CHECK_U64(v, 7, "c is decimal");
    CHECK_U64(opts_get_uint(&o, "absent", 1, 32, 0, &v), VMM_OK, "absent");
    CHECK_U64(v, 0, "the default may lie outside the range");
    opts_free(&o);
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        snprintf(arg, sizeof(arg), "n=%s", bad[i]);
        CHECK_U64(opts_parse(&o, "--device", arg, NULL), VMM_OK, "parse %s", arg);
        g_last_log[0] = '\0';
        CHECK_U64(opts_get_uint(&o, "n", 1, 32, 0, &v), VMM_ERR_INVAL, "\"%s\" rejected", bad[i]);
        CHECK(strstr(g_last_log, "property 'n' must be an integer in 1..32") != NULL,
              "message: \"%s\"", g_last_log);
        opts_free(&o);
    }
}

static void case_size(void)
{
    static const struct { const char *text; uint64_t v; } good[] = {
        { "0", 0 }, { "4096", 4096 }, { "0x1000", 4096 }, { "3K", 3072 }, { "3k", 3072 },
        { "256M", 256ull << 20 }, { "2g", 2ull << 30 }, { "17179869183G", 17179869183ull << 30 },
        { "18446744073709551615", UINT64_MAX },
    };
    static const char *const bad[] = { "", "M", "-1", "+4M", " 4M", "4MB", "4T", "4 M", "1.5G",
                                       "17179869184G", "18446744073709551616" };
    char arg[64];
    struct opts o;
    uint64_t v;
    size_t i;

    T_CASE("字节数属性：后缀 K、M、G，溢出和多余的字符报错，缺省时取默认值");
    for (i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        CHECK_U64(opts_parse_size(good[i].text, &v), VMM_OK, "\"%s\"", good[i].text);
        CHECK_U64(v, good[i].v, "\"%s\"", good[i].text);
    }
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        snprintf(arg, sizeof(arg), "size=%s", bad[i]);
        CHECK_U64(opts_parse(&o, "--device", arg, NULL), VMM_OK, "parse %s", arg);
        g_last_log[0] = '\0';
        CHECK_U64(opts_get_size(&o, "size", 1, &v), VMM_ERR_INVAL, "\"%s\" rejected", bad[i]);
        CHECK(strstr(g_last_log, "property 'size' must be a size") != NULL, "message: \"%s\"",
              g_last_log);
        CHECK_U64(opts_get_size(&o, "absent", 7, &v), VMM_OK, "absent");
        CHECK_U64(v, 7, "default");
        opts_free(&o);
    }
}

static void case_mac(void)
{
    static const char *const bad[] = { "", "52:54:00:12:34", "52:54:00:12:34:56:78",
                                       "52:54:00:12:34:567", "52-54-00-12-34-56",
                                       "52:54:00:12:34:5g", " 52:54:00:12:34:56",
                                       "52:+4:00:12:34:56" };
    uint8_t mac[6];
    char arg[64];
    struct opts o;
    size_t i;

    T_CASE("MAC 属性：六组十六进制冒号分隔，组播地址报错，缺省时取默认值");
    CHECK_U64(opts_parse(&o, "--device", "a=02:aB:cd:EF:00:9f", NULL), VMM_OK, "parse");
    CHECK_U64(opts_get_mac(&o, "a", "52:54:00:00:00:01", mac), VMM_OK, "mixed case");
    CHECK(!memcmp(mac, "\x02\xab\xcd\xef\x00\x9f", 6), "value");
    CHECK_U64(opts_get_mac(&o, "absent", "52:54:00:00:00:01", mac), VMM_OK, "absent");
    CHECK(!memcmp(mac, "\x52\x54\x00\x00\x00\x01", 6), "default");
    opts_free(&o);
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        snprintf(arg, sizeof(arg), "mac=%s", bad[i]);
        CHECK_U64(opts_parse(&o, "--device", arg, NULL), VMM_OK, "parse %s", arg);
        g_last_log[0] = '\0';
        CHECK_U64(opts_get_mac(&o, "mac", "52:54:00:00:00:01", mac), VMM_ERR_INVAL,
                  "\"%s\" rejected", bad[i]);
        CHECK(strstr(g_last_log, "is not of the form xx:xx:xx:xx:xx:xx") != NULL,
              "message: \"%s\"", g_last_log);
        opts_free(&o);
    }
    CHECK_U64(opts_parse(&o, "--device", "mac=01:00:5e:00:00:01", NULL), VMM_OK, "parse");
    CHECK_U64(opts_get_mac(&o, "mac", "52:54:00:00:00:01", mac), VMM_ERR_INVAL, "multicast");
    CHECK(strstr(g_last_log, "is a multicast address") != NULL, "message: \"%s\"", g_last_log);
    opts_free(&o);
}

static void case_bus(void)
{
    static const char *const bad[] = { "bus=s0", "bus=.0", "bus=", "bus=s0.1", "bus=0" };
    struct opts o;
    char *id;
    size_t i;

    T_CASE("bus=：控制器的 id 加 .0，没写时是 NULL");
    CHECK_U64(opts_parse(&o, "--device", "bus=my.ctl.0", NULL), VMM_OK, "parse");
    CHECK_U64(opts_get_bus(&o, &id), VMM_OK, "well formed");
    CHECK(id && !strcmp(id, "my.ctl"), "id");
    free(id);
    opts_free(&o);
    CHECK_U64(opts_parse(&o, "--device", "a=1", NULL), VMM_OK, "parse");
    CHECK_U64(opts_get_bus(&o, &id), VMM_OK, "absent");
    CHECK(!id, "NULL");
    opts_free(&o);
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK_U64(opts_parse(&o, "--device", bad[i], NULL), VMM_OK, "parse %s", bad[i]);
        CHECK_U64(opts_get_bus(&o, &id), VMM_ERR_INVAL, "\"%s\" rejected", bad[i]);
        CHECK(strstr(g_last_log, "must be the id of a controller followed by .0") != NULL,
              "message: \"%s\"", g_last_log);
        opts_free(&o);
    }
}

static void case_id(void)
{
    T_CASE("id 规则同 QEMU 的 id_wellformed：字母开头，其后字母、数字或 -._");
    CHECK(opts_id_wellformed("d0"), "d0");
    CHECK(opts_id_wellformed("Disk-1.root_a"), "Disk-1.root_a");
    CHECK(!opts_id_wellformed(""), "empty");
    CHECK(!opts_id_wellformed("0d"), "leading digit");
    CHECK(!opts_id_wellformed("_d"), "leading underscore");
    CHECK(!opts_id_wellformed("d/0"), "slash");
    CHECK(!opts_id_wellformed("d 0"), "space");
}

static void case_ppm(void)
{
    static const struct {
        const char *text;
        uint32_t    ppm;
    } good[] = {
        { "0", 0 }, { "1", 10000 }, { "0.5", 5000 }, { "100", 1000000 }, { "0.0001", 1 },
        { "12.3456", 123456 }, { "007.10", 71000 }, { "100.0", 1000000 },
    };
    static const char *const bad[] = {
        "", ".", "1.", ".5", "-1", "+1", " 1", "1%", "100.0001", "101", "0.00001", "1.2.3", "1e1",
        "99999999999999999999",
    };
    char arg[64];
    struct opts o;
    uint32_t v;
    size_t i;

    T_CASE("percentages: from 0 to 100 with at most four decimals, exact");
    for (i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        snprintf(arg, sizeof(arg), "p=%s", good[i].text);
        CHECK_U64(opts_parse(&o, "--netdev", arg, NULL), VMM_OK, "parse %s", arg);
        CHECK_U64(opts_get_ppm(&o, "p", &v), VMM_OK, "\"%s\"", good[i].text);
        CHECK_U64(v, good[i].ppm, "\"%s\"", good[i].text);
        CHECK_U64(opts_get_ppm(&o, "absent", &v), VMM_OK, "absent");
        CHECK_U64(v, 0, "absent");
        opts_free(&o);
    }
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        snprintf(arg, sizeof(arg), "p=%s", bad[i]);
        CHECK_U64(opts_parse(&o, "--netdev", arg, NULL), VMM_OK, "parse %s", arg);
        g_last_log[0] = '\0';
        CHECK_U64(opts_get_ppm(&o, "p", &v), VMM_ERR_INVAL, "\"%s\" rejected", bad[i]);
        CHECK(strstr(g_last_log, "must be a percentage") != NULL, "message: \"%s\"", g_last_log);
        opts_free(&o);
    }
}

int main(int argc, char **argv)
{
    int i;

    T_MAIN_BEGIN();
    for (i = 1; i < argc; i++)
        if (!strcmp(argv[i], "-v"))
            vmm_log_level = 3;

    case_implied();
    case_escape();
    case_escape_first();
    case_errors();
    case_check_keys();
    case_repeated();
    case_bool();
    case_uint();
    case_size();
    case_mac();
    case_bus();
    case_id();
    case_ppm();
    return T_SUMMARY();
}
