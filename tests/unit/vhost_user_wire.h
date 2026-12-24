/* tests/unit/vhost_user_wire.h — 单元测试里扮演 vhost-user 协议的另一头
 *
 * 编号、长度和标志按 QEMU docs/interop/vhost-user.rst 直接写数字，收发直接用
 * sendmsg/recvmsg，不引用 vhost/user_msg.h：两边用同一份定义的话，定义写错时
 * 两头一起错，测试照样通过。
 */
#ifndef TEST_VHOST_USER_WIRE_H
#define TEST_VHOST_USER_WIRE_H

#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>

/* 请求编号 */
enum {
    W_GET_FEATURES = 1, W_SET_FEATURES = 2, W_SET_OWNER = 3, W_SET_MEM_TABLE = 5,
    W_NUM = 8, W_ADDR = 9, W_BASE = 10, W_GET_BASE = 11, W_KICK = 12, W_CALL = 13, W_ERR = 14,
    W_GET_PROTOCOL = 15, W_SET_PROTOCOL = 16, W_QUEUE_NUM = 17, W_ENABLE = 18, W_GET_CONFIG = 24,
};

#define W_VERSION     1u
#define W_REPLY       4u
#define W_NEED_REPLY  8u
#define W_NOFD        0x100u
#define W_F_PROTOCOL  30        /* virtio feature 位 */
#define W_P_MQ        (1u << 0)
#define W_P_REPLY_ACK (1u << 3)
#define W_P_CONFIG    (1u << 9)

/* 头和 payload 在内存里不相邻（b 按 8 字节对齐），收发时分成两段 */
struct wire {
    uint32_t request, flags, size;
    union {
        uint8_t  b[512];
        uint32_t u32[128];
        uint64_t u64[64];
    };
    int      fds[16];
    unsigned nr_fds;
};

/* 收一条，成功返回 1，对方断开返回 0 */
static inline int wire_recv(int sock, struct wire *m)
{
    union { struct cmsghdr c; char b[CMSG_SPACE(sizeof(int) * 16)]; } ctrl;
    struct iovec iov = { m, 12 };
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1,
                         .msg_control = ctrl.b, .msg_controllen = sizeof(ctrl.b) };
    struct cmsghdr *c;

    memset(m, 0, sizeof(*m));
    if (recvmsg(sock, &mh, MSG_CMSG_CLOEXEC | MSG_WAITALL) != 12)
        return 0;
    c = CMSG_FIRSTHDR(&mh);
    if (c && c->cmsg_type == SCM_RIGHTS) {
        m->nr_fds = (unsigned)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        memcpy(m->fds, CMSG_DATA(c), sizeof(int) * m->nr_fds);
    }
    return m->size <= sizeof(m->b) &&
           (!m->size || recv(sock, m->b, m->size, MSG_WAITALL) == (ssize_t)m->size);
}

static inline int wire_send(int sock, const struct wire *m)
{
    union { struct cmsghdr c; char b[CMSG_SPACE(sizeof(int) * 16)]; } ctrl;
    struct iovec iov[2] = { { (void *)m, 12 }, { (void *)m->b, m->size } };
    struct msghdr mh = { .msg_iov = iov, .msg_iovlen = 2 };

    if (m->nr_fds) {
        memset(&ctrl, 0, sizeof(ctrl));
        mh.msg_control = ctrl.b;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * m->nr_fds);
        ctrl.c.cmsg_level = SOL_SOCKET;
        ctrl.c.cmsg_type = SCM_RIGHTS;
        ctrl.c.cmsg_len = CMSG_LEN(sizeof(int) * m->nr_fds);
        memcpy(CMSG_DATA(&ctrl.c), m->fds, sizeof(int) * m->nr_fds);
    }
    return sendmsg(sock, &mh, MSG_NOSIGNAL) == (ssize_t)(12 + m->size);
}

#endif /* TEST_VHOST_USER_WIRE_H */
