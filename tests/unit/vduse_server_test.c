/* tests/unit/vduse_server_test.c — 作为 VDUSE 设备的 virtio 磁盘
 *
 * 链接真实的 vduse/server.c、vduse/iova.c、virtio 层和 blk.c、blockdev.c。内核的 vduse 模块换
 * 成桩：open、ioctl 落到 struct kernel 上，设备 fd 是一根保留消息边界的 socket，用例在另一头
 * 发消息、收回答，自己往共享内存里摆环和请求。事件循环也是桩，每发一条消息就手动跑一轮，全
 * 程单线程。
 *
 * IOVA 和它在文件里的位置刻意不同，换算用错了就会读到别的内容。
 *
 * 判据来源：
 *   - Linux 的 Documentation/userspace-api/vduse.rst 和 drivers/vdpa/vdpa_user/vduse_dev.c：创
 *     建时的检查（ACCESS_PLATFORM、保留字段为 0、vq_align 的范围、磁盘不能有 CONFIG_WCE），
 *     消息和回答的次序，回答 FAILED 时 status 不变，配置变更中断只在 DRIVER_OK 之后接受，打
 *     开着或接在总线上的设备不能删除，EPOLLERR 表示设备不能再用。
 *   - OASIS VirtIO 1.3 第 2.7、5.2 节：环的布局、读写请求。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <linux/vduse.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_ring.h>

#include "vmm.h"
#include "block/blockdev.h"
#include "io/event_loop.h"
#include "vduse/server.h"
#include "virtio/blk.h"
#include "harness.h"

#define F(b) (1ULL << (b))

int vmm_log_level = -1;
static char g_log[4096];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    size_t n = strlen(g_log);
    va_list ap;

    (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_log + n, sizeof(g_log) - n, fmt, ap);
    va_end(ap);
    if (level <= vmm_log_level)
        fprintf(stderr, "       [vmm] %s\n", g_log + n);
}

#define CHECK_SAID(what)                                                      \
    CHECK(strstr(g_log, (what)), "log says \"%s\", it is \"%s\"", what, g_log)

/* ------------------------------------------------------------------ */
/* 事件循环                                                            */
/* ------------------------------------------------------------------ */

static struct { int fd; evl_handler_fn fn; void *opaque; } g_evl[16];
static unsigned g_nr_evl;

int evl_add(struct event_loop *loop, int fd, uint32_t events, evl_handler_fn fn, void *opaque)
{
    (void)loop; (void)events;
    g_evl[g_nr_evl].fd = fd;
    g_evl[g_nr_evl].fn = fn;
    g_evl[g_nr_evl++].opaque = opaque;
    return VMM_OK;
}

int evl_del(struct event_loop *loop, int fd)
{
    unsigned i;

    (void)loop;
    for (i = 0; i < g_nr_evl; i++)
        if (g_evl[i].fd == fd)
            g_evl[i].fd = -1;
    return VMM_OK;
}

int evl_mod(struct event_loop *loop, int fd, uint32_t events)
{
    (void)loop; (void)fd; (void)events;
    return VMM_OK;
}

/* 派发到没有就绪的为止 */
static void io_run(void)
{
    unsigned i, rounds;

    for (rounds = 0; rounds < 1000; rounds++) {
        for (i = 0; i < g_nr_evl; i++) {
            struct pollfd p = { .fd = g_evl[i].fd, .events = POLLIN };

            if (p.fd >= 0 && poll(&p, 1, 0) == 1) {
                g_evl[i].fn(g_evl[i].opaque, p.fd, (uint32_t)p.revents);
                break;
            }
        }
        if (i == g_nr_evl)
            return;
    }
    CHECK(false, "the event loop spins");
}

/* ------------------------------------------------------------------ */
/* 内核的 vduse 模块                                                   */
/* ------------------------------------------------------------------ */

#define QUEUES   2
#define QSZ      16
#define SECTORS  256u
#define RAM_SIZE 0x80000u

#define RINGS    0x10000u       /* 三个区域的 IOVA */
#define DATA     0x40000u
#define ROM      0x90000u
#define REGION   0x8000u        /* 每个区域的长度，测试可以改短 */

struct region { uint64_t start, offset; uint8_t perm; uint64_t len; };

