/* src/net/wire.c — 见 include/net/wire.h */
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include "vmm.h"
#include "net/netdev.h"
#include "net/wire.h"

int wire_pair(const char *id, int fds[2])
{
    const int size = WIRE_BYTES;

    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds) < 0) {
        vmm_err("netdev %s: socketpair: %s", id, strerror(errno));
        return VMM_ERR_SYS;
    }
    if (setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) < 0 ||
        setsockopt(fds[1], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) < 0) {
        vmm_err("netdev %s: SO_SNDBUF: %s", id, strerror(errno));
        close(fds[0]);
        close(fds[1]);
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

ssize_t wire_recv(int fd, size_t hdr_len, void *frame, size_t size)
{
    uint8_t hdr[NETDEV_VNET_HDR_LEN];
    struct iovec iov[2] = { { hdr, hdr_len }, { frame, size } };
    struct msghdr m = { .msg_iov = iov, .msg_iovlen = 2 };
    ssize_t n;

    do {
        n = recvmsg(fd, &m, 0);
        if (n <= 0)
            return -1;
    } while ((size_t)n <= hdr_len || (m.msg_flags & MSG_TRUNC));
    return n - (ssize_t)hdr_len;
}

bool wire_send(int fd, size_t hdr_len, const void *frame, size_t len)
{
    static const uint8_t no_offload[NETDEV_VNET_HDR_LEN];
    struct iovec iov[2] = { { (void *)no_offload, hdr_len }, { (void *)frame, len } };

    /* 网卡那一端和后端一起关闭，别的失败只有一种可能：装不下 */
    return writev(fd, iov, 2) >= 0;
}
