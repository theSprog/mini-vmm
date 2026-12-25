/* tests/unit/vhost_vsock_test.c — 收发队列由 vhost-vsock 处理的 virtio socket 设备
 *
 * 链接真实的 vhost/vsock.c、vhost/vhost.c 和 virtio.c。前一半用例的内核是替身：open、
 * close、ioctl 由本文件提供，动作按发生的次序记进一份日志，次序就是判据。日志里 OPEN、
 * CLOSE 是实例的打开和关闭，CID:n、RUN:n 是设置 CID 和运行，RING:n 是交出第 n 个队列的地
 * 址，KICK:n:- 是让内核放开它的 kick。
 *
 * 判据来源：linux drivers/vhost/vsock.c 和 vhost.c。SET_OWNER 在先；运行着的 vring 不能改
 * 大小和起点；SET_RUNNING(0) 返回之后内核不再访问环，但连接和排着的包还在；关闭实例才会
 * 重置连接、丢掉包。
 *
 * 后一半用真的 /dev/vhost-vsock 和 AF_VSOCK socket，用例扮演 guest 的驱动，验证替身证明不
 * 了的事：内核真的按交出去的地址收发，复位真的让 host 的程序看到连接断开，旧连接的包不会
 * 发给新的驱动，环坏了真的会写 VRING_ERR。打不开设备时打印 SKIP。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <linux/vhost.h>
#include <linux/vm_sockets.h>

#include "memory.h"
#include "vhost/vsock.h"
#include "virtio/vsock.h"
#include "virtio_driver.h"
#include "fake_mem.h"

#define F(b)     (1ULL << (b))
#define CID      42
#define WAIT_MS  5000       /* 只兜“事件永远不来”，正常是毫秒级 */

int vmm_log_level = -1;
static char g_last_log[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
    if (level <= vmm_log_level)
        fprintf(stderr, "       [vmm] %s\n", g_last_log);
}

static char g_log[4096];

static void __attribute__((format(printf, 1, 2))) act(const char *fmt, ...)
{
    size_t n = strlen(g_log);
    va_list ap;

    if (n && n + 1 < sizeof(g_log))
        g_log[n++] = ' ';
    va_start(ap, fmt);
    vsnprintf(g_log + n, sizeof(g_log) - n, fmt, ap);
    va_end(ap);
}

#define CHECK_LOG(want, what)                                                 \
    CHECK(!strcmp(g_log, (want)), "%s\n       got  \"%s\"\n       want \"%s\"", what, g_log, want)

static struct vmm_mem_slot g_slots[9] = {
    { .gpa = 0, .size = DRV_RAM_SIZE / 2, .hva = g_ram },
    { .gpa = DRV_RAM_SIZE / 2, .size = DRV_RAM_SIZE / 2, .hva = g_ram + DRV_RAM_SIZE / 2 },
};
static unsigned g_nr_slots = 2;

/* ------------------------------------------------------------------ */
/* 假的 vhost-vsock                                                    */
/* ------------------------------------------------------------------ */

#define RING_FEATURES (F(VIRTIO_F_VERSION_1) | F(VIRTIO_RING_F_INDIRECT_DESC) |  \
                       F(VIRTIO_RING_F_EVENT_IDX))
/* 内核还有不该给 guest 的：VHOST_F_LOG_ALL、ACCESS_PLATFORM */
#define KERNEL_FEATURES (RING_FEATURES | F(VIRTIO_VSOCK_F_SEQPACKET) | F(VHOST_F_LOG_ALL) | \
                         F(VIRTIO_F_ACCESS_PLATFORM))

static bool g_real;                 /* 系统调用直接交给内核 */
static struct {
    int      fd;                    /* 0 表示没有打开 */
    bool     owned, running;
    uint64_t features;
    int      kick[2], call[2], err[2];
    unsigned num[2], nr_call;
    struct vhost_vring_addr addr[2];
    uint32_t nregions;
    struct vhost_memory_region region[4];
} g_in;
static uint64_t      g_kernel_features = KERNEL_FEATURES;
static bool          g_open_fails, g_cid_taken;
static unsigned long g_fail_req;    /* 这个请求返回 EFAULT */