static struct kernel {
    bool     exists, attached, broken;
    uint8_t  status;
    uint32_t queues;
    uint64_t features, driver_features;
    uint32_t device_id;
    uint8_t  config[256];
    uint32_t config_size;
    uint16_t max_size[QUEUES + 1];
    struct vduse_vq_info vq[QUEUES + 1];
    int      kick[QUEUES + 1];      /* 登记的 eventfd，-1 是没有 */
    unsigned irqs[QUEUES + 1], config_irqs;
    unsigned get_fds;               /* 要过几次段 */
    struct region region[3];
    int      open_errno, denied;    /* 打开设备节点：总是失败；前几次 EACCES */
} g_k;

static int      g_ram_fd;
static uint8_t *g_ram;
static int      g_sock = -1;        /* 内核这一头 */
static char     g_dir[] = "/tmp/vduse_server_test.XXXXXX";
static char     g_node[64];

/* 对着设备 fd 的那一头已经关掉 */
static bool peer_closed(void)
{
    struct pollfd p = { .fd = g_sock };

    return g_sock < 0 || (poll(&p, 1, 0) == 1 && (p.revents & POLLHUP));
}

static int fail(int err)
{
    errno = err;
    return -1;
}

static int open_node(void)
{
    int sv[2];

    if (g_k.open_errno)
        return fail(g_k.open_errno);
    if (g_k.denied > 0) {
        /* udev 这时才改权限 */
        g_k.denied--;
        chmod(g_node, 0600);
        return fail(EACCES);
    }
    if (!g_k.exists)
        return fail(ENOENT);
    if (!peer_closed())
        return fail(EBUSY);
    if (g_sock >= 0)
        close(g_sock);
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sv) != 0)
        exit(2);
    g_sock = sv[0];
    return sv[1];
}

int open(const char *path, int flags, ...)
{
    va_list ap;
    mode_t mode;

    va_start(ap, flags);
    mode = flags & O_CREAT ? va_arg(ap, mode_t) : 0;
    va_end(ap);
    if (strcmp(path, "/dev/vduse/control") == 0)
        return (int)syscall(SYS_openat, AT_FDCWD, "/dev/null", O_RDWR | O_CLOEXEC, 0);
    if (strcmp(path, "/dev/vduse/disk0") == 0)
        return open_node();
    return (int)syscall(SYS_openat, AT_FDCWD, path, flags, mode);
}

int inotify_add_watch(int fd, const char *path, uint32_t mask)
{
    return (int)syscall(SYS_inotify_add_watch, fd,
                        strcmp(path, "/dev/vduse") == 0 ? g_dir : path, mask);
}

static int create_dev(const struct vduse_dev_config *c)
{
    unsigned i;

    for (i = 0; i < sizeof(c->reserved) / 4; i++)
        if (c->reserved[i])
            return fail(EINVAL);
    if (c->ngroups || c->nas || strcmp(c->name, "disk0") != 0 || !c->vq_num ||
        c->vq_align < 4 || c->vq_align > 4096 || (c->vq_align & (c->vq_align - 1)) ||
        !(c->features & F(VIRTIO_F_ACCESS_PLATFORM)) || c->config_size > sizeof(g_k.config) ||
        (c->features & F(VIRTIO_BLK_F_CONFIG_WCE)))
        return fail(EINVAL);
    if (g_k.exists)
        return fail(EEXIST);
    g_k.exists      = true;
    g_k.queues      = c->vq_num;
    g_k.features    = c->features;
    g_k.device_id   = c->device_id;
    g_k.config_size = c->config_size;
    memcpy(g_k.config, c->config, c->config_size);
    return 0;
}

static int destroy_dev(const char *name)
{
    if (!g_k.exists || strcmp(name, "disk0") != 0)
        return fail(EINVAL);
    if (g_k.attached || !peer_closed())
        return fail(EBUSY);
    g_k.exists = g_k.broken = false;
    memset(g_k.max_size, 0, sizeof(g_k.max_size));
    return 0;
}

