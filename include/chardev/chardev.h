/* include/chardev/chardev.h — 字符设备后端（--chardev）与前端之间的接口
 *
 * 前端是 guest 看得见的字符设备（virtio-serial 的端口、COM1），后端是 host
 * 上的字节流：本进程的终端（stdio），或者一个 unix socket。两者之间只有
 * 下面几个动作，都在 I/O 线程上发生，chardev_resume 除外：
 *
 *   输入  后端读到字节后调用前端的 receive()，前端返回接受了多少。少于给它
 *        的就是前端暂时放不下（例如 guest 没有空闲的接收 buffer、端口还没
 *        打开），剩下的字节留在后端，后端停止读 fd，直到前端调用
 *        chardev_resume()。所以前端不会丢输入，host 侧的发送方会被反压。
 *   输出  前端调用 chardev_write()，返回写出了多少。少于要写的就是后端暂时
 *        写不下（socket 的发送缓冲满了），后端可写之后调用前端的 writable()。
 *        后端没有连上对端时输出被丢弃并计数，返回值是全部长度：没有人接收
 *        的输出不该让 guest 等下去。对端连着却写不下时，等还是丢由前端决定，
 *        因为只有它知道 guest 里写的一方等不等得起。
 *   事件  对端连上（OPENED）、断开（CLOSED）、终端大小变了（RESIZED）。
 *        CLOSED 在对端断开前发来的字节全部交给前端之后才报，前端看到的
 *        顺序和对端发送的顺序一致。
 *
 * 线程和锁
 *   前端的回调由 I/O 线程在不持任何锁时调用，前端自己加锁（virtio 设备拿
 *   io_lock）。chardev_write 只在 I/O 线程上调用，可以持 io_lock：它不会
 *   回调前端，否则前端会在自己已经持有的锁上死锁。chardev_resume 可以在
 *   任意线程、持任意锁时调用，它只做一次原子交换和一次 eventfd 写。
 *
 * 生命周期
 *   解析  chardev_parse 检查参数并登记到进程内的表里，id 在表里唯一。
 *        命令行上的 --chardev 和 monitor 的 chardev-add 走同一个入口。
 *   连接  命令行解析完之后 chardev_link 把每个 --device 的 chardev= 解析
 *        成对象；前端 attach 时 chardev_set_frontend 登记回调。没有设备
 *        引用的 chardev 是允许的，可以留给之后 device_add 的端口。
 *   打开  chardev_open 注册 fd 到 I/O 线程（evl_start 之前，或者在 I/O 线程
 *        上），socket 从这时开始监听。
 *   删除  chardev_remove 关闭并释放，只能在 I/O 线程上、没有前端时调用。
 *        进程退出时 chardev_close_all 关掉剩下的全部（I/O 线程已停）。
 *
 * stdio 后端只有一个，Linux 模式下总是存在，Ctrl-A x 退出 VMM 的转义也由
 * 它处理。--chardev stdio,id=X 只是给它起名，让前端可以引用它。
 */
#ifndef CHARDEV_CHARDEV_H
#define CHARDEV_CHARDEV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#include "backend.h"

struct event_loop;
struct vmm_device;
struct chardev;

/* 后端暂存还没交给前端的输入。socket 只在暂存为空时读，读一次最多这么多；
 * stdio 一直读（Ctrl-A x 不能被 guest 卡住），暂存满了之后的输入丢弃 */
#define CHARDEV_BUF  4096

enum chardev_event {
    CHARDEV_OPENED,
    CHARDEV_CLOSED,
    CHARDEV_RESIZED,
};

struct chardev_frontend {
    /* 交给前端 len 字节，返回接受的字节数（0..len） */
    size_t (*receive)(void *opaque, const uint8_t *buf, size_t len);
    void   (*event)(void *opaque, enum chardev_event ev);
    /* 可选。chardev_write 写不全之后，后端又可以写了 */
    void   (*writable)(void *opaque);
};

/* 计数只由 I/O 线程更新，读者在 I/O 线程上（monitor）或 I/O 线程停下之后读 */
struct chardev_stats {
    uint64_t rx_bytes;      /* 交给前端并被接受的 */
    uint64_t rx_dropped;    /* stdio 暂存满时丢掉的 */
    uint64_t tx_bytes;      /* 写给对端的 */
    uint64_t tx_dropped;    /* 没有对端时丢掉的 */
    uint64_t connects;      /* socket 接受的连接数 */
};

/* 一种后端的实现，见 chardev.c 和各后端文件 */
struct chardev_ops;