/* 每个实例的 fd 号都不同：重新打开时恰好拿到原来的号，会掩盖还在用旧 fd 的地方 */
int open(const char *path, int flags, ...)
{
    static int next = 100;
    int fd;

    if (g_real || strcmp(path, "/dev/vhost-vsock"))
        return (int)syscall(SYS_openat, AT_FDCWD, path, flags, 0600);
    if (g_open_fails) {
        errno = ENOENT;
        return -1;
    }
    memset(&g_in, 0, sizeof(g_in));
    act("OPEN");
    fd = (int)syscall(SYS_openat, AT_FDCWD, "/dev/null", O_RDWR | O_CLOEXEC, 0);
    g_in.fd = fcntl(fd, F_DUPFD_CLOEXEC, next++);
    syscall(SYS_close, fd);
    return g_in.fd;
}

int close(int fd)
{
    if (!g_real && fd > 0 && fd == g_in.fd) {
        act("CLOSE");
        g_in.fd = 0;
    }
    return (int)syscall(SYS_close, fd);
}

static int refuse(int err)
{
    act("REFUSED");
    errno = err;
    return -1;
}

static int fake_vring(unsigned long req, void *arg)
{
    const struct vhost_vring_state *st = arg;
    const struct vhost_vring_file *f = arg;
    const struct vhost_vring_addr *a = arg;

    if (f->index > 1)               /* index 都是第一个字段 */
        return refuse(ENOBUFS);
    switch (req) {
    case VHOST_SET_VRING_NUM:
    case VHOST_SET_VRING_BASE:
        if (g_in.running)
            return refuse(EBUSY);
        if (req == VHOST_SET_VRING_NUM)
            g_in.num[st->index] = st->num;
        else if (st->num)
            return refuse(EINVAL);
        return 0;
    case VHOST_GET_VRING_BASE: ((struct vhost_vring_state *)arg)->num = 7; return 0;
    case VHOST_SET_VRING_ADDR:
        g_in.addr[a->index] = *a;
        act("RING:%u", a->index);
        return 0;
    case VHOST_SET_VRING_KICK:
        g_in.kick[f->index] = f->fd;
        if (f->fd < 0)
            act("KICK:%u:-", f->index);
        return 0;
    case VHOST_SET_VRING_ERR:  g_in.err[f->index] = f->fd; return 0;
    case VHOST_SET_VRING_CALL:
        g_in.call[f->index] = f->fd;
        g_in.nr_call++;
        return 0;
    default:
        return refuse(ENOTTY);
    }
}

static int fake_vhost(unsigned long req, void *arg)
{
    if (req == g_fail_req) {
        errno = EFAULT;
        return -1;
    }
    if (req == VHOST_SET_OWNER) {
        g_in.owned = true;
        return 0;
    }
    if (!g_in.owned)
        return refuse(EPERM);
    switch (req) {
    case VHOST_GET_FEATURES: *(uint64_t *)arg = g_kernel_features; return 0;
    case VHOST_SET_FEATURES: g_in.features = *(uint64_t *)arg; return 0;
    case VHOST_SET_MEM_TABLE: {
        const struct vhost_memory *m = arg;

        g_in.nregions = m->nregions;
        memcpy(g_in.region, m->regions, m->nregions * sizeof(g_in.region[0]));
        return 0;
    }
    case VHOST_VSOCK_SET_GUEST_CID:
        act("CID:%llu", (unsigned long long)*(uint64_t *)arg);
        if (g_cid_taken) {
            errno = EADDRINUSE;
            return -1;
        }
        return 0;
    case VHOST_VSOCK_SET_RUNNING:
        g_in.running = *(int *)arg;
        act("RUN:%d", *(int *)arg);
        return 0;
    default:
        return fake_vring(req, arg);
    }
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *arg;

    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (g_real)
        return (int)syscall(SYS_ioctl, fd, req, arg);
    if (fd > 0 && fd == g_in.fd)
        return fake_vhost(req, arg);
    errno = EBADF;
    return -1;
}

/* ------------------------------------------------------------------ */
/* 设备                                                                */
/* ------------------------------------------------------------------ */