/* 给出 e->start 所在的段。只读的段给只读的 fd */
static int iotlb_get_fd(struct vduse_iotlb_entry *e)
{
    char path[64];
    unsigned i;

    g_k.get_fds++;
    for (i = 0; i < 3; i++) {
        const struct region *r = &g_k.region[i];

        if (e->start > e->last || e->start >= r->start + r->len || e->last < r->start)
            continue;
        e->start  = r->start;
        e->last   = r->start + r->len - 1;
        e->offset = r->offset;
        e->perm   = r->perm;
        snprintf(path, sizeof(path), "/proc/self/fd/%d", g_ram_fd);
        return open(path, (r->perm == VDUSE_ACCESS_RO ? O_RDONLY : O_RDWR) | O_CLOEXEC);
    }
    return fail(EINVAL);
}

static int vq_setup(const struct vduse_vq_config *c)
{
    unsigned i;

    for (i = 0; i < sizeof(c->reserved2) / 2; i++)
        if (c->reserved2[i])
            return fail(EINVAL);
    if (c->index >= g_k.queues || c->reserved1 || c->group)
        return fail(EINVAL);
    g_k.max_size[c->index] = c->max_size;
    return 0;
}

static int queue_ioctl(unsigned long req, void *arg)
{
    uint32_t qi = *(uint32_t *)arg;

    if (qi >= g_k.queues)
        return fail(EINVAL);
    if (req == VDUSE_VQ_GET_INFO) {
        *(struct vduse_vq_info *)arg = g_k.vq[qi];
        ((struct vduse_vq_info *)arg)->index = qi;
    } else if (req == VDUSE_VQ_SETUP_KICKFD) {
        g_k.kick[qi] = ((struct vduse_vq_eventfd *)arg)->fd;
    } else {
        if (!(g_k.status & VIRTIO_CONFIG_S_DRIVER_OK))
            return fail(EINVAL);
        g_k.irqs[qi]++;
    }
    return 0;
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *arg;

    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (g_k.broken && _IOC_TYPE(req) == VDUSE_BASE && req != VDUSE_CREATE_DEV &&
        req != VDUSE_DESTROY_DEV)
        return fail(EPERM);
    switch (req) {
    case VDUSE_CREATE_DEV:       return create_dev(arg);
    case VDUSE_DESTROY_DEV:      return destroy_dev(arg);
    case VDUSE_IOTLB_GET_FD:     return iotlb_get_fd(arg);
    case VDUSE_DEV_GET_FEATURES: *(uint64_t *)arg = g_k.driver_features; return 0;
    case VDUSE_VQ_SETUP:         return vq_setup(arg);
    case VDUSE_VQ_GET_INFO:
    case VDUSE_VQ_SETUP_KICKFD:
    case VDUSE_VQ_INJECT_IRQ:    return queue_ioctl(req, arg);
    case VDUSE_DEV_INJECT_CONFIG_IRQ:
        if (!(g_k.status & VIRTIO_CONFIG_S_DRIVER_OK))
            return fail(EINVAL);
        g_k.config_irqs++;
        return 0;
    }
    return (int)syscall(SYS_ioctl, fd, req, arg);
}

/* ------------------------------------------------------------------ */
/* 设备进程                                                            */
/* ------------------------------------------------------------------ */

static char                g_img[] = "/tmp/vduse_server_test.img.XXXXXX";
static struct blockdev     g_bd;
static struct virtio_blk   g_disk;
static struct vduse_server g_srv;
static bool                g_running;       /* g_srv 初始化成功，还没有关 */

/* 进程死去：fd 全部关掉，别的什么都没做 */
static void server_dies(void)
{
    unsigned qi;

    if (!g_running)
        return;
    vduse_iova_invalidate(&g_srv.iova, 0, UINT64_MAX);
    vduse_iova_trim(&g_srv.iova);
    close(g_srv.fd);
    for (qi = 0; qi < g_disk.vd.nr_queues; qi++)
        close(g_disk.vd.queues[qi].kick_fd);
    g_nr_evl = 0;
    g_running = false;
}

static int server_starts(unsigned queues)
{
    int r;

    g_nr_evl = 0;
    g_log[0] = 0;
    memset(&g_srv, 0, sizeof(g_srv));
    memset(&g_disk, 0, sizeof(g_disk));
    virtio_blk_init(&g_disk, "disk", &g_bd, queues);
    r = vduse_server_init(&g_srv, &g_disk.vd, "disk0", NULL);
    g_running = r == VMM_OK;
    if (r != VMM_OK)
        for (unsigned qi = 0; qi < queues; qi++)
            close(g_disk.vd.queues[qi].kick_fd);
    return r;
}

