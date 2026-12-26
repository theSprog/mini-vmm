/* src/unix_listen.c — 见 include/unix_listen.h */
#define _GNU_SOURCE
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include "vmm.h"
#include "unix_listen.h"

static bool remove_stale(const char *what, const char *path)
{
    struct stat st;

    if (lstat(path, &st) != 0)
        return true;            /* 不存在；别的原因由 bind 报出来 */
    if (!S_ISSOCK(st.st_mode)) {
        vmm_err("%s: %s exists and is not a socket", what, path);
        return false;
    }
    if (unlink(path) != 0) {
        vmm_err("%s: cannot remove the stale socket %s: %s", what, path, strerror(errno));
        return false;
    }
    return true;
}

int unix_bind(const char *what, const char *path, int type)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    int fd;

    if (!path[0] || strlen(path) >= sizeof(sa.sun_path)) {
        vmm_err("%s: a socket path must be 1 to %zu bytes: %s", what,
                sizeof(sa.sun_path) - 1, path);
        return -1;
    }
    if (!remove_stale(what, path))
        return -1;
    fd = socket(AF_UNIX, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        vmm_err("%s: socket: %s", what, strerror(errno));
        return -1;
    }
    memcpy(sa.sun_path, path, strlen(path) + 1);
    if (fchmod(fd, 0600) != 0 || bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        vmm_err("%s: bind %s: %s", what, path, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

int unix_listen(const char *what, const char *path, int backlog)
{
    int fd = unix_bind(what, path, SOCK_STREAM);

    if (fd >= 0 && listen(fd, backlog) != 0) {
        vmm_err("%s: listen %s: %s", what, path, strerror(errno));
        unlink(path);
        close(fd);
        return -1;
    }
    return fd;
}