static struct vhost_vsock g_v;

/* 新的一台设备。返回 vhost_vsock_init 的结果，成功时已经接上 transport */
static int device(uint32_t cid)
{
    unsigned i;
    int r;

    if (g_v.vm)
        vhost_vsock_close(&g_v);
    for (i = 0; i < g_nr_evl; i++)
        close(g_evl[i].fd);
    g_nr_evl = 0;
    g_drv_irqfd = -1;
    memset(&g_v, 0, sizeof(g_v));
    g_listeners = NULL;
    g_log[0] = 0;
    r = vhost_vsock_init(&g_v, "vsock", cid, &g_vm, NULL);
    if (r == VMM_OK)
        drv_attach(&g_v.vd);
    return r;
}

static void start(uint32_t features)
{
    drv_start(&g_v.vd, features);
}

static void signal_fd(int fd)
{
    uint64_t one = 1;

    if (write(fd, &one, sizeof(one)) != sizeof(one))
        abort();
}

/* ------------------------------------------------------------------ */
/* 用例：替身                                                          */
/* ------------------------------------------------------------------ */

static void case_open(void)
{
    uint64_t cid = 0;
    unsigned i;

    T_CASE("open: an owner, one region per memory slot, the CID; nothing runs yet");
    CHECK_U64(device(CID), VMM_OK, "init");
    CHECK_LOG("OPEN CID:42", "opened and reserved");
    CHECK_U64(g_in.nregions, 2, "regions");
    for (i = 0; i < 2; i++) {
        CHECK_U64(g_in.region[i].guest_phys_addr, g_slots[i].gpa, "GPA");
        CHECK_U64(g_in.region[i].memory_size, g_slots[i].size, "size");
        CHECK_U64(g_in.region[i].userspace_addr, (uintptr_t)g_slots[i].hva, "HVA");
    }
    CHECK(g_shared_with && !strcmp(g_shared_with, "vsock"), "layout given to %s", g_shared_with);
    CHECK_U64(g_v.vd.device_id, 19, "device ID");
    CHECK_U64(g_v.vd.nr_queues, 3, "queues");
    virtio_config_read(&g_v.vd, 0, 8, &cid);
    CHECK_U64(cid, CID, "guest_cid in the configuration space");

    T_CASE("open: SEQPACKET is offered when the kernel has it, internal features never");
    CHECK_U64(virtio_get_device_features(&g_v.vd, 0),
              (uint32_t)(F(VIRTIO_VSOCK_F_SEQPACKET) | RING_FEATURES), "low features");
    CHECK_U64(virtio_get_device_features(&g_v.vd, 1), RING_FEATURES >> 32, "high features");
    g_kernel_features &= ~F(VIRTIO_VSOCK_F_SEQPACKET);
    CHECK_U64(device(CID), VMM_OK, "init");
    CHECK_U64(virtio_get_device_features(&g_v.vd, 0), (uint32_t)RING_FEATURES, "without it");

    T_CASE("open: refused without a ring feature the guest is offered");
    g_kernel_features = KERNEL_FEATURES & ~F(VIRTIO_RING_F_EVENT_IDX);
    CHECK_U64(device(CID), VMM_ERR_SYS, "init");
    CHECK(strstr(g_last_log, "lack"), "log: %s", g_last_log);
    CHECK_LOG("OPEN CLOSE", "the instance is closed again");
    g_kernel_features = KERNEL_FEATURES;

    T_CASE("open: a CID in use and a missing device are reported");
    g_cid_taken = true;
    CHECK_U64(device(CID), VMM_ERR_SYS, "CID in use");
    g_cid_taken = false;
    CHECK(strstr(g_last_log, "CID 42 is already in use"), "log: %s", g_last_log);
    g_open_fails = true;
    CHECK_U64(device(CID), VMM_ERR_SYS, "no device node");
    g_open_fails = false;
    CHECK(strstr(g_last_log, "cannot open /dev/vhost-vsock"), "log: %s", g_last_log);
}