/* 没有设备，没有进程，内存是空的 */
static void nothing(void)
{
    unsigned i;

    server_dies();
    memset(&g_k, 0, sizeof(g_k));
    for (i = 0; i <= QUEUES; i++)
        g_k.kick[i] = -1;
    g_k.region[0] = (struct region){ RINGS, 0x20000, VDUSE_ACCESS_RW, REGION };
    g_k.region[1] = (struct region){ DATA,  0x08000, VDUSE_ACCESS_RW, REGION };
    g_k.region[2] = (struct region){ ROM,   0x30000, VDUSE_ACCESS_RO, REGION };
    memset(g_ram, 0, RAM_SIZE);
}

/* ------------------------------------------------------------------ */
/* 驱动和内核的动作                                                    */
/* ------------------------------------------------------------------ */

static uint8_t *iova(uint64_t a)
{
    unsigned i;

    for (i = 0; i < 3; i++)
        if (a >= g_k.region[i].start && a < g_k.region[i].start + REGION)
            return g_ram + g_k.region[i].offset + (a - g_k.region[i].start);
    printf("IOVA 0x%llx is not in a region\n", (unsigned long long)a);
    exit(2);
}

static uint64_t ring_iova(unsigned qi, unsigned part) { return RINGS + (qi * 3 + part) * 0x1000u; }
static uint16_t *avail(unsigned qi) { return (uint16_t *)iova(ring_iova(qi, 1)); }
static uint16_t *used(unsigned qi)  { return (uint16_t *)iova(ring_iova(qi, 2)); }

static uint32_t g_req_id = 7;

/* 发一条消息，返回回答的 result，*state 收回答带的环状态 */
static uint32_t message(struct vduse_dev_request *req, struct vduse_vq_state *state)
{
    struct vduse_dev_response resp;

    req->request_id = ++g_req_id;
    if (send(g_sock, req, sizeof(*req), 0) != sizeof(*req))
        exit(2);
    io_run();
    memset(&resp, 0xff, sizeof(resp));
    CHECK(recv(g_sock, &resp, sizeof(resp), 0) == sizeof(resp) && resp.request_id == g_req_id,
          "message %u has an answer", req->type);
    CHECK(resp.reserved[0] == 0, "reserved fields are 0");
    if (state)
        *state = resp.vq_state;
    return resp.result;
}

static uint32_t set_status(uint8_t status)
{
    struct vduse_dev_request req = { .type = VDUSE_SET_STATUS, .s.status = status };
    unsigned qi;
    uint32_t r;

    if (status == 0) {
        /* 内核先清自己的状态再通知 */
        g_k.status = 0;
        g_k.driver_features = 0;
        for (qi = 0; qi < QUEUES; qi++) {
            memset(&g_k.vq[qi], 0, sizeof(g_k.vq[qi]));
            g_k.kick[qi] = -1;
        }
    }
    r = message(&req, NULL);
    if (r == VDUSE_REQ_RESULT_OK)
        g_k.status = status;
    return r;
}

static uint32_t update_iotlb(uint64_t start, uint64_t last)
{
    struct vduse_dev_request req = { .type = VDUSE_UPDATE_IOTLB, .iova = { start, last } };

    return message(&req, NULL);
}

#define S_FEATURES (VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |    \
                    VIRTIO_CONFIG_S_FEATURES_OK)
#define S_OK       (S_FEATURES | VIRTIO_CONFIG_S_DRIVER_OK)

