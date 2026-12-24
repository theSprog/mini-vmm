/* include/vhost/user_msg.h — vhost-user 协议的消息：编号、布局、在 socket 上收发
 *
 * vhost-user 把 vhost 的 ioctl 换成 unix stream socket 上的消息，两头都是普通
 * 进程：拥有设备、配置队列的一方叫 front end（VMM），处理队列的一方叫 back
 * end。两边用同一份定义。除了标明是 virtio 的内容（配置空间），数字都是本机
 * 字节序，因为两边在同一台机器上。
 *
 * 一条消息是 12 字节的头加 size 字节的 payload。需要交出去的 fd（内存、eventfd）
 * 作为 SCM_RIGHTS 辅助数据跟着头的第一个字节走，payload 里不出现 fd 的号码，
 * 因为号码只在一个进程里有意义。
 *
 * 请求分两类：GET_* 一类本身就有回复，回复用同一个编号、带 REPLY 标志；其余的
 * 默认没有回复，协商了 REPLY_ACK 之后，发送方可以给消息加 NEED_REPLY，对方处理
 * 完回一个 u64，0 表示成功。
 *
 * 参考：QEMU docs/interop/vhost-user.rst。环的 state 和 addr 沿用 linux/vhost.h。
 */
#ifndef VMM_VHOST_USER_MSG_H
#define VMM_VHOST_USER_MSG_H

#include <stdint.h>
#include <linux/vhost_types.h>

/* 请求编号，只列用到的 */
enum vhost_user_request {
    VHOST_USER_GET_FEATURES          = 1,
    VHOST_USER_SET_FEATURES          = 2,
    VHOST_USER_SET_OWNER             = 3,
    VHOST_USER_SET_MEM_TABLE         = 5,
    VHOST_USER_SET_VRING_NUM         = 8,
    VHOST_USER_SET_VRING_ADDR        = 9,
    VHOST_USER_SET_VRING_BASE        = 10,
    VHOST_USER_GET_VRING_BASE        = 11,
    VHOST_USER_SET_VRING_KICK        = 12,
    VHOST_USER_SET_VRING_CALL        = 13,
    VHOST_USER_SET_VRING_ERR         = 14,
    VHOST_USER_GET_PROTOCOL_FEATURES = 15,
    VHOST_USER_SET_PROTOCOL_FEATURES = 16,
    VHOST_USER_GET_QUEUE_NUM         = 17,
    VHOST_USER_SET_VRING_ENABLE      = 18,
    VHOST_USER_GET_CONFIG            = 24,
};

/* 头里的 flags：低 2 位是协议版本 */
#define VHOST_USER_VERSION_MASK  0x3u
#define VHOST_USER_VERSION       0x1u
#define VHOST_USER_REPLY         (1u << 2)
#define VHOST_USER_NEED_REPLY    (1u << 3)

/* 借用一个 virtio feature 位表示“支持 protocol feature”。它不是设备的
 * feature，不出现在 guest 面前。确认了它，环在启动后还要 SET_VRING_ENABLE 才
 * 工作；没确认时环一启动就是启用的 */
#define VHOST_USER_F_PROTOCOL_FEATURES 30

/* protocol feature，位号，只列用到的 */
#define VHOST_USER_PROTOCOL_F_MQ         0   /* GET_QUEUE_NUM */
#define VHOST_USER_PROTOCOL_F_REPLY_ACK  3   /* NEED_REPLY */
#define VHOST_USER_PROTOCOL_F_CONFIG     9   /* GET_CONFIG */

/* SET_VRING_KICK / CALL / ERR 的 u64：低 8 位是环号，NOFD 表示没有带 fd */
#define VHOST_USER_VRING_INDEX  0xFFu
#define VHOST_USER_VRING_NOFD   0x100u

#define VHOST_USER_MAX_REGIONS  8
#define VHOST_USER_MAX_CONFIG   256

/* 一段 guest 内存。user_addr 是它在 front end 进程里的地址，环的地址用它表示；
 * 带来的 fd 从 mmap_offset 起映射 size 字节就是这一段的内容 */
struct vhost_user_region {
    uint64_t gpa;
    uint64_t size;
    uint64_t user_addr;
    uint64_t mmap_offset;
};

struct vhost_user_memory {
    uint32_t nr;
    uint32_t padding;
    struct vhost_user_region region[VHOST_USER_MAX_REGIONS];
};

struct vhost_user_config {
    uint32_t offset;
    uint32_t size;
    uint32_t flags;
    uint8_t  data[VHOST_USER_MAX_CONFIG];
};

struct vhost_user_hdr {
    uint32_t request;
    uint32_t flags;
    uint32_t size;
};

struct vhost_user_msg {
    struct vhost_user_hdr hdr;
    union {
        uint64_t                 u64;
        struct vhost_vring_state state;
        struct vhost_vring_addr  addr;
        struct vhost_user_memory memory;
        struct vhost_user_config config;
    };
    /* 随消息走的 fd。收到的归接收方，没用上的由它关掉（vhost_user_close_fds） */
    int      fds[VHOST_USER_MAX_REGIONS];
    unsigned nr_fds;
};

/* 请求名，日志用；不认识的编号返回 "unknown request" */
const char *vhost_user_request_str(uint32_t request);

/* 发送 m，hdr.size 和 fds 由调用方填好，flags 里的版本由这里补上。成功返回
 * VMM_OK，对方已经断开返回 VMM_ERR_EXIT，其余失败返回 VMM_ERR_SYS。日志由调用
 * 方打：对方断开在一头是错误、在另一头是正常结束 */
int  vhost_user_send(int sock, struct vhost_user_msg *m);

/* 收一条完整的消息，阻塞到收完。对方断开（不论在消息边界还是中间）返回
 * VMM_ERR_EXIT；头不合法（版本、长度）返回 VMM_ERR_INVAL；系统调用失败返回
 * VMM_ERR_SYS。失败时没有留下 fd。
 *
 * socket 设了 SO_RCVTIMEO 时，每次超时调一次 waiting(opaque) 然后接着等；
 * waiting 可以为 NULL */
int  vhost_user_recv(int sock, struct vhost_user_msg *m, void (*waiting)(void *), void *opaque);

void vhost_user_close_fds(struct vhost_user_msg *m);

#endif /* VMM_VHOST_USER_MSG_H */