static void case_start(void)
{
    unsigned i;

    T_CASE("DRIVER_OK: both packet queues are handed over, then the kernel runs them");
    CHECK_U64(device(CID), VMM_OK, "init");
    g_log[0] = 0;
    start((uint32_t)(F(VIRTIO_VSOCK_F_SEQPACKET) | F(VIRTIO_RING_F_EVENT_IDX)));
    CHECK_LOG("RING:0 RING:1 RUN:1", "a reset before the first start keeps the instance");
    CHECK_U64(g_in.features, F(VIRTIO_F_VERSION_1) | F(VIRTIO_RING_F_EVENT_IDX) |
              F(VIRTIO_VSOCK_F_SEQPACKET), "negotiated features");
    for (i = 0; i < 2; i++) {
        CHECK_U64(g_in.num[i], VIRTIO_VSOCK_QUEUE_SIZE, "queue %u size", i);
        CHECK_U64(g_in.addr[i].desc_user_addr, (uintptr_t)g_ram + DRV_RING(i, 0), "desc");
        CHECK_U64(g_in.addr[i].avail_user_addr, (uintptr_t)g_ram + DRV_RING(i, 1), "avail");
        CHECK_U64(g_in.addr[i].used_user_addr, (uintptr_t)g_ram + DRV_RING(i, 2), "used");
        CHECK_U64(g_in.kick[i], g_v.vd.queues[i].kick_fd, "kick %u is the ioeventfd", i);
        CHECK_U64(*drv_evl_events(g_v.vd.queues[i].kick_fd), 0, "the I/O thread leaves kick %u", i);
    }

    T_CASE("the event queue stays in this process, its buffers stay in the ring");
    CHECK_U64(*drv_evl_events(g_v.vd.queues[VSOCK_EVENTQ].kick_fd), EPOLLIN, "polled here");
    drv_post(VSOCK_EVENTQ, "i4");
    drv_run(&g_v.vd, VSOCK_EVENTQ);
    CHECK_U64(drv_used(VSOCK_EVENTQ), 0, "no event");
    CHECK_U64(g_v.vd.status, 0xF, "running");
}

static void case_reset(void)
{
    unsigned i;

    T_CASE("reset: the kernel stops, kicks come back, a new instance takes the CID");
    CHECK_U64(device(CID), VMM_OK, "init");
    start(0);
    g_log[0] = 0;
    virtio_set_status(&g_v.vd, 0);
    CHECK_LOG("RUN:0 KICK:0:- KICK:1:- CLOSE OPEN CID:42", "order");
    for (i = 0; i < 2; i++)
        CHECK_U64(*drv_evl_events(g_v.vd.queues[i].kick_fd), EPOLLIN, "kick %u polled again", i);
    CHECK_U64(g_in.nregions, 2, "the new instance knows the memory");
    g_log[0] = 0;
    virtio_set_status(&g_v.vd, 0);
    CHECK_LOG("", "a second reset has nothing to replace");
    start(0);
    CHECK_LOG("RING:0 RING:1 RUN:1", "the new instance runs");
    CHECK_U64(g_in.call[0], g_v.vq[0].call.relay_fd, "and got its own call eventfd");

    T_CASE("memory changes reach the instance that is open now");
    g_ranges[0] = (struct mem_range){ .gpa = 0, .len = DRV_RAM_SIZE, .hva = g_ram };
    g_nr_ranges = 1;
    CHECK_U64(fake_mem_changed(0, DRV_RAM_SIZE, 2 << 20, true), VMM_OK, "plugged");
    CHECK_U64(g_in.nregions, 1, "a new table");
    CHECK_U64(g_in.region[0].memory_size, DRV_RAM_SIZE, "with the new memory");
    CHECK(g_listeners && !g_listeners->next, "one listener, however often it was opened");
    g_nr_ranges = 0;

    T_CASE("reset: when the CID is lost the device needs a reset, and comes back with it");
    g_cid_taken = true;
    virtio_set_status(&g_v.vd, 0);
    drv_start_expect(&g_v.vd, 0, 0xF | DRV_NEEDS_RESET);
    CHECK_U64(g_in.fd, 0, "no instance");
    CHECK_U64(fake_mem_changed(0, 2 << 20, 2 << 20, true), VMM_OK, "memory may still change");
    g_cid_taken = false;
    start(0);
    CHECK(g_in.running, "running again");

    T_CASE("close: the instance is closed");
    g_log[0] = 0;
    vhost_vsock_close(&g_v);
    CHECK_LOG("CLOSE", "closed");
}

