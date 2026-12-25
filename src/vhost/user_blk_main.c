/* src/vhost/user_blk_main.c — vhost-user-blk：把一个磁盘镜像做成 virtio 磁盘，
 * 经 unix socket 提供给一个 VMM
 *
 * 选项名沿用 vhost-user 协议文档的 Backend program conventions，管理程序可以用同
 * 一种方式启动不同的后端。生命周期也按它的约定：服务一条连接，front end 断开
 * 就退出，由启动它的一方决定要不要再起一个。
 *
 * 监听的 socket 接受连接之后就删除：之后没有人能再连上，留着只会让下一次启动报
 * 地址被占用。
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "vmm.h"
#include "block/blockdev.h"
#include "io/event_loop.h"
#include "vhost/user_backend.h"
#include "virtio/blk.h"

/* 报给驱动的数据段数上限。Queue Size 由 front end 决定，本进程协商时不知道，而
 * 一个请求的描述符数不能超过它；按 128 留出请求头和状态字节，这是 front end 通常
 * 的默认值 */
#define SEG_MAX (128 - 2)

struct config {
    const char *socket_path;
    int         fd;             /* 已连接的 socket，-1 表示没给 */
    const char *blk_file;
    bool        read_only;
    unsigned    nr_queues;
};

static void usage(FILE *f)
{
    fprintf(f,
"usage: vhost-user-blk (--socket-path=PATH | --fd=N) --blk-file=FILE [options]\n"
"\n"
"Serve a raw disk image as a virtio disk to one vhost-user front end (a VMM),\n"
"then exit when it disconnects.\n"
"\n"
"  --socket-path=PATH   listen on this unix socket; it is removed once the front\n"
"                       end has connected\n"
"  --fd=N               use the connected socket inherited as file descriptor N\n"
"  --blk-file=FILE      raw disk image\n"
"  --read-only          refuse writes\n"
"  --num-queues=N       queues offered to the front end, 1..%u (default 1)\n"
"  --print-capabilities print the capabilities as JSON and exit\n"
"  --verbose            log every ring start and stop\n"
"  --help               show this help\n"
"\n"
"example, serving a disk to mini-vmm:\n"
"  vhost-user-blk --socket-path=/tmp/blk.sock --blk-file=disk.img &\n"
"  vmm --mode linux --mem-backend memfd \\\n"
"      --device virtio-blk-pci,vhost-user=/tmp/blk.sock ...\n", VIRTIO_MAX_QUEUES);
}

static bool parse_uint(const char *opt, const char *s, unsigned min, unsigned max, unsigned *out)
{
    char *end;
    unsigned long v;

    errno = 0;
    v = strtoul(s, &end, 10);
    if (*s < '0' || *s > '9' || *end || errno || v < min || v > max) {
        fprintf(stderr, "vhost-user-blk: %s: '%s' is not a number in %u..%u\n", opt, s, min, max);
        return false;
    }
    *out = (unsigned)v;
    return true;
}

