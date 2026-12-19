/* include/chardev/chardev_impl.h — chardev 的公共部分和各后端之间的接口
 *
 * 只给 src/chardev/ 下的文件用。公共部分（chardev.c）负责登记、前端、
 * 输入暂存和流控；后端只管自己的 fd。
 */
#ifndef CHARDEV_CHARDEV_IMPL_H
#define CHARDEV_CHARDEV_IMPL_H

#include "chardev/chardev.h"

struct opts;

struct chardev_ops {
    const char *type;               /* --chardev 的第一个元素 */
    const char *help;               /* --chardev help 里的一行 */
    const char *const *props;       /* 合法属性名，NULL 结尾，含 "backend" 和 "id" */
    /* 读属性、分配 c->priv。失败时已打印原因 */
    int     (*parse)(struct chardev *c, const struct opts *o);
    /* 注册 fd，c->loop 已设好 */
    int     (*open)(struct chardev *c);
    /* 写给对端，返回写出的字节数；写不下时返回较少的字节数，并在可写之后
     * 调 chardev_writable。对端出错（已断开）时返回 -1，调用方按丢弃计数 */
    ssize_t (*write)(struct chardev *c, const void *buf, size_t len);
    /* 开始（on）或停止读输入 fd。停止期间 c->len 可能非 0 */
    void    (*set_input)(struct chardev *c, bool on);
    bool    (*connected)(const struct chardev *c);
    /* 可选 */
    bool    (*get_size)(const struct chardev *c, uint16_t *cols, uint16_t *rows);
    /* 可选。chardev_peer_closed 之后、暂存交完、CLOSED 报给前端之后调用，
     * 后端可以接受新的对端了 */
    void    (*closed)(struct chardev *c);
    /* 关闭 fd、释放 priv。没打开过（只 parse 过）的也会调用。I/O 线程上
     * 或 I/O 线程停下之后 */
    void    (*close)(struct chardev *c);
};

extern const struct chardev_ops chardev_socket_ops;
extern const struct chardev_ops chardev_stdio_ops;

/* 后端读到的字节已经放进 c->buf[off+len, ...)、len 已加上：交给前端，
 * 前端放不下时停止读输入，等 chardev_resume */
void chardev_input(struct chardev *c);

/* 对端断开了。暂存为空时立即报 CLOSED，否则等暂存交完再报 */
void chardev_peer_closed(struct chardev *c);

/* stdio 的 chardev_stdio_open 用：建唤醒用的 eventfd，标记为已打开 */
int  chardev_stdio_open_common(struct chardev *c, struct event_loop *loop);

/* 报一个事件给前端（没有前端时什么都不做） */
void chardev_event(struct chardev *c, enum chardev_event ev);

/* 后端又可以写了 */
void chardev_writable(struct chardev *c);

#endif /* CHARDEV_CHARDEV_IMPL_H */
