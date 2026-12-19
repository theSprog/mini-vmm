/* include/backend.h — --device 经 id 引用的后端共有的部分
 *
 * --netdev、--drive 这类后端在解析阶段各自收集，--device 的 netdev=、
 * drive= 属性只记下 id，因为后端可以写在引用它的 --device 后面。全部参数
 * 解析完后由 backend_link 把引用解析成对象，规则对每一类后端都一样：
 *   - 同一类后端的 id 不重复；
 *   - 引用的 id 必须存在；
 *   - 一个后端只接一个前端：两个前端共用一个后端时，收到的数据该给谁、
 *     谁的缓存算数都没有定义；
 *   - 每个后端都有前端：没有前端的后端是漏写了 --device，后端照样会被
 *     打开，guest 里却没有对应的设备，看起来一切正常。可以在运行时由
 *     device_add 接上前端的后端（optional）例外。
 *
 * 每类后端的结构体以 BACKEND_HDR 开头，字段既能按 nd->id 直接访问，也能
 * 作为 struct backend_hdr 交给 backend_link。
 */
#ifndef BACKEND_H
#define BACKEND_H

#include <stdbool.h>

/* id 的长度上限。QEMU 对 id 没有长度限制，这里只是为了定长存储 */
#define BACKEND_ID_MAX  32

#define BACKEND_HDR_FIELDS                                                    \
    char        id[BACKEND_ID_MAX];                                           \
    const char *arg;    /* 原始参数，报错用；指向 argv，进程内有效 */        \
    const char *user    /* 引用它的 --device 参数，backend_link 填 */

struct backend_hdr {
    BACKEND_HDR_FIELDS;
};

/* 放在后端结构体的第一个成员位置：指向结构体的指针和指向 hdr 的指针可以
 * 互相转换，bind 回调靠这一点拿回具体类型 */
#define BACKEND_HDR                                                           \
    union {                                                                   \
        struct backend_hdr hdr;                                               \
        struct { BACKEND_HDR_FIELDS; };                                       \
    }

struct vmm_device;

/* 一类后端在报错信息里的写法，以及它在 struct vmm_device 里的引用 */
struct backend_kind {
    const char *opt;        /* 定义它的选项，如 "--netdev" */
    const char *prop;       /* --device 里引用它的属性，如 "netdev" */
    const char *frontend;   /* 需要它的前端，如 "a NIC"，用于“没有前端”的提示 */
    bool        optional;   /* 允许没有前端 */
    /* d 引用的 id，没有引用时为 NULL */
    const char *(*ref)(const struct vmm_device *d);
    /* 把解析出的后端交给 d */
    void (*bind)(struct vmm_device *d, struct backend_hdr *be);
};

/* bes 是这一类的 nr 个后端。按上面的规则解析所有引用；
 * 一条规则不满足时报出原因并继续检查其余的，返回 VMM_ERR_INVAL，这样一次
 * 运行能看到全部写错的地方。id 重复时不再解析引用，因为引用会有歧义。 */
int backend_link(const struct backend_kind *k, struct vmm_device *devs,
                 int nr_devs, struct backend_hdr *const *bes, int nr);

/* 检查 id 的写法和长度，不合法时以 "<opt> <arg>: invalid id ..." 报错 */
int backend_check_id(const char *opt, const char *arg, const char *id);

#endif /* BACKEND_H */
