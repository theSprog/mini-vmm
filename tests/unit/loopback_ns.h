/* 在独立的 user 和 net namespace 中拉起 lo，避免端口冲突。 */
#ifndef TEST_LOOPBACK_NS_H
#define TEST_LOOPBACK_NS_H

#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static bool write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    bool ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text);

    if (fd >= 0)
        close(fd);
    return ok;
}

/* 留下配置 lo 的 socket 和接口名，调用方设置完接口后关闭 socket。 */
static int open_loopback_namespace(struct ifreq *ifr)
{
    char uid[32], gid[32];
    int s;

    snprintf(uid, sizeof(uid), "0 %u 1", geteuid());
    snprintf(gid, sizeof(gid), "0 %u 1", getegid());
    if (unshare(CLONE_NEWUSER | CLONE_NEWNET) < 0 || !write_file("/proc/self/setgroups", "deny") ||
        !write_file("/proc/self/uid_map", uid) || !write_file("/proc/self/gid_map", gid))
        return -1;
    s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    *ifr = (struct ifreq){ .ifr_name = "lo", .ifr_flags = IFF_UP };
    if (s < 0 || ioctl(s, SIOCSIFFLAGS, ifr) < 0)
        return -1;
    return s;
}

static inline bool enter_namespace(void)
{
    struct ifreq ifr;
    int s = open_loopback_namespace(&ifr);

    if (s < 0)
        return false;
    close(s);
    return true;
}

#endif /* TEST_LOOPBACK_NS_H */
