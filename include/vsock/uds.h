/* include/vsock/uds.h — vsock 的 host 后端：每个 vsock 端口对应 host 上的 unix socket
 *
 * host 的程序不需要认识 vsock。两个方向的对应关系（和 Firecracker 相同，它的客户端可以
 * 直接用）：
 *
 *   guest 连 (CID 2, 端口 P)    本后端去连 unix socket PATH_P，例如 /tmp/v.sock_5000。
 *                               host 的程序在那里监听；没有人听时 guest 得到
 *                               ECONNRESET
 *   host 连 guest 的端口 P      host 的程序连 PATH，先发一行 "CONNECT P\n"。guest 接受
 *                               之后收到一行 "OK <host 端口>\n"，然后是数据；guest 没有
 *                               接受时连接直接关闭
 *
 * 所以只有 host 发起时多一行握手：unix socket 的地址是路径，没有地方写端口号。
 *
 * 局限：连接被 guest 用 RST 强行断开时，host 的程序看到的是正常的 EOF，unix socket 没有
 * 办法让对端得到 ECONNRESET（除非还有没读的数据）。
 */
#ifndef VMM_VSOCK_UDS_H
#define VMM_VSOCK_UDS_H

#include <stdint.h>
#include <sys/queue.h>

#include "vsock/host.h"

struct event_loop;
struct vmm_vm;

/* 同时能有多少个 host 的程序连上了还没有说要连哪个端口 */
#define VSOCK_UDS_MAX_HANDSHAKES 64

LIST_HEAD(vsock_stream_list, vsock_stream);

struct vsock_uds {
    /* 由调用方填写 */
    const char              *name;      /* 日志用 */
    const char              *path;
    struct vsock            *vsock;
    struct vmm_vm           *vm;
    struct event_loop       *loop;

    int                      listen_fd;
    int                      wake_fd;   /* eventfd：有 closing 里的流要收拾 */
    unsigned                 nr_handshakes;
    struct vsock_stream_list handshakes;    /* 还没有交给协议层 */
    /* 已经不用、还登记在事件循环里的流，由 I/O 线程注销并关闭 */
    struct vsock_stream_list closing;
};

extern const struct vsock_host_ops vsock_uds_ops;   /* host 参数是 struct vsock_uds */

/* 检查 path 和它派生的路径放得进 sockaddr_un。失败时打印以 what 开头的原因 */
int  vsock_uds_check_path(const char *what, const char *path);
/* 建监听 socket，这时还不接受连接。在 evl_start 之前 */
int  vsock_uds_open(struct vsock_uds *u);
/* I/O 线程停下、协议层关闭所有连接之后 */
void vsock_uds_close(struct vsock_uds *u);

#endif /* VMM_VSOCK_UDS_H */