/* 返回 -1 表示继续运行，否则是退出码 */
static int parse_args(struct config *c, int argc, char **argv)
{
    enum { SOCKET_PATH = 256, FD, BLK_FILE, READ_ONLY, NUM_QUEUES, CAPS, VERBOSE, HELP };
    static const struct option opts[] = {
        { "socket-path",        required_argument, NULL, SOCKET_PATH },
        { "fd",                 required_argument, NULL, FD },
        { "blk-file",           required_argument, NULL, BLK_FILE },
        { "read-only",          no_argument,       NULL, READ_ONLY },
        { "num-queues",         required_argument, NULL, NUM_QUEUES },
        { "print-capabilities", no_argument,       NULL, CAPS },
        { "verbose",            no_argument,       NULL, VERBOSE },
        { "help",               no_argument,       NULL, HELP },
        { 0 },
    };
    unsigned fd;
    int o;

    while ((o = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (o) {
        case SOCKET_PATH: c->socket_path = optarg; break;
        case BLK_FILE:    c->blk_file = optarg; break;
        case READ_ONLY:   c->read_only = true; break;
        case VERBOSE:     vmm_log_level = 3; break;
        case FD:
            if (!parse_uint("--fd", optarg, 0, INT32_MAX, &fd))
                return 1;
            c->fd = (int)fd;
            break;
        case NUM_QUEUES:
            if (!parse_uint("--num-queues", optarg, 1, VIRTIO_MAX_QUEUES, &c->nr_queues))
                return 1;
            break;
        case CAPS:
            printf("{\n  \"type\": \"block\",\n  \"features\": [\"read-only\", \"blk-file\"]\n}\n");
            return 0;
        case HELP:
            usage(stdout);
            return 0;
        default:
            fprintf(stderr, "try 'vhost-user-blk --help'\n");
            return 1;
        }
    }
    if (optind != argc || !c->blk_file || !c->socket_path == (c->fd < 0)) {
        fprintf(stderr, "vhost-user-blk: --blk-file and one of --socket-path, --fd are "
                        "required (try --help)\n");
        return 1;
    }
    return -1;
}

/* 监听 path，等一个 front end 连上来，返回连接 */
static int accept_front_end(const char *path)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    int lfd, fd = -1;

    if (!path[0] || strlen(path) >= sizeof(sa.sun_path)) {
        vmm_err("--socket-path must be 1 to %zu bytes", sizeof(sa.sun_path) - 1);
        return -1;
    }
    memcpy(sa.sun_path, path, strlen(path) + 1);
    lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        vmm_err("socket: %s", strerror(errno));
        return -1;
    }
    if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        vmm_err("cannot listen on %s: %s%s", path, strerror(errno),
                errno == EADDRINUSE ? " (remove the file if no other back end uses it)" : "");
        close(lfd);
        return -1;
    }
    if (listen(lfd, 1) == 0) {
        vmm_info("listening on %s", path);
        do
            fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
        while (fd < 0 && errno == EINTR);
    }
    if (fd < 0)
        vmm_err("%s: %s", path, strerror(errno));
    unlink(path);
    close(lfd);
    return fd;
}

static int serve(struct blockdev *blk, const struct config *c, int sock)
{
    static struct virtio_blk disk;
    static struct vhost_user_backend be;
    static struct event_loop loop;
    int r;

    virtio_blk_init(&disk, "vhost-user-blk", blk, c->nr_queues);
    disk.cfg.seg_max = htole32(SEG_MAX);
    r = evl_init(&loop);
    if (r != VMM_OK)
        return r;
    r = vhost_user_backend_init(&be, &disk.vd, sock, &loop);
    if (r == VMM_OK)
        r = evl_start(&loop, "io");
    if (r == VMM_OK)
        r = vhost_user_backend_wait(&be);
    evl_stop(&loop);
    vhost_user_backend_close(&be);
    evl_destroy(&loop);
    vmm_info("the front end is gone, exiting");
    return r;
}

int main(int argc, char **argv)
{
    struct config c = { .fd = -1, .nr_queues = 1 };
    struct blockdev blk = { .id = "vhost-user-blk", .fd = -1 };
    int rc = parse_args(&c, argc, argv), sock, r;

    if (rc >= 0)
        return rc;
    blk.arg = c.blk_file;
    blk.filename = (char *)c.blk_file;
    blk.read_only = c.read_only;
    /* 先打开镜像再监听：front end 连得上就说明磁盘是好的 */
    if (blockdev_open(&blk) != VMM_OK)
        return 1;
    sock = c.fd >= 0 ? c.fd : accept_front_end(c.socket_path);
    r = sock < 0 ? VMM_ERR_SYS : serve(&blk, &c, sock);
    if (sock >= 0)
        close(sock);
    blockdev_close(&blk);
    return r == VMM_OK ? 0 : 1;
}