static uint32_t negotiate(uint64_t extra)
{
    set_status(VIRTIO_CONFIG_S_ACKNOWLEDGE);
    set_status(VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    g_k.driver_features = F(VIRTIO_F_VERSION_1) | F(VIRTIO_F_ACCESS_PLATFORM) |
                          F(VIRTIO_BLK_F_FLUSH) | extra;
    return set_status(S_FEATURES);
}

static void ring_ready(unsigned qi)
{
    g_k.vq[qi] = (struct vduse_vq_info){ .num = QSZ, .desc_addr = ring_iova(qi, 0),
                                         .driver_addr = ring_iova(qi, 1),
                                         .device_addr = ring_iova(qi, 2), .ready = 1 };
}

/* 新的设备，两个环都在运行 */
static void running(void)
{
    nothing();
    CHECK_U64((uint64_t)server_starts(QUEUES), VMM_OK, "init");
    CHECK_U64(negotiate(0), VDUSE_REQ_RESULT_OK, "FEATURES_OK");
    ring_ready(0);
    ring_ready(1);
    CHECK_U64(set_status(S_OK), VDUSE_REQ_RESULT_OK, "DRIVER_OK");
}

/* 往环 qi 放一个扇区的读，数据在 data，状态字节在它后面。同时最多 5 个 */
static void post(unsigned qi, uint64_t sector, uint64_t data)
{
    unsigned n = avail(qi)[1] % 5, d0 = n * 3;
    uint64_t hdr = DATA + 0x7000 + (qi * 5 + n) * 16;
    struct vring_desc *d = (void *)iova(ring_iova(qi, 0));

    *(struct virtio_blk_outhdr *)iova(hdr) =
        (struct virtio_blk_outhdr){ .type = VIRTIO_BLK_T_IN, .sector = sector };
    d[d0]     = (struct vring_desc){ hdr, 16, VRING_DESC_F_NEXT, (uint16_t)(d0 + 1) };
    d[d0 + 1] = (struct vring_desc){ data, 512, VRING_DESC_F_NEXT | VRING_DESC_F_WRITE,
                                     (uint16_t)(d0 + 2) };
    d[d0 + 2] = (struct vring_desc){ data + 512, 1, VRING_DESC_F_WRITE, 0 };
    avail(qi)[2 + avail(qi)[1] % QSZ] = (uint16_t)d0;
    avail(qi)[1]++;
}

/* 内核写登记的 eventfd。进程死了之后它还在内核里，写它没有人收到 */
static void kick(unsigned qi)
{
    static const uint64_t one = 1;

    if (g_running && g_k.kick[qi] >= 0 && write(g_k.kick[qi], &one, 8) != 8)
        exit(2);
    io_run();
}

static uint8_t pattern(uint64_t i) { return (uint8_t)(i * 7 + (i >> 9) + 1); }

static bool is_sector(const uint8_t *p, uint64_t sector)
{
    unsigned i;

    for (i = 0; i < 512; i++)
        if (p[i] != pattern(sector * 512 + i))
            return false;
    return true;
}

/* 做一次读，数据对、完成和中断各一次 */
static bool read_ok(unsigned qi, uint64_t sector, uint64_t data)
{
    uint16_t before = used(qi)[1];
    unsigned irqs = g_k.irqs[qi];

    memset(iova(data), 0, 512);
    post(qi, sector, data);
    kick(qi);
    return used(qi)[1] == (uint16_t)(before + 1) && g_k.irqs[qi] == irqs + 1 &&
           is_sector(iova(data), sector);
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void test_create(void)
{
    struct virtio_blk_config *c = (void *)g_k.config;

    T_CASE("the device is created as the disk describes it");
    nothing();
    CHECK_U64((uint64_t)server_starts(QUEUES), VMM_OK, "init");
    CHECK(g_k.exists, "the device exists");
    CHECK_U64(g_k.device_id, VIRTIO_ID_BLOCK, "device id");
    CHECK_U64(g_k.queues, QUEUES, "queues");
    CHECK(g_k.max_size[0] == VIRTIO_BLK_QUEUE_SIZE && g_k.max_size[1] == VIRTIO_BLK_QUEUE_SIZE,
          "queue sizes %u %u", g_k.max_size[0], g_k.max_size[1]);
    CHECK_U64(c->capacity, SECTORS, "capacity");
    CHECK_U64(c->num_queues, QUEUES, "num_queues");
    CHECK(g_k.features & F(VIRTIO_F_VERSION_1) && g_k.features & F(VIRTIO_BLK_F_MQ),
          "features 0x%llx", (unsigned long long)g_k.features);
    CHECK(!(g_k.features & F(VIRTIO_F_RING_PACKED)), "split rings only");
}

static void test_udev(void)
{
    T_CASE("the server waits until udev has made the node accessible");
    nothing();
    g_k.denied = 3;
    CHECK_U64((uint64_t)server_starts(1), VMM_OK, "init");
    CHECK_U64((uint64_t)g_k.denied, 0, "refusals left");
}

static void test_open_fails(void)
{
    T_CASE("a device served by another process is left alone");
    nothing();
    CHECK_U64((uint64_t)server_starts(1), VMM_OK, "init");
    {
        struct virtio_blk disk = {0};
        struct vduse_server second = {0};

        virtio_blk_init(&disk, "disk", &g_bd, 1);
        CHECK(vduse_server_init(&second, &disk.vd, "disk0", NULL) != VMM_OK, "second server");
        CHECK_SAID("another process serves this device");
        close(disk.vd.queues[0].kick_fd);
    }
    CHECK(g_k.exists, "the device is still there");

    T_CASE("a device that cannot be opened is removed again");
    nothing();
    g_k.open_errno = EIO;
    CHECK(server_starts(1) != VMM_OK, "init fails");
    CHECK(!g_k.exists, "nothing is left behind");
}

static void test_requests(void)
{
    T_CASE("requests of both queues are answered");
    running();
    CHECK(read_ok(0, 3, DATA), "queue 0");
    CHECK(read_ok(1, 5, DATA + 0x1000), "queue 1");
    CHECK(read_ok(0, 4, DATA), "queue 0 again");
    CHECK_U64(g_k.get_fds, 2, "each region is asked for once");

    T_CASE("a queue that the driver does not use stays off");
    nothing();
    server_starts(QUEUES);
    negotiate(0);
    ring_ready(1);
    CHECK_U64(set_status(S_OK), VDUSE_REQ_RESULT_OK, "DRIVER_OK");
    CHECK(g_k.kick[0] < 0 && g_k.kick[1] >= 0, "kick eventfds %d %d", g_k.kick[0], g_k.kick[1]);
    CHECK(read_ok(1, 1, DATA), "queue 1");
}

static void test_refusals(void)
{
    T_CASE("features that were not offered are refused");
    nothing();
    server_starts(QUEUES);
    CHECK_U64(negotiate(F(VIRTIO_F_RING_PACKED)), VDUSE_REQ_RESULT_FAILED, "FEATURES_OK");

    T_CASE("rings that cannot work are refused");
    nothing();
    server_starts(QUEUES);
    negotiate(0);
    ring_ready(0);
    g_k.vq[0].num = 2 * VIRTIO_BLK_QUEUE_SIZE;
    CHECK_U64(set_status(S_OK), VDUSE_REQ_RESULT_FAILED, "size");
    CHECK_SAID("queue 0 cannot start");
    set_status(0);
    negotiate(0);
    ring_ready(0);
    g_k.vq[0].device_addr = 0x5000;
    CHECK_U64(set_status(S_OK), VDUSE_REQ_RESULT_FAILED, "address");

    T_CASE("an unknown message is refused");
    running();
    {
        struct vduse_dev_request req = { .type = 99 };

        CHECK_U64(message(&req, NULL), VDUSE_REQ_RESULT_FAILED, "answer");
    }
}

static void test_reset(void)
{
    T_CASE("after a reset nothing of the old addresses is used");
    running();
    CHECK(read_ok(0, 3, DATA), "before");
    CHECK_U64(set_status(0), VDUSE_REQ_RESULT_OK, "reset");
    /* 同样的 IOVA，别的内存；没有 UPDATE_IOTLB */
    memset(g_ram, 0, RAM_SIZE);
    g_k.region[0].offset = 0x40000;
    g_k.region[1].offset = 0x50000;
    negotiate(0);
    ring_ready(0);
    CHECK_U64(set_status(S_OK), VDUSE_REQ_RESULT_OK, "DRIVER_OK");
    CHECK(read_ok(0, 6, DATA), "after");
}

/* 设备进程里环 qi 的映射还在。先问一声，不然撤销了就是 SIGSEGV，看不出是哪一条 */
static bool ring_mapped(unsigned qi)
{
    unsigned char in_core;
    void *hva[3];

    vq_split_rings(&g_disk.vd.queues[qi].vq, hva);
    return mincore(hva[2], 1, &in_core) == 0;
}

static void test_iotlb(void)
{
    uint8_t *old;

    T_CASE("a region that changes under a running queue");
    running();
    CHECK(read_ok(0, 3, DATA), "before");
    old = iova(DATA);
    g_k.region[1].offset = 0x50000;
    CHECK_U64(update_iotlb(DATA, DATA + REGION - 1), VDUSE_REQ_RESULT_OK, "UPDATE_IOTLB");
    memset(old, 0, 512);
    CHECK(read_ok(0, 9, DATA), "the new memory is used");
    CHECK(old[0] == 0, "the old memory is not");
    CHECK_U64(g_k.get_fds, 3, "the ring region is kept");

    /* 环所在的段也换了，指向同一处：环还映射在旧的一份上，不能撤销 */
    CHECK_U64(update_iotlb(0, UINT64_MAX), VDUSE_REQ_RESULT_OK, "UPDATE_IOTLB of all");
    if (ring_mapped(1))
        CHECK(read_ok(1, 10, DATA), "the rings still work");
    else
        CHECK(false, "a running ring keeps its mapping");

    T_CASE("a read-only region cannot be written and does no harm");
    running();
    memset(iova(ROM), 0x5a, 512);
    post(0, 3, ROM);
    kick(0);
    CHECK_U64(used(0)[1], 1, "completions");
    CHECK(iova(ROM)[0] == 0x5a, "the memory keeps its content");
}

static void test_bad_request(void)
{
    T_CASE("a buffer outside the regions stops the device and is reported");
    running();
    /* 段在一页的中间结束，后面仍然是映射着的内存：没有检查出来的越界由下面的断言发现，而不是看段
     * 后面碰巧有没有别的映射 */
    g_k.region[1].len = REGION - 256;
    post(0, 3, DATA + REGION - 512);        /* 后一半落在段外，别的都没有错 */
    ((struct vring_desc *)iova(ring_iova(0, 0)))[2].addr = DATA;
    kick(0);
    CHECK_U64(used(0)[1], 0, "completions");
    CHECK_SAID("no way to tell the driver");
    CHECK_U64(g_k.config_irqs, 0, "config interrupts");
    set_status(0);
    memset(g_ram, 0, RAM_SIZE);
    negotiate(0);
    ring_ready(0);
    set_status(S_OK);
    CHECK(read_ok(0, 3, DATA), "a reset brings it back");
}

static void test_vq_state(void)
{
    struct vduse_dev_request req = { .type = VDUSE_GET_VQ_STATE, .vq_state.index = 1 };
    struct vduse_vq_state st;

    T_CASE("the position of a queue");
    running();
    read_ok(1, 1, DATA);
    read_ok(1, 2, DATA);
    CHECK_U64(message(&req, &st), VDUSE_REQ_RESULT_OK, "answer");
    CHECK(st.index == 1 && st.split.avail_index == 2, "queue %u at %u", st.index,
          st.split.avail_index);
    set_status(0);
    g_k.vq[1].split.avail_index = 9;
    CHECK_U64(message(&req, &st), VDUSE_REQ_RESULT_OK, "answer for a stopped queue");
    CHECK_U64(st.split.avail_index, 9, "what the driver has set");
}

static void test_take_over(void)
{
    T_CASE("a new server goes on where the dead one stopped");
    running();
    g_k.attached = true;
    read_ok(0, 1, DATA);
    read_ok(0, 2, DATA);
    server_dies();
    memset(iova(DATA), 0, 0x3000);
    post(0, 3, DATA + 0x1000);
    post(0, 4, DATA + 0x2000);
    kick(0);                                /* 没有人收到 */
    g_k.irqs[0] = g_k.irqs[1] = 0;
    CHECK_U64((uint64_t)server_starts(QUEUES), VMM_OK, "take over");
    CHECK(g_k.irqs[0] == 1 && g_k.irqs[1] == 1,
          "interrupts for completions the dead server did not announce: %u %u", g_k.irqs[0],
          g_k.irqs[1]);
    io_run();
    CHECK_U64(used(0)[1], 4, "completions");
    CHECK(is_sector(iova(DATA + 0x1000), 3) && is_sector(iova(DATA + 0x2000), 4),
          "the waiting requests are done");
    CHECK(iova(DATA)[0] == 0, "finished requests are not done again");
    CHECK_U64(((uint32_t *)used(0))[1 + 2 * 3], 9, "head of the fourth completion");
    CHECK(read_ok(0, 5, DATA) && read_ok(1, 6, DATA), "new requests");

    T_CASE("a take-over between two steps of the driver");
    nothing();
    server_starts(QUEUES);
    g_k.attached = true;
    negotiate(0);
    server_dies();
    CHECK_U64((uint64_t)server_starts(QUEUES), VMM_OK, "take over");
    CHECK_SAID("no driver is using it");
    ring_ready(0);
    CHECK_U64(set_status(S_OK), VDUSE_REQ_RESULT_OK, "DRIVER_OK");
    CHECK(read_ok(0, 5, DATA), "requests");

    T_CASE("an existing device of a different shape is refused and kept");
    running();
    g_k.attached = true;
    server_dies();
    CHECK(server_starts(1) != VMM_OK, "fewer queues");
    CHECK_SAID("different number of queues");
    CHECK(server_starts(QUEUES + 1) != VMM_OK, "more queues");
    CHECK_SAID("different number of queues");
    g_k.attached = false;
    CHECK(server_starts(1) != VMM_OK && g_k.exists, "the device is kept");
}

static void server_ends(void)
{
    unsigned qi;

    vduse_server_close(&g_srv);
    for (qi = 0; qi < g_disk.vd.nr_queues; qi++)
        close(g_disk.vd.queues[qi].kick_fd);
    g_running = false;
}

static void test_end(void)
{
    unsigned i;

    T_CASE("a normal end removes a device that nobody uses");
    nothing();
    server_starts(1);
    vduse_server_stop(&g_srv);
    CHECK_U64((uint64_t)vduse_server_wait(&g_srv), VMM_OK, "result");
    server_ends();
    CHECK(!g_k.exists, "the device is gone");

    T_CASE("a normal end keeps a device that is attached");
    running();
    g_k.attached = true;
    server_ends();
    CHECK(g_k.exists, "the device is kept");
    CHECK_SAID("waits for a new server");

    T_CASE("a device that the kernel has given up on ends the server");
    running();
    for (i = 0; i < g_nr_evl; i++)
        if (g_evl[i].fd == g_srv.fd)
            g_evl[i].fn(g_evl[i].opaque, g_srv.fd, EPOLLERR | EPOLLIN);
    CHECK(vduse_server_wait(&g_srv) != VMM_OK, "the server ends with an error");
    CHECK_SAID("the kernel has given up on disk0");
}

static void test_broken(void)
{
    T_CASE("a device the kernel has given up on is replaced when it is off the bus");
    running();
    g_k.attached = g_k.broken = true;
    server_dies();
    CHECK(server_starts(QUEUES) != VMM_OK, "init while it is attached");
    CHECK_SAID("remove it from the vDPA bus before starting again");
    CHECK(g_k.exists, "the device is left alone");
    g_k.attached = false;
    g_k.status = 0;
    memset(g_k.vq, 0, sizeof(g_k.vq));
    CHECK_U64((uint64_t)server_starts(QUEUES), VMM_OK, "init");
    CHECK(!g_k.broken, "it is a new device");
    CHECK_U64(g_k.max_size[1], VIRTIO_BLK_QUEUE_SIZE, "size of its last queue");
}

/* ------------------------------------------------------------------ */

static void setup(void)
{
    static uint8_t img[SECTORS * 512];
    unsigned i;
    int fd;

    fd = mkstemp(g_img);
    for (i = 0; i < sizeof(img); i++)
        img[i] = pattern(i);
    if (fd < 0 || write(fd, img, sizeof(img)) != sizeof(img) || !mkdtemp(g_dir))
        exit(2);
    close(fd);
    g_bd = (struct blockdev){ .id = "disk", .filename = g_img, .fd = -1 };
    if (blockdev_open(&g_bd) != VMM_OK)
        exit(2);
    snprintf(g_node, sizeof(g_node), "%s/disk0", g_dir);
    fd = creat(g_node, 0600);
    close(fd);
    g_ram_fd = memfd_create("ram", MFD_CLOEXEC);
    if (g_ram_fd < 0 || ftruncate(g_ram_fd, RAM_SIZE) != 0)
        exit(2);
    g_ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g_ram_fd, 0);
    if (g_ram == MAP_FAILED)
        exit(2);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    setup();
    test_create();
    test_udev();
    test_open_fails();
    test_requests();
    test_refusals();
    test_reset();
    test_iotlb();
    test_bad_request();
    test_vq_state();
    test_take_over();
    test_end();
    test_broken();
    server_dies();
    blockdev_close(&g_bd);
    unlink(g_img);
    unlink(g_node);
    rmdir(g_dir);
    return T_SUMMARY();
}
