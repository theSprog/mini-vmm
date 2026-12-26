/* include/opts.h — QEMU 风格的 "type,key=val,..." 参数值解析
 *
 * --device、--netdev、--drive 的参数值都是这种格式，语法沿用 QEMU 的 QemuOpts
 * （util/qemu-option.c 的 get_opt_name_value、get_opt_value），这样 QEMU
 * 的命令行可以几乎原样搬过来对照：
 *
 *   e1000,netdev=n0,mac=52:54:00:12:34:56
 *   ^^^^^ 第一个元素里没有 '=' 时，它是“隐含键”的值（--device 的隐含键
 *         是 driver），写成 driver=e1000 也一样
 *
 *   ifname=a,,b      值里的 ",," 表示一个逗号，值是 "a,b"；键里没有转义
 *
 * 和 QEMU 不同、更严格的三处，都是为了让写错的参数在启动前报错，而不是
 * 静默生效成另一个意思：
 *   - 同一个键出现两次是错误。QEMU 取最后一个，长命令行里改了一处却
 *     忘了删另一处时，看不出生效的是哪个。本来就要给好几个值的键例外，由
 *     使用方在合法的键里标出来。
 *   - 第一个元素之外不带 '=' 的元素是错误。QEMU 把 "foo" 当 foo=on、
 *     "nofoo" 当 foo=off，这种短格式在 QEMU 里已经废弃（会打印警告），
 *     而且拼错的键名会被当成另一个布尔开关。
 *   - 空元素、空键是错误。
 *
 * 解析只管语法。哪些键合法、有没有重复，由使用方在知道类型之后用 opts_check_keys
 * 检查，因为合法键集合取决于隐含键的值（e1000 和 pci-test 的属性不同）。
 */
#ifndef OPTS_H
#define OPTS_H

#include <stdbool.h>

/* 一个参数值里最多的键值对数，留足了余量：设备的属性一般只有几个 */
#define OPTS_MAX_PAIRS  32

struct opts_pair {
    const char *key;
    const char *val;               /* 已去掉转义，可以是空串 */
};

struct opts {
    const char *what;              /* 选项名，比如 "--device"，用于报错 */
    const char *arg;               /* 原始参数值，用于报错 */
    char       *buf;               /* 所有 key/val 字符串的存储，opts_free 释放 */
    int         n;
    struct opts_pair pairs[OPTS_MAX_PAIRS];
};

/* 解析 arg。implied_key 为 NULL 表示没有隐含键，第一个元素也必须带 '='。
 * 失败时打印带 what 和原始 arg 的错误，返回 VMM_ERR_INVAL，o 不需要释放。 */
int  opts_parse(struct opts *o, const char *what, const char *arg,
                const char *implied_key);

/* 取值，键不存在返回 NULL */
const char *opts_get(const struct opts *o, const char *key);

/* 可以重复的键的第 i 个值，从 0 数起，没有那么多时返回 NULL */
const char *opts_get_nth(const struct opts *o, const char *key, int i);

/* 键不存在时报 "missing property"，返回 NULL */
const char *opts_require(const struct opts *o, const char *key);

/* 布尔属性。键不存在时 *out = def。取值集合沿用 QEMU 的 qapi_bool_parse
 * （qapi/qapi-util.c）：on/yes/true/y 与 off/no/false/n，其余报错。 */
int  opts_get_bool(const struct opts *o, const char *key, bool def, bool *out);

/* 网卡的 MAC 地址属性，写法是 xx:xx:xx:xx:xx:xx（十六进制，大小写都行）。
 * 键不存在时取 def（同样的写法）。组播地址报错：网卡用它做源地址发出的帧，
 * 交换机和对端都会当成组播处理 */
int  opts_get_mac(const struct opts *o, const char *key, const char *def, uint8_t mac[6]);

/* 十进制整数属性，必须落在 [min, max]。键不存在时 *out = def（def 不受范围
 * 限制，可以用范围外的值表示“没写”） */
int  opts_get_uint(const struct opts *o, const char *key, unsigned min,
                   unsigned max, unsigned def, unsigned *out);

/* 百分数属性，0 到 100，最多四位小数，换算成百万分之一。键不存在时 *out = 0 */
int  opts_get_ppm(const struct opts *o, const char *key, uint32_t *out);

/* 字节数，可以带 K、M、G 后缀（1024 进制），也可以是 0x 开头的十六进制 */
int  opts_parse_size(const char *s, uint64_t *out);

/* 字节数属性，写法同上。键不存在时 *out = def */
int  opts_get_size(const struct opts *o, const char *key, uint64_t def, uint64_t *out);

/* 控制器上的设备用 bus= 指定挂在哪个控制器上，写法沿用 QEMU：控制器的 id 加 ".0"（它的
 * 第一条总线）。*id 是去掉 ".0" 之后的 id，调用者释放；没写 bus= 时是 NULL */
int  opts_get_bus(const struct opts *o, char **id);

/* id= 的取值规则，沿用 QEMU 的 id_wellformed（util/id.c）：字母开头，其后
 * 是字母、数字或 "-._"，这样从 QEMU 搬过来的命令行里的 id 都能直接用 */
bool opts_id_wellformed(const char *id);

/* 每个键都必须在 allowed（NULL 结尾）里，否则报错并列出合法的键。同一个键只能出现一次，除非在
 * allowed 里写成 "name..." */
int  opts_check_keys(const struct opts *o, const char *const allowed[]);

void opts_free(struct opts *o);

#endif /* OPTS_H */
