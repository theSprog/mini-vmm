/* src/vhost/user_msg.c — vhost-user 消息的收发，见 include/vhost/user_msg.h */
#define _GNU_SOURCE
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include "vmm.h"
#include "vhost/user_msg.h"

/* 协议里没有填充：内存布局就是线上的字节 */
_Static_assert(sizeof(struct vhost_user_hdr) == 12, "message header layout");
_Static_assert(sizeof(struct vhost_vring_state) == 8, "vring state layout");
_Static_assert(sizeof(struct vhost_vring_addr) == 40, "vring addr layout");
_Static_assert(sizeof(struct vhost_user_region) == 32, "memory region layout");
_Static_assert(offsetof(struct vhost_user_memory, region) == 8, "memory table layout");
_Static_assert(offsetof(struct vhost_user_config, data) == 12, "config layout");

/* 最长的 payload：配置空间或内存表 */
#define PAYLOAD_MAX (offsetof(struct vhost_user_msg, fds) - offsetof(struct vhost_user_msg, u64))

union fd_ctrl {
    struct cmsghdr align;
    char buf[CMSG_SPACE(sizeof(int) * VHOST_USER_MAX_REGIONS)];
};

const char *vhost_user_request_str(uint32_t request)
{
    switch (request) {
#define NAME(n) case VHOST_USER_##n: return #n
    NAME(GET_FEATURES);
    NAME(SET_FEATURES);
    NAME(SET_OWNER);
    NAME(SET_MEM_TABLE);
    NAME(SET_VRING_NUM);
    NAME(SET_VRING_ADDR);
    NAME(SET_VRING_BASE);
    NAME(GET_VRING_BASE);
    NAME(SET_VRING_KICK);
    NAME(SET_VRING_CALL);
    NAME(SET_VRING_ERR);
    NAME(GET_PROTOCOL_FEATURES);
    NAME(SET_PROTOCOL_FEATURES);
    NAME(GET_QUEUE_NUM);
    NAME(SET_VRING_ENABLE);
    NAME(GET_CONFIG);
#undef NAME
    default: return "unknown request";
    }
}

/* 对方没了。对方关闭时接收队列里还有没读的数据，这一头得到的是 ECONNRESET */
static bool peer_gone(void)
{
    return errno == EPIPE || errno == ECONNRESET;
}

int vhost_user_send(int sock, struct vhost_user_msg *m)
{
    union fd_ctrl ctrl;
    struct iovec iov[2] = {
        { .iov_base = &m->hdr, .iov_len = sizeof(m->hdr) },
        { .iov_base = &m->u64, .iov_len = m->hdr.size },
    };
    struct msghdr mh = { .msg_iov = iov, .msg_iovlen = 2 };
    size_t left = sizeof(m->hdr) + m->hdr.size;
    struct cmsghdr *c;
    ssize_t n;

    m->hdr.flags = (m->hdr.flags & ~VHOST_USER_VERSION_MASK) | VHOST_USER_VERSION;
    if (m->nr_fds) {
        memset(&ctrl, 0, sizeof(ctrl));
        mh.msg_control = ctrl.buf;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * m->nr_fds);
        c = CMSG_FIRSTHDR(&mh);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * m->nr_fds);
        memcpy(CMSG_DATA(c), m->fds, sizeof(int) * m->nr_fds);
    }
    while (left) {
        n = sendmsg(sock, &mh, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return peer_gone() ? VMM_ERR_EXIT : VMM_ERR_SYS;
        left -= (size_t)n;
        /* fd 跟着第一次发出的字节走，剩下的字节不能再带一遍 */
        mh.msg_control = NULL;
        mh.msg_controllen = 0;
        while (n && (size_t)n >= mh.msg_iov->iov_len) {
            n -= (ssize_t)mh.msg_iov->iov_len;
            mh.msg_iov++;
            mh.msg_iovlen--;
        }
        if (n) {
            mh.msg_iov->iov_base = (uint8_t *)mh.msg_iov->iov_base + n;
            mh.msg_iov->iov_len -= (size_t)n;
        }
    }
    return VMM_OK;
}

static void take_fds(struct vhost_user_msg *m, struct msghdr *mh)
{
    struct cmsghdr *c;

    for (c = CMSG_FIRSTHDR(mh); c; c = CMSG_NXTHDR(mh, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
            continue;
        /* 控制缓冲区只放得下 VHOST_USER_MAX_REGIONS 个，不会写出 m->fds */
        m->nr_fds = (unsigned)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        memcpy(m->fds, CMSG_DATA(c), sizeof(int) * m->nr_fds);
    }
}

/* 收满 len 字节。take 时接收辅助数据里的 fd */
static int recv_full(int sock, struct vhost_user_msg *m, void *buf, size_t len, bool take,
                     void (*waiting)(void *), void *opaque)
{
    while (len) {
        union fd_ctrl ctrl;
        struct iovec iov = { .iov_base = buf, .iov_len = len };
        struct msghdr mh = {
            .msg_iov = &iov, .msg_iovlen = 1,
            .msg_control = take ? ctrl.buf : NULL,
            .msg_controllen = take ? sizeof(ctrl.buf) : 0,
        };
        ssize_t n = recvmsg(sock, &mh, MSG_CMSG_CLOEXEC);

        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (waiting)
                waiting(opaque);
            continue;
        }
        if (n == 0 || (n < 0 && peer_gone()))
            return VMM_ERR_EXIT;
        if (n < 0)
            return VMM_ERR_SYS;
        if (take)
            take_fds(m, &mh);
        /* 只有第一个字节带 fd；带得比协议允许的多，或者带在别处，内核都会
         * 置 MSG_CTRUNC 并关掉放不下的 */
        if (mh.msg_flags & MSG_CTRUNC)
            return VMM_ERR_INVAL;
        take = false;
        buf = (uint8_t *)buf + n;
        len -= (size_t)n;
    }
    return VMM_OK;
}

int vhost_user_recv(int sock, struct vhost_user_msg *m, void (*waiting)(void *), void *opaque)
{
    int r;

    memset(m, 0, sizeof(*m));
    r = recv_full(sock, m, &m->hdr, sizeof(m->hdr), true, waiting, opaque);
    if (r == VMM_OK && ((m->hdr.flags & VHOST_USER_VERSION_MASK) != VHOST_USER_VERSION ||
                        m->hdr.size > PAYLOAD_MAX))
        r = VMM_ERR_INVAL;
    if (r == VMM_OK)
        r = recv_full(sock, m, &m->u64, m->hdr.size, false, waiting, opaque);
    if (r != VMM_OK)
        vhost_user_close_fds(m);
    return r;
}

void vhost_user_close_fds(struct vhost_user_msg *m)
{
    while (m->nr_fds)
        close(m->fds[--m->nr_fds]);
}
