/* include/vsock/host.h — vsock 的协议层和 host 后端之间的接口
 *
 * 协议层（conn.h）只知道“host 一侧有一条字节流”，不知道它是什么 socket、host 的程序怎样
 * 找到 guest 的端口；后端只管自己的 socket，不认识 vsock 的包。
 *
 * 所有函数都在持 io_lock 时调用。connect、read、write 只在 I/O 线程上调用；close 和
 * listen 也会在 vCPU 线程上调用（驱动复位设备），所以后端在 close 里不能马上撤销事件
 * 循环里的登记，要转交给 I/O 线程。
 */
#ifndef VMM_VSOCK_HOST_H
#define VMM_VSOCK_HOST_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/uio.h>

struct vsock;
struct vsock_conn;
struct vsock_stream;    /* 由后端定义，host 一侧的一条字节流 */

/* 协议层调用后端 */
struct vsock_host_ops {
    /* guest 要连 host 的 port。没有人在听时返回 NULL */
    struct vsock_stream *(*connect)(void *host, uint32_t port, struct vsock_conn *c);
    /* host 发起的连接被 guest 接受了，host_port 是分给它的端口号 */
    void    (*accepted)(struct vsock_stream *s, uint32_t host_port);
    /* 返回传输的字节数，read 返回 0 是对端不再发送；出错返回 -errno，暂时做不了是
     * -EAGAIN，之后能做时由 vsock_host_ready 通知 */
    ssize_t (*read)(struct vsock_stream *s, const struct iovec *iov, int n);
    ssize_t (*write)(struct vsock_stream *s, const struct iovec *iov, int n);
    /* guest 不再接收（SHUT_RD）或不再发送（SHUT_WR），让 host 的程序看到 */
    void    (*shutdown)(struct vsock_stream *s, int how);
    /* 之后不会再用 s，也不会再收到它的事件 */
    void    (*close)(struct vsock_stream *s);
    /* 开始或停止接受 host 发起的连接 */
    void    (*listen)(void *host, bool on);
};

/* 后端调用协议层，都在 I/O 线程上、持 io_lock */

/* host 的程序要连 guest 的 guest_port。连接数已满时返回 NULL，s 仍归后端 */
struct vsock_conn *vsock_host_connect(struct vsock *v, struct vsock_stream *s,
                                      uint32_t guest_port);

/* 可以读、可以写了，或者对端已经整个关闭（hangup）。没有变化时多调一次无害 */
void vsock_host_ready(struct vsock_conn *c, bool readable, bool writable, bool hangup);

#endif /* VMM_VSOCK_HOST_H */