static void case_irq(void)
{
    unsigned n;

    T_CASE("interrupts: relayed without an irqfd, handed to KVM with one");
    CHECK_U64(device(CID), VMM_OK, "init");
    start(0);
    signal_fd(g_in.call[VSOCK_TXQ]);
    drv_io_run();
    CHECK_U64(g_notify[VSOCK_TXQ], 1, "queue 1 notified through the transport");
    CHECK_U64(g_notify[VSOCK_RXQ], 0, "queue 0 not");
    g_drv_irqfd = 900;
    virtio_irq_routing_changed(&g_v.vd);
    CHECK_U64(g_in.call[0], 900, "receive queue uses the irqfd");
    CHECK_U64(g_in.call[1], 900, "transmit queue too");
    n = g_in.nr_call;
    virtio_irq_routing_changed(&g_v.vd);
    CHECK_U64(g_in.nr_call, n, "nothing changed, nothing handed over");
    g_drv_irqfd = -1;
    virtio_irq_routing_changed(&g_v.vd);
    CHECK_U64(g_in.call[0], g_v.vq[0].call.relay_fd, "masked: relay again");
    virtio_set_status(&g_v.vd, 0);
    n = g_in.nr_call;
    virtio_irq_routing_changed(&g_v.vd);
    CHECK_U64(g_in.nr_call, n, "a stopped device hands over nothing");
}

static void case_errors(void)
{
    static const struct { unsigned long req; const char *name; } step[] = {
        { VHOST_SET_FEATURES, "start fails at SET_FEATURES: NEEDS_RESET, a reset recovers" },
        { VHOST_SET_VRING_ADDR, "start fails at SET_VRING_ADDR: NEEDS_RESET, a reset recovers" },
        { VHOST_SET_VRING_ERR, "start fails at SET_VRING_ERR: NEEDS_RESET, a reset recovers" },
        { VHOST_VSOCK_SET_RUNNING, "start fails at SET_RUNNING: NEEDS_RESET, a reset recovers" },
    };
    unsigned i;

    T_CASE("VRING_ERR: the instance goes and the device needs a reset");
    CHECK_U64(device(CID), VMM_OK, "init");
    start(0);
    g_log[0] = 0;
    CHECK(g_in.err[0] != g_in.err[1], "every queue has its own error eventfd");
    signal_fd(g_in.err[VSOCK_TXQ]);
    drv_io_run();
    CHECK_LOG("RUN:0 KICK:0:- KICK:1:- CLOSE OPEN CID:42", "connections are gone too");
    CHECK_U64(g_v.vd.status, 0xF | DRV_NEEDS_RESET, "NEEDS_RESET");
    CHECK_U64(g_notify_config, 1, "config change notification");

    T_CASE("VRING_ERR written before a reset does not hit the restarted device");
    start(0);
    signal_fd(g_in.err[0]);
    start(0);
    drv_io_run();
    CHECK_U64(g_v.vd.status, 0xF, "still running");

    for (i = 0; i < 4; i++) {
        T_CASE(step[i].name);
        virtio_set_status(&g_v.vd, 0);
        g_fail_req = step[i].req;
        drv_start_expect(&g_v.vd, 0, 0xF | DRV_NEEDS_RESET);
        g_fail_req = 0;
        CHECK(!g_in.running, "stopped");
        CHECK_U64(*drv_evl_events(g_v.vd.queues[0].kick_fd), EPOLLIN, "kicks came back");
        start(0);
        CHECK(g_in.running, "a reset recovers");
    }

    T_CASE("a driver that leaves a packet queue disabled gets NEEDS_RESET");
    virtio_set_status(&g_v.vd, 0);
    g_log[0] = 0;
    virtio_set_status(&g_v.vd, 3);
    virtio_set_driver_features(&g_v.vd, 1, 1);
    virtio_set_status(&g_v.vd, 0xB);
    virtio_set_status(&g_v.vd, 0xF);
    CHECK_U64(g_v.vd.status, 0xF | DRV_NEEDS_RESET, "NEEDS_RESET");
    CHECK_LOG("", "nothing handed over");
}