struct chardev {
    BACKEND_HDR;                    /* id、arg、user，见 backend.h */
    const struct chardev_ops *ops;
    struct chardev *next;           /* 进程内的表 */
    struct event_loop *loop;        /* chardev_open 之后有效 */
    bool    opened;
    bool    owns_arg;               /* arg 是 chardev_parse 的调用方给的拷贝，释放时一起释放 */

    const struct chardev_frontend *fe;
    void   *fe_opaque;

    /* 输入流控，见 chardev.c 的 deliver */
    int     wake_fd;                /* eventfd，chardev_resume 用它唤醒 I/O 线程 */
    bool    blocked;                /* 原子访问：I/O 线程置位，任意线程清零 */
    bool    eof;                    /* 对端已断开，暂存交完之后报 CLOSED */
    uint8_t buf[CHARDEV_BUF];
    size_t  off, len;               /* 暂存里还没交出的是 buf[off, off+len) */

    struct chardev_stats stats;
    void   *priv;                   /* 后端自己的状态 */
};

/* --chardev 和 chardev-add 的参数值，如 "socket,id=c0,path=/tmp/s,server=on,wait=off"。
 * opt 是报错时的选项名。成功时对象已登记，id 不和已有的重复。arg 要在
 * 对象的生命周期里有效（argv，或调用方 strdup 的拷贝，由 chardev_remove
 * 释放时 owns_arg 为 true）。失败时已打印原因 */
int  chardev_parse(const char *opt, const char *arg, bool owns_arg, struct chardev **out);

/* --chardev help 的输出 */
void chardev_list_types(FILE *f);

/* 按 id 查找，没有时返回 NULL */
struct chardev *chardev_find(const char *id);

/* 遍历全部已登记的 chardev：c 为 NULL 时返回第一个 */
struct chardev *chardev_next(struct chardev *c);

/* 命令行解析完之后调用一次：把每个设备的 chardev= 解析成对象。规则同
 * backend.h，只是 chardev 可以没有前端。失败时已打印原因 */
int  chardev_link(struct vmm_device *devs, int nr_devs);

/* 一个运行时添加的设备引用 id：存在且还没有前端时登记 user 并返回对象，
 * 否则打印原因（带 who 前缀）返回 NULL */
struct chardev *chardev_claim(const char *who, const char *id, const char *user);
/* 撤销 chardev_claim 或 chardev_link 的登记，同时清掉前端 */
void chardev_release(struct chardev *c);

/* 前端 attach 时登记回调，fe 为 NULL 表示撤销。I/O 线程上或 evl_start 之前。
 * 登记时对端已经连上的话，立即在下一轮 I/O 线程循环里补报 OPENED，前端
 * 不必自己查 */
void chardev_set_frontend(struct chardev *c, const struct chardev_frontend *fe,
                          void *opaque);

/* 打开并注册到 loop。stdio 由 chardev_stdio_open 单独打开，这里跳过 */
int  chardev_open(struct chardev *c, struct event_loop *loop);
/* 打开表里所有还没打开的（stdio 除外），evl_start 之前 */
int  chardev_open_all(struct event_loop *loop);

/* 见文件头。返回写出的字节数，没有对端时返回 len */
size_t chardev_write(struct chardev *c, const void *buf, size_t len);

/* 见文件头 */
void chardev_resume(struct chardev *c);

/* 对端是否连着（stdio 总是 true） */
bool chardev_connected(const struct chardev *c);

/* 后端是终端时取它的大小，否则返回 false */
bool chardev_get_size(const struct chardev *c, uint16_t *cols, uint16_t *rows);

/* 关闭并从表里删除。只能在 I/O 线程上调用，c 不能有 user（前端） */
void chardev_remove(struct chardev *c);

/* 进程退出前、I/O 线程停下之后调用：关闭全部，恢复终端，删掉 socket 文件。
 * 可以重复调用 */
void chardev_close_all(void);

struct monitor;
/* 登记 chardev-add、chardev-remove、info chardev。新的 chardev 在 loop 上打开 */
int  chardev_monitor_register(struct monitor *m, struct event_loop *loop);

/* ---- stdio ---- */

/* 本进程终端的那个 chardev，Linux 模式下总是存在：没有 --chardev stdio 时
 * 在这里以 id "stdio" 创建（不登记 id，命令行上的 id 不会和它冲突）。
 * 只有内存不足时返回 NULL */
struct chardev *chardev_stdio(void);

/* 打开 stdio：切 raw 模式、注册 stdin 和 SIGWINCH。用户按 Ctrl-A x 时在
 * I/O 线程上调用 quit(opaque)。evl_start 之前调用 */
int  chardev_stdio_open(struct event_loop *loop, void (*quit)(void *), void *opaque);

#endif /* CHARDEV_CHARDEV_H */
