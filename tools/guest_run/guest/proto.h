/* guest 里的两个程序和 host 之间的 vsock 协议。host 一侧在 session.py
 *
 * 控制连接（PORT_CTL，agent 发起）：
 *   host 发一个任务：u32 长度（小端），随后是 NUL 结尾的字符串序列
 *       "0|1"（有没有 rootfs）、"0|1"（有没有 programs 共享）、argv...
 *   guest 发帧：1 字节类型 + u32 长度 + 内容
 *       'O' 测试的输出；'S' "退出码 测试前tainted 测试后tainted"；'F' agent 做不下去的原因
 *   host 收到 'S' 或 'F' 后回 1 字节 'B'，guest 这才关机。输出和结果走同一条连接，
 *   所以结果到达时输出一定已经到齐；等回话再关机，是因为关机时还在 virtqueue 里
 *   没被取走的数据会丢
 *   连接中途断开时 agent 重新连接，不再收任务，从被打断的那一帧重新发；host 丢掉旧连接上
 *   没收完的半帧。'S' 因此可能收到两次
 *
 * 同步连接（PORT_SYNC，grun-sync 发起，一次一条），按行：
 *   guest "SYNC 点名"；host 随后发 "MEM"（guest 回 "MEM <MemTotal KiB>"）、
 *   "WAIT <KiB>"（MemTotal 达到后 guest 回 "OK"）任意次，最后发 "GO"
 */
#ifndef GUEST_RUN_PROTO_H
#define GUEST_RUN_PROTO_H

#include <errno.h>
#include <stdint.h>
#include <sys/socket.h>
#include <unistd.h>
#include <linux/vm_sockets.h>

#define PORT_CTL   1000
#define PORT_SYNC  1001

static inline int host_connect(unsigned port)
{
    struct sockaddr_vm addr = {
        .svm_family = AF_VSOCK, .svm_cid = VMADDR_CID_HOST, .svm_port = port,
    };
    int fd = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0);

    if (fd >= 0 && connect(fd, (struct sockaddr *)&addr, sizeof(addr))) {
        int err = errno;

        close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

static inline int write_all(int fd, const void *buf, size_t n)
{
    const char *p = buf;

    while (n) {
        ssize_t w = write(fd, p, n);

        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static inline int read_all(int fd, void *buf, size_t n)
{
    char *p = buf;

    while (n) {
        ssize_t r = read(fd, p, n);

        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

#endif