/* ------------------------------------------------------------------ */
/* 用例：真的 vhost-vsock                                              */
/* ------------------------------------------------------------------ */

#define PORT 1234u

static uint32_t g_cid;              /* 这次测试占到的 CID */
static uint32_t g_peer_port;        /* host 一侧 socket 的端口，从 REQUEST 里得到 */

static void die(const char *what)
{
    printf("%s: %s\n", what, strerror(errno));
    exit(2);
}

/* 找一个没人用的 CID。别的测试和虚拟机也在这台 host 上 */
static bool real_device(void)
{
    unsigned i;

    for (i = 0; i < 16; i++) {
        g_cid = 0x40000000u + (((unsigned)getpid() * 16 + i) & 0xfffffffu);
        if (device(g_cid) == VMM_OK)
            return true;
    }
    return false;
}

/* 非阻塞地开始连 guest 的 PORT */
static int host_connect(int type)
{
    struct sockaddr_vm a = { .svm_family = AF_VSOCK, .svm_cid = g_cid, .svm_port = PORT };
    int s = socket(AF_VSOCK, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);

    if (s < 0)
        die("socket(AF_VSOCK)");
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) == 0 || errno != EINPROGRESS)
        die("connect");
    return s;
}

static short host_wait(int s, short events)
{
    struct pollfd p = { .fd = s, .events = events };

    return poll(&p, 1, WAIT_MS) == 1 ? p.revents : 0;
}

static int host_error(int s)
{
    int e = 0;
    socklen_t n = sizeof(e);

    getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &n);
    return e;
}

