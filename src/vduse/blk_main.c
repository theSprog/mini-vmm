/* src/vduse/blk_main.c — vduse-blk：把一个磁盘镜像做成 host 内核 vDPA 总线上的 virtio 磁盘
 *
 * 只负责把设备做出来。接到总线上（vdpa dev add）、绑定哪个驱动是管理员的事，需要的权限也不同：
 * 绑定 virtio-vdpa，host 自己多出一块 /dev/vdX；绑定 vhost-vdpa，出现一个给 VMM 用的
 * /dev/vhost-vdpa-N。
 *
 * SIGTERM 和 SIGINT 正常退出：正在做的请求做完，设备没有接到总线上时一起删除。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>

#include "vmm.h"
#include "opts.h"
#include "block/blockdev.h"
#include "io/event_loop.h"
#include "vduse/server.h"
#include "virtio/blk.h"

struct config {
    const char *name;
    const char *blk_file;
    bool        read_only;
    unsigned    nr_queues;
};

static void usage(FILE *f)
{
    fprintf(f,
"usage: vduse-blk --name=NAME --blk-file=FILE [options]\n"
"\n"
"Serve a raw disk image as a virtio block device on the vDPA bus of this host.\n"
"If the device NAME exists already, take it over from the server that is gone.\n"
"\n"
"  --name=NAME          name of the device, creates /dev/vduse/NAME\n"
"  --blk-file=FILE      raw disk image\n"
"  --read-only          refuse writes\n"
"  --num-queues=N       queues offered to the driver, 1..%u (default 1)\n"
"  --verbose            log every message and queue start\n"
"  --help               show this help\n"
"\n"
"example, a disk image as /dev/vdX of this host:\n"
"  vduse-blk --name=disk0 --blk-file=disk.img &\n"
"  modprobe virtio-vdpa\n"
"  vdpa dev add name disk0 mgmtdev vduse\n"
"  ...\n"
"  vdpa dev del disk0\n"
"  kill %%1\n", VIRTIO_MAX_QUEUES);
}

/* 返回 -1 表示继续运行，否则是退出码 */
static int parse_args(struct config *c, int argc, char **argv)
{
    enum { NAME = 256, BLK_FILE, READ_ONLY, NUM_QUEUES, VERBOSE, HELP };
    static const struct option opts[] = {
        { "name",       required_argument, NULL, NAME },
        { "blk-file",   required_argument, NULL, BLK_FILE },
        { "read-only",  no_argument,       NULL, READ_ONLY },
        { "num-queues", required_argument, NULL, NUM_QUEUES },
        { "verbose",    no_argument,       NULL, VERBOSE },
        { "help",       no_argument,       NULL, HELP },
        { 0 },
    };
    unsigned long v;
    char *end;
    int o;

    while ((o = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (o) {
        case NAME:      c->name = optarg; break;
        case BLK_FILE:  c->blk_file = optarg; break;
        case READ_ONLY: c->read_only = true; break;
        case VERBOSE:   vmm_log_level = 3; break;
        case NUM_QUEUES:
            v = strtoul(optarg, &end, 10);
            if (*optarg < '0' || *optarg > '9' || *end || v < 1 || v > VIRTIO_MAX_QUEUES) {
                fprintf(stderr, "vduse-blk: --num-queues: '%s' is not a number in 1..%u\n",
                        optarg, VIRTIO_MAX_QUEUES);
                return 1;
            }
            c->nr_queues = (unsigned)v;
            break;
        case HELP:
            usage(stdout);
            return 0;
        default:
            fprintf(stderr, "try 'vduse-blk --help'\n");
            return 1;
        }
    }
    if (optind != argc || !c->name || !c->blk_file) {
        fprintf(stderr, "vduse-blk: --name and --blk-file are required (try --help)\n");
        return 1;
    }
    /* 名字是 /dev/vduse 下的文件名，control 是控制设备自己 */
    if (!opts_id_wellformed(c->name) || strcmp(c->name, "control") == 0) {
        fprintf(stderr, "vduse-blk: --name: '%s' must start with a letter, followed by letters, "
                        "digits, '-', '.' or '_', and must not be 'control'\n", c->name);
        return 1;
    }
    return -1;
}

static void on_signal(void *opaque, int fd, uint32_t events)
{
    struct signalfd_siginfo si;

    (void)events;
    if (read(fd, &si, sizeof(si)) == sizeof(si))
        vduse_server_stop(opaque);
}

/* 信号变成事件循环上的一个 fd。在创建线程之前屏蔽，别的线程才会继承 */
static int open_signals(void)
{
    sigset_t set;

    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigprocmask(SIG_BLOCK, &set, NULL);
    return signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
}

static int serve(struct blockdev *blk, const struct config *c)
{
    static struct virtio_blk disk;
    static struct vduse_server server;
    static struct event_loop loop;
    int sig = open_signals(), r;

    virtio_blk_init(&disk, "vduse-blk", blk, c->nr_queues);
    r = evl_init(&loop);
    if (r != VMM_OK)
        return r;
    r = vduse_server_init(&server, &disk.vd, c->name, &loop);
    if (r != VMM_OK)
        goto out;
    r = evl_add(&loop, sig, EPOLLIN, on_signal, &server);
    if (r == VMM_OK)
        r = evl_start(&loop, "io");
    if (r == VMM_OK) {
        vmm_info("serving %s as %s", c->blk_file, c->name);
        r = vduse_server_wait(&server);
    }
    evl_stop(&loop);
    vduse_server_close(&server);
out:
    evl_destroy(&loop);
    close(sig);
    return r;
}

int main(int argc, char **argv)
{
    struct config c = { .nr_queues = 1 };
    struct blockdev blk = { .id = "vduse-blk", .fd = -1 };
    int rc = parse_args(&c, argc, argv), r;

    if (rc >= 0)
        return rc;
    blk.arg = c.blk_file;
    blk.filename = (char *)c.blk_file;
    blk.read_only = c.read_only;
    if (blockdev_open(&blk) != VMM_OK)
        return 1;
    r = serve(&blk, &c);
    blockdev_close(&blk);
    return r == VMM_OK ? 0 : 1;
}
