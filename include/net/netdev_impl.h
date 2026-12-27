/* include/net/netdev_impl.h — netdev 的公共部分和各后端类型之间的接口
 *
 * 只给实现后端的文件用。公共部分（netdev.c）负责解析共有的属性、连接前后端、读写每个队列的
 * fd、流控和计数；一种后端类型只负责让这些 fd 存在：每次 read 得到一帧，每次 write 送出一帧，
 * 不阻塞，读得到时 poll 报可读。帧不能用 read、write 收发的后端自己给出 recv 和 send，fd 只用来等。
 */
#ifndef NET_NETDEV_IMPL_H
#define NET_NETDEV_IMPL_H

#include "net/link_relay.h"
#include "net/netdev.h"

struct opts;

/* 公共部分处理的属性，每种类型的 props 都以它们开头 */
#define NETDEV_COMMON_PROPS  "type", "id", "pcap", LINK_PROPS

struct netdev_ops {
    const char *type;               /* --netdev 的第一个元素 */
    const char *help;               /* --netdev help 里的一行 */
    /* 合法属性名，NULL 结尾，以 NETDEV_COMMON_PROPS 开头。列了 "queues" 就要实现 set_queue */
    const char *const *props;
    /* nd->priv 指向这么多字节，解析之前清零，和 nd 一起释放 */
    size_t priv_size;
    /* 读自己的属性，只检查和记录。失败时已打印原因，nd 由调用方释放 */
    int  (*parse)(struct netdev *nd, const struct opts *o);
    /* 打开 nd->nr_queues 个队列，fd 依次放进 fds，全部挂着，offload 全关。nd->fe 和每个队列的
     * loop 已设好。失败时已打印原因，不留下打开的 fd。
     * NULL 表示帧不经过本进程，也就没有 fd，下面几个都不会调用，set_offload 除外 */
    int  (*open)(struct netdev *nd, int *fds);
    /* 挂上或摘下一个队列。失败时已打印原因 */
    int  (*set_queue)(struct netdev *nd, unsigned qi, bool attach);
    /* 可选，没有表示这种后端不会交出、也不接受用了 offload 的帧。见 netdev_set_offload */
    int  (*set_offload)(struct netdev *nd, unsigned tun_flags);
    /* 可选，要么都没有，要么都有。没有时用 read 和 writev。
     * recv 取下一帧，*frame 在下一次调用之前有效，内容和返回值与 read 相同，没有帧时是 EAGAIN；只在
     * 队列的 I/O 线程上调用。send 的返回值与 writev 相同，帧可以先攒着，send_end 才真正发出去；前端
     * 发完一批调用一次，也可能和 send 同时在另一个线程上调用。它返回 true 表示还有没发完的，fd 可写
     * 时再调用一次 */
    ssize_t (*recv)(struct netdev *nd, unsigned qi, const uint8_t **frame);
    ssize_t (*send)(struct netdev *nd, unsigned qi, const struct iovec *iov, int iovcnt);
    bool    (*send_end)(struct netdev *nd, unsigned qi);
    /* 可选。在关闭各队列的 fd 之前调用，I/O 线程已经停止。没打开过的也会调用，也可能调用
     * 不止一次 */
    void (*close)(struct netdev *nd);
};

/* 后端从别的途径得知队列 qi 可能又能发了，或者帧从此会被丢掉、不用再等：让退回过帧的前端再发。在
 * 队列的 I/O 线程上调用 */
void netdev_retry_send(struct netdev *nd, unsigned qi);

extern const struct netdev_ops netdev_tap_ops;
extern const struct netdev_ops netdev_user_ops;
extern const struct netdev_ops netdev_stream_ops;
extern const struct netdev_ops netdev_dgram_ops;
extern const struct netdev_ops netdev_vhost_user_ops;
extern const struct netdev_ops netdev_af_xdp_ops;

#endif /* NET_NETDEV_IMPL_H */