/* 等设备在接收队列上还回第 n 个 buffer */
static bool guest_wait_rx(unsigned n)
{
    unsigned left;

    for (left = WAIT_MS; left && drv_used(VSOCK_RXQ) < n; left--) {
        drv_io_run();
        usleep(1000);
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return drv_used(VSOCK_RXQ) >= n;
}

static void guest_send(uint16_t op, uint16_t type, const char *data)
{
    uint32_t len = (uint32_t)strlen(data);
    struct virtio_vsock_hdr h = {
        .src_cid = g_cid, .dst_cid = VMADDR_CID_HOST, .src_port = PORT, .dst_port = g_peer_port,
        .len = len, .type = type, .op = op, .buf_alloc = 65536,
    };
    char spec[32];
    struct chain c;

    snprintf(spec, sizeof(spec), "o%zu o%u", sizeof(h), len ? len : 1);
    c = drv_post(VSOCK_TXQ, spec);
    memcpy(c.out, &h, sizeof(h));
    memcpy(c.out + sizeof(h), data, len);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    virtio_kick(&g_v.vd, VSOCK_TXQ);
}

/* host 连过来、guest 接受，返回 host 的 socket。用掉接收队列的第一个 buffer */
static int real_connect(void)
{
    struct chain rx = drv_post(VSOCK_RXQ, "i44 i100");
    const struct virtio_vsock_hdr *h = (const void *)rx.in;
    int s;

    virtio_kick(&g_v.vd, VSOCK_RXQ);
    s = host_connect(SOCK_STREAM);
    CHECK(guest_wait_rx(1), "the REQUEST arrived");
    CHECK_U64(h->op, VIRTIO_VSOCK_OP_REQUEST, "op");
    CHECK_U64(h->dst_cid, g_cid, "dst_cid");
    CHECK_U64(h->src_cid, VMADDR_CID_HOST, "src_cid");
    CHECK_U64(h->dst_port, PORT, "dst_port");
    g_peer_port = h->src_port;
    guest_send(VIRTIO_VSOCK_OP_RESPONSE, VIRTIO_VSOCK_TYPE_STREAM, "");
    CHECK(host_wait(s, POLLOUT) & POLLOUT, "connected");
    CHECK_U64(host_error(s), 0, "no error");
    return s;
}

static void real_roundtrip(int s)
{
    struct chain rx = drv_post(VSOCK_RXQ, "i44 i100");
    const struct virtio_vsock_hdr *h = (const void *)rx.in;
    unsigned before = g_notify[VSOCK_RXQ];
    char got[16] = "";

    virtio_kick(&g_v.vd, VSOCK_RXQ);
    if (send(s, "to guest", 8, 0) != 8)
        die("send");
    CHECK(guest_wait_rx(2), "the data arrived");
    CHECK_U64(h->op, VIRTIO_VSOCK_OP_RW, "op");
    CHECK_U64(h->len, 8, "len");
    CHECK(!memcmp(rx.in + 44, "to guest", 8), "bytes for the guest");
    drv_io_run();
    CHECK(g_notify[VSOCK_RXQ] > before, "receive queue interrupt");
    guest_send(VIRTIO_VSOCK_OP_RW, VIRTIO_VSOCK_TYPE_STREAM, "to host");
    CHECK(host_wait(s, POLLIN) & POLLIN, "readable");
    CHECK_U64(recv(s, got, sizeof(got), 0), 7, "bytes for the host");
    CHECK(!strcmp(got, "to host"), "got %s", got);
}

static void check_disconnected(int s)
{
    CHECK(host_wait(s, POLLIN) & POLLERR, "the host sees the connection go");
    CHECK_U64(host_error(s), ECONNRESET, "reason");
}

static void case_real(void)
{
    /* 断开了的 socket 到最后才关：内核在 close 时可能还往这个 CID 发一个 RST，它会占掉
     * 用例给新连接准备的接收 buffer */
    int s, left, old[2], n = 0;

    T_CASE("real vhost-vsock: a host socket reaches the driver and data passes both ways");
    if (!real_device()) {
        CHECK(false, "no usable CID: %s", g_last_log);
        return;
    }
    start(0);
    s = real_connect();
    real_roundtrip(s);

    T_CASE("real vhost-vsock: the CID is taken as long as the device exists");
    {
        uint64_t cid = g_cid;
        int fd = open("/dev/vhost-vsock", O_RDWR | O_CLOEXEC);

        CHECK(ioctl(fd, VHOST_VSOCK_SET_GUEST_CID, &cid) < 0 && errno == EADDRINUSE, "in use");
        close(fd);
    }

    T_CASE("real vhost-vsock: a reset disconnects the host, nothing old reaches the new driver");
    if (send(s, "late", 4, 0) != 4)     /* 没有接收 buffer，留在内核的队列里 */
        die("send");
    virtio_set_status(&g_v.vd, 0);
    check_disconnected(s);
    old[n++] = s;
    start(0);
    s = real_connect();                 /* 第一个包就是新连接的 REQUEST */
    real_roundtrip(s);

    T_CASE("real vhost-vsock: a broken avail index reports VRING_ERR, reset recovers");
    __atomic_store_n(&drv_avail(VSOCK_TXQ)[1],
                     (uint16_t)(drv_avail(VSOCK_TXQ)[1] + VIRTIO_VSOCK_QUEUE_SIZE + 1),
                     __ATOMIC_SEQ_CST);
    virtio_kick(&g_v.vd, VSOCK_TXQ);
    for (left = WAIT_MS; left && !(g_v.vd.status & DRV_NEEDS_RESET); left--) {
        drv_io_run();
        usleep(1000);
    }
    CHECK_U64(g_v.vd.status, 0xF | DRV_NEEDS_RESET, "NEEDS_RESET");
    check_disconnected(s);
    old[n++] = s;
    start(0);
    s = real_connect();
    real_roundtrip(s);
    vhost_vsock_close(&g_v);
    check_disconnected(s);
    close(s);
    while (n--)
        close(old[n]);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    if (argc > 1 && !strcmp(argv[1], "-v"))
        vmm_log_level = 3;
    T_HANG_GUARD(120);                  /* 只兜处理写成死循环 */

    case_open();
    case_start();
    case_reset();
    case_irq();
    case_errors();
    g_real = true;
    if (access("/dev/vhost-vsock", R_OK | W_OK) < 0)
        printf("  SKIP real vhost-vsock: /dev/vhost-vsock: %s\n", strerror(errno));
    else
        case_real();
    return T_SUMMARY();
}
